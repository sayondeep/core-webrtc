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

/* CoreRTC, Step R1: what the camera's KVS signaling client will start from.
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
 * R1 fetches them once and logs only their shape, never their values: anyone
 * with them can act as this camera on the channel until they expire. */
void rmaker_corertc_camera_init(void)
{
    const char *node_id = esp_rmaker_get_node_id();
    if (!node_id) {
        ESP_LOGE(TAG, "No node id: is RainMaker started?");
        return;
    }
    char channel_name[32] = {0};
    snprintf(channel_name, sizeof(channel_name), "%s%s", ESP_RMAKER_CHANNEL_NAME_PREFIX, node_id);

    char *aws_region = esp_rmaker_get_aws_region();   /* heap: ours to free */
    if (!aws_region) {
        ESP_LOGE(TAG, "Failed to get AWS region");
        return;
    }

    const char *access_key, *secret_key, *session_token;
    uint32_t access_key_len, secret_key_len, session_token_len, valid_s;
    if (rmaker_fetch_aws_credentials(0, &access_key, &access_key_len, &secret_key, &secret_key_len,
                                     &session_token, &session_token_len, &valid_s) != 0) {
        ESP_LOGE(TAG, "Failed to get AWS credentials for the KVS signaling service");
        free(aws_region);
        return;
    }

    ESP_LOGI(TAG, "KVS signaling service: channel %s, region %s", channel_name, aws_region);
    ESP_LOGI(TAG, "AWS credentials: access key %" PRIu32 " bytes, secret key %" PRIu32
             " bytes, session token %" PRIu32 " bytes, valid for %" PRIu32 " s",
             access_key_len, secret_key_len, session_token_len, valid_s);
    free(aws_region);
}
