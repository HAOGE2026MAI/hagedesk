# HageDesk Workspace Rules

## 1. Repository Paths
- Workspace root: `c:\Users\admin\PycharmProjects\hagedesk`
- Active HageDesk project root: `hagedesk\` (`CHANGELOG.md`, `ENGINEERING_RULES.md`, `scripts\`, `deploy\`, `server\`, `release\`)
- Desktop Git repo (branch `hagedesk`): `hagedesk\desktop`
- MiniRTC Git submodule (branch `hagedesk`): `hagedesk\desktop\deps\submodules\minirtc`
- Never `git push` to upstream `origin` (`kunkundi/crossdesk` or `kunkundi/minirtc`). Keep local commits clean on branch `hagedesk`, one issue per commit.

## 2. MiniRTC Freeze Policy
- `hagedesk\desktop\deps\submodules\minirtc` is frozen at tag `hagedesk-v1.1.0` against speculative patches.
- Do not edit `minirtc` unless **both** controller and host (controlled PC) logs prove the root cause lives inside MiniRTC, and commit any approved change cleanly with tests.

## 3. Dual-Endpoint Troubleshooting First
- Portable builds (`v1.1.0+`) write logs beside the executable at `HageDesk-win-x64-vX.Y.Z\logs\` (`crossdesk.log`, `minirtc.log`, `service\crossdesk.log`, `session_helper\crossdesk.log`).
- For remote playback/stall/disconnect issues, request **both** controller and remote host logs before patching (use `python hagedesk/scripts/release.py collect-logs` to bundle local logs).

## 4. Versioning & Release Pipeline (Mandatory Script)
- **Version rule (满 10 进一位)**: `1.0.9 -> 1.1.0`, `1.1.9 -> 1.2.0`, `1.9.9 -> 2.0.0`.
- Always use `python hagedesk/scripts/release.py` instead of manual `xmake f` / temp scripts — it enforces `--CROSSDESK_PORTABLE=y`, builds all 9 release binaries, verifies `FileVersion`, signs Ed25519 manifests, and atomically publishes to VPS with HTTPS loopback SHA-256 checks:
  - `python hagedesk/scripts/release.py status`
  - `python hagedesk/scripts/release.py next-version --apply`
  - `python hagedesk/scripts/release.py build <ver>`
  - `python hagedesk/scripts/release.py package <ver>`
  - `python hagedesk/scripts/release.py publish <ver>`
- Always update `hagedesk/CHANGELOG.md` (`## [vX.Y.Z] - YYYY-MM-DD`) and `hagedesk/desktop/apps/desktop/resources/release-notes.json` before packaging.

## 5. VPS Deployment Target
- SSH host alias: `hagedesk-vps` (configured in `~/.ssh/config`, public IP `1.94.203.126`, key auth only).
- Binaries & manifest path: `/opt/hagedesk/data/binaries` (`https://desk.hage.pw:8443/version.json`).
- **Security**: Never store plaintext passwords or private keys in repository files, scripts, or docs.

## 6. GitHub Mirror & External Review Sync
- Public monorepo mirror (flattened `desktop` + `minirtc` + `server` + `deploy` + `scripts`, excluding `keys/`, `release/`, `build/`, `dist/`): `https://github.com/HAOGE2026MAI/hagedesk` (branch `main`).
- After commits or releases (and before delegating full-repo reviews to `edge-gemini`), sync cleanly with `python hagedesk/scripts/sync_github.py --push` (enforces secret scan and never pushes to upstream `origin`).
