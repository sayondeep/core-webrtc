/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include <esp_rmaker_core.h>
#include <esp_rmaker_standard_params.h>

#include <esp_rmaker_time_sync.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "rmaker_camera.h"
#include "credentials_provider.h"

static const char *TAG = "rmaker_camera";

/* Create a RainMaker camera device with name and channel parameters */
esp_rmaker_device_t *esp_rmaker_camera_device_create(const char *dev_name, void *priv_data)
{
    esp_rmaker_device_t *device = esp_rmaker_device_create(dev_name, ESP_RMAKER_DEVICE_CAMERA, priv_data);
    if (device) {
        /* Add name parameter */
        esp_rmaker_device_add_param(device, esp_rmaker_name_param_create(ESP_RMAKER_DEF_NAME_PARAM, dev_name));

        /* Create and add channel parameter using the node ID */
        const char *node_id = esp_rmaker_get_node_id();
        if (node_id) {
            char channel_name[32] = {0};
            snprintf(channel_name, sizeof(channel_name), "%s%s", ESP_RMAKER_CHANNEL_NAME_PREFIX, node_id);

            esp_rmaker_param_t *channel_param = esp_rmaker_param_create(
                ESP_RMAKER_DEF_CHANNEL_NAME, ESP_RMAKER_PARAM_CHANNEL, esp_rmaker_str(channel_name), PROP_FLAG_READ);
            if (channel_param) {
                esp_rmaker_device_add_param(device, channel_param);
            }
        }
    }
    return device;
}

/* CoreRTC: the KVS SDK's start-up is gone from here: its event handler and
 * rmaker_webrtc_camera_init() (app_webrtc with kvs_signaling and the KVS peer
 * connection). The camera's own signaling client and stack replace them
 * (Steps R2-R5); credentials_provider.c, RainMaker's part, stays. */

/* CoreRTC, Steps R1 and R3c: what the camera's KVS signaling client starts from.
 *
 * The RainMaker app finds the camera through Amazon's KVS signaling SERVICE
 * (a cloud relay for offers, answers and candidates; no KVS code runs here).
 * To use it the camera needs three things, all from RainMaker:
 *
 *   1. the channel's name: "esp-v1-" + the node id (the app opens the same one);
 *   2. the AWS region the channel lives in (from the node's credential endpoint);
 *   3. temporary AWS credentials (access key, secret key, session token),
 *      issued for the role "esp-videostream-v1-NodeRole", which may use only
 *      the KVS signaling calls. They expire: R6 renews them.
 *
 * Only their shape is logged, never their values: anyone with them can act as
 * this camera on the channel until they expire.
 *
 * R3c: the order matters, and nothing gives up. AWS refuses a request signed
 * with a wrong clock, and RainMaker's SNTP once needed 77 s after a power cycle
 * (R2): so wait for the clock first, as long as it takes. The credentials come
 * over HTTPS through RainMaker's work queue, which gives up after 10 s: so ask
 * again every 5 s until they come. Then hand everything to `ready`. */
static void kvs_start_task(void *arg)
{
    rmaker_camera_kvs_ready_t ready = (rmaker_camera_kvs_ready_t)arg;

    while (!esp_rmaker_time_check()) {
        ESP_LOGI(TAG, "KVS signaling: waiting for the clock (SNTP) before signing anything");
        esp_rmaker_time_wait_for_sync(pdMS_TO_TICKS(10000));
    }

    char channel_name[32] = {0};
    snprintf(channel_name, sizeof(channel_name), "%s%s", ESP_RMAKER_CHANNEL_NAME_PREFIX, esp_rmaker_get_node_id());

    char *aws_region = NULL;  /* heap: ours to free */
    while ((aws_region = esp_rmaker_get_aws_region()) == NULL) {
        ESP_LOGW(TAG, "KVS signaling: no AWS region yet, asking again in 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    rmaker_camera_kvs_info_t info = {
        .channel_name = channel_name,
        .region = aws_region,
    };
    uint32_t access_key_len, secret_key_len, session_token_len;
    for (int attempt = 1;; attempt++) {
        if (rmaker_fetch_aws_credentials(0, &info.access_key, &access_key_len, &info.secret_key, &secret_key_len,
                                         &info.session_token, &session_token_len, &info.valid_seconds) == 0) {
            break;
        }
        ESP_LOGW(TAG, "KVS signaling: no AWS credentials (attempt %d), asking again in 5 s", attempt);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    ESP_LOGI(TAG, "KVS signaling service: channel %s, region %s", channel_name, aws_region);
    ESP_LOGI(TAG, "AWS credentials: access key %" PRIu32 " bytes, secret key %" PRIu32
             " bytes, session token %" PRIu32 " bytes, valid for %" PRIu32 " s",
             access_key_len, secret_key_len, session_token_len, info.valid_seconds);
    ready(&info);  /* copies what it keeps */
    free(aws_region);
    vTaskDelete(NULL);
}

void rmaker_corertc_camera_init(rmaker_camera_kvs_ready_t ready)
{
    if (!ready) {
        ESP_LOGE(TAG, "rmaker_corertc_camera_init: no ready callback");
        return;
    }
    /* Waiting and HTTPS through the work queue: its own task, so app_main is not held. */
    if (xTaskCreate(kvs_start_task, "kvs_start", 4096, (void *)ready, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "rmaker_corertc_camera_init: cannot start its task");
    }
}
