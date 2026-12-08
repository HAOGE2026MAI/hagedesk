"""SSH/SFTP helper for the HageDesk hub VPS (passwordless SSH key auth).

Uses the SSH key configured for Host `hagedesk-vps` in ~/.ssh/config
(or ~/.ssh/id_ed25519). Never stores plaintext passwords anywhere.
Host key is pinned in ~/.ssh/hagedesk_vps_hostkey on first use.

Usage:
  python vps_ssh.py run "<shell command>"
  python vps_ssh.py put <local> <remote>
  python vps_ssh.py get <remote> <local>
"""
from __future__ import annotations

import base64
import hashlib
import os
import sys
from pathlib import Path

import paramiko

HOST = os.environ.get("HAGEDESK_VPS_HOST", "1.94.203.126")
USER = os.environ.get("HAGEDESK_VPS_USER", "root")
SSH_DIR = Path.home() / ".ssh"
PIN = SSH_DIR / "hagedesk_vps_hostkey"
LEGACY_PIN = Path(os.environ.get("LOCALAPPDATA", ".")) / "Temp" / "hagedesk_diag" / "vps_hostkey.txt"


def _configured_key_files() -> list[str]:
    keys: list[Path] = []
    cfg_path = SSH_DIR / "config"
    if cfg_path.is_file():
        cfg = paramiko.SSHConfig.from_path(str(cfg_path))
        for alias in ("hagedesk-vps", HOST):
            for key_file in cfg.lookup(alias).get("identityfile", []):
                expanded = Path(os.path.expanduser(key_file))
                if expanded.is_file() and expanded not in keys:
                    keys.append(expanded)
    default_ed25519 = SSH_DIR / "id_ed25519"
    if default_ed25519.is_file() and default_ed25519 not in keys:
        keys.append(default_ed25519)
    return [str(k) for k in keys]


def _ensure_host_key_pin() -> Path:
    if not PIN.exists() and LEGACY_PIN.is_file():
        SSH_DIR.mkdir(parents=True, exist_ok=True)
        PIN.write_bytes(LEGACY_PIN.read_bytes())
    return PIN


def connect() -> paramiko.SSHClient:
    key_files = _configured_key_files()
    password = os.environ.get("HAGEDESK_VPS_PW")
    if not key_files and not password:
        raise SystemExit(
            "No SSH key found (~/.ssh/config hagedesk-vps or ~/.ssh/id_ed25519) "
            "and HAGEDESK_VPS_PW is not set."
        )
    client = paramiko.SSHClient()
    pin_path = _ensure_host_key_pin()
    if pin_path.exists():
        client.load_host_keys(str(pin_path))
        client.set_missing_host_key_policy(paramiko.RejectPolicy())
    else:
        client.set_missing_host_key_policy(paramiko.AutoAddPolicy())

    last_error: Exception | None = None
    if key_files:
        try:
            client.connect(
                HOST,
                username=USER,
                key_filename=key_files,
                timeout=25,
                banner_timeout=30,
                auth_timeout=30,
                look_for_keys=False,
                allow_agent=False,
            )
            last_error = None
        except Exception as exc:
            last_error = exc
            if not password:
                raise

    if last_error is not None or not key_files:
        if not password:
            raise SystemExit("SSH key auth failed and HAGEDESK_VPS_PW is not set")
        client.connect(
            HOST,
            username=USER,
            password=password,
            timeout=25,
            banner_timeout=30,
            auth_timeout=30,
            look_for_keys=False,
            allow_agent=False,
        )

    if not pin_path.exists():
        SSH_DIR.mkdir(parents=True, exist_ok=True)
        client.save_host_keys(str(pin_path))

    key = client.get_transport().get_remote_server_key()
    fp = base64.b64encode(hashlib.sha256(key.asbytes()).digest()).decode().rstrip("=")
    print(f"[hostkey] {key.get_name()} {fp}")
    return client


def run(client: paramiko.SSHClient, command: str, timeout: int = 120) -> int:
    _, stdout, stderr = client.exec_command(command, timeout=timeout)
    out = stdout.read().decode("utf-8", "replace")
    err = stderr.read().decode("utf-8", "replace")
    code = stdout.channel.recv_exit_status()
    if out:
        sys.stdout.write(out)
    if err:
        sys.stderr.write(err)
    return code


def main() -> None:
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    mode = sys.argv[1]
    client = connect()
    try:
        if mode == "run":
            sys.exit(run(client, sys.argv[2]))
        sftp = client.open_sftp()
        try:
            if mode == "put":
                sftp.put(sys.argv[2], sys.argv[3])
                print(f"uploaded {sys.argv[2]} -> {sys.argv[3]} ({sftp.stat(sys.argv[3]).st_size} bytes)")
            elif mode == "get":
                sftp.get(sys.argv[2], sys.argv[3])
                print(f"downloaded {sys.argv[2]} -> {sys.argv[3]}")
            else:
                raise SystemExit(f"unknown mode: {mode}")
        finally:
            sftp.close()
    finally:
        client.close()


if __name__ == "__main__":
    main()
