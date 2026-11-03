/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <string.h>
#include "ap_controller.h"

#define NS_PER_SECOND 1000000000ULL

ap_state_t ap_state;
static ap_config_t confirmed;
static ap_config_t target;
static uint8_t request;
static uint64_t deadline;
static bool sent;
static bool apply_after_discovery;
static bool stopping;
static bool refresh;

static void transmit(void)
{
    ap_message_t message = { .type = request };
    if (request == AP_MSG_GET_CAPABILITIES) {
        memcpy(message.data.country, confirmed.settings.country, 2);
    } else if (request == AP_MSG_APPLY_CONFIG) {
        message.data.config = target;
    }
    sent = ap_control_send(&message);
}

static void begin(uint8_t type, uint64_t now)
{
    request = type;
    unsigned seconds = type == AP_MSG_APPLY_CONFIG ? 45 : type == AP_MSG_GET_STATE ? 2 : 4;
    deadline = now + seconds * NS_PER_SECOND;
    transmit();
}

static void close_port(void)
{
    ap_control_set_gate(false);
    ap_state.flags &= ~AP_SHARED_PORT_ENABLED;
    ap_state.flags |= AP_SHARED_STATE_STALE | AP_SHARED_BUSY;
    ap_state.station_valid = 0;
}

static void stop(uint64_t now)
{
    close_port();
    stopping = true;
    apply_after_discovery = false;
    begin(AP_MSG_STOP, now);
}

static void fail(uint16_t result, uint64_t now)
{
    ap_state.operation = AP_OP_FAILED;
    ap_state.last_result = result;
    stop(now);
}

static void apply(uint64_t now)
{
    ap_state.operation = AP_OP_PENDING;
    ap_state.last_result = AP_RESULT_OK;
    if (target.settings.radio_enabled) {
        close_port();
        begin(AP_MSG_APPLY_CONFIG, now);
    } else {
        stop(now);
    }
}

void ap_controller_init(const ap_config_t *initial, uint64_t now)
{
    confirmed = *initial;
    target = *initial;
    ap_state.config = initial->settings;
    ap_state.operation = AP_OP_PENDING;
    close_port();
    apply_after_discovery = true;
    begin(AP_MSG_GET_CAPABILITIES, now);
}

uint64_t ap_controller_deadline(void)
{
    return request ? deadline : 0;
}

void ap_controller_tick(uint64_t now)
{
    if (!request) {
        if (refresh && (ap_state.flags & AP_SHARED_CAPABILITIES_VALID)) {
            refresh = false;
            begin(AP_MSG_GET_STATE, now);
        }
    } else if (now >= deadline) {
        ap_state.control_result = AP_RESULT_TIMEOUT;
        if (request == AP_MSG_APPLY_CONFIG) {
            fail(AP_RESULT_TIMEOUT, now);
        } else if (request == AP_MSG_GET_STATE) {
            // Leave a working port open if we only lost a status update.
            ap_state.flags |= AP_SHARED_STATE_STALE | AP_SHARED_BUSY;
            refresh = true;
            begin(AP_MSG_PING, now);
        } else {
            begin(request, now);
        }
    } else if (!sent) {
        transmit();
    }
}

static void record_status(const ap_status_t *status, uint64_t now)
{
    ap_state.status = *status;
    ap_state.fetched_ns = now;
    ap_state.flags |= AP_SHARED_STATE_VALID;
    ap_state.flags &= ~AP_SHARED_STATE_STALE;
}

void ap_controller_response(const ap_message_t *message, uint64_t now)
{
    if (!request || !sent || message->type != (request | AP_REPLY)) {
        return;
    }
    if (now >= deadline && (request == AP_MSG_APPLY_CONFIG || request == AP_MSG_GET_STATE)) {
        ap_controller_tick(now);
        return;
    }

    switch (request) {
    case AP_MSG_STOP: {
        if (message->data.result == AP_RESULT_OK) {
            ap_status_t down = { .state = AP_STATE_DOWN };
            record_status(&down, now);
            if (ap_state.operation != AP_OP_FAILED) {
                confirmed = target;
                ap_state.config = confirmed.settings;
                ap_state.operation = AP_OP_DISABLED;
            }
        } else if (ap_state.operation != AP_OP_FAILED) {
            ap_state.operation = AP_OP_FAILED;
            ap_state.last_result = AP_RESULT_HOSTAPD_FAILED;
        }
        // The guest handles the console in order. Once discovery replies, all earlier
        // apply and stop replies have passed, including any retries.
        begin(AP_MSG_GET_CAPABILITIES, now);
        return;
    }
    case AP_MSG_PING:
        begin(AP_MSG_GET_CAPABILITIES, now);
        return;
    case AP_MSG_GET_CAPABILITIES: {
        const ap_capabilities_response_t *reply = &message->data.discovery;
        if (reply->result != AP_RESULT_OK || !ap_validate_capabilities(&reply->capabilities)
            || memcmp(reply->capabilities.country, confirmed.settings.country, 2)) {
            ap_state.control_result = AP_RESULT_UNAVAILABLE;
            return;
        }
        ap_state.capabilities = reply->capabilities;
        ap_state.flags |= AP_SHARED_CAPABILITIES_VALID;
        stopping = false;
        if (apply_after_discovery) {
            apply_after_discovery = false;
            if (!ap_validate_config(&target, &ap_state.capabilities)) {
                fail(AP_RESULT_UNSUPPORTED, now);
            } else {
                apply(now);
            }
            return;
        }
        break;
    }
    case AP_MSG_APPLY_CONFIG: {
        const ap_apply_response_t *reply = &message->data.apply;
        if (reply->result != AP_RESULT_OK || !ap_status_matches(&reply->status, &target, &ap_state.capabilities)) {
            fail(reply->result == AP_RESULT_OK ? AP_RESULT_INVALID_MESSAGE : reply->result, now);
            return;
        }
        if (!ap_control_set_gate(true)) {
            fail(AP_RESULT_INTERNAL, now);
            return;
        }
        ap_state.flags |= AP_SHARED_PORT_ENABLED;
        record_status(&reply->status, now);
        confirmed = target;
        ap_state.config = confirmed.settings;
        ap_state.operation = AP_OP_SUCCEEDED;
        ap_state.last_result = AP_RESULT_OK;
        break;
    }
    case AP_MSG_GET_STATE: {
        const ap_state_response_t *reply = &message->data.state;
        if (reply->result != AP_RESULT_OK || !ap_validate_state(reply)) {
            ap_state.flags |= AP_SHARED_STATE_STALE;
            ap_state.control_result = AP_RESULT_UNAVAILABLE;
            request = 0;
            return;
        }
        bool expected = (ap_state.flags & AP_SHARED_PORT_ENABLED)
                      ? ap_status_matches(&reply->status, &confirmed, &ap_state.capabilities)
                      : reply->status.state != AP_STATE_ENABLED;
        if (!expected) {
            fail(AP_RESULT_UNAVAILABLE, now);
            return;
        }
        record_status(&reply->status, now);
        ap_state.station_valid = reply->station_valid;
        memcpy(ap_state.stations, reply->stations, reply->station_valid * sizeof(ap_station_t));
        break;
    }
    }
    ap_state.flags &= ~AP_SHARED_BUSY;
    ap_state.control_result = AP_RESULT_OK;
    request = 0;
    ap_controller_tick(now);
}

unsigned ap_controller_set(ap_config_t *config, uint64_t now)
{
    if (!(ap_state.flags & AP_SHARED_CAPABILITIES_VALID)) {
        return WIFI_PP_UNAVAILABLE;
    }
    if (ap_state.flags & AP_SHARED_BUSY) {
        return WIFI_PP_BUSY;
    }
    if (memcmp(config->settings.country, confirmed.settings.country, 2)) {
        return WIFI_PP_INVALID;
    }
    if (!config->passphrase_len) {
        config->passphrase_len = confirmed.passphrase_len;
        memcpy(config->passphrase, confirmed.passphrase, sizeof(config->passphrase));
    }
    if (!ap_validate_config(config, &ap_state.capabilities)) {
        return WIFI_PP_INVALID;
    }
    target = *config;
    apply(now);
    return WIFI_PP_OK;
}

void ap_controller_disable(uint64_t now)
{
    if (stopping && ap_state.operation != AP_OP_FAILED) {
        return;
    }
    target = confirmed;
    target.settings.radio_enabled = false;
    if (!stopping) {
        apply(now);
    } else {
        ap_state.operation = AP_OP_PENDING;
        ap_state.last_result = AP_RESULT_OK;
        // If the recovery stop already replied, finish discovery before sending another.
        apply_after_discovery = request == AP_MSG_GET_CAPABILITIES;
    }
}

void ap_controller_refresh(uint64_t now)
{
    if (request != AP_MSG_GET_STATE) {
        refresh = true;
        ap_controller_tick(now);
    }
}
