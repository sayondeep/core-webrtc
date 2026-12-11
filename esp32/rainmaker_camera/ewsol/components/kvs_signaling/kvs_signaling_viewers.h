/*
 * CoreRTC (Step E2): several viewers on esp-webrtc-solution's KVS signaling.
 *
 * Their signaling keeps one viewer id, the sender of the last message, and
 * sends every reply to it: with two viewers, answers and candidates go to
 * whoever spoke last. These two calls let the camera route by viewer.
 */
#pragma once

#include "esp_peer_signaling.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The sender (KVS client id) of the message being delivered. Valid only
 * inside the on_msg callback; copy it to keep it. NULL if KVS gave none.
 * These two act on the one running KVS signaling (the app has one): the
 * handle esp_peer_signaling_start returns is a wrapper, not ours. */
const char *kvs_signaling_sender(void);

/* Sends an SDP answer or an ICE candidate to one viewer. SDP always goes as
 * an answer: the camera is the KVS master and only answers. */
int kvs_signaling_send_to(const char *client_id, esp_peer_signaling_msg_t *msg);

/* In kvs_signaling.c, with no header of their own. */
extern const char *channel_name;
const esp_peer_signaling_impl_t *esp_signaling_get_kvs_impl(void);

#ifdef __cplusplus
}
#endif
