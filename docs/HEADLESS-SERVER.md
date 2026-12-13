# SM-J700M headless server image

## Target

Build the existing Nura-based postmarketOS port for Samsung SM-J700M
(j7elte, Exynos 7580) without a graphical UI or framebuffer unlock screen.
The image is intended to run as a small always-on home server.

## Included device functions

The device package retains the existing Nura kernel, firmware package,
Bluetooth, audio, camera, GPS, power, sensors, Wi-Fi, CP loader and RIL
packages. The CP loader and RIL remain installed for later manual use, but
are not started automatically. A failed or absent cellular modem must not
block the headless boot.

The software-GL/Xorg package is excluded because it exists only to provide
a graphical framebuffer display path. The j7elte FDE package is also
excluded: its unl0kr passphrase prompt and framebuffer hook require a
working display. Do not enable FDE on this headless profile unless a
non-display unlock path is implemented and tested.

The profile adds OpenSSH and NetworkManager and enables their OpenRC services
on first package installation. OpenRC is required; the Nura 3.10 kernel is
not a supported target for current postmarketOS systemd deployments.

## Network setup

The Wi-Fi driver is built into the kernel (BCM4343/bcmdhd). The existing
j7elte-wifi package provisions the per-device MAC state directory. It does
not contain a household SSID or password.

NetworkManager is enabled at boot. Before the first unattended boot, create
a NetworkManager connection profile in the root filesystem with the intended
SSID and password, or provide a temporary local administration path. Do not
commit Wi-Fi credentials to this repository.

OpenSSH is enabled at boot. Set a strong account password during image
installation and verify host-key generation before exposing SSH to the LAN.
Do not expose SSH directly to the public internet.

## USB

The existing kernel configuration and device tree include the Samsung
EHCI/OHCI host controllers, USB2 PHY and Exynos USB switch. The USB storage
stack is also configured. This is source-level support only; OTG VBUS,
connector role switching, and a real USB storage device still require
testing on the SM-J700M. USB gadget networking is a separate peripheral
mode and is not implied by host-mode support.

## Build limitations

This repository is a code/documentation snapshot, not a self-contained
postmarketOS build workspace. It explicitly omits the complete kernel
source tree, build toolchain, stock ROM, extracted Samsung firmware blobs,
and proprietary modem/RIL binaries. The archived package recipes also need
to be imported into a compatible pmaports checkout before pmbootstrap can
resolve them.

Therefore this profile change is not itself a flashable image. A complete
image build still requires:
1. A Linux build host with a current pmbootstrap installation.
2. A compatible pmaports revision and the archived device/kernel packages.
3. The exact SM-J700M stock firmware supplied locally so the firmware
   extraction package can populate Wi-Fi and other required blobs.
4. A build and install configuration selecting OpenRC and no graphical UI.
5. A successful package build, rootfs image build, boot image build, and
   validation of the generated artifacts.

Do not flash an image until the build workflow records the exact source
revisions, package versions, artifact hashes, and recovery procedure.

## Acceptance tests

- Kernel reaches multi-user userspace without a display, touchscreen, SIM,
  or successful modem boot.
- NetworkManager starts and the saved Wi-Fi profile connects to the router.
- SSH starts and accepts LAN connections with password/key authentication.
- USB OTG host enumerates a known-good USB flash drive, exposes a block
  device, and can mount/unmount it safely.
- Reboot preserves Wi-Fi settings and SSH access.
- No graphical display manager, Xorg server, unl0kr prompt, CP loader, or
  RIL daemon is required for normal boot.
