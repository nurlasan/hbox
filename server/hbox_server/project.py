"""Страница проекта (/task → /hbox/admin/task, за входом) и политика конфиденциальности (/privacy, открыта).

Текст — project.md и privacy.md рядом (Markdown), схема и живой список плат — здесь.
"""

import os
import time
from pathlib import Path

import markdown
from starlette.requests import Request
from starlette.responses import PlainTextResponse

from . import devices

HERE = Path(__file__).parent

DOC_STYLE = """
.doc{max-width:980px;margin:0 auto}
.doc h1{font-size:30px;margin:6px 0 4px} .doc h2{font-size:21px;margin:34px 0 10px;padding-top:14px;
border-top:1px solid var(--line)} .doc h3{font-size:16px;margin:20px 0 6px}
.doc p,.doc li{line-height:1.55} .doc ul,.doc ol{padding-left:22px}
.doc table{border-collapse:collapse;width:100%;margin:8px 0 14px;background:var(--card);border-radius:10px;
overflow:hidden;box-shadow:0 1px 2px rgba(0,0,0,.05)}
.doc th,.doc td{text-align:left;padding:8px 12px;border-bottom:1px solid var(--line);vertical-align:top}
.doc th{background:var(--chip);font-size:13px} .doc tr:last-child td{border-bottom:0}
.doc code{background:var(--chip);padding:1px 5px;border-radius:5px;font-size:.92em}
.hero{background:linear-gradient(135deg,#1e3a8a,#7c3aed);color:#fff;border-radius:16px;padding:22px 26px;
margin-bottom:18px} .hero h1{color:#fff;margin:0} .hero p{margin:6px 0 0;opacity:.9}
.hero a{color:#fff;font-weight:600}
.boards{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:10px;margin:12px 0}
.bd{background:var(--card);border-radius:12px;padding:10px 12px;box-shadow:0 1px 2px rgba(0,0,0,.06)}
.bd b{font-size:15px} .bd .small{line-height:1.5}
.diagram{background:var(--card);border-radius:14px;padding:10px;box-shadow:0 1px 2px rgba(0,0,0,.06);
overflow-x:auto} .diagram svg{min-width:860px;width:100%;height:auto;display:block}
"""

# Схема: бокс → пути → сервер → потребители. Цвета — как на сайте.
DIAGRAM = """<svg viewBox="0 0 1000 470" xmlns="http://www.w3.org/2000/svg" font-family="system-ui,sans-serif">
<defs><marker id="ar" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto">
<path d="M0,0L10,5L0,10z" fill="#64748b"/></marker>
<marker id="ag" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto">
<path d="M0,0L10,5L0,10z" fill="#7c3aed"/></marker></defs>
<style>.bx{fill:#fff;stroke:#cbd5e1;stroke-width:1.5}.t{font-size:14px;font-weight:700;fill:#0f172a}
.s{font-size:11.5px;fill:#475569}.l{stroke:#64748b;stroke-width:1.8;fill:none;marker-end:url(#ar)}
.lp{stroke:#7c3aed;stroke-width:1.8;fill:none;stroke-dasharray:6 4;marker-end:url(#ag)}
.cap{font-size:11px;fill:#334155}.zone{fill:#f8fafc;stroke:#e2e8f0;stroke-dasharray:4 4}</style>
<rect class="zone" x="10" y="20" width="230" height="430" rx="14"/>
<text class="s" x="24" y="42">Заведение</text>
<rect class="bx" x="28" y="60" width="194" height="196" rx="12"/>
<text class="t" x="44" y="86">Бокс Hbox</text>
<text class="s" x="44" y="108">ESP32-S3 SuperMini</text>
<text class="s" x="44" y="128">INMP441 → MP3 128 кбит/с</text>
<text class="s" x="44" y="148">microSD: часы, 7 дней</text>
<text class="s" x="44" y="168">модем ML307R / A7670C</text>
<text class="s" x="44" y="188">сторож, отчёт о сбоях</text>
<text class="s" x="44" y="208">обновление по воздуху</text>
<text class="s" x="44" y="236" font-weight="700" fill="#16a34a">звонит сам (NAT оператора)</text>
<rect class="bx" x="28" y="290" width="194" height="70" rx="12"/>
<text class="t" x="44" y="316">Сотовая сеть</text>
<text class="s" x="44" y="338">activ / Beeline, CGNAT</text>
<path class="l" d="M125 256V288"/>
<rect class="zone" x="270" y="20" width="440" height="430" rx="14"/>
<text class="s" x="284" y="42">Интернет и наш сервер</text>
<rect class="bx" x="290" y="60" width="200" height="62" rx="10"/>
<text class="t" x="304" y="84">Прямой путь</text>
<text class="s" x="304" y="104">5.222.76.197:18443, наш CA</text>
<rect class="bx" x="290" y="140" width="200" height="62" rx="10"/>
<text class="t" x="304" y="164">Cloudflare Tunnel</text>
<text class="s" x="304" y="184">hbox.fabtech.uz — запасной</text>
<rect class="bx" x="290" y="220" width="200" height="62" rx="10" stroke-dasharray="5 4"/>
<text class="t" x="304" y="244">Старый адрес</text>
<text class="s" x="304" y="264">178.104.149.56 → пересылка</text>
<path class="l" d="M222 325C255 325 258 91 288 91"/>
<path class="l" d="M222 330C262 330 262 171 288 171"/>
<path class="l" d="M222 335C268 335 270 251 288 251"/>
<rect x="520" y="60" width="176" height="300" rx="12" fill="#eef2ff" stroke="#6366f1" stroke-width="1.5"/>
<text class="t" x="536" y="86">Сервер 5.222.76.197</text>
<text class="s" x="536" y="106">Hetzner hel1, docker</text>
<text class="s" x="536" y="132">• nginx :18443</text>
<text class="s" x="536" y="152">• hbox-server</text>
<text class="s" x="536" y="172">  приём с докачкой</text>
<text class="s" x="536" y="192">  живой поток, архив</text>
<text class="s" x="536" y="212">  команды, прошивки</text>
<text class="s" x="536" y="232">• cloudflared</text>
<text class="s" x="536" y="258">записи — 7 дней</text>
<text class="s" x="536" y="284">SSH — только Tailscale</text>
<text class="s" x="536" y="304">снаружи: 18443, 41641/udp</text>
<path class="l" d="M490 91H518"/><path class="l" d="M490 171H518"/><path class="l" d="M490 251H518"/>
<rect class="bx" x="290" y="370" width="200" height="62" rx="10"/>
<text class="t" x="304" y="394">GitHub Actions</text>
<text class="s" x="304" y="414">сборка прошивки → релизы</text>
<path class="l" d="M490 400C540 400 560 380 580 362"/>
<rect class="zone" x="740" y="20" width="250" height="430" rx="14"/>
<text class="s" x="754" y="42">Кто пользуется</text>
<rect class="bx" x="758" y="60" width="214" height="80" rx="10"/>
<text class="t" x="772" y="84">Сайт</text>
<text class="s" x="772" y="104">вход Google, платы, часы,</text>
<text class="s" x="772" y="122">настройки, прошивка, LIVE</text>
<rect class="bx" x="758" y="158" width="214" height="100" rx="10"/>
<text class="t" x="772" y="182">k0belek / ЕЦП</text>
<text class="s" x="772" y="202">поток Icecast по ключу</text>
<text class="s" x="772" y="220">архив часов, состояние</text>
<text class="s" x="772" y="238">/stream/&lt;бокс&gt;/…</text>
<rect class="bx" x="758" y="300" width="214" height="80" rx="10" stroke="#7c3aed"/>
<text class="t" x="772" y="324">Приёмник клиента</text>
<text class="s" x="772" y="344">часы с карты и поток</text>
<text class="s" x="772" y="362">прямо с бокса (push)</text>
<path class="l" d="M696 100H756"/><path class="l" d="M696 208H756"/>
<path class="lp" d="M222 150C420 150 380 440 600 440S740 380 756 350"/>
<text class="cap" x="560" y="432" fill="#7c3aed">push: мимо нашего сервера</text>
</svg>"""


def _doc(name: str, **fmt) -> str:
    text = (HERE / name).read_text()
    for k, v in fmt.items():
        text = text.replace("{" + k + "}", v)
    return text


def _render(md: str) -> str:
    return markdown.markdown(md, extensions=["tables", "sane_lists"])


def _boards() -> str:
    from .admin import ONLINE_S, esc, local

    now = time.time()
    out = []
    for dev, d in sorted(devices.load().items()):
        st = d.get("status", {})
        if str(st.get("fw", "")).startswith("web"):
            continue  # симуляторы
        seen = d.get("seen")
        online = bool(seen and now - seen < ONLINE_S)
        out.append(
            f'<div class="bd"><b>{esc(dev)}</b> <span class="dot{" on" if online else ""}"></span>'
            f'<div class="small muted">{"на связи" if online else "нет связи"}'
            f'{" · " + local(seen) if seen else ""}<br>прошивка {esc(st.get("fw", "?"))}'
            f'<br>сигнал {esc(st.get("csq", "–"))} · {esc(st.get("op", ""))}'
            f'<br>{"пишет" if st.get("rec") else "не пишет"} · очередь {esc(st.get("pending_mb", "–"))} МБ</div></div>')
    return f'<div class="boards">{"".join(out)}</div>'


async def task(request: Request):
    from .admin import BASE, page

    body = (f'<div class="doc"><div class="hero"><h1>Hbox — проект</h1>'
            f"<p>Схема, порядок работы, что сделано, задачи и решения · "
            f'<a href="{BASE}/task.md" download="hbox-project.md">скачать .md</a> · '
            f'<a href="{BASE}/">к платам</a></p></div>'
            f"<h2>Платы сейчас</h2>{_boards()}"
            f'<h2>Схема</h2><div class="diagram">{DIAGRAM}</div>'
            f"{_render(_doc('project.md').split(chr(10), 1)[1])}</div>")
    return page("Hbox — проект", f"<style>{DOC_STYLE}</style>{body}")


async def task_md(request: Request):
    return PlainTextResponse(_doc("project.md"), media_type="text/markdown; charset=utf-8",
                             headers={"Content-Disposition": 'attachment; filename="hbox-project.md"'})


async def privacy(request: Request):
    from .admin import page

    mail = os.environ.get("HBOX_CONTACT_EMAIL", "").strip()
    md = _doc("privacy.md", contact=f": {mail}" if mail else "", contact_en=f": {mail}" if mail else "")
    return page("Hbox — Privacy Policy", f'<style>{DOC_STYLE}</style><div class="doc">{_render(md)}</div>')
