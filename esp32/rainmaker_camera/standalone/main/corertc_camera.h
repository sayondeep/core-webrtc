/*
 * CoreRTC: the RainMaker camera's own stack, in place of the KVS SDK.
 *
 * Step R3c: given the channel, region and AWS credentials from RainMaker
 * (rmaker_corertc_camera_init's ready callback), join the KVS signaling
 * service's control plane: describe the channel, get its endpoints as master,
 * get its TURN servers. R4 opens the channel's WebSocket from there.
 */

#pragma once

#include "rmaker_camera.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The ready callback for rmaker_corertc_camera_init(): copies `info` and
 * starts our event loop in its own task. Returns at once. */
void corertc_camera_start(const rmaker_camera_kvs_info_t *info);

#ifdef __cplusplus
}
#endif
