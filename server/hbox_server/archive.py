"""Архив часов и состояние бокса для внешних систем (k0belek) по ключу потока (hbox-wwa, hbox-89k).

Ключ тот же, что у ссылки живого потока: ?key=<ключ> или Authorization: Bearer <ключ>.

    GET /hbox/v1/stream/<бокс>/hours?from=&to=   (ISO 8601 или секунды Unix; по умолчанию последние сутки)
        → {"archive": true, "hours": [{"hour": "2026-12-08T10:00:00Z", "state": "ready|sending|missing",
                                       "files": [{"name", "start", "bytes", "done"}]}]}
    GET /hbox/v1/stream/<бокс>/<YYYYMMDDHH>.mp3   (час по UTC)
        → MP3 часа: готовые файлы, начатые в этот час, подряд; 404 — на сервере нет (state: sending|missing)
    GET /hbox/v1/stream/<бокс>/status
        → состояние: на связи ли, пишет ли, сигнал, карта, очередь, потери, прошивка, последний файл

Хранение на сервере — 7 дней. Пропущенный при обрыве час бокс досылает с карты сам; пока досылает —
state "sending". Архив на сервере выключен на сайте — "archive": false, часы — только выдачей с бокса
(push.py).
"""

import time
from datetime import datetime, timezone
from pathlib import Path

from starlette.requests import Request
from starlette.responses import JSONResponse, StreamingResponse

from . import push

# не больше, чем хранится на сервере, с запасом
RANGE_MAX = 8 * 86400
# бокс спрашивает настройки не реже чем раз в 5 мин; столько без связи — не на связи
ONLINE_S = 15 * 60


def _iso(t: int) -> str:
    return datetime.fromtimestamp(t, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _start(name: str) -> int | None:
    """Время начала из имени <канал>_YYYYMMDD_HHMMSS.<ext> (UTC)."""
    from .app import NAME

    m = NAME.match(name)
    if not m:
        return None
    return int(datetime.strptime(m[1] + m[2], "%Y%m%d%H%M%S").replace(tzinfo=timezone.utc).timestamp())


def files(dev: str, t0: int, t1: int) -> list[dict]:
    """Файлы бокса на сервере (готовые и досылаемые), начатые в [t0, t1), по времени."""
    from .app import DATA

    out = []
    for p in (DATA / dev).glob("*/*"):
        start = _start(p.name)
        if start is not None and t0 <= start < t1:
            out.append({"name": p.name, "start": start, "bytes": p.stat().st_size, "done": True, "path": p})
    for p in (DATA / ".partial" / dev).glob("*.part"):
        start = _start(p.name[:-5])
        if start is not None and t0 <= start < t1:
            out.append({"name": p.name[:-5], "start": start, "bytes": p.stat().st_size, "done": False, "path": p})
    return sorted(out, key=lambda f: (f["start"], not f["done"]))


def _range(q) -> tuple[int, int]:
    now = int(time.time())
    t1 = push._time(q["to"]) if q.get("to") else now
    t0 = push._time(q["from"]) if q.get("from") else t1 - 86400
    t0 -= t0 % 3600
    if not 0 < t0 < t1 or t1 - t0 > RANGE_MAX:
        raise ValueError
    return t0, t1


async def hours(request: Request):
    found = push._device(request)
    if not found:
        return JSONResponse({"error": "bad key"}, status_code=401)
    dev, d = found
    try:
        t0, t1 = _range(request.query_params)
    except (ValueError, TypeError, OverflowError):
        return JSONResponse({"error": "from, to: ISO 8601 или секунды Unix, не больше 8 суток"}, status_code=400)
    got = files(dev, t0, t1)
    out = []
    for h in range(t0, t1, 3600):
        fs = [f for f in got if h <= f["start"] < h + 3600]
        state = "ready" if any(f["done"] for f in fs) else "sending" if fs else "missing"
        out.append({"hour": _iso(h), "state": state,
                    "files": [{"name": f["name"], "start": _iso(f["start"]), "bytes": f["bytes"], "done": f["done"]}
                              for f in fs]})
    return JSONResponse({"archive": d.get("archive", True), "hours": out})


def _cat(paths: list[Path]):
    for p in paths:
        with open(p, "rb") as f:
            while chunk := f.read(65536):
                yield chunk


async def hour_mp3(request: Request):
    found = push._device(request)
    if not found:
        return JSONResponse({"error": "bad key"}, status_code=401)
    dev, _ = found
    name = request.path_params["hour"]
    try:
        h = int(datetime.strptime(name.removesuffix(".mp3"), "%Y%m%d%H").replace(tzinfo=timezone.utc).timestamp())
        if not name.endswith(".mp3"):
            raise ValueError
    except ValueError:
        return JSONResponse({"error": "ждём <YYYYMMDDHH>.mp3 (час по UTC)"}, status_code=404)
    fs = files(dev, h, h + 3600)
    ready = [f["path"] for f in fs if f["done"] and f["name"].endswith(".mp3")]
    if not ready:
        return JSONResponse({"error": "not on server", "state": "sending" if fs else "missing"}, status_code=404)
    return StreamingResponse(_cat(ready), media_type="audio/mpeg",
                             headers={"Content-Length": str(sum(p.stat().st_size for p in ready)),
                                      "Content-Disposition": f'attachment; filename="{dev}_{name}"'})


async def status(request: Request):
    found = push._device(request)
    if not found:
        return JSONResponse({"error": "bad key"}, status_code=401)
    dev, d = found
    st = d.get("status", {})
    seen = d.get("seen")
    last = max((f["start"] for f in files(dev, 0, 2**31) if f["done"]), default=None)
    boot = (d.get("boots") or [{}])[-1]
    return JSONResponse({
        "device": dev,
        "online": bool(seen and time.time() - seen < ONLINE_S),
        "seen": _iso(seen) if seen else None,
        "recording": st.get("rec") == 1,
        "signal_csq": st.get("csq"),
        "operator": st.get("op"),
        "sd_free_mb": st.get("sd_free"),
        "sd_total_mb": st.get("sd_total"),
        "queue_files": st.get("pending"),
        "queue_mb": st.get("pending_mb"),
        "dropped_files": st.get("dropped"),
        "audio_overflows": st.get("overflows"),
        "uptime_min": st.get("uptime"),
        "last_boot": {"at": _iso(boot["t"]), "reset": boot.get("reset")} if boot.get("t") else None,
        "firmware": st.get("fw"),
        "last_file_on_server": _iso(last) if last else None,
        "archive": d.get("archive", True),
    })
