/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define WIFI_LINK_SET_ENABLED 0

typedef struct wifi_link_direction {
    uint64_t packets;
    uint64_t bytes;
    uint64_t invalid;
    uint64_t no_buffer;
    uint64_t disabled;
    uint32_t queue_hwm;
} wifi_link_direction_t;

typedef struct wifi_link_stats {
    bool enabled;
    uint64_t queue_errors;
    wifi_link_direction_t rx;
    wifi_link_direction_t tx;
} wifi_link_stats_t;
