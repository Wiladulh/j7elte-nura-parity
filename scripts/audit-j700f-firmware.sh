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

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/extracted"

printf 'Archive SHA512: %s\\n' "$(sha512sum "$archive" | awk '{print $1}')"\ntar -tzf "$archive" > "$tmp/archive.list"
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

printf 'FILE\tJ700M_MANIFEST_SHA512\tJ700F_ARCHIVE_SHA512\tRESULT\n'
while read -r expected name; do
  [[ -n "${expected:-}" && -n "${name:-}" ]] || continue
  checked=$((checked + 1))

  mapfile -d '' candidates < <(find "$tmp/extracted" -type f -name "$name" -print0)
  if [[ ${#candidates[@]} -ne 1 ]]; then
    printf '%s\t%s\t%s\tMISSING_OR_DUPLICATE(%s)\n' "$name" "$expected" "-" "${#candidates[@]}"
    missing=$((missing + 1))
    continue
  fi

  actual="$(sha512sum "${candidates[0]}" | awk '{print $1}')"
  if [[ "$actual" == "$expected" ]]; then
    result="IDENTICAL"
    matches=$((matches + 1))
  else
    result="DIFFERENT"
    mismatches=$((mismatches + 1))
  fi
  printf '%s\t%s\t%s\t%s\n' "$name" "$expected" "$actual" "$result"
done < "$manifest"

printf '\nChecked: %d; identical to SM-J700M manifest: %d; different: %d; missing/duplicate: %d\n' \
  "$checked" "$matches" "$mismatches" "$missing"

if [[ "$checked" -ne 11 || "$matches" -ne 6 || "$mismatches" -ne 5 || "$missing" -ne 0 ]]; then
  printf 'ERROR: archive contents do not match the previously reviewed 6-identical/5-different inventory. Do not package these blobs.\n' >&2
  exit 1
fi

printf 'PASS: archive contains all 11 expected files and matches the reviewed 6/5 checksum split.\n'
