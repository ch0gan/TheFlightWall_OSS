/*
Purpose: Apply a signed firmware image uploaded through the web UI, and manage
the bootloader's rollback check for any newly installed image.

THE SIGNATURE IS THE TRUST DECISION, not the transport. ECDSA P-256 over the
image's SHA-256 decides whether uploaded bytes may boot; without the private
key, nobody can make them run.

NOTHING IS MADE BOOTABLE BEFORE IT IS VERIFIED. The image streams into the
INACTIVE OTA slot -- which is exactly what that slot is for, and costs nothing
if the download is rubbish -- but the boot partition is only switched after the
signature checks out. A failed download, a corrupted body or a forged image
leaves the running firmware untouched and still bootable.

AND THE BOOTLOADER GETS THE LAST WORD. CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is
on, so a newly-flashed image boots PENDING VERIFY and is reverted unless it
declares itself healthy. See markRunningImageValid() for what "healthy" means
here -- deliberately more than "reached setup()".
*/
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

namespace FirmwareUpdater
{
    /** What this build is, from git via tools/inject_version.py. */
    const char *runningVersion();

    /** UTC Unix timestamp when the running OTA image passed validation, or 0. */
    uint64_t installedAt();

    /**
     * Tell the bootloader the running image works, cancelling the rollback it
     * would otherwise perform on the next reboot.
     *
     * Called once the device has proved it can do its job -- WiFi associated
     * AND a flight fetch succeeded -- not merely that it booted. That
     * distinction is the entire value of rollback: an image that starts,
     * initialises the panel and then cannot reach the network is precisely the
     * failure a cable-free update most needs protecting against, and it would
     * pass a "reached setup()" test happily.
     *
     * A no-op when the running image is not pending verification, which is the
     * normal case for a cable-flashed build.
     */
    void markRunningImageValid();

    /** True while the running image still owes the bootloader a verdict. */
    bool awaitingValidation();

    /**
     * The build target this image was compiled for: "matrixportal_s3",
     * "esp32s3" or "esp32dev".
     *
     * WHY THE OTA PATH NEEDS THIS. The device verifies the SIGNATURE -- which
     * proves the image is authentic, not that it is meant for this board. A correctly signed
     * MatrixPortal image installed on a DevKit is a boot loop: different pin
     * map, qio_qspi against the N16R8's octal PSRAM (platformio.ini: "qio_opi
     * on this board leaves the PSRAM uninitialised and it boot-loops"), and a
     * different partition layout. Recovery needs a cable, which is precisely
     * what OTA exists to avoid.
     *
     * Derived from the same macros HardwareConfiguration.h dispatches on, in
     * the same order -- the MatrixPortal test MUST come first, because that
     * board is also an ESP32-S3 and CONFIG_IDF_TARGET_ESP32S3 cannot tell them
     * apart.
     */
    const char *buildTarget();

    struct ApplyResult
    {
        bool ok = false;
        String error;
    };

    bool beginLocalUpload(const uint8_t *signature, size_t signatureSize,
                          const String &target, size_t imageSize, String &error);
    size_t writeLocalUpload(const uint8_t *data, size_t size);
    ApplyResult finishLocalUpload();
    void abortLocalUpload();

    /**
     * The ArduinoOTA password. A non-empty compiledIn (from Secrets.h) is
     * saved to NVS and returned; an empty one returns the saved value.
     *
     * WHY NVS. A GitHub release is built without Secrets.h, so its
     * FW_OTA_PASSWORD is empty. Without the saved copy, installing a release
     * would switch off `pio run -t upload` over WiFi -- the recovery path if
     * the signing key is ever lost.
     */
    String otaPassword(const char *compiledIn);

    // ---- Updates from GitHub releases ---------------------------------------
    //
    // The release workflow (.github/workflows/release.yml) publishes
    // manifest.json beside one signed image per board. The device reads the
    // manifest from the latest release, and installs only an image whose
    // ECDSA signature verifies against the key compiled into it. The TLS
    // connection is not verified; the signature is the trust decision.
    //
    // The check and the download run in a task on core 0. Nothing here
    // touches the display: loop() polls releaseProgress() and draws.

    /**
     * Call every loop() pass. networkUp: WiFi is connected. fetchIdle: no
     * flight fetch is running. Queued checks and installs start only when
     * both are true, so two TLS sessions never compete for memory.
     * autoUpdate and localHour (-1 when the clock isn't set) drive the
     * nightly install.
     */
    void releaseLoop(bool networkUp, bool fetchIdle, bool autoUpdate, int localHour);

    /** Queue a manifest check. */
    void checkForRelease();

    /** Queue an install of the newer release. False, with error, if there is none or another update runs. */
    bool installRelease(String &error);

    /** True while a check or install task runs, or one is queued: don't start a flight fetch. */
    bool releaseBusy();

    /** Install progress 0-100, or -1 when no install is running. */
    int releaseProgress();

    /** The version being installed, for the update screen. */
    String releaseInstallingVersion();

    /**
     * Read once by loop(): 1 = the install succeeded and the device should
     * restart, -1 = it failed (see the status error), 0 = nothing new.
     */
    int consumeReleaseOutcome();

    /** Fills /api/status's "update" object. */
    void releaseStatusJson(JsonObject out, bool autoUpdate);

    /**
     * -1, 0 or 1 as a is older, the same as, or newer than b. Compares
     * MAJOR.MINOR.PATCH and ignores a leading "v" and anything after "+"
     * or "-", so "1.0.0+6a2e838-dirty" equals "1.0.0".
     */
    int compareVersions(const char *a, const char *b);
}
