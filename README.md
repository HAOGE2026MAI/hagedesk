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

- `hagedesk/desktop` (`hagedesk`): `1a9e4f8 (2026-12-19) chore(release): bump version to v1.3.2 and update release notes`
- `hagedesk/desktop/deps/submodules/minirtc` (`hagedesk`): `d602a1d (2026-12-13) feat(transport): add read-only dual-endpoint timeline trace callback`

## Excluded From GitHub Mirror

- Signing keys (`hagedesk/keys/`), `.env`, and runtime `hagedesk.server.json`
- Compiled binaries, portable archives, and logs (`hagedesk/release/`, `hagedesk/server/dist/`, `hagedesk/desktop/build/`)
- Upstream reference directories outside `hagedesk/`
