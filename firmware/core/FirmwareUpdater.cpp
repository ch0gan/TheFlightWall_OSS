#include "core/FirmwareUpdater.h"
#include "config/FirmwareSigningKey.h"

#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <time.h>

#ifndef FW_VERSION
#define FW_VERSION "unknown"
#endif

namespace
{
    mbedtls_sha256_context localUploadHash;
    uint8_t localUploadSignature[128];
    size_t localUploadSignatureSize = 0;
    bool localUploadActive = false;

    /**
     * ECDSA P-256 verification of `sig` over a 32-byte SHA-256 `hash`, using
     * the public key compiled into this image.
     *
     * mbedtls_pk_verify with MBEDTLS_MD_SHA256 and a DER signature is precisely
     * what `openssl dgst -sha256 -sign` produces on the other side -- the two
     * halves were checked against each other before either was wired up.
     */
    bool verifySignature(const uint8_t hash[32], const uint8_t *sig, size_t sigLen, String &err)
    {
        mbedtls_pk_context pk;
        mbedtls_pk_init(&pk);

        // +1 for the NUL: mbedtls_pk_parse_public_key wants the terminator
        // COUNTED for a PEM key, and silently fails to parse without it.
        const size_t pemLen = strlen(kFirmwareSigningPublicKeyPem) + 1;
        int rc = mbedtls_pk_parse_public_key(
            &pk, (const unsigned char *)kFirmwareSigningPublicKeyPem, pemLen);
        if (rc != 0)
        {
            err = String("public key unusable (") + rc + ")";
            mbedtls_pk_free(&pk);
            return false;
        }

        rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, 32, sig, sigLen);
        mbedtls_pk_free(&pk);
        if (rc != 0)
        {
            // The one error a user must be able to read plainly: these bytes
            // were not signed by the key this device trusts.
            err = "signature does not verify";
            return false;
        }
        return true;
    }

    void recordInstallDate(bool newlyValidated)
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", false))
            return;

        if (newlyValidated && !prefs.getBool("date_pending", false))
            prefs.putBool("date_pending", true);

        if (prefs.getBool("date_pending", false))
        {
            const time_t now = time(nullptr);
            if (now >= 1700000000)
            {
                prefs.putULong64("installed_at", static_cast<uint64_t>(now));
                prefs.remove("date_pending");
            }
        }
        prefs.end();
    }
}

namespace FirmwareUpdater
{
    const char *runningVersion()
    {
        return FW_VERSION;
    }

    uint64_t installedAt()
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", true))
            return 0;
        const uint64_t timestamp = prefs.getULong64("installed_at", 0);
        prefs.end();
        return timestamp;
    }

    bool awaitingValidation()
    {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) != ESP_OK)
            return false;
        return state == ESP_OTA_IMG_PENDING_VERIFY;
    }

    void markRunningImageValid()
    {
        if (!awaitingValidation())
        {
            recordInstallDate(false);
            return;
        }
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
        {
            Serial.println("[ota] running image marked valid; rollback cancelled");
            recordInstallDate(true);
        }
        else
            Serial.println("[ota] could not mark the image valid -- it will roll back");
    }

    const char *buildTarget()
    {
        // Same dispatch order as HardwareConfiguration.h. The MatrixPortal is
        // ALSO an ESP32-S3, so its explicit board flag must be tested before
        // CONFIG_IDF_TARGET_ESP32S3 or every MatrixPortal would call itself a
        // DevKit -- which is exactly the confusion this function prevents.
#if defined(FLIGHTWALL_BOARD_MATRIXPORTAL_S3)
        return "matrixportal_s3";
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
        return "esp32s3";
#else
        return "esp32dev";
#endif
    }

    bool beginLocalUpload(const uint8_t *signature, size_t signatureSize,
                          const String &target, size_t imageSize, String &error)
    {
        if (target != buildTarget())
        {
            error = String("image target '") + target + "' does not match this board ('" + buildTarget() + "')";
            return false;
        }
        if (!signature || signatureSize == 0 || signatureSize > sizeof(localUploadSignature))
        {
            error = "invalid firmware signature";
            return false;
        }
        if (!Update.begin(imageSize ? imageSize : UPDATE_SIZE_UNKNOWN, U_FLASH))
        {
            error = String("cannot start update: ") + Update.errorString();
            return false;
        }

        memcpy(localUploadSignature, signature, signatureSize);
        localUploadSignatureSize = signatureSize;
        mbedtls_sha256_init(&localUploadHash);
        mbedtls_sha256_starts(&localUploadHash, 0);
        localUploadActive = true;
        return true;
    }

    size_t writeLocalUpload(const uint8_t *data, size_t size)
    {
        if (!localUploadActive)
            return 0;
        const size_t written = Update.write(const_cast<uint8_t *>(data), size);
        if (written == size)
            mbedtls_sha256_update(&localUploadHash, data, size);
        return written;
    }

    ApplyResult finishLocalUpload()
    {
        ApplyResult result;
        if (!localUploadActive)
        {
            result.error = "no firmware upload in progress";
            return result;
        }

        uint8_t hash[32];
        mbedtls_sha256_finish(&localUploadHash, hash);
        mbedtls_sha256_free(&localUploadHash);
        localUploadActive = false;

        String error;
        if (!verifySignature(hash, localUploadSignature, localUploadSignatureSize, error))
        {
            Update.abort();
            result.error = error;
            return result;
        }
        if (!Update.end(true))
        {
            result.error = String("could not finalise: ") + Update.errorString();
            return result;
        }

        Serial.println("[ota] local firmware signature verified");
        result.ok = true;
        return result;
    }

    void abortLocalUpload()
    {
        if (!localUploadActive)
            return;
        mbedtls_sha256_free(&localUploadHash);
        localUploadActive = false;
        Update.abort();
    }
}
