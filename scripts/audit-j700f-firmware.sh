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

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/extracted"

printf 'ARCHIVE_SHA512\t%s\n' "$(sha512sum "$archive" | awk '{print $1}')"
tar -tzf "$archive" > "$tmp/archive.list"
awk '
  /^\// { bad=1 }
  {
    count=split($0, part, "/")
    for (i=1; i<=count; i++) if (part[i] == "..") bad=1
  }
  END { exit bad }
' "$tmp/archive.list" || {
  printf 'ERROR: archive contains an absolute or parent-traversal path\n' >&2
  exit 2
}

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
