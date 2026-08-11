/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include "config.h"
#include "channels/rdpgfx.h"
#include "plugins/channels.h"
#include "rdp.h"
#include "settings.h"

#include <freerdp/client/rdpgfx.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/event.h>
#include <guacamole/client.h>
#include <guacamole/display.h>

#include <stdlib.h>
#include <string.h>

/**
 * Check if a H.264 NAL unit buffer contains a keyframe (IDR slice or SPS).
 */
static int guac_rdp_h264_is_keyframe(const BYTE* data, UINT32 length) {
    for (UINT32 i = 0; i + 3 < length; i++) {
        if (data[i] == 0 && data[i+1] == 0) {
            int offset = -1;
            if (data[i+2] == 1)
                offset = i + 3;
            else if (i + 4 < length && data[i+2] == 0 && data[i+3] == 1)
                offset = i + 4;
            if (offset >= 0 && (UINT32) offset < length) {
                int nal_type = data[offset] & 0x1F;
                if (nal_type == 5 || nal_type == 7)
                    return 1;
            }
        }
    }
    return 0;
}

/**
 * Wrapper for the FreeRDP GDI SurfaceCommand callback. Intercepts AVC420
 * and AVC444 commands to store raw H.264 NAL units on the display layer
 * for passthrough to clients during the next frame flush.
 *
 * The original handler is always called to perform GDI decoding, which
 * updates the pixel buffer and dirty tracking. The H.264 data is sent
 * to clients by the display worker pipeline (in guac_display_plan_apply)
 * instead of encoding the pixel data as JPEG/PNG/WebP.
 */
static UINT guac_rdp_gfx_surface_command(RdpgfxClientContext* context,
        const RDPGFX_SURFACE_COMMAND* cmd) {

    /* gfx->custom points to rdpGdi (set by gdi_graphics_pipeline_init) */
    rdpGdi* gdi = (rdpGdi*) context->custom;
    rdpContext* rdp_context = gdi->context;
    guac_client* client = ((rdp_freerdp_context*) rdp_context)->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;

    /* Save H.264 NAL data BEFORE calling the original handler. The original
     * GDI handler may free or modify cmd->extra data during AVC decoding,
     * so we must copy it while it's still valid. */
    unsigned char* saved_h264 = NULL;
    UINT32 saved_length = 0;
    int saved_keyframe = 0;

    if (cmd->codecId == RDPGFX_CODECID_AVC420 && cmd->extra != NULL) {
        RDPGFX_AVC420_BITMAP_STREAM* avc420 =
                (RDPGFX_AVC420_BITMAP_STREAM*) cmd->extra;
        if (avc420->data != NULL && avc420->length > 0) {
            saved_length = avc420->length;
            saved_h264 = malloc(saved_length);
            if (saved_h264 != NULL) {
                memcpy(saved_h264, avc420->data, saved_length);
                saved_keyframe = guac_rdp_h264_is_keyframe(
                        saved_h264, saved_length);
            }
        }
    }
    else if ((cmd->codecId == RDPGFX_CODECID_AVC444
           || cmd->codecId == RDPGFX_CODECID_AVC444v2)
           && cmd->extra != NULL) {
        RDPGFX_AVC444_BITMAP_STREAM* avc444 =
                (RDPGFX_AVC444_BITMAP_STREAM*) cmd->extra;
        if (avc444->bitstream[0].data != NULL
                && avc444->bitstream[0].length > 0) {
            saved_length = avc444->bitstream[0].length;
            saved_h264 = malloc(saved_length);
            if (saved_h264 != NULL) {
                memcpy(saved_h264, avc444->bitstream[0].data, saved_length);
                saved_keyframe = guac_rdp_h264_is_keyframe(
                        saved_h264, saved_length);
            }
        }
    }

    /* Run normal GDI decode — this calls BeginPaint/EndPaint internally,
     * updates the pixel buffer, and marks the dirty region. Must happen
     * after we've saved the H.264 data above. */
    UINT result = CHANNEL_RC_OK;
    pcRdpgfxSurfaceCommand orig =
            (pcRdpgfxSurfaceCommand) rdp_client->orig_surface_command;
    if (orig != NULL)
        result = orig(context, cmd);

    /* Store saved H.264 data on the display layer for passthrough.
     * guac_display_layer_set_h264 acquires pending_frame.lock internally,
     * which is safe since EndPaint has already released it above. */
    if (saved_h264 != NULL) {
        guac_display_layer* default_layer =
                guac_display_default_layer(rdp_client->display);
        guac_display_layer_set_h264(default_layer,
                saved_h264, saved_length, saved_keyframe,
                cmd->left, cmd->top, cmd->width, cmd->height);
        guac_client_log(client, GUAC_LOG_TRACE,
                "H.264 passthrough: %u bytes, %s, %ux%u at %u,%u",
                saved_length,
                saved_keyframe ? "keyframe" : "delta",
                cmd->width, cmd->height, cmd->left, cmd->top);
        free(saved_h264);
    }

    return result;
}

/**
 * Callback which associates handlers specific to Guacamole with the
 * RdpgfxClientContext instance allocated by FreeRDP to deal with received
 * RDPGFX (Graphics Pipeline) messages.
 *
 * This function is called whenever a channel connects via the PubSub event
 * system within FreeRDP, but only has any effect if the connected channel is
 * the RDPGFX channel. This specific callback is registered with the
 * PubSub system of the relevant rdpContext when guac_rdp_rdpgfx_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_rdpgfx_channel_connected(rdpContext* context,
        ChannelConnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;

    /* Ignore connection event if it's not for the RDPGFX channel */
    if (strcmp(args->name, RDPGFX_DVC_CHANNEL_NAME) != 0)
        return;

    /* Init GDI-backed support for the Graphics Pipeline */
    RdpgfxClientContext* rdpgfx = (RdpgfxClientContext*) args->pInterface;
    rdpGdi* gdi = context->gdi;

    if (!gdi_graphics_pipeline_init(gdi, rdpgfx)) {
        guac_client_log(client, GUAC_LOG_WARNING, "Rendering backend for RDPGFX "
                "channel could not be loaded. Graphics may not render at all!");
    }
    else {
        guac_client_log(client, GUAC_LOG_DEBUG, "RDPGFX channel will be used for "
                "the RDP Graphics Pipeline Extension.");

        /* Wrap SurfaceCommand to intercept H.264 data after GDI decode.
         * Store the original callback per-connection to avoid clobbering
         * when multiple RDP sessions are active concurrently. */
        guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
        rdp_client->orig_surface_command = (void*) rdpgfx->SurfaceCommand;
        rdpgfx->SurfaceCommand = guac_rdp_gfx_surface_command;

        guac_client_log(client, GUAC_LOG_INFO,
                "H.264 passthrough enabled for RDPGFX channel.");
    }

}

/**
 * Callback which handles any RDPGFX cleanup specific to Guacamole.
 *
 * This function is called whenever a channel disconnects via the PubSub event
 * system within FreeRDP, but only has any effect if the disconnected channel
 * is the RDPGFX channel. This specific callback is registered with the PubSub
 * system of the relevant rdpContext when guac_rdp_rdpgfx_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_rdpgfx_channel_disconnected(rdpContext* context,
        ChannelDisconnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;

    /* Ignore disconnection event if it's not for the RDPGFX channel */
    if (strcmp(args->name, RDPGFX_DVC_CHANNEL_NAME) != 0)
        return;

    /* Un-init GDI-backed support for the Graphics Pipeline */
    RdpgfxClientContext* rdpgfx = (RdpgfxClientContext*) args->pInterface;
    rdpGdi* gdi = context->gdi;
    gdi_graphics_pipeline_uninit(gdi, rdpgfx);

    guac_client_log(client, GUAC_LOG_DEBUG, "RDPGFX channel support unloaded.");

}

void guac_rdp_rdpgfx_load_plugin(rdpContext* context) {

    /* Subscribe to and handle channel connected events */
    PubSub_SubscribeChannelConnected(context->pubSub,
        (pChannelConnectedEventHandler) guac_rdp_rdpgfx_channel_connected);

    /* Subscribe to and handle channel disconnected events */
    PubSub_SubscribeChannelDisconnected(context->pubSub,
        (pChannelDisconnectedEventHandler) guac_rdp_rdpgfx_channel_disconnected);

    /* Add "rdpgfx" channel */
    guac_freerdp_dynamic_channel_collection_add(context->settings, "rdpgfx", NULL);

}
