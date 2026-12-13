"""Unified HageDesk Windows portable release & diagnostics tool.

Enforces project engineering invariants:
  - Base-10 carry versioning ("满 10 进一位"): 1.0.9 -> 1.1.0, 1.1.9 -> 1.2.0
  - Portable build flag ALWAYS enabled (--CROSSDESK_PORTABLE=y)
  - Full 9-binary release build + Windows FileVersion verification
  - Ed25519 manifest signing & public-key self-check
  - Atomic VPS publish + server-side HTTPS loopback SHA-256 verification
  - Dual-endpoint log bundling for troubleshooting

Usage:
  python scripts/release.py status
  python scripts/release.py next-version [--apply]
  python scripts/release.py build <version>
  python scripts/release.py package <version> [--date YYYY-MM-DD] [--dry-run] [--manifest-only]
  python scripts/release.py publish <version> [--verify-client-download]
  python scripts/release.py all <version> [--date YYYY-MM-DD]
  python scripts/release.py collect-logs [--release-dir <dir>] [--out <zip>]
"""
from __future__ import annotations

import argparse
import base64
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import ssl
import subprocess
import sys
import time
import urllib.request
import zipfile
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import (
    Ed25519PrivateKey,
    Ed25519PublicKey,
)

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent
DESKTOP = ROOT / "desktop"
MINIRTC = DESKTOP / "deps" / "submodules" / "minirtc"
OPTIONS_LUA = DESKTOP / "apps" / "desktop" / "xmake" / "options.lua"
XMAKE_CONF = DESKTOP / ".xmake" / "windows" / "x64" / "xmake.conf"
BUILD = DESKTOP / "build" / "windows" / "x64" / "release"
RELEASE = ROOT / "release"
KEYS = ROOT / "keys" / "update-signing-ed25519.json"
CHANGELOG = ROOT / "CHANGELOG.md"

REMOTE_DIR = "/opt/hagedesk/data/binaries"
BASE_URL = "https://desk.hage.pw:8443"
DOWNLOAD_URL = BASE_URL + "/downloads/{}"
PUBLIC_KEY_HEX = "1a6c1863a8140b17565f18840dbe8fa3b3754e9ed67420c7ac169bb1a3717b91"

BUILD_TARGETS = [
    "crossdesk",
    "wgc_plugin",
    "hagedesk_service",
    "hagedesk_session_helper",
    "hagedesk_updater",
    "hagedesk_privacy_window",
    "hagedesk_privacy_cursor_helper",
    "HageDeskProbe",
    "HageDeskHealthd",
]

VERSION_CHECK_BINARIES = [
    "HageDesk.exe",
    "wgc_plugin.dll",
    "hagedesk_service.exe",
    "hagedesk_updater.exe",
]

BINARIES = [
    "HageDesk.exe",
    "HageDeskHealthd.exe",
    "HageDeskProbe.exe",
    "hagedesk_privacy_cursor_helper.exe",
    "hagedesk_privacy_window.dll",
    "hagedesk_service.exe",
    "hagedesk_session_helper.exe",
    "hagedesk_updater.exe",
    "wgc_plugin.dll",
    "slint_cpp.dll",
]
CARRIED = ["usbmmidd_v2", "hagedesk.server.json"]

README_TEMPLATE = """# HageDesk v{version} (Windows x64 便携绿色版)

1. 直接双击 `HageDesk.exe` 即可运行（已内置 `hagedesk.server.json` 零配置指向 `desk.hage.pw`，免填 IP/端口/证书）。
2. 点击右上角「检查更新」可查看当前版本、检查与安装最新版本或阅读「更新日志」；软件基本信息与开源许可见左下角「设置 → 关于」。
3. 如需连接到其他人的自建 HageDesk 服务器，点击左下角「服务器: desk.hage.pw」粘贴对方的 `hagedesk://srv/...` 配置口令即可一键切换。
4. 完整版本变更记录见同目录 `CHANGELOG.md`。
5. 开源协议：GNU AGPL-3.0
"""


def parse_version(raw: str) -> tuple[int, int, int]:
    cleaned = raw.strip().lstrip("v")
    m = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)", cleaned)
    if not m:
        raise SystemExit(f"Invalid version '{raw}'; expected MAJOR.MINOR.PATCH (e.g. 1.1.0)")
    return int(m.group(1)), int(m.group(2)), int(m.group(3))


def bump_base10(raw: str) -> str:
    """Increment version with base-10 carry ('满 10 进一位').

    Examples:
      1.0.8  -> 1.0.9
      1.0.9  -> 1.1.0
      1.0.10 -> 1.1.0  (already reached 10 in patch, carry into minor)
      1.1.0  -> 1.1.1
      1.1.9  -> 1.2.0
      1.9.9  -> 2.0.0
    """
    major, minor, patch = parse_version(raw)
    if patch >= 9:
        patch = 0
        minor += 1
    else:
        patch += 1
    if minor >= 10:
        minor = 0
        major += 1
    return f"{major}.{minor}.{patch}"


def read_options_version() -> str:
    text = OPTIONS_LUA.read_text(encoding="utf-8")
    m = re.search(
        r'option\("CROSSDESK_VERSION"\)\s*set_default\("([^"]+)"\)',
        text,
        re.MULTILINE,
    )
    if not m:
        raise SystemExit(f"Could not find CROSSDESK_VERSION in {OPTIONS_LUA}")
    return m.group(1)


def write_options_version(version: str) -> None:
    parse_version(version)
    text = OPTIONS_LUA.read_text(encoding="utf-8")
    new_text, count = re.subn(
        r'(option\("CROSSDESK_VERSION"\)\s*set_default\(")([^"]+)("\))',
        rf"\g<1>{version}\g<3>",
        text,
        count=1,
        flags=re.MULTILINE,
    )
    if count != 1:
        raise SystemExit(f"Failed to update CROSSDESK_VERSION in {OPTIONS_LUA}")
    OPTIONS_LUA.write_text(new_text, encoding="utf-8")


def run_cmd(cmd: list[str], cwd: Path | None = None, check: bool = True) -> subprocess.CompletedProcess:
    print("+", " ".join(cmd))
    return subprocess.run(cmd, cwd=str(cwd) if cwd else None, check=check)


def git_summary(repo: Path) -> str:
    branch = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "--abbrev-ref", "HEAD"], text=True).strip()
    rev = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "--short", "HEAD"], text=True).strip()
    dirty = subprocess.check_output(["git", "-C", str(repo), "status", "--short"], text=True).strip()
    state = "clean" if not dirty else f"dirty ({len(dirty.splitlines())} entries)"
    return f"{branch}@{rev} [{state}]"


def check_portable_conf() -> bool:
    if not XMAKE_CONF.is_file():
        return False
    text = XMAKE_CONF.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"CROSSDESK_PORTABLE\s*=\s*true", text))


def check_cuda_conf() -> bool:
    if not XMAKE_CONF.is_file():
        return False
    text = XMAKE_CONF.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"USE_CUDA\s*=\s*true", text))


def resolve_cuda_dir() -> Path:
    candidates: list[Path] = []
    for env_key in ("CUDA_DIR", "CUDA_PATH", "CUDA_HOME"):
        val = os.environ.get(env_key, "").strip()
        if val:
            candidates.append(Path(val))
    candidates.append(Path.home() / ".hagedesk-sdk" / "cuda")
    toolkit_root = Path(r"C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA")
    if toolkit_root.is_dir():
        candidates.extend(sorted(toolkit_root.iterdir(), reverse=True))
    for cand in candidates:
        if (cand / "include" / "cuda.h").is_file():
            return cand
    raise SystemExit(
        "ABORT: CUDA headers (include/cuda.h) not found! Set CUDA_DIR/CUDA_PATH "
        "or provision headers into ~/.hagedesk-sdk/cuda/include/cuda.h so "
        "Direct NVENC/NVDEC (--USE_CUDA=y) can be built."
    )


def read_pe_file_version(path: Path) -> str:
    ps = f'(Get-Item -LiteralPath "{path}").VersionInfo.FileVersion'
    out = subprocess.check_output(
        ["powershell", "-NoProfile", "-Command", ps],
        text=True,
    ).strip()
    return out


def cmd_status(_args: argparse.Namespace) -> None:
    opt_ver = read_options_version()
    pub_ver = "unknown"
    manifest = RELEASE / "version.json"
    if manifest.is_file():
        pub_ver = json.loads(manifest.read_text(encoding="utf-8")).get("version", "unknown")
    print(f"desktop repo        : {git_summary(DESKTOP)}")
    print(f"minirtc submodule   : {git_summary(MINIRTC)}")
    print(f"options.lua version : v{opt_ver}")
    print(f"local version.json  : v{pub_ver}")
    print(f"next version (满10进1): v{bump_base10(opt_ver)}")
    print(f"xmake portable flag : {'true (OK)' if check_portable_conf() else 'FALSE (run build to fix!)'}")
    print(f"xmake USE_CUDA flag : {'true (OK)' if check_cuda_conf() else 'FALSE (run build to enable NVENC/NVDEC!)'}")


def cmd_next_version(args: argparse.Namespace) -> None:
    current = read_options_version()
    nxt = bump_base10(current)
    print(f"current: v{current} -> next: v{nxt}")
    if args.apply:
        write_options_version(nxt)
        print(f"updated {OPTIONS_LUA} -> {nxt}")


def cmd_build(args: argparse.Namespace) -> None:
    version = args.version.lstrip("v")
    parse_version(version)
    if read_options_version() != version:
        write_options_version(version)
        print(f"synced {OPTIONS_LUA} -> {version}")

    cuda_dir = resolve_cuda_dir()
    print(f"using CUDA headers  : {cuda_dir}")

    # Always force CROSSDESK_PORTABLE=y and USE_CUDA=y (matching upstream
    # CrossDesk Windows x64 CI: Direct NVENC/NVDEC dynamically loaded at
    # runtime with graceful fallback to WMF/D3D11VA on non-NVIDIA GPUs).
    run_cmd(
        [
            "xmake",
            "f",
            "-m",
            "release",
            f"--CROSSDESK_VERSION={version}",
            "--CROSSDESK_PORTABLE=y",
            "--USE_CUDA=y",
            f"--CUDA_DIR={cuda_dir}",
            "-y",
        ],
        cwd=DESKTOP,
    )
    if not check_portable_conf():
        raise SystemExit("ABORT: xmake.conf does not have CROSSDESK_PORTABLE = true!")
    if not check_cuda_conf():
        raise SystemExit("ABORT: xmake.conf does not have USE_CUDA = true!")

    run_cmd(["xmake", "build", *BUILD_TARGETS], cwd=DESKTOP)

    for name in VERSION_CHECK_BINARIES:
        binary = BUILD / name
        if not binary.is_file():
            raise SystemExit(f"Missing built binary: {binary}")
        actual = read_pe_file_version(binary)
        print(f"verified {name}: FileVersion={actual}")
        if actual != version:
            raise SystemExit(f"Version mismatch on {name}: expected {version}, got {actual}")
    print(f"build ok: v{version} (portable=true, USE_CUDA=true, {len(BUILD_TARGETS)} targets)")


def _sign(payload: str, seed_hex: str) -> str:
    key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(seed_hex))
    return key.sign(payload.encode("utf-8")).hex()


def _public_hex(seed_hex: str) -> str:
    key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(seed_hex))
    raw = key.public_key().public_bytes(
        serialization.Encoding.Raw, serialization.PublicFormat.Raw
    )
    return raw.hex()


def _update_entry(version: str, filename: str, digest: str, size: int, seed_hex: str) -> dict:
    payload_obj = {
        "schema": 1,
        "platform": "windows-x64-portable",
        "version": version,
        "filename": filename,
        "url": DOWNLOAD_URL.format(filename),
        "sha256": digest,
        "size": size,
    }
    payload = json.dumps(payload_obj, separators=(",", ":"), ensure_ascii=False)
    return {
        "version": version,
        "filename": filename,
        "url": payload_obj["url"],
        "sha256": digest,
        "size": size,
        "update": {"payload": payload, "signature": _sign(payload, seed_hex)},
    }


def _extract_changelog_notes(version: str) -> str:
    notes_section: list[str] = []
    for line in CHANGELOG.read_text(encoding="utf-8").splitlines():
        if line.startswith(f"## [v{version}]"):
            if notes_section:
                break
            notes_section = ["collect"]
            continue
        if notes_section and line.startswith("## ["):
            break
        if notes_section:
            notes_section.append(line)
    if len(notes_section) <= 1:
        raise SystemExit(f"Missing '## [v{version}]' section in {CHANGELOG}; update CHANGELOG.md first.")
    body = [l for l in notes_section[1:] if l.strip() and l.strip() != "---"]
    return "\n".join(l[2:] if l.startswith("- ") else l for l in body)


def _prepare_server_sidecar_json(src: Path) -> str:
    data = json.loads(src.read_text(encoding="utf-8"))
    token = data.get("config_token", "")
    if not isinstance(token, str) or not token.startswith("hagedesk://srv/"):
        raise SystemExit(f"Invalid config_token in {src}")
    b64 = token[len("hagedesk://srv/"):]
    b64 += "=" * (-len(b64) % 4)
    env = json.loads(base64.urlsafe_b64decode(b64))
    p_b64 = env["p"] + "=" * (-len(env["p"]) % 4)
    s_b64 = env["s"] + "=" * (-len(env["s"]) % 4)
    raw_payload = base64.urlsafe_b64decode(p_b64)
    raw_sig = base64.urlsafe_b64decode(s_b64)
    payload = json.loads(raw_payload)
    server_pub = str(payload.get("server_pubkey", "")).strip().lower()
    if len(server_pub) != 64:
        raise SystemExit(f"Invalid server_pubkey in {src}")
    Ed25519PublicKey.from_public_bytes(bytes.fromhex(server_pub)).verify(raw_sig, raw_payload)
    existing = str(data.get("trusted_pubkey", "")).strip().lower()
    if existing and existing != server_pub:
        raise SystemExit(f"trusted_pubkey mismatch in {src}: {existing} != {server_pub}")
    data["trusted_pubkey"] = server_pub
    return json.dumps(data, indent=2, ensure_ascii=False) + "\n"


def cmd_package(args: argparse.Namespace) -> None:
    version = args.version.lstrip("v")
    parse_version(version)
    date = args.date or dt.date.today().isoformat()

    if not args.manifest_only:
        if not check_portable_conf():
            raise SystemExit("ABORT: current xmake build is NOT CROSSDESK_PORTABLE=true; run 'release.py build' first.")
        for name in VERSION_CHECK_BINARIES:
            actual = read_pe_file_version(BUILD / name)
            if actual != version:
                raise SystemExit(f"ABORT: {name} has FileVersion={actual}, expected {version}. Run 'release.py build {version}' first.")

    keys = json.loads(KEYS.read_text(encoding="utf-8"))
    seed_hex, pub_hex = keys["private_key_hex"], keys["public_key_hex"]
    if _public_hex(seed_hex) != pub_hex or pub_hex != PUBLIC_KEY_HEX:
        raise SystemExit("Signing key mismatch against embedded client public key!")

    previous = json.loads((RELEASE / "version.json").read_text(encoding="utf-8"))
    prev_entry = previous["downloads"]["windows-x64-portable"]["update"]
    if _sign(prev_entry["payload"], seed_hex) != prev_entry["signature"]:
        raise SystemExit(f"Cannot reproduce published v{previous['version']} signature")
    print(f"self-check ok: reproduced published signature for v{previous['version']}")

    prev_version = previous["version"].lstrip("v")
    prev_dir = RELEASE / f"HageDesk-win-x64-v{prev_version}"
    out_dir = RELEASE / f"HageDesk-win-x64-v{version}"
    zip_path = RELEASE / f"hagedesk-win-x64-portable-v{version}.zip"
    if (out_dir.exists() or zip_path.exists()) and not args.manifest_only and not args.dry_run:
        raise SystemExit(f"Release {out_dir.name} already exists; remove it first if rebuilding.")
    if args.manifest_only and not zip_path.is_file():
        raise SystemExit(f"Missing {zip_path}")

    files: list[tuple[str, Path]] = []
    for name in BINARIES:
        src = BUILD / name
        if not src.is_file():
            src = prev_dir / name
        if not src.is_file():
            raise SystemExit(f"Missing binary: {name}")
        files.append((name, src))
    for name in CARRIED:
        src = prev_dir / name
        if not src.exists():
            raise SystemExit(f"Missing carried asset: {name}")
        if src.is_dir():
            for path in sorted(src.rglob("*")):
                if path.is_file():
                    files.append((str(path.relative_to(prev_dir)), path))
        elif name == "hagedesk.server.json":
            files.append((name, ("text", _prepare_server_sidecar_json(src))))
        else:
            files.append((name, src))

    notes = _extract_changelog_notes(version)
    out_name = out_dir.name
    members: list[tuple[str, object]] = [
        (str(Path(out_name) / rel).replace("\\", "/"), src) for rel, src in files
    ]
    members.append((f"{out_name}/README.txt", ("text", README_TEMPLATE.format(version=version))))
    members.append((f"{out_name}/CHANGELOG.md", CHANGELOG))

    print(f"release v{version}: {len(members)} files")
    for arc, src in members:
        size = len(src[1].encode("utf-8")) if isinstance(src, tuple) else src.stat().st_size
        print(f"  {arc:<62} {size:10d}")
    if args.dry_run:
        return

    if not args.manifest_only:
        out_dir.mkdir(parents=True)
        for rel, src in files:
            dst = out_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(src, tuple):
                dst.write_text(src[1], encoding="utf-8")
            else:
                shutil.copy2(src, dst)
        (out_dir / "README.txt").write_text(README_TEMPLATE.format(version=version), encoding="utf-8")
        shutil.copy2(CHANGELOG, out_dir / "CHANGELOG.md")
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
            for arc, src in members:
                if isinstance(src, tuple):
                    zf.writestr(arc, src[1].encode("utf-8"))
                else:
                    zf.write(src, arc)

    data = zip_path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    print(f"zip {zip_path.name} size={len(data)} sha256={digest}")

    entry = _update_entry(version, zip_path.name, digest, len(data), seed_hex)
    Ed25519PublicKey.from_public_bytes(bytes.fromhex(pub_hex)).verify(
        bytes.fromhex(entry["update"]["signature"]),
        entry["update"]["payload"].encode("utf-8"),
    )

    manifest = {
        "version": version,
        "releaseName": f"HageDesk v{version}",
        "releaseDate": date,
        "patch": 0,
        "releaseNotes": notes,
        "downloads": {"windows-x64-portable": entry},
    }
    out_manifest = RELEASE / f"version-v{version}.json"
    out_manifest.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"manifest {out_manifest}")
    print(f"signature {entry['update']['signature']}")


def _check_local_package(version: str) -> tuple[Path, Path, dict]:
    manifest_path = RELEASE / f"version-v{version}.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest["version"] != version:
        raise SystemExit(f"Manifest version {manifest['version']} != {version}")
    entry = manifest["downloads"]["windows-x64-portable"]["update"]
    Ed25519PublicKey.from_public_bytes(bytes.fromhex(PUBLIC_KEY_HEX)).verify(
        bytes.fromhex(entry["signature"]),
        entry["payload"].encode("utf-8"),
    )
    payload = json.loads(entry["payload"])
    zip_path = RELEASE / payload["filename"]
    data = zip_path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != payload["sha256"] or len(data) != payload["size"]:
        raise SystemExit("Local zip does not match signed manifest")
    print(f"local package ok: {zip_path.name} {len(data)} bytes sha256={digest}")
    return manifest_path, zip_path, payload


def cmd_publish(args: argparse.Namespace) -> None:
    sys.path.insert(0, str(SCRIPT_DIR))
    import vps_ssh  # noqa: E402

    version = args.version.lstrip("v")
    parse_version(version)
    manifest_path, zip_path, payload = _check_local_package(version)

    client = vps_ssh.connect()
    try:
        vps_ssh.run(client, f"test -d {REMOTE_DIR} && df -m {REMOTE_DIR} | tail -1")
        zip_tmp = f"{REMOTE_DIR}/{zip_path.name}.upload"
        manifest_tmp = f"{REMOTE_DIR}/version-v{version}.json.new"

        def sftp_put(local: Path, remote: str) -> None:
            sftp = client.open_sftp()
            try:
                sftp.put(str(local), remote)
                rsize = sftp.stat(remote).st_size
            finally:
                sftp.close()
            if rsize != local.stat().st_size:
                raise SystemExit(f"Upload size mismatch for {remote}: {rsize} != {local.stat().st_size}")
            print(f"uploaded {remote} ({rsize} bytes)")

        t0 = time.time()
        sftp_put(zip_path, zip_tmp)
        print(f"zip upload took {time.time() - t0:.0f} s")
        sftp_put(manifest_path, manifest_tmp)

        publish_script = f"""
set -e
cd {REMOTE_DIR}
echo '{payload["sha256"]}  {zip_path.name}.upload' | sha256sum -c - >/dev/null && echo 'server zip hash ok'
python3 - <<'PY'
import hashlib, json, os
m = json.load(open('{manifest_tmp}'))
p = json.loads(m['downloads']['windows-x64-portable']['update']['payload'])
assert m['version'] == p['version'] == '{version}', (m['version'], p['version'])
assert p['filename'] == '{zip_path.name}', p['filename']
assert hashlib.sha256(open('{zip_path.name}.upload', 'rb').read()).hexdigest() == p['sha256'], 'server hash'
assert os.path.getsize('{zip_path.name}.upload') == p['size'], 'server size'
print('server manifest ok:', m['version'], m['releaseDate'])
PY
prev=$(python3 -c "import json;print(json.load(open('version.json'))['version'])")
echo "currently published: $prev"
[ "$prev" != "{version}" ] || {{ echo 'already published'; exit 3; }}
mv -f {zip_path.name}.upload {zip_path.name}
ln -sfn {zip_path.name} HageDesk-win-x64-portable-v{version}.zip
cp -p version.json version-v$prev.json.bak
mv -f {manifest_tmp} version.json
ln -sfn {zip_path.name} HageDesk-win-x64-portable-latest.zip
# Verify live HTTPS serving locally on VPS (immune to slow client WAN)
served_sha=$(curl -sk https://127.0.0.1:8443/downloads/{zip_path.name} | sha256sum | awk '{{print $1}}')
[ "$served_sha" = "{payload["sha256"]}" ] || {{ echo "HTTPS served sha mismatch: $served_sha"; exit 4; }}
echo "server HTTPS loopback download sha256 ok: $served_sha"
"""
        if vps_ssh.run(client, publish_script, timeout=180) != 0:
            raise SystemExit("Publish failed on VPS; manifest NOT swapped if stopped early.")
    finally:
        client.close()

    # Verify external manifest matches byte-for-byte
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    with urllib.request.urlopen(BASE_URL + "/version.json", timeout=30, context=ctx) as resp:
        served = resp.read()
    if served.strip() != manifest_path.read_bytes().strip():
        raise SystemExit("Live external version.json differs from local manifest!")
    print(f"live external manifest matches version-v{version}.json")

    if args.verify_client_download:
        with urllib.request.urlopen(BASE_URL + "/downloads/" + zip_path.name, timeout=300, context=ctx) as resp:
            h = hashlib.sha256()
            received = 0
            t0 = time.time()
            while chunk := resp.read(1 << 16):
                h.update(chunk)
                received += len(chunk)
        if h.hexdigest() != payload["sha256"] or received != payload["size"]:
            raise SystemExit(f"Client download mismatch: {received} bytes, sha256={h.hexdigest()}")
        print(f"full client download ok: {received} bytes in {time.time() - t0:.0f} s")

    shutil.copy2(manifest_path, RELEASE / "version.json")
    print(f"synced local {RELEASE / 'version.json'} -> v{version}")


def cmd_all(args: argparse.Namespace) -> None:
    cmd_build(args)
    cmd_package(args)
    cmd_publish(args)


def cmd_collect_logs(args: argparse.Namespace) -> None:
    if args.release_dir:
        base = Path(args.release_dir)
    else:
        ver = read_options_version()
        base = RELEASE / f"HageDesk-win-x64-v{ver}"
    logs_dir = base / "logs"
    if not logs_dir.is_dir():
        raise SystemExit(f"Logs directory not found: {logs_dir}")

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_zip = Path(args.out) if args.out else (base / f"hagedesk-logs-{stamp}.zip")
    count = 0
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED) as zf:
        for path in sorted(logs_dir.rglob("*")):
            if path.is_file():
                zf.write(path, str(path.relative_to(base)).replace("\\", "/"))
                count += 1
    print(f"bundled {count} log file(s) -> {out_zip}")


def cmd_build_e2e(args: argparse.Namespace) -> None:
    if not check_portable_conf() or not check_cuda_conf():
        raise SystemExit("Run release.py build with the current version before building the E2E verifier")
    if not args.pacing_trial:
        run_cmd(["xmake", "build", "hagedesk_e2e_verify"], cwd=DESKTOP)
        return
    # Only the isolated trial executable links this translation unit. The shipping
    # archive and the receiver keep the original setter; no vendor file is written.
    engine = DESKTOP / "deps" / "submodules" / "minirtc"
    if subprocess.check_output(["git", "status", "--porcelain"], cwd=engine).strip():
        raise SystemExit("Pacing trial requires a clean MiniRTC tree")
    original = subprocess.check_output(["git", "show", "HEAD:src/qos/pacing_controller.cc"], cwd=engine).decode("utf-8")
    setter = "  send_burst_interval_ = burst_interval;"
    if original.count(setter) != 1:
        raise SystemExit("Unknown pacing setter; inspect the new baseline before testing")
    text = original.replace(setter, "  send_burst_interval_ = DiagnosticSendInterval(burst_interval);")
    output = DESKTOP / "build" / "pacing-policy-test" / "pacing_policy_body.inc"
    output.parent.mkdir(exist_ok=True)
    if output.exists():
        if output.read_text(encoding="utf-8") != text.replace("\r\n", "\n"):
            raise SystemExit(f"Unrecognized generated test artifact; not overwriting {output}")
    else:
        with output.open("x", encoding="utf-8", newline="\n") as f:
            f.write(text)
    run_cmd(["xmake", "build", "hagedesk_pacing_host_trial"], cwd=DESKTOP)


def main() -> None:
    parser = argparse.ArgumentParser(description="HageDesk release & diagnostics CLI")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("status", help="Show git baseline, version, and portable build status").set_defaults(func=cmd_status)

    p_next = sub.add_parser("next-version", help="Compute next version (满 10 进一位)")
    p_next.add_argument("--apply", action="store_true", help="Write next version to options.lua")
    p_next.set_defaults(func=cmd_next_version)

    p_e2e = sub.add_parser("build-e2e", help="Build the E2E verifier with the configured portable/CUDA baseline")
    p_e2e.add_argument("--pacing-trial", action="store_true", help="Build only the isolated 40/5 ms host, not a release artifact")
    p_e2e.set_defaults(func=cmd_build_e2e)

    p_build = sub.add_parser("build", help="Configure portable mode and build all 9 release binaries")
    p_build.add_argument("version", help="Target version (e.g. 1.1.1)")
    p_build.set_defaults(func=cmd_build)

    p_pkg = sub.add_parser("package", help="Assemble portable zip and sign Ed25519 manifest")
    p_pkg.add_argument("version", help="Target version (e.g. 1.1.1)")
    p_pkg.add_argument("--date", default=None, help="Release date YYYY-MM-DD (default: today)")
    p_pkg.add_argument("--dry-run", action="store_true")
    p_pkg.add_argument("--manifest-only", action="store_true")
    p_pkg.set_defaults(func=cmd_package)

    p_pub = sub.add_parser("publish", help="Upload and atomically publish release to VPS")
    p_pub.add_argument("version", help="Target version (e.g. 1.1.1)")
    p_pub.add_argument("--verify-client-download", action="store_true", help="Also download full zip over WAN")
    p_pub.set_defaults(func=cmd_publish)

    p_all = sub.add_parser("all", help="Build + package + publish end-to-end")
    p_all.add_argument("version", help="Target version (e.g. 1.1.1)")
    p_all.add_argument("--date", default=None)
    p_all.add_argument("--dry-run", action="store_true")
    p_all.add_argument("--manifest-only", action="store_true")
    p_all.add_argument("--verify-client-download", action="store_true")
    p_all.set_defaults(func=cmd_all)

    p_logs = sub.add_parser("collect-logs", help="Bundle portable logs/ for dual-endpoint troubleshooting")
    p_logs.add_argument("--release-dir", default=None, help="Path to HageDesk-win-x64-vX.Y.Z")
    p_logs.add_argument("--out", default=None, help="Output zip path")
    p_logs.set_defaults(func=cmd_collect_logs)

    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
