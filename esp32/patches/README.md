# Patches to the SDKs we build against

Changes to code that is not ours, kept here so that a clean checkout can be patched the same way.
Apply after cloning or updating esp-matter:

    esp32/patches/apply.sh            # uses $ESP_MATTER_PATH; safe to run again

| Patch | For | Why |
|---|---|---|
| `connectedhomeip/0001-inet-atomic-endpoint-reference-count.patch` | esp-matter's connectedhomeip at `99a81bd32` | The Matter-over-TCP crash on the ESP32-P4 (calls through a freed endpoint in `TCPBase::FindInUseConnection` / `TCPEndPoint::DriveSending`): the lwIP thread and the CHIP thread changed an endpoint's plain reference count at the same time. Not fixed upstream (master `e53a1316f6b`, 2026-12-08). Found in C1.25a (`webrtc.md`). |
| `connectedhomeip/0002-crypto-certificate-valid-from-this-second.patch` | esp-matter's connectedhomeip at `99a81bd32` | The mbedTLS backend refused a certificate whose notBefore is the current second (strict `mbedtls_x509_time_is_past()`), against its own comment and the OpenSSL backend. SmartThings signs the device's CSR with notBefore = now and provisions it within a second: ProvisionClientCertificate failed with DynamicConstraintError. Found in C1.25c. |

Each patch file begins with its explanation; `git apply` skips that text. When the SDK moves on, check
whether upstream has fixed it before carrying a patch forward.
