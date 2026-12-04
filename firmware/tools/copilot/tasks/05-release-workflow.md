# Task 05: GitHub release workflow and packaging script

## Goal

When the owner pushes a tag such as `v1.0.1`, GitHub Actions builds the
firmware for two boards, signs each image, and publishes a GitHub release
with a `manifest.json` that the device reads. The device code is already
written (`core/FirmwareUpdater.cpp`, `fetchManifest()` and
`downloadAndInstall()`); match it exactly.

## Files to create

1. `tools/release/package_release.sh` (under `firmware/`), Bash, LF line
   endings (it runs on Linux). It does the packaging so it can be tested
   locally.
2. `../.github/workflows/release.yml` (repo root, so the path from
   `firmware/` is `../.github/workflows/release.yml`), LF line endings.

## Do not touch

Every other file. Never read `config/Secrets.h` or anything under
`%USERPROFILE%\.flightwall\`.

## package_release.sh

Usage: `tools/release/package_release.sh TAG KEY_FILE OUT_DIR`, run from
`firmware/`. Bash with `set -euo pipefail`.

For each env in `esp32s3 matrixportal_s3`:

- Inputs are in `.pio/build/<env>/`: `firmware.bin`, `bootloader.bin`,
  `partitions.bin`, `fw_version.txt`.
- Fail if `fw_version.txt` is not exactly the tag without its leading `v`.
- Copy `firmware.bin` to `OUT_DIR/flightwall-<env>.bin`.
- Sign: `openssl dgst -sha256 -sign KEY_FILE -out OUT_DIR/flightwall-<env>.sig OUT_DIR/flightwall-<env>.bin`
  (DER signature, ECDSA P-256).
- Verify the signature with the public key derived from KEY_FILE
  (`openssl ec -in KEY_FILE -pubout`) and fail if it doesn't verify.
- Write `OUT_DIR/flightwall-<env>-target.txt` containing the env name, with
  no newline (the web page's manual upload needs it).
- Build a full USB image `OUT_DIR/flightwall-<env>-full.bin` with esptool
  `merge_bin`: `--chip esp32s3 merge_bin -o OUT --flash_mode keep --flash_size SIZE 0x0 bootloader.bin 0x8000 partitions.bin 0xe000 BOOT_APP0 0x10000 firmware.bin`.
  SIZE is `16MB` for esp32s3 and `8MB` for matrixportal_s3. BOOT_APP0 is
  `$HOME/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin`.
  Run esptool as `${ESPTOOL:-python $HOME/.platformio/packages/tool-esptoolpy/esptool.py}`.

Then write `OUT_DIR/manifest.json` (use Python for the JSON):

```json
{
  "version": "1.0.1",
  "notes": "FlightWall v1.0.1",
  "targets": {
    "esp32s3": {
      "url": "https://github.com/REPO/releases/download/v1.0.1/flightwall-esp32s3.bin",
      "size": 1310781,
      "sha256": "64 lowercase hex characters",
      "sig": "base64 of the DER .sig file, one line"
    },
    "matrixportal_s3": { "...": "same fields" }
  }
}
```

REPO comes from `${GITHUB_REPOSITORY:-ch0gan/TheFlightWall_OSS}`. `size` is a
number. Print the manifest at the end.

## release.yml

- `on: push: tags: ["v*"]`, `permissions: contents: write`, `ubuntu-latest`,
  `defaults.run.working-directory: firmware`.
- Steps, in order:
  1. `actions/checkout@v4`.
  2. Fail with a clear message if secret `FW_SIGNING_KEY` is empty.
  3. Fail if the tag without `v` doesn't equal `firmware/VERSION` (strip
     whitespace and CR).
  4. `actions/setup-python@v5` (3.11), `actions/cache@v4` on
     `~/.platformio` keyed on `hashFiles('firmware/platformio.ini')`,
     `pip install platformio`.
  5. Build with `FW_RELEASE_BUILD=1` in the environment:
     `pio run -e esp32s3 -e matrixportal_s3`.
  6. Write the secret to `$RUNNER_TEMP/fw-signing-key.pem` with `umask 077`.
     Check that its public key matches the one compiled into the firmware:
     extract the two base64 lines from `config/FirmwareSigningKey.h` and
     compare them with the base64 body of `openssl ec -pubout`. Fail with
     "FW_SIGNING_KEY does not match config/FirmwareSigningKey.h" if they
     differ.
  7. Run `tools/release/package_release.sh "$GITHUB_REF_NAME" "$RUNNER_TEMP/fw-signing-key.pem" dist`.
  8. Delete the key file in a step with `if: always()`.
  9. `softprops/action-gh-release@v2` with `generate_release_notes: true`
     and `files: firmware/dist/*`.
- A comment at the top explains: how to release (bump `firmware/VERSION`,
  commit, tag `vX.Y.Z`, push the tag), the `FW_SIGNING_KEY` secret, and
  that devices read `releases/latest/download/manifest.json`.

## Done when

1. Build outputs for `esp32s3` exist in `.pio/build/esp32s3/` (Claude built
   them; `fw_version.txt` there reads `1.0.0+...`). Test the script against
   them with a throwaway key in a temp folder:
   - Generate it with `openssl ecparam -genkey -name prime256v1 -noout -out <tmp>/test.pem`.
   - Copy `.pio/build/esp32s3` to a temp folder, set its `fw_version.txt`
     to `1.0.0`, and run the script with `TAG=v1.0.0` against that copy. Add
     an optional fourth argument, `BUILD_ROOT` (default `.pio/build`), and an
     optional `ENVS` environment variable (default
     `esp32s3 matrixportal_s3`) so this test can run on one env.
   - The script finishes, the signature verifies, and `manifest.json` is
     valid JSON with the fields above.
2. Delete the temp folder and the throwaway key afterward.
3. `release.yml` parses as YAML (check with Python if `yaml` is available;
   otherwise review it carefully).
