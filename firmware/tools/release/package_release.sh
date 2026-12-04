#!/usr/bin/env bash
# Packages a release: copies, signs and verifies each board's firmware image,
# builds the USB image, and writes manifest.json.
#
# Usage: tools/release/package_release.sh TAG KEY_FILE OUT_DIR [BUILD_ROOT]
# Run from firmware/. BUILD_ROOT defaults to .pio/build; ENVS (space
# separated) defaults to "esp32s3 matrixportal_s3".
set -euo pipefail

if [ "$#" -lt 3 ] || [ "$#" -gt 4 ]; then
    echo "Usage: $0 TAG KEY_FILE OUT_DIR [BUILD_ROOT]" >&2
    exit 2
fi

TAG="$1"
KEY_FILE="$2"
OUT_DIR="$3"
BUILD_ROOT="${4:-.pio/build}"
ENVS="${ENVS:-esp32s3 matrixportal_s3}"
REPO="${GITHUB_REPOSITORY:-ch0gan/TheFlightWall_OSS}"
VERSION="${TAG#v}"
BOOT_APP0="$HOME/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"
ESPTOOL="${ESPTOOL:-python $HOME/.platformio/packages/tool-esptoolpy/esptool.py}"

flash_size() {
    case "$1" in
        esp32s3) echo 16MB ;;
        matrixportal_s3) echo 8MB ;;
        *) echo "No flash size known for env $1" >&2; return 1 ;;
    esac
}

mkdir -p "$OUT_DIR"
PUBKEY="$(mktemp)"
trap 'rm -f "$PUBKEY"' EXIT
openssl ec -in "$KEY_FILE" -pubout -out "$PUBKEY" 2>/dev/null

for env in $ENVS; do
    in="$BUILD_ROOT/$env"
    for f in firmware.bin bootloader.bin partitions.bin fw_version.txt; do
        [ -f "$in/$f" ] || { echo "Missing $in/$f" >&2; exit 1; }
    done

    built="$(tr -d '\r\n' < "$in/fw_version.txt")"
    if [ "$built" != "$VERSION" ]; then
        echo "$env: fw_version.txt is '$built' but the tag needs '$VERSION'" >&2
        exit 1
    fi

    bin="$OUT_DIR/flightwall-$env.bin"
    sig="$OUT_DIR/flightwall-$env.sig"
    cp "$in/firmware.bin" "$bin"

    openssl dgst -sha256 -sign "$KEY_FILE" -out "$sig" "$bin"
    if ! openssl dgst -sha256 -verify "$PUBKEY" -signature "$sig" "$bin" >/dev/null; then
        echo "$env: signature does not verify" >&2
        exit 1
    fi

    printf '%s' "$env" > "$OUT_DIR/flightwall-$env-target.txt"

    # shellcheck disable=SC2086
    $ESPTOOL --chip esp32s3 merge_bin -o "$OUT_DIR/flightwall-$env-full.bin" \
        --flash_mode keep --flash_size "$(flash_size "$env")" \
        0x0 "$in/bootloader.bin" 0x8000 "$in/partitions.bin" \
        0xe000 "$BOOT_APP0" 0x10000 "$in/firmware.bin"
done

# shellcheck disable=SC2086
python3 - "$VERSION" "$REPO" "$OUT_DIR" $ENVS <<'PY'
import base64, hashlib, json, os, sys

version, repo, out = sys.argv[1:4]
envs = sys.argv[4:]
targets = {}
for env in envs:
    with open(os.path.join(out, f"flightwall-{env}.bin"), "rb") as f:
        data = f.read()
    with open(os.path.join(out, f"flightwall-{env}.sig"), "rb") as f:
        sig = base64.b64encode(f.read()).decode("ascii")
    targets[env] = {
        "url": f"https://github.com/{repo}/releases/download/v{version}/flightwall-{env}.bin",
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "sig": sig,
    }
manifest = {"version": version, "notes": f"FlightWall v{version}", "targets": targets}
with open(os.path.join(out, "manifest.json"), "w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")
PY

cat "$OUT_DIR/manifest.json"
