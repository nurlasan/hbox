"""Вход на сайт через Google (OpenID Connect) — по списку разрешённых адресов.

Настройка (.env): HBOX_GOOGLE_CLIENT_ID, HBOX_GOOGLE_CLIENT_SECRET — клиент OAuth «веб-приложение» в Google
Cloud Console с адресом возврата <HBOX_PUBLIC_URL>/hbox/admin/auth; HBOX_ADMIN_EMAILS — адреса через запятую;
HBOX_SESSION_KEY — случайная строка для подписи cookie (сменить — все выйдут). Без них — только пароль (Basic).

Токен Google берём прямо с его сервера по TLS в обмен на код, поэтому подпись id_token не проверяем
(так разрешает OpenID Connect Core, п. 3.1.3.7); проверяем aud, iss, срок и подтверждённость адреса.
"""

import base64
import hashlib
import hmac
import json
import os
import secrets
import time
import urllib.parse
import urllib.request

from starlette.requests import Request
from starlette.responses import RedirectResponse, Response

COOKIE = "hbox_session"
STATE_COOKIE = "hbox_login_state"
SESSION_S = 30 * 86400
AUTH_URL = "https://accounts.google.com/o/oauth2/v2/auth"
TOKEN_URL = "https://oauth2.googleapis.com/token"
ISSUERS = ("https://accounts.google.com", "accounts.google.com")


def _env(k: str) -> str:
    return os.environ.get(k, "").strip()


def enabled() -> bool:
    return bool(_env("HBOX_GOOGLE_CLIENT_ID") and _env("HBOX_GOOGLE_CLIENT_SECRET") and _env("HBOX_SESSION_KEY")
                and allowed())


def allowed() -> set[str]:
    return {e.strip().lower() for e in _env("HBOX_ADMIN_EMAILS").split(",") if e.strip()}


def _redirect_uri() -> str:
    return _env("HBOX_PUBLIC_URL").rstrip("/") + "/hbox/admin/auth" if _env("HBOX_PUBLIC_URL") else \
        "https://hbox.fabtech.uz/hbox/admin/auth"


def _sign(value: str) -> str:
    mac = hmac.new(_env("HBOX_SESSION_KEY").encode(), value.encode(), hashlib.sha256).hexdigest()
    return f"{value}|{mac}"


def _unsign(token: str) -> str | None:
    value, _, mac = token.rpartition("|")
    if not value or not _env("HBOX_SESSION_KEY"):
        return None
    good = hmac.new(_env("HBOX_SESSION_KEY").encode(), value.encode(), hashlib.sha256).hexdigest()
    return value if hmac.compare_digest(mac, good) else None


def user(request: Request) -> str | None:
    """Адрес вошедшего по cookie или None."""
    if not enabled():
        return None
    value = _unsign(request.cookies.get(COOKIE, ""))
    if not value:
        return None
    email, _, until = value.rpartition("|")
    try:
        if int(until) < time.time():
            return None
    except ValueError:
        return None
    return email if email in allowed() else None


NEXT_COOKIE = "hbox_login_next"


def _next(request: Request) -> str:
    """куда вернуть после входа: только страницы сайта"""
    from .admin import BASE

    n = request.query_params.get("next", "")
    return n if n.startswith(BASE + "/") and "//" not in n and "\\" not in n else BASE + "/"


async def login_page(request: Request):
    from .admin import BASE, page

    if not enabled():
        return RedirectResponse(f"{BASE}/", 303)
    return page("Hbox — вход", f'<div class="box" style="max-width:360px;margin:60px auto;text-align:center">'
                f'<h1>Hbox</h1><p><a class="btn" href="{BASE}/login/google?next={urllib.parse.quote(_next(request))}">'
                f"Войти через Google</a></p>"
                f'<p class="muted small"><a href="{BASE}/?pw=1">войти по паролю</a></p></div>')


async def login(request: Request):
    if not enabled():
        return Response("Вход через Google не настроен", 404)
    state = secrets.token_urlsafe(24)
    q = urllib.parse.urlencode({"client_id": _env("HBOX_GOOGLE_CLIENT_ID"), "redirect_uri": _redirect_uri(),
                                "response_type": "code", "scope": "openid email", "state": state,
                                "prompt": "select_account"})
    r = RedirectResponse(f"{AUTH_URL}?{q}", 303)
    r.set_cookie(STATE_COOKIE, state, max_age=600, path="/hbox/admin", httponly=True, secure=True, samesite="lax")
    r.set_cookie(NEXT_COOKIE, _next(request), max_age=600, path="/hbox/admin", httponly=True, secure=True,
                 samesite="lax")
    return r


def exchange(code: str) -> dict:
    """Код → claims из id_token (запрос к Google; в тестах подменяется)."""
    body = urllib.parse.urlencode({"code": code, "client_id": _env("HBOX_GOOGLE_CLIENT_ID"),
                                   "client_secret": _env("HBOX_GOOGLE_CLIENT_SECRET"),
                                   "redirect_uri": _redirect_uri(), "grant_type": "authorization_code"}).encode()
    req = urllib.request.Request(TOKEN_URL, data=body, headers={"Content-Type": "application/x-www-form-urlencoded"})
    with urllib.request.urlopen(req, timeout=15) as r:
        tok = json.load(r)
    payload = tok["id_token"].split(".")[1]
    return json.loads(base64.urlsafe_b64decode(payload + "=" * (-len(payload) % 4)))


def _fail(text: str) -> Response:
    from .admin import BASE, page

    return page("Вход", f'<p>{text}</p><p><a href="{BASE}/login">Войти ещё раз</a></p>')


async def callback(request: Request):
    import asyncio

    if not enabled():
        return Response("Вход через Google не настроен", 404)
    q = request.query_params
    state = request.cookies.get(STATE_COOKIE, "")
    if not state or not secrets.compare_digest(state, q.get("state", "")) or not q.get("code"):
        return _fail("Вход не удался (устарела страница входа).")
    try:
        claims = await asyncio.to_thread(exchange, q["code"])
    except Exception:
        return _fail("Google не подтвердил вход.")
    email = str(claims.get("email", "")).lower()
    if (claims.get("aud") != _env("HBOX_GOOGLE_CLIENT_ID") or claims.get("iss") not in ISSUERS
            or int(claims.get("exp", 0)) < time.time() or claims.get("email_verified") is not True):
        return _fail("Google не подтвердил вход.")
    if email not in allowed():
        return _fail(f"У {email} нет доступа к сайту Hbox.")
    from .admin import BASE

    nxt = request.cookies.get(NEXT_COOKIE, "")
    r = RedirectResponse(nxt if nxt.startswith(BASE + "/") and "//" not in nxt else f"{BASE}/", 303)
    r.delete_cookie(NEXT_COOKIE, path="/hbox/admin")
    r.set_cookie(COOKIE, _sign(f"{email}|{int(time.time()) + SESSION_S}"), max_age=SESSION_S, path="/hbox/admin",
                 httponly=True, secure=True, samesite="lax")
    r.delete_cookie(STATE_COOKIE, path="/hbox/admin")
    return r


async def logout(request: Request):
    from .admin import BASE

    r = RedirectResponse(f"{BASE}/login" if enabled() else f"{BASE}/", 303)
    r.delete_cookie(COOKIE, path="/hbox/admin")
    return r
