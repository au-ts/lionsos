/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <string.h>
#include <lions/firewall/ap_protocol.h>

static bool printable(const uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        if (data[i] < 0x20 || data[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

static bool country_code(const uint8_t country[2])
{
    return country[0] >= 'A' && country[0] <= 'Z' && country[1] >= 'A' && country[1] <= 'Z';
}

// The console is a byte stream. SLIP delimiters let us skip a partial frame if the guest restarts.
#define END 0xc0
#define ESC 0xdb
#define ESC_END 0xdc
#define ESC_ESC 0xdd

static size_t payload_size(uint8_t type)
{
    switch (type) {
    case AP_MSG_GET_CAPABILITIES:
        return 2;
    case AP_MSG_APPLY_CONFIG:
        return sizeof(ap_config_t);
    case AP_MSG_GET_CAPABILITIES | AP_REPLY:
        return sizeof(ap_capabilities_response_t);
    case AP_MSG_APPLY_CONFIG | AP_REPLY:
        return sizeof(ap_apply_response_t);
    case AP_MSG_STOP | AP_REPLY:
        return sizeof(uint16_t);
    case AP_MSG_GET_STATE | AP_REPLY:
        return sizeof(ap_state_response_t);
    case AP_MSG_GET_STATE:
    case AP_MSG_STOP:
    case AP_MSG_PING:
    case AP_MSG_PING | AP_REPLY:
        return 0;
    default:
        return SIZE_MAX;
    }
}

size_t ap_encode(const ap_message_t *message, uint8_t frame[AP_FRAME_SIZE])
{
    size_t size = payload_size(message->type);
    if (size == SIZE_MAX) {
        return 0;
    }
    size_t n = 0;
    frame[n++] = END;
    frame[n++] = message->type;
    const uint8_t *payload = (const uint8_t *)&message->data;
    for (size_t i = 0; i < size; i++) {
        uint8_t byte = payload[i];
        if (byte == END || byte == ESC) {
            frame[n++] = ESC;
            byte = byte == END ? ESC_END : ESC_ESC;
        }
        frame[n++] = byte;
    }
    frame[n++] = END;
    return n;
}

bool ap_decode(ap_decoder_t *decoder, uint8_t byte, ap_message_t *message)
{
    if (byte == END) {
        size_t n = decoder->length;
        bool escaped = decoder->escaped;
        decoder->length = 0;
        decoder->escaped = false;
        if (!n || n > sizeof(decoder->bytes) || escaped || payload_size(decoder->bytes[0]) != n - 1) {
            return false;
        }
        message->type = decoder->bytes[0];
        memcpy(&message->data, decoder->bytes + 1, n - 1);
        return true;
    }
    if (decoder->length >= sizeof(decoder->bytes)) {
        decoder->length = sizeof(decoder->bytes) + 1;
    } else if (decoder->escaped) {
        decoder->escaped = false;
        if (byte != ESC_END && byte != ESC_ESC) {
            decoder->length = sizeof(decoder->bytes) + 1;
        } else {
            decoder->bytes[decoder->length++] = byte == ESC_END ? END : ESC;
        }
    } else if (byte == ESC) {
        decoder->escaped = true;
    } else {
        decoder->bytes[decoder->length++] = byte;
    }
    return false;
}

static bool channel_valid(uint8_t band, uint8_t channel)
{
    return band == AP_BAND_2GHZ ? channel >= 1 && channel <= 13
                                : band == AP_BAND_5GHZ && channel >= 32 && channel <= 177;
}

const ap_radio_option_t *ap_find_option(const ap_capabilities_t *caps, const ap_settings_t *settings)
{
    for (size_t i = 0; i < caps->option_count; i++) {
        const ap_radio_option_t *option = &caps->options[i];
        if (option->band == settings->band && option->channel == settings->channel
            && option->width == settings->width) {
            return option;
        }
    }
    return NULL;
}

bool ap_validate_capabilities(const ap_capabilities_t *caps)
{
    if (!country_code(caps->country) || !caps->option_count || caps->option_count > AP_MAX_RADIO_OPTIONS) {
        return false;
    }
    for (size_t i = 0; i < caps->option_count; i++) {
        const ap_radio_option_t *option = &caps->options[i];
        if (!channel_valid(option->band, option->channel) || !channel_valid(option->band, option->center_channel)
            || option->width >= AP_WIDTH_COUNT || (option->band == AP_BAND_2GHZ && option->width == AP_WIDTH_80)) {
            return false;
        }
    }
    return true;
}

bool ap_validate_config(const ap_config_t *config, const ap_capabilities_t *caps)
{
    const ap_settings_t *settings = &config->settings;
    if (settings->radio_enabled > 1 || !country_code(settings->country) || !settings->ssid_len
        || settings->ssid_len > AP_SSID_MAX_LEN || !printable(settings->ssid, settings->ssid_len)
        || config->passphrase_len > AP_PASSPHRASE_MAX_LEN || !printable(config->passphrase, config->passphrase_len)
        || (config->passphrase_len && config->passphrase_len < 8)) {
        return false;
    }
    return !settings->radio_enabled
        || (config->passphrase_len >= 8 && channel_valid(settings->band, settings->channel)
            && settings->width < AP_WIDTH_COUNT && (!caps || ap_find_option(caps, settings)));
}

static bool valid_status(const ap_status_t *status)
{
    return status->state <= AP_STATE_FAILED && status->band < AP_BAND_COUNT && status->width < AP_WIDTH_COUNT
        && status->ssid_len <= AP_SSID_MAX_LEN && printable(status->ssid, status->ssid_len);
}

bool ap_status_matches(const ap_status_t *status, const ap_config_t *config, const ap_capabilities_t *caps)
{
    const ap_settings_t *settings = &config->settings;
    if (!valid_status(status)) {
        return false;
    }
    if (!settings->radio_enabled) {
        return status->state == AP_STATE_DOWN;
    }
    ap_settings_t observed = *settings;
    observed.width = status->width;
    return status->state == AP_STATE_ENABLED && (status->flags & AP_STATUS_IDENTITY_VALID)
        && status->freq_mhz == (status->band == AP_BAND_2GHZ ? 2407 : 5000) + 5 * status->channel
        && status->band == settings->band && status->channel == settings->channel && status->width <= settings->width
        && status->ssid_len == settings->ssid_len && !memcmp(status->ssid, settings->ssid, settings->ssid_len)
        && !memcmp(status->country, settings->country, 2) && ap_find_option(caps, &observed);
}

bool ap_validate_state(const ap_state_response_t *state)
{
    return state->result <= AP_RESULT_INTERNAL && valid_status(&state->status)
        && state->station_valid <= AP_MAX_STATIONS && state->station_valid <= state->status.station_count
        && (state->status.state == AP_STATE_ENABLED || !state->status.station_count);
}
