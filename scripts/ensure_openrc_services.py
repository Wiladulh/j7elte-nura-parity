#!/usr/bin/env python3
"""Ensure required OpenRC services are enabled in a mounted target rootfs."""

from __future__ import annotations

import argparse
from pathlib import Path

DEFAULT_SERVICES = ("j7elte-usb-recovery", "networkmanager", "sshd")


def ensure_services(rootfs: Path, services: tuple[str, ...] = DEFAULT_SERVICES) -> list[Path]:
    root = rootfs.resolve(strict=True)
    if not root.is_dir():
        raise ValueError(f"rootfs is not a directory: {rootfs}")

    runlevel = root / "etc/runlevels/default"
    runlevel.mkdir(parents=True, exist_ok=True)
    resolved_runlevel = runlevel.resolve(strict=True)
    if not resolved_runlevel.is_relative_to(root):
        raise ValueError("OpenRC default runlevel directory escapes the target rootfs")
    if not resolved_runlevel.is_dir():
        raise ValueError("OpenRC default runlevel path is not a directory")

    validated: list[Path] = []
    for service in services:
        if not service or "/" in service or service in {".", ".."}:
            raise ValueError(f"invalid OpenRC service name: {service!r}")

        init_script = root / "etc/init.d" / service
        if not init_script.is_file():
            raise FileNotFoundError(f"required OpenRC init script is missing: /etc/init.d/{service}")
        resolved_init = init_script.resolve(strict=True)
        if not resolved_init.is_relative_to(root):
            raise ValueError(f"OpenRC init script escapes the target rootfs: {service}")

        link = runlevel / service
        expected_target = f"../../init.d/{service}"
        if link.is_symlink():
            actual_target = str(link.readlink())
            if actual_target != expected_target:
                raise ValueError(
                    f"incorrect OpenRC symlink for {service}: "
                    f"expected {expected_target!r}, found {actual_target!r}"
                )
        elif link.exists():
            raise ValueError(f"OpenRC runlevel entry is not a symlink: {link}")
        else:
            link.symlink_to(expected_target)

        resolved_link = link.resolve(strict=True)
        if not resolved_link.is_relative_to(root):
            raise ValueError(f"OpenRC runlevel symlink escapes the target rootfs: {service}")
        if resolved_link != resolved_init:
            raise ValueError(f"OpenRC runlevel symlink resolves to the wrong init script: {service}")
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
