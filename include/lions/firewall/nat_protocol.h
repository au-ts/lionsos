/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

/* PP call parameters for webserver to enable/disable NAT on a Tx virtualiser */
typedef enum fw_nat_pp_type {
    NAT_SET_ENABLED = 0,
} fw_nat_pp_type_t;

/* Argument indices for NAT_SET_ENABLED */
typedef enum {
    NAT_SET_ENABLED_ARG_PROTOCOL = 0,
    NAT_SET_ENABLED_ARG_ENABLED, /* bool: 1 = enable, 0 = disable */
    NAT_SET_ENABLED_NUM_ARGS,
} fw_nat_set_enabled_args_t;

/* Return value indices */
typedef enum {
    NAT_RET_ERR = 0,
} fw_nat_ret_args_t;
