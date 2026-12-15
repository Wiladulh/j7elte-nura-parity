#!/usr/bin/env python3
"""Ensure required OpenRC services are enabled in a mounted target rootfs."""

from __future__ import annotations

import argparse
from pathlib import Path

from resolve_rootfs_path import resolve as resolve_rootfs_guest_path

DEFAULT_SERVICES = ("j7elte-usb-recovery", "networkmanager", "sshd")


def ensure_guest_directory(root: Path, guest_path: str) -> Path:
    """Create a guest directory without following unchecked host-side symlinks."""
    parts = [part for part in guest_path.split("/") if part]
    current_guest = ""
    for part in parts:
        current_guest += f"/{part}"
        try:
            resolved = Path(resolve_rootfs_guest_path(str(root), current_guest))
        except FileNotFoundError:
            candidate = root / current_guest.lstrip("/")
            if candidate.is_symlink():
                raise FileNotFoundError(
                    f"broken symlink in OpenRC directory path: {current_guest}"
                )
            parent_guest = current_guest.rsplit("/", 1)[0] or "/"
            parent = Path(resolve_rootfs_guest_path(str(root), parent_guest))
            resolved = parent / part
            resolved.mkdir()
        if not resolved.is_dir():
            raise ValueError(f"OpenRC directory component is not a directory: {current_guest}")
    return Path(resolve_rootfs_guest_path(str(root), guest_path))


def ensure_services(rootfs: Path, services: tuple[str, ...] = DEFAULT_SERVICES) -> list[Path]:
    root = rootfs.resolve(strict=True)
    if not root.is_dir():
        raise ValueError(f"rootfs is not a directory: {rootfs}")

    runlevel_guest = "/etc/runlevels/default"
    runlevel = ensure_guest_directory(root, runlevel_guest)

    validated: list[Path] = []
    for service in services:
        if not service or "/" in service or service in {".", ".."}:
            raise ValueError(f"invalid OpenRC service name: {service!r}")

        init_guest = f"/etc/init.d/{service}"
        resolved_init = Path(resolve_rootfs_guest_path(str(root), init_guest))
        if not resolved_init.is_file():
            raise FileNotFoundError(f"required OpenRC init script is missing: {init_guest}")

        link = runlevel / service
        if not link.is_symlink():
            if link.exists():
                raise ValueError(f"OpenRC runlevel entry is not a symlink: {link}")
            link.symlink_to(f"../../init.d/{service}")

        actual_target = str(link.readlink())
        if not actual_target:
            raise ValueError(f"OpenRC symlink has an empty target: {service}")
        target_guest = (
            actual_target
            if actual_target.startswith("/")
            else f"{runlevel_guest}/{actual_target}"
        )

        # Absolute guest symlinks must resolve inside the target rootfs,
        # never against the host's /etc.
        resolved_link = Path(resolve_rootfs_guest_path(str(root), target_guest))
        if resolved_link != resolved_init:
            raise ValueError(
                f"incorrect OpenRC symlink for {service}: "
                f"target {actual_target!r} does not resolve to {init_guest}"
            )
        validated.append(link)

    return validated


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("rootfs", type=Path)
    parser.add_argument(
        "services",
        nargs="*",
        default=list(DEFAULT_SERVICES),
        help="OpenRC service names (default: USB recovery, NetworkManager, sshd)",
    )
    args = parser.parse_args()
    for link in ensure_services(args.rootfs, tuple(args.services)):
        print(f"enabled: {link.relative_to(args.rootfs.resolve())}")


if __name__ == "__main__":
    main()
