# HageDesk

Self-hosted remote desktop suite (Windows Desktop client + MiniRTC media stack + Go Hub server + Docker deployment + signed release pipeline).

> This repository is a clean monorepo mirror of the active HageDesk workspace (flattened from local `desktop` and `minirtc` Git repositories without secrets or build artifacts) for collaborative engineering and code review.

## Repository Layout

| Path | Description |
| --- | --- |
| `AGENTS.md` | Workspace rules, freeze policies, versioning & release workflow |
| `HageDesk_实施方案.md` | Architecture & implementation plan |
| `hagedesk/CHANGELOG.md` | Release changelog |
| `hagedesk/ENGINEERING_RULES.md` | Engineering standards & checklists |
| `hagedesk/desktop/` | Desktop client (C++ / Slint UI / Windows service & session helper) |
| `hagedesk/desktop/deps/submodules/minirtc/` | MiniRTC WebRTC/ICE/media engine |
| `hagedesk/server/` | Go Hub server (auth, devices, signaling, TURN credentials, updater manifest) |
| `hagedesk/deploy/` | Docker Compose & coturn deployment templates |
| `hagedesk/scripts/` | Release automation (`release.py`), VPS helper (`vps_ssh.py`), GitHub mirror sync (`sync_github.py`) |

## Synced Local Commits

- `hagedesk/desktop` (`hagedesk`): `18cd09e (2026-12-09) feat: standalone UU-style account panel, permanent machine_id, self-connect guard, and non-self device list (v1.1.3)`
- `hagedesk/desktop/deps/submodules/minirtc` (`hagedesk`): `2d50995 (2026-12-08) fix(minirtc): avoid WMF HEVC timeout double-counting, enforce BWE relay ceiling, and verify SPKI cert validity/SAN`

## Excluded From GitHub Mirror

- Signing keys (`hagedesk/keys/`), `.env`, and runtime `hagedesk.server.json`
- Compiled binaries, portable archives, and logs (`hagedesk/release/`, `hagedesk/server/dist/`, `hagedesk/desktop/build/`)
- Upstream reference directories outside `hagedesk/`
