"""Выдача записей с бокса напрямую на приёмник клиента, минуя наш сервер (hbox-9jj).

Наш сервер здесь — только команды и состояние: звук идёт с SD-карты бокса прямо на приёмник клиента
(исходящее соединение с бокса — NAT оператора не мешает). Приёмник говорит тем же протоколом файлов,
что и наш сервер (docs/protocol.md, «Файлы с докачкой»): им может быть копия hbox-server у клиента.

Клиент — по ключу потока бокса (тот же, что у ссылки живого потока, выдаётся на сайте):

    POST   /hbox/v1/stream/<бокс>/push   {"url": "https://host[:port][/путь API]", "token": "...",
                                          "from": "2026-12-07T10:00:00Z" | секунды Unix, "to": ...,
                                          "live": true|false, "ca": "-----BEGIN CERTIFICATE-----..."}
           → 200 {"id": "..."}            новый запрос заменяет прежний
    GET    /hbox/v1/stream/<бокс>/push   → {"request": {...}, "status": {...}} (без токена и CA)
    DELETE /hbox/v1/stream/<бокс>/push   → 200 — отменить (живой поток останавливается)

Бокс узнаёт о запросе из ответа /config (поля push_*), CA приёмника берёт с GET /hbox/v1/push/ca и
сообщает ход с каждым /config: push=<id>&push_state=run|live|done|fail&push_files=&push_missing=&push_err=.
"""

import re
import secrets
import time
import zlib
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import urlsplit

from starlette.requests import Request
from starlette.responses import JSONResponse, PlainTextResponse

from . import devices, stream

HOST = re.compile(r"^[A-Za-z0-9.-]{1,63}$")
API_PATH = re.compile(r"^(/[A-Za-z0-9._~-]+){0,4}$")
# токен уходит в заголовок Authorization с бокса — только безопасные символы
TOKEN = re.compile(r"^[A-Za-z0-9._~-]{1,64}$")
PUSH_ID = re.compile(r"^[0-9a-f]{8}$")
STATES = ("run", "live", "done", "fail")
# не больше, чем лежит на карте
RANGE_MAX = 7 * 86400
# модем ML307R берёт сертификат одним куском, 6 КБ уже не принял
CA_MAX = 4096
# пока есть запрос, бокс спрашивает настройки чаще: отмену и новый запрос видит быстрее
RECHECK = 60
DEFAULT_CA = Path(__file__).parent / "push_ca.pem"  # ISRG Root X1 (Let's Encrypt)


def _time(v) -> int:
    if isinstance(v, bool):
        raise ValueError
    if isinstance(v, (int, float)):
        return int(v)
    return int(datetime.fromisoformat(str(v).replace("Z", "+00:00")).astimezone(timezone.utc).timestamp())


def parse(body: dict, now: float | None = None) -> dict:
    """Запрос клиента → команда боксу; ValueError — с понятным текстом."""
    if not isinstance(body, dict):
        raise ValueError("ждём JSON-объект")
    u = urlsplit(str(body.get("url", "")))
    try:
        port = u.port or 443
    except ValueError:
        raise ValueError("url: плохой порт") from None
    path = u.path.rstrip("/") or "/hbox/v1"
    if u.scheme != "https" or not HOST.match(u.hostname or "") or u.query or u.username or not API_PATH.match(path):
        raise ValueError("url: https://хост[:порт][/путь API]")
    token = str(body.get("token", ""))
    if not TOKEN.match(token):
        raise ValueError("token: 1–64 символа [A-Za-z0-9._~-]")
    live = body.get("live", False)
    if not isinstance(live, bool):
        raise ValueError("live: true/false")
    t0 = t1 = 0
    if body.get("from") is not None or body.get("to") is not None:
        try:
            t0, t1 = _time(body["from"]), _time(body["to"])
        except (KeyError, ValueError, TypeError, OverflowError):
            raise ValueError("from, to: ISO 8601 или секунды Unix") from None
        t0 -= t0 % 3600  # файлы часовые: от начала часа
        now = now or time.time()
        if not 0 < t0 < t1 or t1 - t0 > RANGE_MAX + 3600 or t1 < now - RANGE_MAX - 86400:
            raise ValueError("from < to, не больше 7 суток (столько хранит карта)")
    if not t1 and not live:
        raise ValueError("нужны from/to или live")
    ca = body.get("ca") or DEFAULT_CA.read_text()
    if (not isinstance(ca, str) or len(ca) > CA_MAX or ca.count("-----BEGIN CERTIFICATE-----") != 1
            or "-----END CERTIFICATE-----" not in ca):
        raise ValueError(f"ca: один сертификат PEM, до {CA_MAX} байт")
    return {"id": secrets.token_hex(4), "host": u.hostname, "port": port, "path": path, "token": token,
            "from": t0, "to": t1, "live": live, "ca": ca.strip() + "\n", "created": int(now or time.time())}


def public(p: dict | None) -> dict | None:
    return p and {k: v for k, v in p.items() if k not in ("token", "ca")}


def active(d: dict) -> dict | None:
    """Команда для бокса: запрос есть и не закончен (живой поток не кончается, пока его не отменят)."""
    p = d.get("push")
    if not p:
        return None
    st = d.get("push_status") or {}
    if st.get("id") == p["id"] and st.get("state") in ("done", "fail") and not p["live"]:
        return None
    return p


def config_fields(d: dict) -> dict:
    p = active(d)
    if not p:
        return {}
    return {"push": p["id"], "push_host": p["host"], "push_port": p["port"], "push_path": p["path"],
            "push_token": p["token"], "push_from": p["from"], "push_to": p["to"], "push_live": p["live"],
            "push_ca": f"{zlib.crc32(p['ca'].encode()):08x}"}


def report(q) -> dict | None:
    """Ход запроса из параметров /config."""
    pid, state = q.get("push", ""), q.get("push_state", "")
    if not PUSH_ID.match(pid) or state not in STATES:
        return None
    st = {"id": pid, "state": state, "at": int(time.time())}
    for k in ("files", "missing", "err"):
        try:
            st[k] = int(q[f"push_{k}"])
        except (KeyError, ValueError):
            pass
    return st


def _device(request: Request) -> tuple[str, dict] | None:
    dev = request.path_params["dev"]
    d = devices.load().get(dev)
    key = stream.key_of(request)
    if not d or not d.get("stream_key") or not key or not secrets.compare_digest(d["stream_key"], key):
        return None
    return dev, d


async def api(request: Request):
    found = _device(request)
    if not found:
        return JSONResponse({"error": "bad key"}, status_code=401)
    dev, d = found
    if request.method == "POST":
        try:
            p = parse(await request.json())
        except ValueError as e:
            return JSONResponse({"error": str(e)}, status_code=400)
        devices.update(dev, push=p, push_status=None)
        return JSONResponse({"id": p["id"]})
    if request.method == "DELETE":
        devices.update(dev, push=None)
        return JSONResponse({"ok": True})
    st = d.get("push_status")
    p = d.get("push")
    return JSONResponse({"request": public(p), "status": st if p and st and st.get("id") == p["id"] else None,
                         "seen": d.get("seen")})


async def ca(request: Request):
    """CA приёмника для бокса (по токену устройства)."""
    from .app import device_of

    dev = device_of(request)
    if not dev:
        return JSONResponse({"error": "unknown device"}, status_code=401)
    p = active(devices.load()[dev])
    if not p:
        return JSONResponse({"error": "no push"}, status_code=404)
    return PlainTextResponse(p["ca"])
