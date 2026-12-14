# J7ELTE headless image build

The image workflow is started manually from the repository's `main` branch.
It builds the device package dependency graph, creates split boot/root images
with Nura pmbootstrap, provisions a WPA-Personal NetworkManager profile and an
SSH public key, then encrypts the complete export before uploading it.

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

## Run and retrieve

1. Open **Actions → J7ELTE headless image build**.
2. Select **Run workflow** on branch `main`.
3. After a successful run, download the `.tar.gz.age` artifact.
4. Decrypt it locally with age and the matching SSH private key. For example:

   ```sh
   age --decrypt --identity ~/.ssh/id_ed25519 j7elte-headless-export.tar.gz.age > j7elte-headless-export.tar.gz
   tar -tzf j7elte-headless-export.tar.gz
   ```

The uploaded image artifact is encrypted. The plaintext rootfs image and
NetworkManager keyfile are created only on the ephemeral Actions runner and
are not uploaded. The keyfile necessarily contains the Wi-Fi PSK in plaintext
inside the decrypted rootfs; protect the decrypted image accordingly.

## Scope and limitations

- This first image is for the SM-J700M / `samsung-j7elte`, ARM64, UI `none`,
  OpenRC, with NetworkManager and SSH enabled.
- The first network profile supports WPA-Personal. Enterprise Wi-Fi, open
  networks, and WPA3-only networks are not configured by this workflow.
- The workflow disables automatic startup of `j7elte-cbd` and `j7elte-ril`
  as defined by the device package. It does not remove their packages.
- A successful image build does not prove that the phone boots or that Wi-Fi,
  SSH, Bluetooth, camera, audio, GPS, or cellular data work on hardware.
- The J700M bootloader/recovery flashing path still needs a separate, verified
  device-specific installation procedure. Do not flash an image based only on
  the fact that CI generated it.
