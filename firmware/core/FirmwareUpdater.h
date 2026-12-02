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
}
