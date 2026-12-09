/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_rmaker_core.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Channel name prefix for KVS WebRTC */
#define ESP_RMAKER_CHANNEL_NAME_PREFIX "esp-v1-"

/* RainMaker device and parameter definitions */
#define ESP_RMAKER_DEF_CHANNEL_NAME "Channel"
#define ESP_RMAKER_DEVICE_CAMERA "esp.device.camera"
#define ESP_RMAKER_PARAM_CHANNEL "esp.param.channel"

/**
 * @brief Create a RainMaker camera device with name and channel parameters
 *
 * This function creates a camera device and automatically adds the name
 * parameter and channel parameter (based on node ID) to it.
 *
 * @param dev_name Device name
 * @param priv_data Private data to associate with the device
 * @return Pointer to the created device, or NULL on failure
 */
esp_rmaker_device_t *esp_rmaker_camera_device_create(const char *dev_name, void *priv_data);

/**
 * @brief CoreRTC: what the camera's KVS signaling client needs (Step R3c)
 *
 * Valid only during the ready callback: copy what you keep. The credentials
 * are secrets; never log them.
 */
typedef struct {
    const char *channel_name;   /*!< "esp-v1-<node id>" */
    const char *region;         /*!< "us-east-1" */
    const char *access_key;
    const char *secret_key;
    const char *session_token;
    uint32_t valid_seconds;     /*!< from now */
} rmaker_camera_kvs_info_t;

typedef void (*rmaker_camera_kvs_ready_t)(const rmaker_camera_kvs_info_t *info);

/**
 * @brief CoreRTC: start the camera's side of the KVS signaling service
 *
 * In place of the KVS SDK's rmaker_webrtc_camera_init(). Starts a task that
 * waits for a valid clock (as long as it takes), fetches the channel name, the
 * AWS region and temporary AWS credentials from RainMaker (asking again every
 * 5 s until they come), logs their shape, and calls `ready` from that task.
 * Call after esp_rmaker_start(). Returns at once.
 */
void rmaker_corertc_camera_init(rmaker_camera_kvs_ready_t ready);

#ifdef __cplusplus
}
#endif
