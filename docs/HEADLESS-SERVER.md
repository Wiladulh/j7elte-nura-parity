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

This profile deliberately selects OpenRC and enables the NetworkManager and
OpenSSH services in its device package install hook. This is a port-specific
choice for the legacy downstream kernel. Compatibility of a current
systemd-based postmarketOS root filesystem with this exact 3.10 kernel has
not been demonstrated here; it should not be described as categorically
unsupported without a build and boot test.

Alpine splits OpenRC service files into separate packages. The current Alpine
package metadata provides `networkmanager-openrc` when both OpenRC and
NetworkManager are installed, and `openssh-server-common-openrc` when
OpenRC and the OpenSSH server common package are installed. The actual
resolved package set must still be checked in the selected pmaports/APK
repository during the image build.

## Network setup

The Wi-Fi driver is built into the kernel (`CONFIG_BCM4343=y`, bcmdhd).
The existing `j7elte-wifi` package provisions the per-device MAC state
directory and enables its directory-setup service. It does not contain a
household SSID or password. Its standalone wpa_supplicant configuration is
not consumed by NetworkManager.

NetworkManager is enabled at boot. For an unattended first boot, a
NetworkManager connection keyfile must be installed into the root filesystem
before image export, with restrictive permissions (root-owned, mode 0600).
Do not commit Wi-Fi credentials to this repository or put them in public
workflow logs. If the image is built without a pre-provisioned profile, a
temporary local administration path is required before the phone can be
reached over the home LAN.

OpenSSH is enabled at boot. Set a strong account password or install a
trusted public key before exposing SSH to the LAN. Verify host-key generation
and test login on the private LAN. Do not expose SSH directly to the public
internet.

## USB

The committed kernel configuration contains built-in EHCI/OHCI host
controllers, USB OTG support, USB PHY support, and USB storage
(`CONFIG_USB_EHCI_HCD=y`, `CONFIG_USB_OHCI_HCD=y`,
`CONFIG_USB_OTG=y`, `CONFIG_USB_STORAGE=y`). This is compile-time
configuration only. The repository snapshot does not include the complete
kernel source/device-tree build output needed to prove the Exynos USB role
switch, VBUS supply, and connector wiring. OTG host operation therefore
remains unverified until a real USB storage device is tested on the
SM-J700M. USB gadget networking is a separate peripheral mode and is not
implied by host-mode support.

## Build limitations

This repository is a code/documentation snapshot, not a self-contained
postmarketOS build workspace. The kernel source is fetched by its APKBUILD from the pinned LineageOS
commit during a build; it is not vendored in this repository. The repository
does contain the user-supplied `j700f-firmware-blobs.tar.gz` archive. A
GitHub Actions checksum audit (run
[49194415403](https://github.com/Wiladulh/j7elte-nura-parity/actions/runs/49194415403))
verified that all 11 filenames expected by the existing J700M firmware
manifest are present: six blobs are byte-identical to the J700M manifest and
five differ. The differing files are the three bcmdhd Wi-Fi firmware files
(`bcmdhd_sta.bin`, `bcmdhd_apsta.bin`, `bcmdhd_mfg.bin`) and both Wi-Fi
NVRAM files (`nvram_net.txt`, `nvram_mfg.txt`). The Bluetooth HCD, camera
firmware, and MFC firmware/setfiles match the J700M manifest.

The archive also contains `modem.bin` (92,274,688 bytes) and four Wi-Fi
configuration files: `wpa_supplicant.conf`,
`wpa_supplicant_overlay.conf`, `p2p_supplicant_overlay.conf`, and
`cred.conf`. They are deliberately not installed by this profile.
Cellular firmware is outside the current acceptance scope and the CP loader
is disabled at boot. The Wi-Fi configuration/credential files are not
substitutes for a NetworkManager system connection keyfile; their contents
are not copied into the image. CI inspected only their configuration field
names (never printed values) and found no network blocks or SSID/PSK/password
fields in those four files. `cred.conf` remains unused because its purpose
is unclear and NetworkManager does not consume it.

The five differing Wi-Fi/NVRAM blobs are J700F-specific. The supplied
archive's NVRAM metadata reports boardtype=0x0727, boardrev=0x1101,
boardnum=22, boardflags=0x00404201 and ccode=GB for the network NVRAM
(ccode=ALL for manufacturing NVRAM). These values are useful evidence, but
they do not prove RF calibration, board-parameter, or regulatory-domain
compatibility with an SM-J700M. The J700F archive is now the firmware
package's pinned source because it is the only supplied source containing
the required Wi-Fi blobs. Wi-Fi association, stability, transmit power and
regulatory behavior still require testing on the actual SM-J700M. Do not
describe this as verified hardware compatibility.

The firmware APKBUILD now downloads the committed J700F archive from a
pinned repository commit and installs the 11 expected files into the paths
used by the existing bcmdhd, Bluetooth, camera and MFC drivers. It no longer
requires a separate J700M AP tar or a generated `firmware.tar.gz`. The
package-staging test verifies the archive checksum and byte-for-byte copies
of all 12 installed paths (the Bluetooth HCD is installed under two names).
This test is not an Alpine package build and does not validate runtime
hardware behavior. No external ROM or additional firmware source is used.
The CP loader and RIL are native userspace implementations in this
repository, not proprietary RIL binaries. Cellular firmware loading is
optional for this headless profile because the CP loader is deliberately not
started.

Therefore this profile change is not itself a flashable image. A complete
image build still requires:
1. A Linux build host with a compatible pmbootstrap installation.
2. A compatible pmaports revision and the archived device/kernel packages.
3. A successful firmware package build using the pinned J700F archive.
4. A build and install configuration selecting OpenRC and no graphical UI.
5. A locally provisioned NetworkManager keyfile and a secure SSH login path.
6. A successful rootfs image build, boot image build, artifact hash
   verification, and recovery procedure.

Do not flash an image until the build workflow records the exact source
revisions, package versions, artifact hashes, and recovery procedure.

## Acceptance tests

- Kernel reaches multi-user userspace without a display, touchscreen, SIM,
  or successful modem boot.
- NetworkManager starts and the saved Wi-Fi profile connects to the router.
- SSH starts and accepts LAN connections with key or password authentication.
- USB OTG host enumerates a known-good USB flash drive, exposes a block
  device, and can mount/unmount it safely.
- Reboot preserves Wi-Fi settings and SSH access.
- No graphical display manager, Xorg server, unl0kr prompt, CP loader, or
  RIL daemon is required for normal boot.
