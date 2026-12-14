#!/usr/bin/env python3
"""Install an SSH public key into a user account in a target root filesystem."""
from __future__ import annotations
import base64
import os
import struct
import sys
import tempfile
from pathlib import Path, PurePosixPath

def validate_public_key(key: str) -> str:
    if not key or "\n" in key or "\r" in key:
        raise ValueError("SSH public key must be exactly one non-empty line")
    fields = key.split()
    if len(fields) < 2 or fields[0] not in {"ssh-ed25519", "ssh-rsa"}:
        raise ValueError("SSH public key must be ssh-ed25519 or ssh-rsa")
    try:
        blob = base64.b64decode(fields[1], validate=True)
    except (ValueError, base64.binascii.Error) as exc:
        raise ValueError("SSH public key contains invalid base64 data") from exc
    if len(blob) < 4:
        raise ValueError("SSH public key blob is truncated")
    size = struct.unpack(">I", blob[:4])[0]
    if size == 0 or len(blob) < 4 + size:
        raise ValueError("SSH public key blob is malformed")
    embedded = blob[4:4 + size].decode("ascii", errors="strict")
    if embedded != fields[0]:
        raise ValueError("SSH public key type does not match its encoded key blob")
    return key

def account_home(rootfs: Path, username: str) -> tuple[Path, int, int]:
    passwd_file = rootfs / "etc/passwd"
    if not passwd_file.is_file():
        raise ValueError("target rootfs does not contain /etc/passwd")
    entries = [line.split(":") for line in passwd_file.read_text(encoding="utf-8").splitlines()]
    matches = [entry for entry in entries if len(entry) == 7 and entry[0] == username]
    if len(matches) != 1:
        raise ValueError(f"expected exactly one passwd entry for {username}")
    entry = matches[0]
    try:
        uid, gid = int(entry[2]), int(entry[3])
    except ValueError as exc:
        raise ValueError("target account has invalid UID or GID") from exc
    home = PurePosixPath(entry[5])
    if not home.is_absolute() or home == PurePosixPath("/") or ".." in home.parts:
        raise ValueError("target account has an unsafe home directory")
    root = rootfs.resolve(strict=True)
    resolved = root.joinpath(*home.parts[1:]).resolve(strict=False)
    try:
        resolved.relative_to(root)
    except ValueError as exc:
        raise ValueError("target account home directory escapes the rootfs") from exc
    return resolved, uid, gid

def install_authorized_key(rootfs: Path, username: str, public_key: str) -> Path:
    key = validate_public_key(public_key)
    home, uid, gid = account_home(rootfs, username)
    home.mkdir(parents=True, exist_ok=True)
    if home.is_symlink() or not home.is_dir():
        raise ValueError("target account home is not a real directory")
    os.chmod(home, 0o755)
    os.chown(home, uid, gid)
    ssh_dir = home / ".ssh"
    if ssh_dir.is_symlink():
        raise ValueError("refusing to follow a symlink at the target .ssh directory")
    ssh_dir.mkdir(mode=0o700, exist_ok=True)
    if not ssh_dir.is_dir():
        raise ValueError("target .ssh path is not a directory")
    os.chmod(ssh_dir, 0o700)
    os.chown(ssh_dir, uid, gid)
    target = ssh_dir / "authorized_keys"
    if target.is_symlink():
        raise ValueError("refusing to follow a symlink at authorized_keys")
    lines = target.read_text(encoding="utf-8").splitlines() if target.exists() else []
    if key not in lines:
        lines.append(key)
    fd, temp_name = tempfile.mkstemp(prefix=".authorized_keys.", dir=ssh_dir)
    temporary = Path(temp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as stream:
            stream.write("\n".join(lines) + "\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(temporary, 0o600)
        os.chown(temporary, uid, gid)
        os.replace(temporary, target)
    finally:
        temporary.unlink(missing_ok=True)
    os.chmod(target, 0o600)
    os.chown(target, uid, gid)
    return target

def main() -> int:
    if len(sys.argv) != 3:
        print("usage: install_ssh_authorized_key.py ROOTFS USERNAME", file=sys.stderr)
        return 2
    try:
        key = sys.stdin.read()
        path = install_authorized_key(Path(sys.argv[1]), sys.argv[2], key.rstrip("\n"))
    except (OSError, UnicodeError, ValueError) as exc:
        print(f"SSH key provisioning failed: {exc}", file=sys.stderr)
        return 1
    print(path)
    print(f"Installed SSH authorized key for {sys.argv[2]} at {path}", file=sys.stderr)
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
