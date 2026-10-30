/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sddf/network/mac802.h>
#include <lions/firewall/dhcp.h>
#include <lions/firewall/udp.h>

#define DHCP_FRAME_HEADER_LEN (ETH_HDR_LEN + IPV4_HDR_LEN_MIN + sizeof(udp_hdr_t))
#define DHCP_MIN_FRAME_LEN (DHCP_FRAME_HEADER_LEN + DHCP_MIN_MSG_LEN)

/* The header and options borrow the caller's RX buffer. Addresses are in wire order. */
typedef struct dhcp_packet {
    const dhcp_hdr_t *hdr;
    size_t options_len;
    uint32_t src_ip;
    uint32_t dst_ip;
} dhcp_packet_t;

/* Storage for one selected option. The reader copies at most capacity bytes and
 * records the full logical length. Callers validate lengths before using data.
 */
typedef struct dhcp_option {
    uint8_t code;
    void *data;
    size_t capacity;
    size_t len;
    bool present;
} dhcp_option_t;

bool dhcp_packet_parse(const void *data, size_t len, uint8_t op, dhcp_packet_t *packet);
bool dhcp_options_read(const dhcp_packet_t *packet, dhcp_option_t *options, size_t count);

typedef struct dhcp_option_writer {
    uint8_t *next;
    uint8_t *end;
} dhcp_option_writer_t;

/* Initialise a frame and its option writer. Returns NULL if capacity is too small. */
dhcp_hdr_t *dhcp_packet_begin(void *data, size_t capacity, uint8_t op, dhcp_option_writer_t *writer);

/* Reserve a complete TLV, leaving space for END. Failure leaves the writer unchanged. */
uint8_t *dhcp_option_reserve(dhcp_option_writer_t *writer, uint8_t code, size_t len);
bool dhcp_option_put(dhcp_option_writer_t *writer, uint8_t code, const void *data, size_t len);
bool dhcp_option_put_u32(dhcp_option_writer_t *writer, uint8_t code, uint32_t wire_value);

/* Write END, padding, lengths and checksums. Returns the Ethernet frame length. */
size_t dhcp_packet_finish(void *data, dhcp_option_writer_t *writer, const uint8_t src_mac[MAC802_BYTES],
                          const uint8_t dst_mac[MAC802_BYTES], uint32_t src_ip, uint32_t dst_ip);
