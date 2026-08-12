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

#include "channels/disp.h"
#include "plugins/channels.h"
#include "fs.h"
#include "rdp.h"
#include "settings.h"

#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <freerdp/event.h>
#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/protocol-constants.h>
#include <guacamole/rect.h>
#include <guacamole/socket.h>
#include <guacamole/timestamp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

guac_rdp_disp* guac_rdp_disp_alloc(guac_client* client) {

    guac_rdp_disp* disp = guac_mem_alloc(sizeof(guac_rdp_disp));
    disp->client = client;

    /* Not yet connected */
    disp->disp = NULL;

    /* No requests have been made */
    disp->last_request = guac_timestamp_current();
    disp->requested_width  = 0;
    disp->requested_height = 0;
    disp->reconnect_needed = 0;
    disp->monitor_count = 0;

    return disp;

}

void guac_rdp_disp_free(guac_rdp_disp* disp) {
    guac_mem_free(disp);
}

/**
 * Callback which associates handlers specific to Guacamole with the
 * DispClientContext instance allocated by FreeRDP to deal with received
 * Display Update (client-initiated dynamic display resizing) messages.
 *
 * This function is called whenever a channel connects via the PubSub event
 * system within FreeRDP, but only has any effect if the connected channel is
 * the Display Update channel. This specific callback is registered with the
 * PubSub system of the relevant rdpContext when guac_rdp_disp_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_disp_channel_connected(rdpContext* context,
        ChannelConnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
    guac_rdp_disp* guac_disp = rdp_client->disp;

    /* Ignore connection event if it's not for the Display Update channel */
    if (strcmp(args->name, DISP_DVC_CHANNEL_NAME) != 0)
        return;

    /* Abort if display update module is not yet initialized */
    if (guac_disp == NULL)
        return;

    /* Init module with current display size */
    guac_rdp_disp_set_size(guac_disp, rdp_client->settings,
            context->instance, guac_rdp_get_width(context->instance),
            guac_rdp_get_height(context->instance));

    /* Store reference to the display update plugin once it's connected */
    DispClientContext* disp = (DispClientContext*) args->pInterface;
    guac_disp->disp = disp;

    guac_client_log(client, GUAC_LOG_DEBUG, "Display update channel "
            "will be used for display size changes.");

}

/**
 * Callback which disassociates Guacamole from the DispClientContext instance
 * that was originally allocated by FreeRDP and is about to be deallocated.
 *
 * This function is called whenever a channel disconnects via the PubSub event
 * system within FreeRDP, but only has any effect if the disconnected channel
 * is the Display Update channel. This specific callback is registered with the
 * PubSub system of the relevant rdpContext when guac_rdp_disp_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_disp_channel_disconnected(rdpContext* context,
        ChannelDisconnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
    guac_rdp_disp* guac_disp = rdp_client->disp;

    /* Ignore disconnection event if it's not for the Display Update channel */
    if (strcmp(args->name, DISP_DVC_CHANNEL_NAME) != 0)
        return;

    /* Abort if display update module is not yet initialized */
    if (guac_disp == NULL)
        return;

    /* Channel is no longer connected */
    guac_disp->disp = NULL;

    guac_client_log(client, GUAC_LOG_DEBUG, "Display update channel "
            "disconnected.");

}

void guac_rdp_disp_load_plugin(rdpContext* context) {

    /* Subscribe to and handle channel connected events */
    PubSub_SubscribeChannelConnected(context->pubSub,
        (pChannelConnectedEventHandler) guac_rdp_disp_channel_connected);

    /* Subscribe to and handle channel disconnected events */
    PubSub_SubscribeChannelDisconnected(context->pubSub,
            (pChannelDisconnectedEventHandler) guac_rdp_disp_channel_disconnected);

    /* Add "disp" channel */
    guac_freerdp_dynamic_channel_collection_add(context->settings, "disp", NULL);

}

void guac_rdp_disp_set_size(guac_rdp_disp* disp, guac_rdp_settings* settings,
        freerdp* rdp_inst, int width, int height) {

    /* Guard against NULL disp — can be called before channel is initialized */
    if (disp == NULL)
        return;

    guac_rect resize = {
        .left = 0,
        .top = 0,
        .right = width,
        .bottom = height
    };

    /* Fit width and height within bounds, maintaining aspect ratio */
    guac_rect_shrink(&resize, GUAC_RDP_DISP_MAX_SIZE, GUAC_RDP_DISP_MAX_SIZE);

    width = guac_rect_width(&resize);
    height = guac_rect_height(&resize);

    /* As it's possible for a rectangle to exceed the maximum allowed
     * dimensions, yet fall below the minimum allowed dimensions once adjusted,
     * we don't bother preserving aspect ratio for the unlikely case that a
     * dimension is below the minimums (consider a rectangle like 16384x256) */
    if (width  < GUAC_RDP_DISP_MIN_SIZE) width  = GUAC_RDP_DISP_MIN_SIZE;
    if (height < GUAC_RDP_DISP_MIN_SIZE) height = GUAC_RDP_DISP_MIN_SIZE;

    /* Round both dimensions down to a multiple of 16. The RDP graphics
     * pipeline encodes H.264 in 16x16 macroblocks, and when the negotiated
     * display dimensions aren't mod-16 the server pads the encoded frame
     * with all-zero YUV macroblocks. The chroma plane spans the boundary
     * between real rows and padding rows, contaminating the bottom-most
     * real chroma sample. After the client canvas bilinear-scales the
     * decoded output, this contamination spreads into a saturated green
     * band (YUV(0,0,0) -> RGB ~ #008700) along the bottom edge. Mod-2
     * rounding is not enough -- the entire bottom 16-row macroblock
     * strip is affected, not just the single odd row. The cost is up
     * to 15px of unused canvas margin, which the user can eliminate by
     * sizing their viewport so the requested height is already mod-16. */
    width  -= width  % 16;
    height -= height % 16;

    /* Store deferred size */
    disp->requested_width = width;
    disp->requested_height = height;

    /* Send display update notification if possible */
    guac_rdp_disp_update_size(disp, settings, rdp_inst);

}

/**
 * The size, in bytes, of the buffer used to build the "multimon-layout" JSON.
 * A handful of small integer rects, so this fixed bound is sufficient.
 */
#define GUAC_RDP_MULTIMON_LAYOUT_SIZE 512

/**
 * Recomputes the left offset of each active monitor (tiled left-to-right,
 * top-aligned), clamping and rounding each dimension to comply with the
 * Display Control channel restrictions, and stores the resulting combined
 * desktop dimensions as the requested size.
 */
static void guac_rdp_disp_recalc(guac_rdp_disp* disp) {

    int left = 0;
    int max_height = 0;

    for (int i = 0; i < disp->monitor_count; i++) {

        int width  = disp->monitors[i].width;
        int height = disp->monitors[i].height;

        /* Clamp to the allowed range and round down to a multiple of 16 (RDP
         * requires even monitor widths; mod-16 also avoids H.264 macroblock
         * padding artifacts along the bottom/right edges) */
        if (width  > GUAC_RDP_DISP_MAX_SIZE) width  = GUAC_RDP_DISP_MAX_SIZE;
        if (height > GUAC_RDP_DISP_MAX_SIZE) height = GUAC_RDP_DISP_MAX_SIZE;
        width  -= width  % 16;
        height -= height % 16;
        if (width  < GUAC_RDP_DISP_MIN_SIZE) width  = GUAC_RDP_DISP_MIN_SIZE;
        if (height < GUAC_RDP_DISP_MIN_SIZE) height = GUAC_RDP_DISP_MIN_SIZE;

        disp->monitors[i].width  = width;
        disp->monitors[i].height = height;
        disp->monitors[i].left   = left;

        left += width;
        if (height > max_height) max_height = height;

    }

    /* The combined desktop is the bounding box of all monitors */
    disp->requested_width  = left;
    disp->requested_height = max_height;

}

/**
 * Publishes the current monitor layout to the connected client as a JSON
 * "multimon-layout" parameter on the default layer, so a multi-monitor client
 * can split the combined framebuffer into per-monitor windows.
 */
static void guac_rdp_disp_publish_layout(guac_rdp_disp* disp) {

    guac_client* client = disp->client;

    if (disp->monitor_count <= 0)
        return;

    char json[GUAC_RDP_MULTIMON_LAYOUT_SIZE];
    int pos = 0;

    pos += snprintf(json + pos, sizeof(json) - pos, "{");
    for (int i = 0; i < disp->monitor_count && pos < (int) sizeof(json) - 1; i++) {
        pos += snprintf(json + pos, sizeof(json) - pos,
                "%s\"%d\":{\"left\":%d,\"top\":0,\"width\":%d,\"height\":%d}",
                (i ? "," : ""), i, disp->monitors[i].left,
                disp->monitors[i].width, disp->monitors[i].height);
    }
    if (pos < (int) sizeof(json) - 1)
        snprintf(json + pos, sizeof(json) - pos, "}");

    guac_protocol_send_set(client->socket, GUAC_DEFAULT_LAYER,
            GUAC_PROTOCOL_LAYER_PARAMETER_MULTIMON_LAYOUT, json);
    guac_socket_flush(client->socket);

    guac_client_log(client, GUAC_LOG_DEBUG,
            "multimon-layout published (%d monitor(s)): %s",
            disp->monitor_count, json);

}

void guac_rdp_disp_set_monitor(guac_rdp_disp* disp, guac_rdp_settings* settings,
        freerdp* rdp_inst, int index, int width, int height) {

    if (disp == NULL)
        return;

    /* Number of monitors permitted (primary plus configured secondaries),
     * capped at the number of heads supported */
    int max_monitors = settings->max_secondary_monitors + 1;
    if (max_monitors > GUAC_RDP_MAX_MONITORS)
        max_monitors = GUAC_RDP_MAX_MONITORS;

    /* Ensure the primary monitor exists before any secondary is referenced */
    if (disp->monitor_count < 1)
        disp->monitor_count = 1;

    /* A positive size adds or updates the monitor at the given index */
    if (width > 0 && height > 0) {

        /* Ignore out-of-range indexes and refuse to create a gap in the
         * (contiguous) layout */
        if (index < 0 || index >= max_monitors || index > disp->monitor_count)
            return;

        disp->monitors[index].width  = width;
        disp->monitors[index].height = height;

        /* Grow the active count if this request adds a new monitor */
        if (index == disp->monitor_count)
            disp->monitor_count = index + 1;

    }

    /* A non-positive size removes the secondary monitor at the given index,
     * shifting any monitors to its right down to keep the layout contiguous.
     * The primary monitor (index 0) cannot be removed. */
    else {

        if (index <= 0 || index >= disp->monitor_count)
            return;

        for (int i = index; i < disp->monitor_count - 1; i++)
            disp->monitors[i] = disp->monitors[i + 1];

        disp->monitor_count--;

    }

    guac_rdp_disp_recalc(disp);

    /* Send the updated layout to the server (and republish to the client) */
    guac_rdp_disp_update_size(disp, settings, rdp_inst);

}

void guac_rdp_disp_update_size(guac_rdp_disp* disp,
        guac_rdp_settings* settings, freerdp* rdp_inst) {

    int width = disp->requested_width;
    int height = disp->requested_height;

    /* Do not update size if no requests have been received */
    if (width == 0 || height == 0)
        return;

    guac_timestamp now = guac_timestamp_current();

    /* Limit display update frequency */
    if (now - disp->last_request <= GUAC_RDP_DISP_UPDATE_INTERVAL)
        return;

    /* Do NOT send requests unless the size will change */
    if (rdp_inst != NULL
            && width == guac_rdp_get_width(rdp_inst)
            && height == guac_rdp_get_height(rdp_inst))
        return;

    disp->last_request = now;

    if (settings->resize_method == GUAC_RESIZE_RECONNECT) {

        /* Update settings with new dimensions */
        settings->width = width;
        settings->height = height;

        /* Signal reconnect */
        disp->reconnect_needed = 1;

    }

    else if (settings->resize_method == GUAC_RESIZE_DISPLAY_UPDATE) {

        /* Multi-monitor: send the full client-requested monitor layout and
         * republish it to the client so it can split the combined framebuffer */
        if (disp->monitor_count > 1) {

            int count = disp->monitor_count;
            if (count > GUAC_RDP_MAX_MONITORS)
                count = GUAC_RDP_MAX_MONITORS;

            DISPLAY_CONTROL_MONITOR_LAYOUT monitors[GUAC_RDP_MAX_MONITORS];
            for (int i = 0; i < count; i++) {
                monitors[i] = (DISPLAY_CONTROL_MONITOR_LAYOUT) {
                    .Flags  = (i == 0) ? 0x1 : 0x0, /* PRIMARY on monitor 0 */
                    .Left = disp->monitors[i].left,
                    .Top = 0,
                    .Width  = disp->monitors[i].width,
                    .Height = disp->monitors[i].height,
                    .PhysicalWidth = 0,
                    .PhysicalHeight = 0,
                    .Orientation = 0,
                    .DesktopScaleFactor = 0,
                    .DeviceScaleFactor = 0
                };
            }

            if (disp->disp != NULL) {
                guac_client* client = disp->client;
                guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
                pthread_mutex_lock(&(rdp_client->message_lock));
                disp->disp->SendMonitorLayout(disp->disp, count, monitors);
                pthread_mutex_unlock(&(rdp_client->message_lock));
            }

            guac_rdp_disp_publish_layout(disp);

        }

        /* Single monitor */
        else {
            DISPLAY_CONTROL_MONITOR_LAYOUT monitors[1] = {{
                .Flags  = 0x1, /* DISPLAYCONTROL_MONITOR_PRIMARY */
                .Left = 0,
                .Top = 0,
                .Width  = width,
                .Height = height,
                .PhysicalWidth = 0,
                .PhysicalHeight = 0,
                .Orientation = 0,
                .DesktopScaleFactor = 0,
                .DeviceScaleFactor = 0
            }};

            /* Send display update notification if display channel is connected */
            if (disp->disp != NULL) {

                guac_client* client = disp->client;
                guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;

                pthread_mutex_lock(&(rdp_client->message_lock));
                disp->disp->SendMonitorLayout(disp->disp, 1, monitors);
                pthread_mutex_unlock(&(rdp_client->message_lock));

            }
        }

    }

}

int guac_rdp_disp_reconnect_needed(guac_rdp_disp* disp) {
    guac_rdp_client* rdp_client = (guac_rdp_client*) disp->client->data;

    /* Do not reconnect if files are open. */
    if (rdp_client->filesystem != NULL
            && rdp_client->filesystem->open_files > 0)
        return 0;

    /* Do not reconnect if an active print job is present */
    if (rdp_client->active_job != NULL)
        return 0;
    
    
    return disp->reconnect_needed;
}

void guac_rdp_disp_reconnect_complete(guac_rdp_disp* disp) {
    disp->reconnect_needed = 0;
    disp->last_request = guac_timestamp_current();
}

