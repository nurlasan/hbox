# Project Instructions for AI Agents

This file provides instructions and context for AI coding agents working on this project.

<!-- BEGIN BEADS INTEGRATION v:1 profile:minimal hash:1105d646 -->
## Beads Issue Tracker

This project uses **bd (beads)** for issue tracking. Run `bd prime` to see full workflow context and commands.

### Quick Reference

```bash
bd ready              # Find available work
bd show <id>          # View issue details
bd update <id> --claim  # Claim work
bd close <id>         # Complete work
```

### Rules

- Use `bd` for ALL task tracking — do NOT use TodoWrite, TaskCreate, or markdown TODO lists
- Run `bd prime` for detailed command reference and session close protocol
- Use `bd remember` for persistent knowledge — do NOT use MEMORY.md files

**Architecture in one line:** issues live in a local Dolt DB; sync uses `refs/dolt/data` on your git remote; `.beads/issues.jsonl` is a passive export. See https://github.com/gastownhall/beads/blob/main/docs/core-concepts/sync-concepts.md for details and anti-patterns.

## Agent Context Profiles

The managed Beads block is task-tracking guidance, not permission to override repository, user, or orchestrator instructions.

- **Conservative (default)**: Use `bd` for task tracking. Do not run git commits, git pushes, or Dolt remote sync unless explicitly asked. At handoff, report changed files, validation, and suggested next commands.
- **Minimal**: Keep tool instruction files as pointers to `bd prime`; use the same conservative git policy unless active instructions say otherwise.
- **Team-maintainer**: Only when the repository explicitly opts in, agents may close beads, run quality gates, commit, and push as part of session close. A current "do not commit" or "do not push" instruction still wins.

## Session Completion

This protocol applies when ending a Beads implementation workflow. It is subordinate to explicit user, repository, and orchestrator instructions.

1. **File issues for remaining work** - Create beads for anything that needs follow-up
2. **Run quality gates** (if code changed) - Tests, linters, builds
3. **Update issue status** - Close finished work, update in-progress items
4. **Handle git/sync by active profile**:
   ```bash
   # Conservative/minimal/default: report status and proposed commands; wait for approval.
   git status

   # Team-maintainer opt-in only, unless current instructions forbid it:
   git pull --rebase
   git push
   git status
   ```
5. **Hand off** - Summarize changes, validation, issue status, and any blocked sync/commit/push step

**Critical rules:**
- Explicit user or orchestrator instructions override this Beads block.
- Do not commit or push without clear authority from the active profile or the current user request.
- If a required sync or push is blocked, stop and report the exact command and error.
<!-- END BEADS INTEGRATION -->


## Build & Test

Прошивка (`firmware/`, ESP-IDF v5.5, ESP32-S3) собирается только в GitHub Actions (`.github/workflows/firmware.yml`,
артефакт `hbox-firmware`: bootloader.bin 0x0, partition-table.bin 0x8000, hbox.bin 0x10000). Локально образ espressif/idf не тянуть: 12 ГБ, диск сервера переполняется.

```bash
gh run list -R nurlasan/hbox -L 3          # статус сборки
gh run download -R nurlasan/hbox -n hbox-firmware -D <папка>
```

Windows-утилиты — `pcclient/` (esp_flash.bat, bench.bat, net.bat).

Сервер (`server/`, протокол — `docs/protocol.md`) — на своём сервере 5.222.76.197 (Hetzner hel1,
`ssh hbox-kt`, только через Tailscale), снаружи только порт 18443 (nginx `deploy/nginx.conf`) и Cloudflare-тоннель
hbox.fabtech.uz. Ключи TLS — `deploy/tls/`, токены — `.env`. Старый адрес 178.104.149.56:18443 лишь пересылает
платы со старой прошивкой на новый сервер (`deploy/nginx-relay.conf`, `deploy/relay.override.yml`).

```bash
docker build -t hbox-server:dev server && docker run --rm hbox-server:dev python -m pytest -q   # тесты
docker compose -p hbox up -d --build                                                         # запуск
```

## Architecture Overview

Hbox — запись звука в заведениях. ESP32-S3 (ESP-IDF) + INMP441 пишет MP3 моно 128 кбит/с 44.1 кГц
в часовые файлы на microSD (7 дней), модем ML307R (запасной A7670C) отправляет их с докачкой
на наш сервер. Запись и часы работы задаются удалённо с сервера. Требования — `docs/requirements.md`.

## Conventions & Patterns

- Время хранится в UTC, отображается в Asia/Almaty.
- Имя файла: `<ID канала>_YYYYMMDD_HHMMSS.mp3`, время начала по UTC, файл ровно с начала часа.
- Согласие заведений на запись обеспечивает заказчик.
- Токены, пароли, ключи и сертификаты — не в git.
