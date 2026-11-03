/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once
#include <lions/firewall/ap_protocol.h>
#include <lions/firewall/wifi_link.h>

enum fw_wifi_pp_type { WIFI_REFRESH, WIFI_CONFIG_SET, WIFI_DISABLE, WIFI_GET_CONFIG };
enum fw_wifi_pp_result { WIFI_PP_OK, WIFI_PP_INVALID, WIFI_PP_BUSY, WIFI_PP_UNAVAILABLE };
enum ap_operation_state { AP_OP_IDLE, AP_OP_PENDING, AP_OP_SUCCEEDED, AP_OP_FAILED, AP_OP_DISABLED };
#define AP_SHARED_CAPABILITIES_VALID 1U
#define AP_SHARED_STATE_VALID 2U
#define AP_SHARED_STATE_STALE 4U
#define AP_SHARED_PORT_ENABLED 8U
#define AP_SHARED_BUSY 16U

// An empty passphrase means to keep the last one.
#define AP_CONFIG_MR_COUNT ((sizeof(ap_config_t) + sizeof(uint64_t) - 1) / sizeof(uint64_t))
typedef union ap_config_ipc {
    uint64_t words[AP_CONFIG_MR_COUNT];
    ap_config_t config;
} ap_config_ipc_t;

typedef struct ap_state {
    uint32_t flags;
    uint64_t fetched_ns;
    uint16_t operation;
    uint16_t last_result;
    uint16_t station_valid;
    uint16_t control_result;
    ap_settings_t config;
    ap_capabilities_t capabilities;
    ap_status_t status;
    ap_station_t stations[AP_MAX_STATIONS];
} ap_state_t;

_Static_assert(sizeof(ap_state_t) <= 4096, "AP published region bound");
