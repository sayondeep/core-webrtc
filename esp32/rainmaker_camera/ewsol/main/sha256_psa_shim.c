/*
 * The legacy mbedtls_sha256_* functions, on top of PSA.
 *
 * esp-webrtc-solution's KVS signaling signs its AWS requests (SigV4) with
 * mbedtls_sha256_init/starts/update/finish (https_client.c). With IDF 6.2 and
 * the P4's hardware SHA, mbedTLS 4 accelerates SHA-256 through a PSA driver and
 * leaves the builtin legacy module out (esp_config.h: #undef MBEDTLS_SHA256_C),
 * so those four functions do not exist and the link fails. These four do the
 * same through psa_hash_*, so the hash still runs on the hardware and
 * esp-webrtc-solution stays unchanged.
 *
 * Their code uses one global context and hashes one message at a time (SigV4
 * signs sequentially, in the signaling task). So does this shim: one PSA
 * operation, whatever context is passed. Nothing else in this build calls the
 * legacy API.
 */
#include <string.h>
#include "esp_log.h"
#include "psa/crypto.h"
#include <mbedtls/private/sha256.h>

static const char *TAG = "sha256_shim";
static psa_hash_operation_t s_op;

void mbedtls_sha256_init(mbedtls_sha256_context *ctx)
{
    (void)ctx;
    psa_hash_abort(&s_op);
    s_op = psa_hash_operation_init();
}

int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    (void)ctx;
    psa_hash_abort(&s_op);
    psa_status_t st = psa_hash_setup(&s_op, is224 ? PSA_ALG_SHA_224 : PSA_ALG_SHA_256);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_hash_setup: %d", (int)st);
        return -1;
    }
    return 0;
}

int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input, size_t ilen)
{
    (void)ctx;
    return psa_hash_update(&s_op, input, ilen) == PSA_SUCCESS ? 0 : -1;
}

int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char *output)
{
    (void)ctx;
    size_t len = 0;
    /* SigV4 asks for SHA-256 only: a 32-byte digest. */
    psa_status_t st = psa_hash_finish(&s_op, output, 32, &len);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_hash_finish: %d", (int)st);
        return -1;
    }
    return 0;
}
