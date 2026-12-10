/*
 * The RainMaker camera on esp-webrtc-solution (Steps E1-E5).
 *
 * E1a: RainMaker's channel, region and temporary AWS credentials go into
 * esp-webrtc-solution's KVS signaling, which joins the channel as master.
 * No peer connection and no video yet (E1b).
 */
#pragma once

#include "rmaker_camera.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The ready callback for rmaker_corertc_camera_init(): copies `info` and
 * starts the signaling in a task of its own. Returns at once. */
void ewsol_camera_start(const rmaker_camera_kvs_info_t *info);

#ifdef __cplusplus
}
#endif
