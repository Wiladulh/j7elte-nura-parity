# J7ELTE headless image build

The image workflow is started manually from the repository's `main` branch.
It builds the device package dependency graph, creates split boot/root images
with Nura pmbootstrap, provisions home Wi-Fi, a USB RNDIS recovery network and
an SSH public key, then encrypts the complete export before uploading it.

## Required repository secrets

Add these under **Settings → Secrets and variables → Actions → Repository secrets**:

- `J7ELTE_WIFI_SSID`: home Wi-Fi SSID (1–32 UTF-8 bytes).
- `J7ELTE_WIFI_PASSWORD`: WPA-Personal passphrase (8–63 printable ASCII
  characters) or a 64-digit hexadecimal PSK.
- `J7ELTE_SSH_PUBLIC_KEY`: one-line `ssh-ed25519` or `ssh-rsa` public key.

Do not add Wi-Fi credentials or private SSH keys to the repository, workflow
inputs, issue comments, or chat. The workflow never needs the private key.

The same SSH public key is used for two purposes: it is installed as the
headless user's `authorized_keys`, and it encrypts the image artifact with
age. Keep the matching private key securely on your own device. It is required
both to decrypt the artifact and to authenticate to the phone over SSH. The
workflow rejects other SSH key types because age's SSH recipient support is
limited to Ed25519 and RSA keys.

## USB SSH recovery (available on first boot)

The device package enables the Samsung Android USB composite gadget's built-in
RNDIS function at boot. This is separate from Wi-Fi and does not require Wi-Fi
credentials or internet access.

The NetworkManager profile `J7ELTE USB recovery` uses IPv4 shared mode on
`rndis0`, with the device address `10.77.0.1/24`. NetworkManager supplies DHCP
to the connected PC; the device package includes `dnsmasq` for that purpose.
The USB recovery profile is never the default route, so it does not replace
the phone's Wi-Fi route.

1. Flash and boot the image with a data-capable USB cable connected to the PC.
2. Wait for the PC to detect a USB Ethernet/RNDIS adapter.
3. Connect with the private key matching `J7ELTE_SSH_PUBLIC_KEY`:

   ```sh
   ssh -i ~/.ssh/id_ed25519 user@10.77.0.1
   ```

   On Windows PowerShell:

   ```powershell
   ssh -i "$env:USERPROFILE\.ssh\id_ed25519" user@10.77.0.1
   ```

4. If home Wi-Fi fails, edit the NetworkManager Wi-Fi profile from this USB
   SSH session, then reconnect Wi-Fi. USB SSH remains available independently.

The kernel source used by this device package already contains the RNDIS
function inside its Android composite gadget. `CONFIG_USB_ETH` is not needed
for this path; the boot service selects the existing `rndis` function through
`/sys/class/android_usb/android0/functions` and enables the gadget. The
OpenRC service is ordered before NetworkManager and sshd.

## Run and retrieve

1. Open **Actions → J7ELTE headless image build**.
2. Select **Run workflow** on branch `main`.
3. After a successful run, download the `.tar.gz.age` artifact.
4. Decrypt it locally with age and the matching SSH private key. For example:

   ```sh
   age --decrypt --identity ~/.ssh/id_ed25519 j7elte-headless-export.tar.gz.age > j7elte-headless-export.tar.gz
   tar -tzf j7elte-headless-export.tar.gz
   ```

The uploaded image artifact is encrypted. It contains the exported boot/root
images plus a separate encrypted package archive named
`j7elte-packages-aarch64.tar.gz.age`. That archive contains exactly these
13 locally built APKs: device, kernel, firmware, and the ten J7ELTE component
packages. It also includes `SHA256SUMS` and `PACKAGE-NAMES.txt`.

Decrypt the package archive with the same private SSH key:

```sh
age --decrypt --identity ~/.ssh/id_ed25519 j7elte-packages-aarch64.tar.gz.age > j7elte-packages-aarch64.tar.gz
tar -tzf j7elte-packages-aarch64.tar.gz
```

The plaintext rootfs image, package archive, and NetworkManager keyfiles are
created only on the ephemeral Actions runner; they are not uploaded. The
home Wi-Fi keyfile necessarily contains the Wi-Fi PSK in plaintext inside the
decrypted rootfs; protect the decrypted image accordingly. The separate
package archive is encrypted because the firmware APK contains proprietary
blobs.

The rootfs validation explicitly checks that `j7elte-cbd`, `j7elte-ril`,
`firmware-samsung-j7elte`, the USB recovery service and its NetworkManager
profile are installed. During export provisioning, the workflow explicitly
creates and validates the root-owned `/etc/j7elte-cbd.disabled` safety marker
instead of relying on a device package post-install hook being executed by the
split-image installation path. Both modem services remain absent from the
OpenRC default runlevel, so the modem does not start automatically.

The firmware APK includes the standalone J700F
`modem.bin` fallback under
`/lib/firmware/postmarketos/samsung-j7elte/modem.bin`; packaging checks its
Samsung TOC header and the image validation checks the installed copy. The CP
loader's RADIO-partition preference and fallback behavior still require
hardware validation. Modem services remain disabled at boot.

## Scope and limitations

- This first image is for the SM-J700M / `samsung-j7elte`, ARM64, UI `none`,
  OpenRC, with NetworkManager and SSH enabled.
- The first Wi-Fi profile supports WPA-Personal. Enterprise Wi-Fi, open
  networks, and WPA3-only networks are not configured by this workflow.
- USB recovery requires a USB data cable and a host OS with an RNDIS driver.
  It does not work through a charge-only cable or a USB port that exposes
  power only.
- SSH access over USB is configured for the first boot, but physical-device
  validation is still required to confirm USB enumeration, DHCP, and SSH
  authentication on the actual SM-J700M.
- The workflow disables automatic startup of `j7elte-cbd` and `j7elte-ril`.
  It does not remove their packages.
- A successful image build does not prove that the phone boots or that Wi-Fi,
  USB networking, SSH, Bluetooth, camera, audio, GPS, or cellular data work
  on hardware.
- The J700M bootloader/recovery flashing path still needs a separate, verified
  device-specific installation procedure. Do not flash an image based only
  on the fact that CI generated it.
