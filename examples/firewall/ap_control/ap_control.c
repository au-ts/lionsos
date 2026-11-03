/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <microkit.h>
#include <string.h>
#include <sddf/serial/queue.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <lions/firewall/config.h>
#include "ap_controller.h"

#define INITIAL_SSID "LionsOS"
#define INITIAL_PASSPHRASE "password123"

__attribute__((__section__(".fw_ap_control_config"))) fw_ap_control_config_t config;
__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;

static const ap_config_t initial_config = {
    .settings = {
        .country = { 'A', 'U' },
        .band = AP_BAND_5GHZ,
        .channel = 36,
        .width = AP_WIDTH_80,
        .radio_enabled = true,
        .ssid_len = sizeof(INITIAL_SSID) - 1,
        .ssid = INITIAL_SSID,
    },
    .passphrase_len = sizeof(INITIAL_PASSPHRASE) - 1,
    .passphrase = INITIAL_PASSPHRASE,
};

static serial_queue_handle_t rx;
static serial_queue_handle_t tx;
static ap_decoder_t decoder;
static uint32_t rx_head;
static uint32_t tx_tail;

static uint64_t now(void)
{
    return sddf_timer_time_now(timer_config.driver_id);
}

bool ap_control_send(const ap_message_t *message)
{
    uint8_t frame[AP_FRAME_SIZE];
    size_t length = ap_encode(message, frame);
    uint32_t used = tx_tail - load_acquire_32(&tx.queue->head);
    if (used > tx.capacity || length > tx.capacity - used) {
        serial_request_consumer_signal(&tx);
        used = tx_tail - load_acquire_32(&tx.queue->head);
        if (used > tx.capacity || length > tx.capacity - used) {
            return false;
        }
        serial_cancel_consumer_signal(&tx);
    }

    // The VMM can write the queue metadata. Keep our own indices when copying bytes.
    for (size_t i = 0; i < length; i++) {
        tx.data_region[tx_tail++ % tx.capacity] = frame[i];
    }
    serial_update_shared_tail(&tx, tx_tail);
    microkit_notify(config.transport.ch);
    return true;
}

bool ap_control_set_gate(bool enabled)
{
    microkit_mr_set(0, enabled);
    microkit_ppcall(config.link_ch, microkit_msginfo_new(WIFI_LINK_SET_ENABLED, 1));
    return microkit_mr_get(0) == 0;
}

static void arm_timer(void)
{
    uint64_t deadline = ap_controller_deadline();
    if (deadline) {
        uint64_t time = now();
        sddf_timer_set_timeout(timer_config.driver_id, deadline > time ? deadline - time : 1);
    }
}

void init(void)
{
    serial_queue_init(&rx, config.transport.rx_queue.vaddr, config.transport.rx_data.size,
                      config.transport.rx_data.vaddr);
    serial_queue_init(&tx, config.transport.tx_queue.vaddr, config.transport.tx_data.size,
                      config.transport.tx_data.vaddr);
    ap_controller_init(&initial_config, now());
    arm_timer();
}

void notified(microkit_channel ch)
{
    if (ch == config.transport.ch) {
        uint32_t available = load_acquire_32(&rx.queue->tail) - rx_head;
        if (available <= rx.capacity) {
            for (uint32_t i = 0; i < available; i++) {
                ap_message_t message;
                uint8_t byte = rx.data_region[rx_head++ % rx.capacity];
                if (ap_decode(&decoder, byte, &message)) {
                    ap_controller_response(&message, now());
                }
            }
            serial_update_shared_head(&rx, rx_head);
        }
        if (serial_require_consumer_signal(&rx)) {
            serial_cancel_consumer_signal(&rx);
            microkit_notify(config.transport.ch);
        }
    }
    ap_controller_tick(now());
    arm_timer();
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    unsigned result = WIFI_PP_INVALID;
    if (ch == config.webserver_ch) {
        switch (microkit_msginfo_get_label(msginfo)) {
        case WIFI_CONFIG_SET:
            if (microkit_msginfo_get_count(msginfo) == AP_CONFIG_MR_COUNT) {
                ap_config_ipc_t request;
                for (size_t i = 0; i < AP_CONFIG_MR_COUNT; i++) {
                    request.words[i] = microkit_mr_get(i);
                }
                result = ap_controller_set(&request.config, now());
            }
            break;
        case WIFI_DISABLE:
            ap_controller_disable(now());
            result = WIFI_PP_OK;
            break;
        case WIFI_REFRESH:
            ap_controller_refresh(now());
            // fall through
        case WIFI_GET_CONFIG:
            // Only the webserver calls here, so it can finish reading before the next copy.
            *(ap_state_t *)config.state.vaddr = ap_state;
            result = WIFI_PP_OK;
            break;
        }
    }
    arm_timer();
    return microkit_msginfo_new(result, 0);
}
