#!/usr/bin/env python3
import pathlib
import struct
import subprocess
import sys
import tempfile


def entry(buf, offset, name, file_offset, load_address, size, crc, image_id):
    struct.pack_into(
        "<12sIIIII",
        buf,
        offset,
        name.encode("ascii"),
        file_offset,
        load_address,
        size,
        crc,
        image_id,
    )


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_cbd_mode0_geometry.py <j7elte-cbd-binary>")

    binary = pathlib.Path(sys.argv[1]).resolve()
    if not binary.is_file():
        raise SystemExit(f"binary not found: {binary}")

    main_size = 0x1234
    image = bytearray(0x300 + main_size)
    image[0:4] = b"TOC\0"
    struct.pack_into("<I", image, 0x14, 0x200)
    struct.pack_into("<I", image, 0x1C, 1)
    entry(image, 0x20, "BOOT", 0x200, 0x40000000, 0x100, 0, 0)
    entry(image, 0x40, "MAIN", 0x300, 0x40010000, main_size, 0, 2)
    entry(image, 0x60, "NV", 0, 0x44900000, 0x100000, 0, 3)
    entry(image, 0x80, "OFFSET", 0, 0, 0, 0, 4)

    with tempfile.TemporaryDirectory(prefix="j7elte-cbd-test-") as tmp:
        cp_image = pathlib.Path(tmp) / "cp.bin"
        cp_image.write_bytes(image)
        result = subprocess.run(
            [str(binary), "--dry-run", "--verbose", "--no-nv",
             "--cp-image", str(cp_image)],
            check=False,
            capture_output=True,
            text=True,
        )

    output = result.stdout + result.stderr
    expected = "SECURITY_REQ(mode0, boot=0x100, main=0x1234)"
    if result.returncode != 0:
        raise SystemExit(f"dry-run exited {result.returncode}:\n{output}")
    if expected not in output:
        raise SystemExit(f"missing expected geometry {expected!r}:\n{output}")

    mode0 = output.index(expected)
    modem_on = output.index("MODEM_ON")
    boot_on = output.index("MODEM_BOOT_ON")
    if not mode0 < modem_on < boot_on:
        raise SystemExit("mode-0 secure request is not before CP power-on")

    print("PASS: mode-0 uses MAIN image size and precedes MODEM_ON/BOOT_ON")


if __name__ == "__main__":
    main()
