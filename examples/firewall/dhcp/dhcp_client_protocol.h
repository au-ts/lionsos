/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "dhcp_protocol.h"

/* All client messages fit in the minimum DHCP payload length. */
#define DHCP_CLIENT_REQUEST_LEN DHCP_MIN_FRAME_LEN

/* Addresses are in wire byte order. Lease durations are in host byte order. */
typedef struct dhcp_client_options {
    uint8_t msg_type;
    uint8_t subnet;
    bool has_subnet;
    bool has_gateway;
    bool has_dns;
    uint32_t server_ip;
    uint32_t gateway;
    uint32_t dns;
    uint32_t lease_time;
    uint32_t t1;
    uint32_t t2;
} dhcp_client_options_t;

/* Addresses are in wire byte order. xid and secs are in host byte order.
 * Zeroing requested_ip/server_id omits those options.
 * Leave ciaddr as zero until the client holds an IP.
 */
typedef struct dhcp_client_request {
    uint8_t msg_type;
    uint32_t xid;
    uint16_t secs;
    uint32_t ciaddr;
    uint32_t dst_ip;
    const uint8_t *dst_mac;
    uint32_t requested_ip;
    uint32_t server_ip;
} dhcp_client_request_t;

/* Address is in wire byte order */
bool dhcp_client_address_usable(uint32_t ip);

/* Decode and validate the options the client uses. Absent lease timers are zero. */
bool dhcp_client_options_parse(const dhcp_packet_t *packet, const uint8_t mac_addr[MAC802_BYTES],
                               dhcp_client_options_t *options);

/* Returns DHCP_CLIENT_REQUEST_LEN, or zero without writing if capacity is too small.
 * Source MAC used for chaddr and client ID.
 */
size_t dhcp_client_request_build(void *data, size_t capacity, const uint8_t mac_addr[MAC802_BYTES],
                                 const dhcp_client_request_t *request);

/* Create a gratuitous ARP request (announcing an address) after successful lease acquisition. */
size_t dhcp_client_announcement_build(void *data, size_t capacity, const uint8_t mac_addr[MAC802_BYTES], uint32_t ip);
