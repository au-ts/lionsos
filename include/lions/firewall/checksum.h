/*
 * Copyright 2025, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdint.h>
#include <lions/firewall/common.h>

/* Adds byte by byte to avoid alignment issues. */
static inline uint32_t fw_checksum_add(const void *pkt, uint16_t len, uint32_t sum)
{
    const uint8_t *data = pkt;
    while (len > 1) {
        sum += (uint16_t)data[0] << 8 | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint16_t)data[0] << 8;
    }
    return sum;
}

static inline uint16_t fw_checksum_finish(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & UINT16_MAX) + (sum >> 16);
    }
    return htons((uint16_t)~sum);
}

/**
 * Calculates the Internet Checksum (RFC 1071).
 *
 * This function computes the 16-bit one's complement sum of all 16-bit words in
 * the provided buffer. If the buffer length is odd, the last byte is treated as
 * a 16-bit word with the low-order byte set to zero.
 *
 * @param pkt Address of the packet for which to calculate the checksum.
 * @param len Number of bytes of the packet to include in checksum calculation.
 * @return The calculated 16-bit Internet Checksum in network byte order.
 */
static inline uint16_t fw_internet_checksum(const void *pkt, uint16_t len)
{
    return fw_checksum_finish(fw_checksum_add(pkt, len, 0));
}

/* Pseudo-header used for UDP and TCP checksum calculation */
typedef struct fw_pseudo_header {
    uint32_t src_ip;
    uint32_t dst_ip;
    /* Always set to 0 */
    uint8_t reserved;
    uint8_t protocol;
    /* Transport layer packet length */
    uint16_t len;
} fw_pseudo_header_t;

/**
 * Calculates the transport layer checksum for UDP and TCP packets.
 *
 * This function computes the 16-bit one's complement sum of all 16-bit words in
 * the IPv4 pseudo-header and provided buffer. A psuedo header is used to avoid
 * needing to recalculate the checksum at each hop (i.e. IP header fields which
 * are updated at each hop like ttl are not included).
 *
 * @param pkt Address of the packet for which to calculate the checksum.
 * @param len Number of bytes of the packet to include in checksum calculation.
 * @param protocol IP protocol of the packet.
 * @param src_ip Source IP address in big endian byte order.
 * @param dst_ip Destination IP address in big endian byte order.
 * @return The calculated 16-bit Internet Checksum in network byte order.
 */
uint16_t calculate_transport_checksum(const void *pkt, uint16_t len, uint8_t protocol, uint32_t src_ip, uint32_t dst_ip)
{
    fw_pseudo_header_t psh = { src_ip, dst_ip, 0, protocol, htons(len) };
    uint32_t sum = fw_checksum_add(&psh, sizeof(psh), 0);
    return fw_checksum_finish(fw_checksum_add(pkt, len, sum));
}
