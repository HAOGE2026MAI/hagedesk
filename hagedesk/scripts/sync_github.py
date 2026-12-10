#!/usr/bin/env python3
"""Sync the HageDesk workspace into a clean, flat GitHub monorepo mirror.

Designed so web tools (e.g., Google Gemini Web GitHub import) can inspect the
full HageDesk source tree (desktop C++/Slint, MiniRTC C++, Go Hub server,
deploy manifests, release scripts, and docs) in a single repository, while:
  - keeping local nested repos (`hagedesk/desktop/.git`, `minirtc/.git`) intact
  - never pushing to upstream `origin` (`kunkundi/crossdesk` / `kunkundi/minirtc`)
  - strictly excluding private signing keys, release binaries, build outputs,
    logs, and unrelated reference folders.

Usage:
  python hagedesk/scripts/sync_github.py               # stage & commit locally
  python hagedesk/scripts/sync_github.py --push        # stage, commit & push
  python hagedesk/scripts/sync_github.py --push -m "msg"
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

WORKSPACE_ROOT = Path(__file__).resolve().parents[2]
HAGEDESK_DIR = WORKSPACE_ROOT / "hagedesk"
DESKTOP_DIR = HAGEDESK_DIR / "desktop"
MINIRTC_DIR = DESKTOP_DIR / "deps" / "submodules" / "minirtc"
MIRROR_DIR = HAGEDESK_DIR / ".github-sync"

DEFAULT_REMOTE = "https://github.com/HAOGE2026MAI/hagedesk.git"
DEFAULT_BRANCH = "main"
GIT_AUTHOR_NAME = "HageDesk"
GIT_AUTHOR_EMAIL = "dev@hage.pw"

MAX_FILE_BYTES = 10 * 1024 * 1024  # 10 MB hard ceiling

ROOT_ALLOW_FILES = [
    "AGENTS.md",
    "HageDesk_实施方案.md",
]

HAGEDESK_ALLOW_FILES = [
    "CHANGELOG.md",
    "ENGINEERING_RULES.md",
]

HAGEDESK_ALLOW_DIRS = [
    "server",
    "deploy",
    "scripts",
]

FORBIDDEN_PATH_PARTS = {
    ".git",
    ".github-sync",
    ".xmake",
    "__pycache__",
    "build",
    "dist",
    "keys",
    "logs",
    "ops",
    "release",
}

FORBIDDEN_FILENAMES = {
    ".env",
    "hagedesk.server.json",
    "turnserver.conf",
    "update-signing-ed25519.json",
}

FORBIDDEN_EXTENSIONS = {
    ".dll",
    ".env",
    ".exe",
    ".key",
    ".lib",
    ".pdb",
    ".pyc",
    ".zip",
}

TEXT_SECRET_PATTERNS = [
    ("PrivateKeyHeader", re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----")),
    ("ConfigToken", re.compile(r"hagedesk://srv/[A-Za-z0-9_\-]{12,}")),
    ("GitHubToken", re.compile(r"(ghp_|gho_|ghu_|ghs_|github_pat_)[A-Za-z0-9_]{10,}")),
]

BINARY_EXTENSIONS = {
    ".a", ".bin", ".bmp", ".cur", ".dll", ".exe", ".gif", ".icns", ".ico",
    ".jar", ".jpeg", ".jpg", ".lib", ".otf", ".p12", ".pdf", ".png", ".so",
    ".ttf", ".wav", ".webp", ".woff", ".woff2", ".zip",
}

GITIGNORE_CONTENT = """# Private keys, credentials, local ops fleet data, and environment secrets
hagedesk/keys/
hagedesk/ops/
*.key
*.env
.env
.env.*
hagedesk.server.json
turnserver.conf

# Build outputs, releases, caches, and logs
hagedesk/release/
hagedesk/server/dist/
hagedesk/desktop/build/
hagedesk/.github-sync/
.xmake/
__pycache__/
*.pyc
logs/
*.exe
*.dll
*.lib
*.pdb
*.zip
"""


def run(cmd: list[str], cwd: Path, check: bool = True, capture: bool = True) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        cmd,
        cwd=str(cwd),
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=capture,
    )
    if check and result.returncode != 0:
        err = (result.stderr or result.stdout or "").strip()
        raise SystemExit(f"Command failed ({result.returncode}): {' '.join(cmd)}\n{err}")
    return result


def git_head_summary(repo: Path) -> str:
    res = run(["git", "log", "-1", "--format=%h (%ad) %s", "--date=short"], cwd=repo)
    return res.stdout.strip()


def is_forbidden(rel_posix: str) -> str | None:
    parts = rel_posix.split("/")
    for part in parts[:-1]:
        if part in FORBIDDEN_PATH_PARTS:
            return f"forbidden directory '{part}'"
    name = parts[-1]
    if name in FORBIDDEN_FILENAMES or name.startswith(".env."):
        return f"forbidden filename '{name}'"
    if name.endswith(".pem") and "/test/" not in f"/{rel_posix}" and "/tests/" not in f"/{rel_posix}":
        return "non-test .pem file"
    ext = Path(name).suffix.lower()
    if ext in FORBIDDEN_EXTENSIONS:
        return f"forbidden extension '{ext}'"
    return None


def collect_files() -> list[tuple[Path, str]]:
    """Return sorted list of (source_path, target_rel_posix)."""
    collected: dict[str, Path] = {}

    def add_file(src: Path, rel_posix: str) -> None:
        if not src.is_file():
            return
        reason = is_forbidden(rel_posix)
        if reason:
            return
        size = src.stat().st_size
        if size > MAX_FILE_BYTES:
            raise SystemExit(f"Refusing to sync oversized file ({size} bytes > {MAX_FILE_BYTES}): {rel_posix}")
        collected[rel_posix] = src

    for name in ROOT_ALLOW_FILES:
        add_file(WORKSPACE_ROOT / name, name)

    for name in HAGEDESK_ALLOW_FILES:
        add_file(HAGEDESK_DIR / name, f"hagedesk/{name}")

    for sub in HAGEDESK_ALLOW_DIRS:
        base = HAGEDESK_DIR / sub
        if not base.is_dir():
            continue
        for root_str, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in FORBIDDEN_PATH_PARTS]
            root_path = Path(root_str)
            for fname in filenames:
                src = root_path / fname
                rel = src.relative_to(WORKSPACE_ROOT).as_posix()
                add_file(src, rel)

    # Tracked files from hagedesk/desktop (excluding nested submodule gitlink)
    dt_out = run(["git", "ls-files", "-z"], cwd=DESKTOP_DIR).stdout
    for rel in dt_out.split("\0"):
        if not rel or rel == "deps/submodules/minirtc":
            continue
        src = DESKTOP_DIR / rel
        if src.is_file():
            add_file(src, f"hagedesk/desktop/{rel}")

    # Tracked files from minirtc submodule (flattened directly into the monorepo)
    mr_out = run(["git", "ls-files", "-z"], cwd=MINIRTC_DIR).stdout
    for rel in mr_out.split("\0"):
        if not rel:
            continue
        src = MINIRTC_DIR / rel
        if src.is_file():
            add_file(src, f"hagedesk/desktop/deps/submodules/minirtc/{rel}")

    return [(collected[k], k) for k in sorted(collected)]


def scan_for_secrets(files: list[tuple[Path, str]]) -> None:
    violations: list[str] = []
    for src, rel in files:
        if src.suffix.lower() in BINARY_EXTENSIONS:
            continue
        # Double-check hard forbid rules
        reason = is_forbidden(rel)
        if reason:
            violations.append(f"{rel}: {reason}")
            continue
        try:
            content = src.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for pat_name, regex in TEXT_SECRET_PATTERNS:
            if regex.search(content):
                violations.append(f"{rel}: matched {pat_name}")
    if violations:
        details = "\n  - ".join(violations[:20])
        raise SystemExit(f"Secret scan FAILED ({len(violations)} findings):\n  - {details}")


def build_readme() -> str:
    dt_head = git_head_summary(DESKTOP_DIR)
    mr_head = git_head_summary(MINIRTC_DIR)
    return f"""# HageDesk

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

- `hagedesk/desktop` (`hagedesk`): `{dt_head}`
- `hagedesk/desktop/deps/submodules/minirtc` (`hagedesk`): `{mr_head}`

## Excluded From GitHub Mirror

- Signing keys (`hagedesk/keys/`), `.env`, and runtime `hagedesk.server.json`
- Compiled binaries, portable archives, and logs (`hagedesk/release/`, `hagedesk/server/dist/`, `hagedesk/desktop/build/`)
- Upstream reference directories outside `hagedesk/`
"""


def sync_mirror(files: list[tuple[Path, str]], remote_url: str, branch: str) -> bool:
    MIRROR_DIR.mkdir(parents=True, exist_ok=True)
    if not (MIRROR_DIR / ".git").exists():
        run(["git", "init", "-b", branch], cwd=MIRROR_DIR)
        run(["git", "config", "user.name", GIT_AUTHOR_NAME], cwd=MIRROR_DIR)
        run(["git", "config", "user.email", GIT_AUTHOR_EMAIL], cwd=MIRROR_DIR)
        run(["git", "config", "core.autocrlf", "false"], cwd=MIRROR_DIR)
        run(["git", "config", "core.longpaths", "true"], cwd=MIRROR_DIR)
        run(["git", "remote", "add", "origin", remote_url], cwd=MIRROR_DIR)
    else:
        run(["git", "config", "user.name", GIT_AUTHOR_NAME], cwd=MIRROR_DIR)
        run(["git", "config", "user.email", GIT_AUTHOR_EMAIL], cwd=MIRROR_DIR)
        run(["git", "config", "core.longpaths", "true"], cwd=MIRROR_DIR)
        remotes = run(["git", "remote"], cwd=MIRROR_DIR).stdout.split()
        if "origin" in remotes:
            run(["git", "remote", "set-url", "origin", remote_url], cwd=MIRROR_DIR)
        else:
            run(["git", "remote", "add", "origin", remote_url], cwd=MIRROR_DIR)

    # Safety guard: NEVER allow pushing to upstream crossdesk/minirtc
    lower_remote = remote_url.lower()
    if "kunkundi/crossdesk" in lower_remote or "kunkundi/minirtc" in lower_remote:
        raise SystemExit(f"Refusing to configure forbidden upstream remote: {remote_url}")

    desired_paths = {rel for _, rel in files} | {"README.md", ".gitignore"}

    # Remove stale files in mirror (except .git)
    for root_str, dirnames, filenames in os.walk(MIRROR_DIR, topdown=False):
        root_path = Path(root_str)
        if ".git" in root_path.relative_to(MIRROR_DIR).parts:
            continue
        for fname in filenames:
            dst = root_path / fname
            rel = dst.relative_to(MIRROR_DIR).as_posix()
            if rel not in desired_paths:
                dst.unlink()
        if root_path != MIRROR_DIR:
            try:
                if not any(root_path.iterdir()):
                    root_path.rmdir()
            except OSError:
                pass

    # Copy files cleanly (only rewrite when size or content differs)
    copied = 0
    for src, rel in files:
        dst = MIRROR_DIR / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        src_bytes = src.read_bytes()
        if not dst.exists() or dst.read_bytes() != src_bytes:
            dst.write_bytes(src_bytes)
            copied += 1

    (MIRROR_DIR / ".gitignore").write_text(GITIGNORE_CONTENT, encoding="utf-8", newline="\n")
    (MIRROR_DIR / "README.md").write_text(build_readme(), encoding="utf-8", newline="\n")

    run(["git", "add", "-A"], cwd=MIRROR_DIR)
    status = run(["git", "status", "--porcelain"], cwd=MIRROR_DIR).stdout.strip()
    print(f"Mirror synced: {len(files)} source files (+ README.md, .gitignore); updated {copied} files.")
    return bool(status)


def main() -> int:
    parser = argparse.ArgumentParser(description="Sync HageDesk to a clean GitHub monorepo mirror.")
    parser.add_argument("--remote", default=DEFAULT_REMOTE, help=f"Target GitHub remote URL (default: {DEFAULT_REMOTE})")
    parser.add_argument("--branch", default=DEFAULT_BRANCH, help=f"Target branch name (default: {DEFAULT_BRANCH})")
    parser.add_argument("--push", action="store_true", help="Push committed mirror to target GitHub remote")
    parser.add_argument("-m", "--message", default="", help="Custom commit message")
    args = parser.parse_args()

    files = collect_files()
    total_bytes = sum(src.stat().st_size for src, _ in files)
    print(f"Collected {len(files)} clean source files ({total_bytes / (1024 * 1024):.2f} MB).")
    scan_for_secrets(files)
    print("Secret & safety scan PASSED (0 violations).")

    has_changes = sync_mirror(files, args.remote, args.branch)
    if has_changes:
        dt_sha = run(["git", "rev-parse", "--short", "HEAD"], cwd=DESKTOP_DIR).stdout.strip()
        mr_sha = run(["git", "rev-parse", "--short", "HEAD"], cwd=MINIRTC_DIR).stdout.strip()
        msg = args.message or f"sync: HageDesk monorepo (desktop@{dt_sha}, minirtc@{mr_sha})"
        run(["git", "commit", "-m", msg], cwd=MIRROR_DIR)
        head = run(["git", "rev-parse", "--short", "HEAD"], cwd=MIRROR_DIR).stdout.strip()
        print(f"Committed clean snapshot {head} on branch '{args.branch}'.")
    else:
        print("Mirror is already up to date (no new changes to commit).")

    if args.push:
        print(f"Pushing branch '{args.branch}' to {args.remote} ...")
        run(["git", "push", "-u", "origin", args.branch], cwd=MIRROR_DIR, capture=False)
        print("Push complete.")
    else:
        print(f"Ready to push. Run with --push once {args.remote} exists on GitHub.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
