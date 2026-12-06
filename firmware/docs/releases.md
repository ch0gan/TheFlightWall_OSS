# Firmware releases and updates

FlightWall can install firmware updates from this repository's GitHub releases. The wall installs only firmware signed with the project's signing key.

## How a wall updates

1. About 2 minutes after it starts, and then every 6 hours, the wall downloads `manifest.json` from the latest release: `https://github.com/ch0gan/TheFlightWall_OSS/releases/latest/download/manifest.json`.
2. If the manifest lists a newer version for the wall's board, the **Firmware Update** card on the **Device** tab shows **Update available**.
3. To install, select **Install** on the card. If **Install updates automatically, between 3 and 5 AM** is on, the wall installs a newer release by itself during those hours.
4. The wall pauses flight checks, downloads the image, and checks its SHA-256 checksum and its signature. If either check fails, the wall discards the image and keeps running the current firmware.
5. The wall restarts into the new firmware. The new firmware counts as good only after WiFi connects and a flight check succeeds. If it restarts before that, the bootloader goes back to the previous firmware.

While the panel is dark, an update doesn't turn it on, so a nightly install doesn't light the room. The web page shows the progress.

If a check fails, the wall tries again in 10 minutes instead of waiting 6 hours. The wall saves the result of its last install. If an install fails, or the new firmware rolls back, the **Firmware Update** card says so, for example: "Nightly install of 1.0.3 on Dec 6, 3:00 AM rolled back: it never connected to WiFi." After a rollback, the wall doesn't install that version again until the next night. You can still install it by hand with **Install**.

The manifest address is built into the firmware (`FW_UPDATE_MANIFEST_URL` in `core/FirmwareUpdater.cpp`), not a setting. On December 5, 2026, the owner chose to keep it that way rather than add a settings field like ScoreBoard's: a field could be mistyped, which quietly stops updates, and the web page has no password. To move the releases, publish one last release from the old address with the new address built in.

| Board | Release build | Updates over WiFi |
|---|---|---|
| ESP32-S3 DevKit N16R8 (`esp32s3`) | Yes | Yes |
| Adafruit MatrixPortal S3 (`matrixportal_s3`) | Yes | Yes |
| ESP32 DevKit (`esp32dev`) | No | No. Its partition layout has one app slot, so it can't hold a second image. |

## Version numbers

The release number is in [`VERSION`](../VERSION), as `MAJOR.MINOR.PATCH`. A release build is stamped with exactly that number. A local build adds its Git commit, for example `1.0.0+6a2e838-dirty`. When it compares versions, the wall ignores everything after the `+`, so a local build of 1.0.0 isn't offered the 1.0.0 release.

## Publish a release

Before your first release, finish the [one-time setup](#one-time-setup).

1. In [`VERSION`](../VERSION), raise the number, for example from `1.0.0` to `1.0.1`.
2. Commit the change and push it.
3. Create a tag that matches, with a `v` in front, and push the tag:

   ```powershell
   git tag v1.0.1
   git push origin v1.0.1
   ```

The **Release** workflow ([`.github/workflows/release.yml`](../../.github/workflows/release.yml)) then does the rest. It does the following:

- Checks that the tag matches `VERSION`, and that the `FW_SIGNING_KEY` secret matches the public key in [`config/FirmwareSigningKey.h`](../config/FirmwareSigningKey.h).
- Builds the firmware for both boards.
- Runs [`tools/release/package_release.sh`](../tools/release/package_release.sh), which signs each image and writes `manifest.json`.
- Publishes a GitHub release with these files:

| File | Purpose |
|---|---|
| `manifest.json` | What walls read: the version, and each board's download URL, size, SHA-256, and signature |
| `flightwall-BOARD.bin` | The update image |
| `flightwall-BOARD.sig` | Its signature, for **Install from a file** |
| `flightwall-BOARD-target.txt` | Its board name, for **Install from a file** |
| `flightwall-BOARD-full.bin` | A complete image (bootloader, partitions, and app) for flashing a new board over USB at address `0x0` |

To follow the build, open the repository's **Actions** tab on GitHub.

## Signing key

The wall trusts only the public key compiled into it, in [`config/FirmwareSigningKey.h`](../config/FirmwareSigningKey.h). The private key, which signs releases, is never committed. Keep it in these places:

| Copy | Purpose | If it's lost |
|---|---|---|
| GitHub repository secret `FW_SIGNING_KEY` | The release workflow signs with it. GitHub doesn't show it again after you save it. | Add it again from your backup. |
| Your password manager | The backup | If the GitHub secret is also lost, see [Replace the key](#replace-the-key). |
| `%USERPROFILE%\.flightwall\fw-signing-key.pem` | Signs a local build with `tools/sign_firmware.sh` | Nothing. Copy it back from your backup when you need it. |

### Replace the key

- **While you still have the old private key:** Put the new public key in `config/FirmwareSigningKey.h`, and publish one release signed with the old key. Walls install it, and accept only the new key from then on. Then replace the `FW_SIGNING_KEY` secret with the new private key.
- **If the old private key is lost:** Walls reject GitHub updates and signed file uploads. To install a build with the new public key on a wall on your network, use `pio run -e esp32s3 -t upload`. That command uses the OTA password, not the signing key. A wall you can't reach over your network needs a USB cable.

## One-time setup

The key pair was created on December 3, 2026. The private key is at `%USERPROFILE%\.flightwall\fw-signing-key.pem`.

1. Save a copy of the private key in your password manager, as a secure note. Open the file in a text editor and copy all of it, including the `BEGIN` and `END` lines.
2. Add the key to GitHub as a repository secret named `FW_SIGNING_KEY`:

   ```powershell
   gh secret set FW_SIGNING_KEY --repo ch0gan/TheFlightWall_OSS --body (Get-Content -Raw "$env:USERPROFILE\.flightwall\fw-signing-key.pem")
   ```

   You can also add it in the browser, under **Settings > Secrets and variables > Actions > New repository secret**.
3. Flash each wall once with `pio run -e esp32s3 -t upload`, so it has the new public key. Walls running older firmware trust the upstream project's key, so they can't install your releases.

## OTA password

The wall saves the OTA password from `config/Secrets.h` in its settings storage the first time it runs a build that has one. A release build is made without `Secrets.h`, so it uses the saved password. That way `pio run -e esp32s3 -t upload` keeps working after a wall installs a release.
