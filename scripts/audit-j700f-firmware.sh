#!/usr/bin/env bash
set -Eeuo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
archive="${1:-$repo_root/j700f-firmware-blobs.tar.gz}"
manifest="$repo_root/code/pmaports/device/archived/firmware-samsung-j7elte/files.sha512"

[[ -f "$archive" ]] || { printf 'ERROR: archive not found: %s\n' "$archive" >&2; exit 2; }
[[ -f "$manifest" ]] || { printf 'ERROR: manifest not found: %s\n' "$manifest" >&2; exit 2; }
command -v tar >/dev/null
command -v sha512sum >/dev/null
command -v find >/dev/null
command -v awk >/dev/null
command -v python3 >/dev/null

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/extracted"

printf 'ARCHIVE_SHA512\t%s\n' "$(sha512sum "$archive" | awk '{print $1}')"
python3 - "$archive" <<'PY'
import sys
import tarfile
from pathlib import PurePosixPath

expected_files = {
    "wifi/bcmdhd_apsta.bin",
    "wifi/bcmdhd_mfg.bin",
    "wifi/bcmdhd_sta.bin",
    "wifi/nvram_mfg.txt",
    "wifi/nvram_net.txt",
    "vendor_fw/firmware/bcm43438A1_V0051.0230.hcd",
    "vendor_fw/firmware/fimc_is_fd.bin",
    "vendor_fw/firmware/fimc_is_fw2_3l2.bin",
    "vendor_fw/firmware/mfc_fw.bin",
    "vendor_fw/firmware/setfile_3l2.bin",
    "vendor_fw/firmware/setfile_5e3.bin",
}
seen = set()
total_size = 0

try:
    with tarfile.open(sys.argv[1], "r:gz") as archive:
        for member in archive.getmembers():
            path = PurePosixPath(member.name)
            if path.is_absolute() or ".." in path.parts or "\\" in member.name:
                raise ValueError(f"unsafe archive path: {member.name!r}")
            name = str(path)
            if member.isdir():
                continue
            if not member.isfile():
                raise ValueError(f"non-regular archive member: {member.name!r}")
            if name in seen:
                raise ValueError(f"duplicate archive file: {member.name!r}")
            seen.add(name)
            total_size += member.size
            if total_size > 128 * 1024 * 1024:
                raise ValueError("uncompressed archive exceeds 128 MiB")
            print(f"ARCHIVE_FILE\t{name}\t{member.size}")
except (OSError, tarfile.TarError, ValueError) as exc:
    print(f"ERROR: unsafe or invalid firmware archive: {exc}", file=sys.stderr)
    raise SystemExit(2)

missing = expected_files - seen
if missing:
    print("ERROR: firmware archive is missing: " + ", ".join(sorted(missing)), file=sys.stderr)
    raise SystemExit(2)

config_paths = (
    "wifi/wpa_supplicant.conf",
    "wifi/wpa_supplicant_overlay.conf",
    "wifi/p2p_supplicant_overlay.conf",
    "wifi/cred.conf",
)
try:
    with tarfile.open(sys.argv[1], "r:gz") as archive:
        normalized_members = {
            str(PurePosixPath(member.name)): member
            for member in archive.getmembers()
        }
        for config_path in config_paths:
            member = normalized_members.get(config_path)
            if member is None:
                continue
            stream = archive.extractfile(member)
            if stream is None:
                print(f"CONFIG_FILE\t{config_path}\tno-readable-content")
                continue
            raw = stream.read()
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError:
                print(f"CONFIG_FILE\t{config_path}\tbinary-or-non-UTF8\tbytes={len(raw)}")
                continue
            keys = set()
            network_blocks = 0
            for line in text.splitlines():
                stripped = line.strip()
                if stripped.startswith("network={"):
                    network_blocks += 1
                if "=" in stripped and not stripped.startswith("#"):
                    key = stripped.split("=", 1)[0].strip().lower()
                    if key in {"ssid", "psk", "password", "passphrase", "wep_key0", "identity", "anonymous_identity", "private_key_passwd"}:
                        keys.add(key)
            print(
                f"CONFIG_FILE\t{config_path}\tbytes={len(raw)}\tnetwork_blocks={network_blocks}"
                f"\tcredential_fields={','.join(sorted(keys)) if keys else 'none'}\tvalues=redacted"
            )
except (OSError, tarfile.TarError) as exc:
    print(f"ERROR: could not inspect archive config metadata: {exc}", file=sys.stderr)
    raise SystemExit(2)

PY

tar -xzf "$archive" -C "$tmp/extracted" --no-same-owner --no-same-permissions

matches=0
mismatches=0
missing=0
checked=0

printf 'FILE\tARCHIVE_PATH\tJ700M_MANIFEST_SHA512\tJ700F_ARCHIVE_SHA512\tRESULT\n'
while read -r expected name; do
  [[ -n "${expected:-}" && -n "${name:-}" ]] || continue
  checked=$((checked + 1))

  mapfile -d '' candidates < <(find "$tmp/extracted" -type f -name "$name" -print0)
  if [[ ${#candidates[@]} -ne 1 ]]; then
    printf '%s\t-\t%s\t-\tMISSING_OR_DUPLICATE(%s)\n' "$name" "$expected" "${#candidates[@]}"
    missing=$((missing + 1))
    continue
  fi

  actual="$(sha512sum "${candidates[0]}" | awk '{print $1}')"
  relative="${candidates[0]#"$tmp/extracted"/}"
  if [[ "$actual" == "$expected" ]]; then
    result="IDENTICAL"
    matches=$((matches + 1))
  else
    result="DIFFERENT"
    mismatches=$((mismatches + 1))
  fi
  printf '%s\t%s\t%s\t%s\t%s\n' "$name" "$relative" "$expected" "$actual" "$result"
done < "$manifest"

printf '\nChecked: %d; identical to SM-J700M manifest: %d; different: %d; missing/duplicate: %d\n' \
  "$checked" "$matches" "$mismatches" "$missing"

for nvram in nvram_net.txt nvram_mfg.txt; do
  mapfile -d '' candidates < <(find "$tmp/extracted" -type f -name "$nvram" -print0)
  if [[ ${#candidates[@]} -eq 1 ]]; then
    printf '\n%s selected NVRAM fields (MAC addresses redacted):\n' "$nvram"
    awk -F= '
      /^[[:space:]]*#/ || NF < 2 { next }
      {
        key=$1
        gsub(/^[[:space:]]+|[[:space:]]+$/, "", key)
        if (key ~ /^(macaddr|et0macaddr|il0macaddr)$/) {
          print key "=<redacted>"
        } else if (key ~ /^(ccode|regrev|boardrev|sromrev|boardflags|boardflags2|xtalfreq|boardnum|boardtype|devid|vendid|antswitch|aa2g|aa5g)$/) {
          value=$2
          gsub(/^[[:space:]]+|[[:space:]]+$/, "", value)
          print key "=" value
        }
      }
    ' "${candidates[0]}"
  fi
done

if [[ "$checked" -ne 11 || "$matches" -ne 6 || "$mismatches" -ne 5 || "$missing" -ne 0 ]]; then
  printf '\nERROR: archive contents do not match the reviewed 6-identical/5-different inventory. Do not package these blobs.\n' >&2
  exit 1
fi

printf '\nPASS: archive contains all 11 expected files and matches the reviewed 6/5 checksum split.\n'
