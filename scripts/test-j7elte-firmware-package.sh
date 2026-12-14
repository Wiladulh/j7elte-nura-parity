#!/usr/bin/env bash
set -Eeuo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
archive="$repo_root/j700f-firmware-blobs.tar.gz"
apkbuild="$repo_root/code/pmaports/device/archived/firmware-samsung-j7elte/APKBUILD"

[[ -f "$archive" && -f "$apkbuild" ]] || {
  printf 'ERROR: required archive or APKBUILD is missing\n' >&2
  exit 2
}

expected_sha="$(awk 'length($1) == 128 && $2 ~ /j700f-firmware-blobs[.]tar[.]gz/ { print $1 }' "$apkbuild")"
actual_sha="$(sha512sum "$archive" | cut -d ' ' -f1)"
[[ -n "$expected_sha" && "$actual_sha" == "$expected_sha" ]] || {
  printf 'ERROR: APKBUILD source checksum mismatch (expected=%s actual=%s)\n' "$expected_sha" "$actual_sha" >&2
  exit 1
}

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/src" "$tmp/pkg"
tar -xzf "$archive" -C "$tmp/src" --no-same-owner --no-same-permissions

bash -n "$apkbuild"
srcdir="$tmp/src"
pkgdir="$tmp/pkg"
source "$apkbuild"
package

check_file() {
  local source_path="$1"
  local package_path="$2"
  [[ -s "$source_path" ]] || { printf 'ERROR: source blob missing: %s\n' "$source_path" >&2; exit 1; }
  [[ -s "$package_path" ]] || { printf 'ERROR: packaged blob missing: %s\n' "$package_path" >&2; exit 1; }
  cmp -s "$source_path" "$package_path" || { printf 'ERROR: packaged blob differs: %s\n' "$package_path" >&2; exit 1; }
}

wifidir="$tmp/pkg/lib/firmware/postmarketos/samsung-j7elte"
fwdir="$tmp/pkg/lib/firmware"
for name in bcmdhd_sta.bin bcmdhd_apsta.bin bcmdhd_mfg.bin nvram_net.txt nvram_mfg.txt; do
  check_file "$tmp/src/wifi/$name" "$wifidir/$name"
done

check_file "$tmp/src/modem.bin" "$wifidir/modem.bin"
modem_toc="$(od -An -tx1 -N4 "$wifidir/modem.bin" | tr -d '[:space:]')"
[[ "$modem_toc" == "544f4300" ]] || { printf 'ERROR: packaged modem.bin has an invalid Samsung TOC header\n' >&2; exit 1; }
check_file "$tmp/src/vendor_fw/firmware/bcm43438A1_V0051.0230.hcd" "$wifidir/BCM43430A1.hcd"
check_file "$tmp/src/vendor_fw/firmware/bcm43438A1_V0051.0230.hcd" "$wifidir/bcm43438A1_V0051.0230.hcd"
for name in fimc_is_fw2_3l2.bin setfile_3l2.bin setfile_5e3.bin fimc_is_fd.bin mfc_fw.bin; do
  check_file "$tmp/src/vendor_fw/firmware/$name" "$fwdir/$name"
done

count="$(find "$tmp/pkg" -type f | wc -l | tr -d ' ')"
[[ "$count" -eq 13 ]] || {
  printf 'ERROR: expected 13 installed paths, found %s\n' "$count" >&2
  exit 1
}

printf 'PASS: firmware APKBUILD checksum verified and all 13 installed paths match the committed J700F archive.\n'
