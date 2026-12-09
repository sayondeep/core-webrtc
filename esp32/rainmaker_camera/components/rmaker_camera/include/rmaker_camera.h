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
 * @brief CoreRTC: start the camera's side of the KVS signaling service
 *
 * In place of the KVS SDK's rmaker_webrtc_camera_init(). Step R1: fetches the
 * channel name, the AWS region and temporary AWS credentials from RainMaker,
 * and logs their shape (never their values). Call after the network is up and
 * the time is set. Blocks up to ~10 s.
 */
void rmaker_corertc_camera_init(void);

#ifdef __cplusplus
}
#endif
