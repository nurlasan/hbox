"""Документация для внешних систем (/hbox/api, открыта): api.md и openapi.yaml рядом.

Секретов здесь быть не должно: страница видна всем.
"""

from pathlib import Path

import markdown
from starlette.requests import Request
from starlette.responses import PlainTextResponse

from .project import DOC_STYLE

HERE = Path(__file__).parent
BASE = "/hbox/api"

STYLE = """
.doc pre{background:#0f172a;color:#e2e8f0;padding:12px 14px;border-radius:10px;overflow-x:auto;line-height:1.45}
.doc pre code{background:none;color:inherit;padding:0} .doc td code{overflow-wrap:anywhere}
.doc table{display:block;overflow-x:auto}
"""

DIAGRAM = """<div class="diagram"><svg viewBox="0 0 760 456" xmlns="http://www.w3.org/2000/svg" role="img"
aria-label="Схема: боксы, сервер и k0belek" font-family="system-ui,sans-serif" text-anchor="middle">
<defs><marker id="ar" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto">
<path d="M0,0L10,5L0,10z" fill="#64748b"/></marker></defs>
<style>.bx{fill:#fff;stroke:#cbd5e1;stroke-width:1.5}.t{font-size:14px;font-weight:700;fill:#0f172a}
.s{font-size:12px;fill:#475569}.l{stroke:#64748b;stroke-width:1.5;fill:none;marker-end:url(#ar)}</style>
<rect width="760" height="456" rx="12" fill="#fff"/>
<rect x="24" y="232" width="712" height="208" rx="12" fill="#f1f5f9" stroke="#cbd5e1"/>
<text class="t" x="380" y="256">Сервер 5.222.76.197, Docker Compose</text>
<path class="l" d="M140 88V270"/><path class="l" d="M620 88V136"/><path class="l" d="M620 192V270"/>
<path class="l" d="M240 302H278"/><path class="l" d="M520 302H482"/><path class="l" d="M380 334V372"/>
<path class="l" d="M250 52H380V164H508" stroke-dasharray="5 4"/>
<rect class="bx" x="24" y="16" width="226" height="72" rx="10"/><text class="t" x="137" y="40">Бокс Hbox</text>
<text class="s" x="137" y="58">микрофон, MP3, microSD</text><text class="s" x="137" y="75">сотовый модем</text>
<rect x="510" y="16" width="226" height="72" rx="10" fill="#eef2ff" stroke="#6366f1" stroke-width="2"/>
<text class="t" x="623" y="40">k0belek</text><text class="s" x="623" y="58">живой поток, архив часов,</text>
<text class="s" x="623" y="75">состояние бокса</text>
<rect class="bx" x="510" y="138" width="226" height="54" rx="10"/><text class="t" x="623" y="160">Cloudflare</text>
<text class="s" x="623" y="178">hbox.fabtech.uz:443</text>
<rect class="bx" x="40" y="272" width="200" height="62" rx="10"/><text class="t" x="140" y="298">proxy (nginx)</text>
<text class="s" x="140" y="317">TLS, порт 18443</text>
<rect class="bx" x="280" y="272" width="200" height="62" rx="10"/><text class="t" x="380" y="298">server (hbox-server)</text>
<text class="s" x="380" y="317">API и сайт, порт 8000</text>
<rect class="bx" x="520" y="272" width="200" height="62" rx="10"/><text class="t" x="620" y="298">tunnel (cloudflared)</text>
<text class="s" x="620" y="317">исходящий тоннель</text>
<rect class="bx" x="280" y="374" width="200" height="54" rx="10"/><text class="t" x="380" y="396">~/hbox/data</text>
<text class="s" x="380" y="414">MP3 за 7 дней, настройки</text>
<g text-anchor="start"><text class="s" x="152" y="156">HTTPS: часы, живые</text>
<text class="s" x="152" y="172">куски, состояние</text><text class="s" x="390" y="112">запасной путь</text>
<text class="s" x="632" y="116">ключ потока</text><text class="s" x="632" y="216">тоннель</text></g></svg></div>"""


async def index(request: Request):
    from .admin import page

    title, text = (HERE / "api.md").read_text().split("\n", 1)
    html = markdown.markdown(text, extensions=["tables", "sane_lists", "fenced_code"])
    body = (f'<div class="doc"><div class="hero"><h1>{title.removeprefix("# ")}</h1>'
            f'<p><a href="{BASE}/openapi.yaml" download>openapi.yaml</a> · '
            f'<a href="{BASE}/hbox-api.md" download>скачать .md</a></p></div>'
            f'{html.replace("<p>{diagram}</p>", DIAGRAM)}</div>')
    r = page("Hbox API", f"<style>{DOC_STYLE}{STYLE}</style>{body}")
    r.headers["X-Robots-Tag"] = "noindex"
    return r


async def openapi(request: Request):
    return PlainTextResponse((HERE / "openapi.yaml").read_text(), media_type="application/yaml",
                             headers={"X-Robots-Tag": "noindex"})


async def api_md(request: Request):
    text = (HERE / "api.md").read_text().replace("{diagram}\n\n", "")
    return PlainTextResponse(text.replace("(/hbox/api/", "(https://hbox.fabtech.uz/hbox/api/"),
                             media_type="text/markdown; charset=utf-8", headers={"X-Robots-Tag": "noindex"})
