/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <stdio.h>
#include <string.h>
#include "ap_radio.h"

#define WIDTH_20 1U
#define WIDTH_PLUS 2U
#define WIDTH_MINUS 4U
#define WIDTH_80 8U

typedef struct radio_channel {
    bool blocked;
    uint8_t widths;
} radio_channel_t;

static const uint8_t channels_5ghz[] = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };

static unsigned frequency(uint8_t band, unsigned channel)
{
    return (band == AP_BAND_2GHZ ? 2407 : 5000) + channel * 5;
}

static void parse_channels(char *text, radio_channel_t channels[2][256])
{
    radio_channel_t *entry = NULL;
    char *save;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned mhz, channel;
        if (strstr(line, "MHz [")) {
            entry = NULL;
            if (sscanf(line, " * %u MHz [%u]", &mhz, &channel) == 2 && channel < 256) {
                uint8_t band = mhz < 3000 ? AP_BAND_2GHZ : AP_BAND_5GHZ;
                if (mhz == frequency(band, channel)) {
                    entry = &channels[band][channel];
                    entry->blocked = strstr(line, "disabled") != NULL;
                }
            }
        } else if (entry) {
            if (strstr(line, "No IR") || strstr(line, "Passive scan") || strstr(line, "No IBSS")
                || strstr(line, "Radar detection")) {
                entry->blocked = true;
            }
            if (strstr(line, "Channel widths:")) {
                entry->widths = (strstr(line, " 20MHz") ? WIDTH_20 : 0) | (strstr(line, " HT40+") ? WIDTH_PLUS : 0)
                              | (strstr(line, " HT40-") ? WIDTH_MINUS : 0) | (strstr(line, " VHT80") ? WIDTH_80 : 0);
            }
        }
    }
}

static void parse_he_bands(char *text, bool supported[2])
{
    unsigned band = 0;
    char *save;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (sscanf(line, " Band %u:", &band) == 1) {
            continue;
        }
        if (band >= 1 && band <= 2 && strstr(line, "HE Iftypes:") && strstr(line, "AP")) {
            supported[band - 1] = true;
        }
    }
}

static bool block_available(const radio_channel_t channels[2][256], uint8_t band, uint8_t width, uint8_t center)
{
    // A wide channel occupies two or four adjacent 20 MHz channels.
    int count = 1 << width;
    int first = center - 2 * (count - 1);
    for (int i = 0; i < count; i++) {
        int member = first + i * 4;
        if (member < 1 || member >= 256 || (band == AP_BAND_2GHZ && member > 13)) {
            return false;
        }
        const radio_channel_t *entry = &channels[band][member];
        unsigned required = WIDTH_20;
        if (width >= AP_WIDTH_40) {
            required |= i % 2 ? WIDTH_MINUS : WIDTH_PLUS;
        }
        if (width == AP_WIDTH_80) {
            required |= WIDTH_80;
        }
        if (entry->blocked || (entry->widths & required) != required) {
            return false;
        }
    }
    return true;
}

bool ap_radio_options(ap_capabilities_t *caps, const uint8_t country[2], char *channel_text, char *information)
{
    radio_channel_t channels[2][256] = { 0 };
    bool he[2] = { false };
    memset(caps, 0, sizeof(*caps));
    parse_channels(channel_text, channels);
    parse_he_bands(information, he);
    memcpy(caps->country, country, 2);
    for (uint8_t band = AP_BAND_2GHZ; band <= AP_BAND_5GHZ; band++) {
        if (!he[band]) {
            continue;
        }
        size_t count = band == AP_BAND_2GHZ ? 13 : sizeof(channels_5ghz);
        for (size_t i = 0; i < count; i++) {
            uint8_t channel = band == AP_BAND_2GHZ ? i + 1 : channels_5ghz[i];
            for (uint8_t width = AP_WIDTH_20; width <= AP_WIDTH_80; width++) {
                if ((band == AP_BAND_2GHZ && width == AP_WIDTH_80) || (channel == 165 && width != AP_WIDTH_20)) {
                    continue;
                }
                uint8_t center = channel;
                if (width == AP_WIDTH_40) {
                    center = band == AP_BAND_2GHZ || i % 2 == 0 ? channel + 2 : channel - 2;
                } else if (width == AP_WIDTH_80) {
                    center = i < 4 ? 42 : 155;
                }
                bool allowed = block_available(channels, band, width, center);
                if (!allowed && band == AP_BAND_2GHZ && width == AP_WIDTH_40 && channel >= 5) {
                    center = channel - 2;
                    allowed = block_available(channels, band, width, center);
                }
                if (allowed) {
                    if (caps->option_count == AP_MAX_RADIO_OPTIONS) {
                        return false;
                    }
                    caps->options[caps->option_count++] = (ap_radio_option_t) { band, channel, width, center };
                }
            }
        }
    }
    return caps->option_count != 0;
}
