/*
Purpose: The PUBLIC half of the firmware signing key.

Safe to commit and safe to publish -- it can only VERIFY. The private half
never enters this repository. It lives in three places:
  - the GitHub repository secret FW_SIGNING_KEY, which the release workflow
    (.github/workflows/release.yml) signs each release with;
  - the owner's password manager, as the backup;
  - %USERPROFILE%\.flightwall\fw-signing-key.pem, for signing a local build
    with tools/sign_firmware.sh. Losing this copy costs nothing.

WHY SIGNING RATHER THAN TRUSTED TRANSPORT. A signature moves the trust decision
off the transport entirely. Whoever supplies the bytes, without this key's
private half they cannot make them boot.

The signature is ECDSA P-256 over the SHA-256 of the image, which is what
`openssl dgst -sha256 -sign` produces and what mbedtls_pk_verify() consumes.

ROTATION. A device trusts only the key compiled into it, so:
  - While you still have the old private key: publish one release that
    contains the NEW public key, signed with the OLD private key. Devices
    install it and from then on accept only the new key.
  - If the old private key is lost: GitHub and web-page updates stop working
    on every device. Install a build with the new public key over WiFi with
    `pio run -e esp32s3 -t upload` (ArduinoOTA, which uses the OTA password,
    not this key), or over USB.

Generated December 3, 2026. The previous key belonged to the upstream project,
whose private half this fork never had.
*/
#pragma once

static const char *kFirmwareSigningPublicKeyPem =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEq5a/6n7xcvWLDJzehO9zDFdZZOi5\n"
    "42C6DtybY4qwnM59n0XbyXFiJgORcq4NDNhHeI4F9GXpjf/RWm0X9JOp4g==\n"
    "-----END PUBLIC KEY-----\n";
