/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AP_SSID_MAX_LEN 32
#define AP_PASSPHRASE_MAX_LEN 63
#define AP_MAX_STATIONS 16
#define AP_MAX_RADIO_OPTIONS 64
#define AP_BAND_COUNT 2

enum ap_msg_type {
    AP_MSG_GET_CAPABILITIES = 1,
    AP_MSG_APPLY_CONFIG,
    AP_MSG_GET_STATE,
    AP_MSG_STOP,
    AP_MSG_PING,
    AP_REPLY = 0x80,
};
enum ap_result {
    AP_RESULT_OK,
    AP_RESULT_INVALID_MESSAGE,
    AP_RESULT_INVALID_CONFIG,
    AP_RESULT_UNSUPPORTED,
    AP_RESULT_UNAVAILABLE,
    AP_RESULT_TIMEOUT,
    AP_RESULT_HOSTAPD_FAILED,
    AP_RESULT_INTERNAL,
};
enum ap_band { AP_BAND_2GHZ, AP_BAND_5GHZ };
enum ap_width { AP_WIDTH_20, AP_WIDTH_40, AP_WIDTH_80, AP_WIDTH_COUNT };
enum ap_state_value { AP_STATE_DOWN, AP_STATE_STARTING, AP_STATE_ENABLED, AP_STATE_FAILED };
#define AP_STATUS_IDENTITY_VALID 1U
#define AP_STATUS_TRUNCATED 2U
#define AP_STATION_SIGNAL_VALID 1U
#define AP_STATION_RX_BYTES_VALID 2U
#define AP_STATION_TX_BYTES_VALID 4U

typedef struct ap_settings {
    uint8_t country[2];
    uint8_t band;
    uint8_t channel;
    uint8_t width;
    uint8_t radio_enabled;
    uint8_t ssid_len;
    uint8_t ssid[AP_SSID_MAX_LEN];
} ap_settings_t;

typedef struct ap_config {
    ap_settings_t settings;
    uint8_t passphrase_len;
    uint8_t passphrase[AP_PASSPHRASE_MAX_LEN];
} ap_config_t;

typedef struct ap_radio_option {
    uint8_t band;
    uint8_t channel;
    uint8_t width;
    uint8_t center_channel;
} ap_radio_option_t;

typedef struct ap_capabilities {
    uint8_t country[2];
    uint16_t option_count;
    ap_radio_option_t options[AP_MAX_RADIO_OPTIONS];
} ap_capabilities_t;

typedef struct ap_station {
    uint8_t mac[6];
    int8_t signal_dbm;
    uint8_t flags;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
} ap_station_t;

typedef struct ap_status {
    uint32_t ap_uptime_s;
    uint16_t freq_mhz;
    uint16_t station_count;
    uint16_t last_error_code;
    uint8_t state;
    uint8_t band;
    uint8_t channel;
    uint8_t width;
    uint8_t ssid_len;
    uint8_t flags;
    uint8_t bssid[6];
    uint8_t country[2];
    uint8_t ssid[AP_SSID_MAX_LEN];
} ap_status_t;

typedef struct ap_capabilities_response {
    uint16_t result;
    ap_capabilities_t capabilities;
} ap_capabilities_response_t;

typedef struct ap_apply_response {
    uint16_t result;
    ap_status_t status;
} ap_apply_response_t;

typedef struct ap_state_response {
    uint16_t result;
    uint16_t station_valid;
    ap_status_t status;
    ap_station_t stations[AP_MAX_STATIONS];
} ap_state_response_t;

typedef struct ap_message {
    uint8_t type;
    union {
        uint16_t result;
        uint8_t country[2];
        ap_config_t config;
        ap_capabilities_response_t discovery;
        ap_apply_response_t apply;
        ap_state_response_t state;
    } data;
} ap_message_t;

#define AP_MESSAGE_SIZE (1 + sizeof(((ap_message_t *)0)->data))
#define AP_FRAME_SIZE (2 + 2 * AP_MESSAGE_SIZE)

typedef struct ap_decoder {
    uint8_t bytes[AP_MESSAGE_SIZE];
    size_t length;
    bool escaped;
} ap_decoder_t;

size_t ap_encode(const ap_message_t *message, uint8_t frame[AP_FRAME_SIZE]);
bool ap_decode(ap_decoder_t *decoder, uint8_t byte, ap_message_t *message);
bool ap_validate_capabilities(const ap_capabilities_t *caps);
bool ap_validate_config(const ap_config_t *config, const ap_capabilities_t *caps);
bool ap_validate_state(const ap_state_response_t *state);
bool ap_status_matches(const ap_status_t *status, const ap_config_t *config, const ap_capabilities_t *caps);
const ap_radio_option_t *ap_find_option(const ap_capabilities_t *caps, const ap_settings_t *settings);
