#include "core/FirmwareUpdater.h"
#include "config/FirmwareSigningKey.h"

#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <time.h>

#ifndef FW_VERSION
#define FW_VERSION "unknown"
#endif

// Where the device looks for releases. GitHub redirects
// releases/latest/download/<file> to that file in the newest release that is
// not a draft or prerelease. Override with -D FW_UPDATE_MANIFEST_URL=... for a
// fork published elsewhere.
#ifndef FW_UPDATE_MANIFEST_URL
#define FW_UPDATE_MANIFEST_URL "https://github.com/ch0gan/TheFlightWall_OSS/releases/latest/download/manifest.json"
#endif

// KEEP A NEW IMAGE PENDING UNTIL IT HAS PROVED ITSELF.
//
// The Arduino core declares this weak and returning false, and in that case
// initArduino() marks every newly installed image valid as soon as it starts,
// before setup() runs (cores/esp32/esp32-hal-misc.c). That silently disabled
// rollback: markRunningImageValid() found nothing pending, so a new image that
// booted but couldn't reach WiFi or fetch flights was kept, and the install date
// was never recorded ("Installed unavailable" on the Status card).
//
// Returning true leaves the image PENDING_VERIFY. markRunningImageValid(), called
// after the first successful flight fetch, approves it. If the device restarts
// before then, the bootloader goes back to the previous image.
extern "C" bool verifyRollbackLater()
{
    return true;
}

namespace
{
    mbedtls_sha256_context localUploadHash;
    uint8_t localUploadSignature[128];
    size_t localUploadSignatureSize = 0;
    bool localUploadActive = false;

    // ---- GitHub release state ----
    // Strings are shared between the task and loop()/the web server, so they
    // are only touched under g_relLock. The flags are single-writer.
    SemaphoreHandle_t g_relLock = nullptr;
    volatile bool g_relTaskRunning = false;
    volatile bool g_relCheckQueued = false;
    volatile bool g_relInstallQueued = false;
    volatile bool g_relInstalling = false;
    volatile int g_relProgress = -1;
    volatile int g_relOutcome = 0; // see consumeReleaseOutcome()
    bool g_relChecked = false;
    bool g_relAvailable = false;
    String g_relLatest, g_relNotes, g_relUrl, g_relSha256, g_relSig, g_relError;
    uint32_t g_relSize = 0;
    time_t g_relLastCheck = 0;           // Unix time of the last finished check, or 0
    volatile unsigned long g_relNextCheckMs = 120000UL; // first check ~2 minutes after boot; the task sets it on a failed check
    unsigned long g_relLastAutoMs = 0;
    volatile bool g_relInstallAuto = false; // the queued install came from the nightly window
    const unsigned long kRelCheckRetryMs = 10UL * 60UL * 1000UL;

    void lockRel()
    {
        if (!g_relLock)
            g_relLock = xSemaphoreCreateMutex();
        xSemaphoreTake(g_relLock, portMAX_DELAY);
    }
    void unlockRel() { xSemaphoreGive(g_relLock); }

    void setRelError(const String &e)
    {
        lockRel();
        g_relError = e;
        unlockRel();
        if (e.length())
            Serial.printf("[update] %s\n", e.c_str());
    }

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

    // ---- The last GitHub install attempt, kept across restarts ----
    //
    // Written after an overnight install of 1.0.3 rolled back on December 6,
    // 2026 and left no trace: the new image never reached WiFi, restarted from
    // the setup AP after 10 minutes, and the bootloader went back to 1.0.1.
    // Only the clock log's restart times showed it had happened at all.
    //
    // NVS "fwmeta": att_state, att_ver (the version installed), att_at (Unix
    // time of the attempt), att_auto (nightly or by hand), att_why (detail).
    enum AttemptState : uint8_t
    {
        AttNone = 0,
        AttRestarting = 1, // downloaded and verified; restarting into att_ver
        AttOnline = 2,     // att_ver is running and reached WiFi, not yet validated
        AttInstalled = 3,  // att_ver validated itself
        AttFailed = 4,     // download or verification failed; still on the old image
        AttRolledBack = 5, // att_ver restarted before validating; back on the old image
    };

    uint8_t attemptState()
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", true))
            return AttNone;
        const uint8_t st = prefs.getUChar("att_state", AttNone);
        prefs.end();
        return st;
    }

    void recordAttempt(uint8_t state, const String &version, bool isAuto, const String &why)
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", false))
            return;
        prefs.putUChar("att_state", state);
        prefs.putString("att_ver", version);
        const time_t now = time(nullptr);
        prefs.putULong("att_at", now >= 1700000000 ? (uint32_t)now : 0);
        prefs.putBool("att_auto", isAuto);
        prefs.putString("att_why", why);
        prefs.end();
    }

    // Changes only the state (and detail), keeping the version and time of
    // the attempt.
    void updateAttempt(uint8_t state, const char *why)
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", false))
            return;
        prefs.putUChar("att_state", state);
        if (why)
            prefs.putString("att_why", why);
        prefs.end();
    }

    String attemptVersion()
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", true))
            return "";
        const String v = prefs.getString("att_ver", "");
        prefs.end();
        return v;
    }

    // Once per boot, from the first releaseLoop() call. An attempt still
    // marked restarting or online means the device restarted since; if this
    // image isn't the one installed, the bootloader rolled back.
    void reconcileAttemptAtBoot()
    {
        const uint8_t st = attemptState();
        if (st != AttRestarting && st != AttOnline)
            return;
        if (FirmwareUpdater::compareVersions(FW_VERSION, attemptVersion().c_str()) == 0)
            return; // the new image is running; validation or rollback is still ahead
        updateAttempt(AttRolledBack, st == AttRestarting
                                         ? "it never connected to WiFi"
                                         : "it connected, but no flight check succeeded");
        Serial.println("[update] the last GitHub install rolled back");
    }

    // True if a nightly install of `version` already ended in a rollback
    // within the last 20 hours: one automatic try per version per night, so a
    // release that can't start doesn't install and roll back until 5 AM.
    bool autoTriedTonight(const String &version)
    {
        Preferences prefs;
        if (!prefs.begin("fwmeta", true))
            return false;
        const uint8_t st = prefs.getUChar("att_state", AttNone);
        const String v = prefs.getString("att_ver", "");
        const uint32_t at = prefs.getULong("att_at", 0);
        prefs.end();
        const time_t now = time(nullptr);
        return st == AttRolledBack && v == version && at != 0 && now >= (time_t)at &&
               now - (time_t)at < 20L * 3600L;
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
            const uint8_t st = attemptState();
            if ((st == AttRestarting || st == AttOnline) &&
                compareVersions(FW_VERSION, attemptVersion().c_str()) == 0)
                updateAttempt(AttInstalled, "");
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
        if (g_relInstalling || g_relInstallQueued)
        {
            error = "a GitHub update is installing";
            return false;
        }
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

namespace
{
    /** Reads the manifest. Returns "" on success or an error for the Status card. */
    String fetchManifest()
    {
        WiFiClientSecure client;
        client.setInsecure(); // the image signature, not TLS, decides what installs
        HTTPClient http;
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS); // GitHub redirects to its CDN
        http.setTimeout(15000);
        http.setUserAgent(String("FlightWall/") + FW_VERSION);
        if (!http.begin(client, FW_UPDATE_MANIFEST_URL))
            return "bad update URL";
        const int code = http.GET();
        if (code == 404)
        {
            http.end();
            return "no releases published yet";
        }
        if (code != 200)
        {
            http.end();
            return String("release check failed (HTTP ") + code + ")";
        }
        JsonDocument doc;
        const DeserializationError jerr = deserializeJson(doc, http.getString());
        http.end();
        if (jerr || !doc["version"].is<const char *>())
            return "release manifest is not valid";

        JsonObject t = doc["targets"][FirmwareUpdater::buildTarget()];
        const char *version = doc["version"];
        lockRel();
        g_relLatest = version;
        g_relNotes = doc["notes"] | "";
        g_relUrl = t["url"] | "";
        g_relSha256 = t["sha256"] | "";
        g_relSig = t["sig"] | "";
        g_relSize = t["size"] | 0;
        g_relChecked = true;
        g_relLastCheck = time(nullptr);
        g_relAvailable = FirmwareUpdater::compareVersions(version, FW_VERSION) > 0 &&
                         g_relUrl.length() && g_relSig.length() && g_relSize > 0;
        const bool noBuild = g_relUrl.length() == 0;
        unlockRel();
        if (noBuild)
            return String("release ") + version + " has no build for " + FirmwareUpdater::buildTarget();
        return "";
    }

    /** Downloads, verifies and installs. Returns "" on success or an error. */
    String downloadAndInstall(const String &url, uint32_t size, const String &sha256Hex, const String &sigB64)
    {
        uint8_t sig[128];
        size_t sigLen = 0;
        if (mbedtls_base64_decode(sig, sizeof(sig), &sigLen,
                                  (const unsigned char *)sigB64.c_str(), sigB64.length()) != 0 ||
            sigLen == 0)
            return "release signature is not valid";

        WiFiClientSecure client;
        client.setInsecure();
        HTTPClient http;
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        http.setTimeout(30000);
        http.useHTTP10(true); // no chunked encoding, so the stream is the raw image
        http.setUserAgent(String("FlightWall/") + FW_VERSION);
        if (!http.begin(client, url))
            return "bad firmware URL";
        const int code = http.GET();
        if (code != 200)
        {
            http.end();
            return String("download failed (HTTP ") + code + ")";
        }
        const int total = http.getSize();
        if (total <= 0 || (uint32_t)total != size)
        {
            http.end();
            return "download size does not match the release";
        }
        if (!Update.begin(size, U_FLASH))
        {
            http.end();
            return String("cannot start update: ") + Update.errorString();
        }

        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        mbedtls_sha256_starts(&ctx, 0);
        WiFiClient *stream = http.getStreamPtr();
        static uint8_t buf[4096];
        uint32_t done = 0;
        unsigned long lastData = millis();
        String err;
        while (done < size)
        {
            const int avail = stream->available();
            if (avail > 0)
            {
                const int want = avail < (int)sizeof(buf) ? avail : (int)sizeof(buf);
                const int n = stream->readBytes(buf, want);
                if (n <= 0)
                    continue;
                mbedtls_sha256_update(&ctx, buf, n);
                if (Update.write(buf, n) != (size_t)n)
                {
                    err = String("flash write failed: ") + Update.errorString();
                    break;
                }
                done += n;
                lastData = millis();
                const int pct = (int)((uint64_t)done * 100 / size);
                g_relProgress = pct > 99 ? 99 : pct; // 100 only once verified
            }
            else if (!http.connected() || millis() - lastData > 20000UL)
            {
                err = String("download stalled at ") + (int)((uint64_t)done * 100 / size) + "%";
                break;
            }
            else
                delay(5);
        }
        http.end();

        uint8_t hash[32];
        mbedtls_sha256_finish(&ctx, hash);
        mbedtls_sha256_free(&ctx);

        if (err.isEmpty() && sha256Hex.length() == 64)
        {
            char hex[65];
            for (int i = 0; i < 32; i++)
                snprintf(hex + i * 2, 3, "%02x", hash[i]);
            if (!sha256Hex.equalsIgnoreCase(hex))
                err = "download is corrupted (checksum mismatch)";
        }
        if (err.isEmpty() && !verifySignature(hash, sig, sigLen, err))
            err = "release " + err; // "release signature does not verify"
        if (err.length())
        {
            Update.abort();
            return err;
        }
        if (!Update.end(true))
            return String("could not finalise: ") + Update.errorString();
        return "";
    }

    void releaseTask(void *arg)
    {
        const bool install = arg != nullptr;
        if (!install)
        {
            const String err = fetchManifest();
            setRelError(err);
            // A failed check retries in 10 minutes rather than 6 hours, so
            // one bad moment can't leave a release unseen through the whole
            // 3-5 AM install window.
            if (err.length())
                g_relNextCheckMs = millis() + kRelCheckRetryMs;
        }
        else
        {
            lockRel();
            const String url = g_relUrl, sha = g_relSha256, sig = g_relSig, ver = g_relLatest;
            const uint32_t size = g_relSize;
            unlockRel();
            Serial.printf("[update] installing %s from %s\n", ver.c_str(), url.c_str());
            const String err = downloadAndInstall(url, size, sha, sig);
            setRelError(err);
            recordAttempt(err.isEmpty() ? AttRestarting : AttFailed, ver, g_relInstallAuto, err);
            if (err.isEmpty())
            {
                g_relProgress = 100;
                g_relOutcome = 1;
            }
            else
            {
                g_relProgress = -1;
                g_relOutcome = -1;
            }
            g_relInstalling = false;
        }
        g_relTaskRunning = false;
        vTaskDelete(nullptr);
    }

    bool startReleaseTask(bool install)
    {
        g_relTaskRunning = true;
        if (install)
        {
            g_relInstalling = true;
            g_relProgress = 0;
        }
        if (xTaskCreatePinnedToCore(releaseTask, install ? "fwinstall" : "fwcheck", 12288,
                                    install ? (void *)1 : nullptr, 1, nullptr, 0) == pdPASS)
            return true;
        g_relTaskRunning = false;
        g_relInstalling = false;
        g_relProgress = -1;
        setRelError("could not start the update task");
        return false;
    }
}

namespace FirmwareUpdater
{
    String otaPassword(const char *compiledIn)
    {
        Preferences prefs;
        String stored;
        if (prefs.begin("ota", false))
        {
            stored = prefs.getString("pass", "");
            if (compiledIn && compiledIn[0] && stored != compiledIn)
            {
                prefs.putString("pass", compiledIn);
                stored = compiledIn;
            }
            prefs.end();
        }
        else if (compiledIn)
            stored = compiledIn;
        return stored;
    }

    int compareVersions(const char *a, const char *b)
    {
        auto parse = [](const char *s, long out[3])
        {
            out[0] = out[1] = out[2] = 0;
            if (*s == 'v' || *s == 'V')
                s++;
            for (int i = 0; i < 3 && *s; i++)
            {
                if (*s < '0' || *s > '9')
                    break;
                out[i] = strtol(s, (char **)&s, 10);
                if (*s != '.')
                    break;
                s++;
            }
        };
        long x[3], y[3];
        parse(a ? a : "", x);
        parse(b ? b : "", y);
        for (int i = 0; i < 3; i++)
            if (x[i] != y[i])
                return x[i] < y[i] ? -1 : 1;
        return 0;
    }

    void releaseLoop(bool networkUp, bool fetchIdle, bool autoUpdate, int localHour)
    {
        static bool s_reconciled = false, s_notedOnline = false;
        if (!s_reconciled)
        {
            s_reconciled = true;
            reconcileAttemptAtBoot();
        }
        if (networkUp && !s_notedOnline)
        {
            s_notedOnline = true;
            if (attemptState() == AttRestarting &&
                compareVersions(FW_VERSION, attemptVersion().c_str()) == 0)
                updateAttempt(AttOnline, nullptr);
        }

        const unsigned long now = millis();
        if (networkUp && !g_relTaskRunning && (long)(now - g_relNextCheckMs) >= 0)
        {
            g_relNextCheckMs = now + 6UL * 3600UL * 1000UL; // every 6 hours
            g_relCheckQueued = true;
        }

        // Nightly install. Re-evaluated every 10 minutes, so a release found
        // during the day installs that night.
        if (autoUpdate && g_relAvailable && !g_relInstallQueued && !g_relTaskRunning &&
            localHour >= 3 && localHour < 5 && now - g_relLastAutoMs > 600000UL)
        {
            g_relLastAutoMs = now;
            lockRel();
            const String latest = g_relLatest;
            unlockRel();
            if (autoTriedTonight(latest))
                Serial.printf("[update] %s rolled back earlier tonight; not retrying until tomorrow\n", latest.c_str());
            else
            {
                String ignored;
                if (installRelease(ignored))
                    g_relInstallAuto = true;
            }
        }

        if (!networkUp || !fetchIdle || g_relTaskRunning || localUploadActive)
            return;
        if (g_relInstallQueued)
        {
            g_relInstallQueued = false;
            startReleaseTask(true);
        }
        else if (g_relCheckQueued)
        {
            g_relCheckQueued = false;
            startReleaseTask(false);
        }
    }

    void checkForRelease()
    {
        g_relCheckQueued = true;
        g_relNextCheckMs = millis() + 6UL * 3600UL * 1000UL;
    }

    bool installRelease(String &error)
    {
        if (g_relInstalling || g_relInstallQueued || localUploadActive)
        {
            error = "another update is running";
            return false;
        }
        if (!g_relAvailable)
        {
            error = "no newer release to install";
            return false;
        }
        g_relInstallQueued = true;
        g_relInstallAuto = false; // releaseLoop() sets it after a nightly call
        return true;
    }

    bool releaseBusy()
    {
        return g_relTaskRunning || g_relInstallQueued;
    }

    int releaseProgress()
    {
        return g_relInstalling || g_relInstallQueued ? (g_relProgress < 0 ? 0 : g_relProgress) : -1;
    }

    String releaseInstallingVersion()
    {
        lockRel();
        const String v = g_relLatest;
        unlockRel();
        return v;
    }

    int consumeReleaseOutcome()
    {
        const int o = g_relOutcome;
        g_relOutcome = 0;
        return o;
    }

    void releaseStatusJson(JsonObject o, bool autoUpdate)
    {
        lockRel();
        o["current"] = FW_VERSION;
        o["target"] = buildTarget();
        o["checked"] = g_relChecked;
        o["available"] = g_relAvailable;
        o["latest"] = g_relLatest;
        o["notes"] = g_relNotes;
        o["error"] = g_relError;
        o["lastCheck"] = (uint32_t)g_relLastCheck;
        unlockRel();
        o["checking"] = (bool)(g_relCheckQueued || (g_relTaskRunning && !g_relInstalling));
        o["installing"] = (bool)(g_relInstalling || g_relInstallQueued);
        o["progress"] = releaseProgress();
        o["auto"] = autoUpdate;

        // The last install attempt, for the Firmware Update card.
        Preferences prefs;
        if (prefs.begin("fwmeta", true))
        {
            const uint8_t st = prefs.getUChar("att_state", AttNone);
            if (st != AttNone)
            {
                static const char *const kNames[] = {"", "restarting", "online", "installed", "failed", "rolled back"};
                JsonObject a = o["lastAttempt"].to<JsonObject>();
                a["version"] = prefs.getString("att_ver", "");
                a["at"] = prefs.getULong("att_at", 0);
                a["auto"] = prefs.getBool("att_auto", false);
                a["result"] = st < sizeof(kNames) / sizeof(kNames[0]) ? kNames[st] : "";
                a["detail"] = prefs.getString("att_why", "");
            }
            prefs.end();
        }
    }
}
