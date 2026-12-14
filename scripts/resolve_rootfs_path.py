#!/usr/bin/env python3
"""Resolve a guest path inside an offline root filesystem without following host-root symlinks."""

from __future__ import annotations

import os
import stat
import sys


def resolve(root: str, guest_path: str) -> str:
    root = os.path.realpath(root)
    if not os.path.isabs(guest_path):
        raise ValueError("guest path must be absolute")

    pending = guest_path.split("/")
    resolved: list[str] = []
    symlink_count = 0

    while pending:
        component = pending.pop(0)
        if component in ("", "."):
            continue
        if component == "..":
            if not resolved:
                raise ValueError("guest path escapes the root filesystem")
            resolved.pop()
            continue

        candidate = os.path.join(root, *resolved, component)
        try:
            info = os.lstat(candidate)
        except FileNotFoundError as exc:
            raise FileNotFoundError(f"missing path inside rootfs: {guest_path}") from exc

        if stat.S_ISLNK(info.st_mode):
            symlink_count += 1
            if symlink_count > 40:
                raise RuntimeError(f"too many symlinks while resolving: {guest_path}")
            target = os.readlink(candidate)
            if os.path.isabs(target):
                resolved = []
                target_parts = target.split("/")
            else:
                target_parts = target.split("/")
            pending = target_parts + pending
            continue

        resolved.append(component)
        if pending and not stat.S_ISDIR(info.st_mode):
            raise NotADirectoryError(f"non-directory component inside rootfs: {guest_path}")

    result = os.path.join(root, *resolved)
    if os.path.commonpath((root, result)) != root:
        raise ValueError("resolved path escapes the root filesystem")
    return result


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: resolve_rootfs_path.py ROOTFS GUEST_ABSOLUTE_PATH", file=sys.stderr)
        return 2
    try:
        print(resolve(sys.argv[1], sys.argv[2]))
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"rootfs path resolution failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
