/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct fw_interface_update {
    bool enabled;
    uint8_t ch;
} fw_interface_update_t;

/* PPC operations for the DHCP client/interface status.
 * Lease information is passed in message registers (bounded size, all words).
 * Addresses are in wire byte order, other values are in host byte order.
 *
 * Operation     Recipient          Request words
 * QUIESCE       Rx, filter         0
 * UPDATE        ARP, ICMP          FW_INTERFACE_UPDATE_NUM_ARGS
 * ACTIVATE      Rx                 0
 * ACTIVATE      router             FW_INTERFACE_LEASE_NUM_ARGS
 * DEACTIVATE    router             0
 * REFRESH       router             FW_INTERFACE_LEASE_NUM_ARGS
 * STATUS        router (web UI)    FW_INTERFACE_STATUS_NUM_ARGS
 */
typedef enum fw_interface_pp_type {
    /* Sent to Rx and filters to stop incoming traffic and return/drain pending packets. No arguments. */
    FW_INTERFACE_QUIESCE = 100,
    /* Sent to ARP and ICMP to update change IP (and drop stale state). Takes IP as single argument. */
    FW_INTERFACE_UPDATE,
    /* Sent to Rx to accept traffic, and to router to install a lease. Rx takes no arguments, router takes a lease. */
    FW_INTERFACE_ACTIVATE,
    /* Sent to router to drop lease and routes. Takes no arguments. */
    FW_INTERFACE_DEACTIVATE,
    /* Sent to router to refresh a lease (update DNS/expiry). Takes a lease as an argument. */
    FW_INTERFACE_REFRESH,
    /* Sent from webserver to router to get interface status. Takes interface index as an argument, returns a lease. */
    FW_INTERFACE_STATUS,
} fw_interface_pp_type_t;

/* Lease arguments */
typedef enum {
    FW_INTERFACE_ARG_IP = 0,
    FW_INTERFACE_ARG_SUBNET,
    FW_INTERFACE_ARG_GATEWAY,
    FW_INTERFACE_ARG_DNS,
    FW_INTERFACE_ARG_LEASE_EXPIRY,
    FW_INTERFACE_LEASE_NUM_ARGS,
} fw_interface_args_t;

#define FW_INTERFACE_UPDATE_NUM_ARGS 1
#define FW_INTERFACE_STATUS_ARG_INTERFACE 0
#define FW_INTERFACE_STATUS_NUM_ARGS 1

typedef enum {
    FW_INTERFACE_ERR_OKAY = 0,
    FW_INTERFACE_ERR_INVALID,
    FW_INTERFACE_ERR_NO_CAPACITY,
} fw_interface_err_t;

/* Lease status return values */
typedef enum {
    FW_INTERFACE_RET_ERR = 0,
    FW_INTERFACE_RET_IP,
    FW_INTERFACE_RET_SUBNET,
    FW_INTERFACE_RET_GATEWAY,
    FW_INTERFACE_RET_DNS,
    FW_INTERFACE_RET_LEASE_EXPIRY,
    FW_INTERFACE_NUM_RET,
} fw_interface_ret_t;
