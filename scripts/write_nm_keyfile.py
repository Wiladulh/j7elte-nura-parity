#!/usr/bin/env python3
"""Write a NetworkManager WPA-Personal keyfile from environment secrets."""

from __future__ import annotations

import os
import sys
import uuid
from pathlib import Path


def escape_keyfile_string(value: str) -> str:
    escaped: list[str] = []
    leading_spaces = len(value) - len(value.lstrip(" "))
    for index, char in enumerate(value):
        if char == "\\":
            escaped.append("\\\\")
        elif char == "\n":
            escaped.append("\\n")
        elif char == "\r":
            escaped.append("\\r")
        elif char == "\t":
            escaped.append("\\t")
        elif char == " " and index < leading_spaces:
            escaped.append("\\s")
        else:
            escaped.append(char)
    return "".join(escaped)


def validate(ssid: str, password: str) -> None:
    ssid_bytes = ssid.encode("utf-8")
    if not 1 <= len(ssid_bytes) <= 32:
        raise ValueError("Wi-Fi SSID must contain 1 to 32 UTF-8 bytes")
    if ssid.endswith(" "):
        raise ValueError("Wi-Fi SSID must not end with a space")
    if any(ord(char) < 0x20 or ord(char) == 0x7F for char in ssid):
        raise ValueError("Wi-Fi SSID must not contain control characters")

    if len(password) == 64 and all(char in "0123456789abcdefABCDEF" for char in password):
        return
    try:
        password_bytes = password.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ValueError("WPA-Personal password must be ASCII") from exc
    if not 8 <= len(password_bytes) <= 63:
        raise ValueError("WPA-Personal password must be 8 to 63 ASCII characters or 64 hex digits")
    if any(byte < 0x20 or byte > 0x7E for byte in password_bytes):
        raise ValueError("WPA-Personal password must contain printable ASCII characters only")
    if password.endswith(" "):
        raise ValueError("WPA-Personal password must not end with a space")


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: write_nm_keyfile.py OUTPUT_PATH", file=sys.stderr)
        return 2

    ssid = os.environ.get("J7ELTE_WIFI_SSID", "")
    password = os.environ.get("J7ELTE_WIFI_PASSWORD", "")
    try:
        validate(ssid, password)
    except ValueError as exc:
        print(f"invalid Wi-Fi configuration: {exc}", file=sys.stderr)
        return 2

    content = (
        "[connection]\n"
        "id=home-wifi\n"
        f"uuid={uuid.uuid4()}\n"
        "type=wifi\n"
        "autoconnect=true\n"
        "autoconnect-priority=100\n"
        "\n"
        "[802-11-wireless]\n"
        f"ssid={escape_keyfile_string(ssid)}\n"
        "mode=infrastructure\n"
        "\n"
        "[802-11-wireless-security]\n"
        "key-mgmt=wpa-psk\n"
        f"psk={escape_keyfile_string(password)}\n"
        "\n"
        "[ipv4]\n"
        "method=auto\n"
        "\n"
        "[ipv6]\n"
        "method=auto\n"
    )

    output = Path(sys.argv[1])
    output.write_text(content, encoding="utf-8", newline="\n")
    output.chmod(0o600)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
