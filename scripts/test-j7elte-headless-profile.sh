#!/usr/bin/env bash
set -Eeuo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
device_apkbuild="$repo_root/code/pmaports/device/archived/device-samsung-j7elte/APKBUILD"
post_install="$repo_root/code/pmaports/device/archived/device-samsung-j7elte/device-samsung-j7elte.post-install"
cbd_init="$repo_root/code/pmaports/device/archived/j7elte-cbd/j7elte-cbd.initd"
kernel_config="$repo_root/code/pmaports/device/archived/linux-samsung-j7elte/config-samsung-j7elte.aarch64"

for file in "$device_apkbuild" "$post_install" "$cbd_init" "$kernel_config"; do
  [[ -s "$file" ]] || { printf 'ERROR: required profile file missing: %s\n' "$file" >&2; exit 2; }
done

deps="$(sed -n '/^depends="/,/^"/p' "$device_apkbuild")"
require_dependency() {
  local package="$1"
  grep -Eq "^[[:space:]]*${package}[[:space:]]*$" <<< "$deps" || {
    printf 'ERROR: required device dependency missing: %s\n' "$package" >&2
    exit 1
  }
}
reject_dependency() {
  local package="$1"
  if grep -Eq "^[[:space:]]*${package}[[:space:]]*$" <<< "$deps"; then
    printf 'ERROR: display-dependent package must not be installed: %s\n' "$package" >&2
    exit 1
  fi
}

for package in \
  linux-samsung-j7elte firmware-samsung-j7elte \
  j7elte-audio-jack j7elte-audio-ucm j7elte-bt j7elte-cam \
  j7elte-cbd j7elte-gpsd j7elte-power j7elte-ril j7elte-sensors \
  j7elte-wifi networkmanager networkmanager-openrc networkmanager-wifi \
  openssh openssh-server-common-openrc postmarketos-base postmarketos-base-openrc; do
  require_dependency "$package"
done

for package in j7elte-fde j7elte-gpu-soft xorg-server unl0kr; do
  reject_dependency "$package"
done

for line in \
  'rc-update add networkmanager default' \
  'rc-update add sshd default' \
  ': > /etc/j7elte-cbd.disabled' \
  'rc-update del j7elte-cbd default' \
  'rc-update del j7elte-ril default'; do
  grep -Fq -- "$line" "$post_install" || {
    printf 'ERROR: headless post-install action missing: %s\n' "$line" >&2
    exit 1
  }
done

grep -Fq 'LOCKFILE=/etc/j7elte-cbd.disabled' "$cbd_init" || {
  printf 'ERROR: CP loader lock-file path changed or missing\n' >&2
  exit 1
}
lock_line="$(grep -nF 'if [ -e "${LOCKFILE}" ]; then' "$cbd_init" | cut -d: -f1)"
start_line="$(grep -nF 'start-stop-daemon --start' "$cbd_init" | cut -d: -f1)"
[[ -n "$lock_line" && -n "$start_line" && "$lock_line" -lt "$start_line" ]] || {
  printf 'ERROR: CP loader lock must be checked before starting the modem loader\n' >&2
  exit 1
}

for option in BCM4343 USB_OTG USB_EHCI_HCD USB_OHCI_HCD USB_STORAGE; do
  grep -Fxq "CONFIG_${option}=y" "$kernel_config" || {
    printf 'ERROR: required built-in kernel option missing: CONFIG_%s=y\n' "$option" >&2
    exit 1
  }
done

printf 'PASS: headless dependencies, explicit OpenRC service packages, modem boot lock, and Wi-Fi/USB kernel options are consistent.\n'
