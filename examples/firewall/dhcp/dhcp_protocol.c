/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <string.h>
#include <lions/firewall/checksum.h>
#include "dhcp_protocol.h"

bool dhcp_packet_parse(const void *data, size_t len, uint8_t op, dhcp_packet_t *packet)
{
    if (len < ETH_HDR_LEN + IPV4_HDR_LEN_MIN || len > NET_BUFFER_SIZE) {
        return false;
    }

    const uint8_t *bytes = data;
    const eth_hdr_t *eth = data;
    if (eth->ethtype != htons(ETH_TYPE_IP)) {
        return false;
    }

    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(bytes + ETH_HDR_LEN);
    size_t ip_hdr_len = ip->ihl * 4;
    size_t ip_len = ntohs(ip->tot_len);
    if (ip->version != 4 || ip_hdr_len < IPV4_HDR_LEN_MIN || ip_len > len - ETH_HDR_LEN
        || ip_len < ip_hdr_len + sizeof(udp_hdr_t) + DHCP_HDR_LEN || ip->protocol != IPV4_PROTO_UDP || ip->more_frag
        || ip->frag_offset1 != 0 || ip->frag_offset2 != 0) {
        return false;
    }
    if (fw_internet_checksum(ip, ip_hdr_len) != 0) {
        return false;
    }

    const udp_hdr_t *udp = (const udp_hdr_t *)(bytes + ETH_HDR_LEN + ip_hdr_len);
    size_t udp_len = ntohs(udp->len);
    bool request = op == DHCP_OP_BOOTREQUEST;
    if (udp->src_port != htons(request ? DHCP_CLIENT_PORT : DHCP_SERVER_PORT)
        || udp->dst_port != htons(request ? DHCP_SERVER_PORT : DHCP_CLIENT_PORT)
        || udp_len < sizeof(*udp) + DHCP_HDR_LEN || udp_len > ip_len - ip_hdr_len) {
        return false;
    }

    if (udp->check != 0 && calculate_transport_checksum(udp, udp_len, IPV4_PROTO_UDP, ip->src_ip, ip->dst_ip) != 0) {
        return false;
    }

    const dhcp_hdr_t *hdr = (const dhcp_hdr_t *)((const uint8_t *)udp + sizeof(*udp));
    if (hdr->op != op || hdr->htype != DHCP_HTYPE_ETH || hdr->hlen != DHCP_HLEN_ETH
        || hdr->magic_cookie != htonl(DHCP_MAGIC_COOKIE)) {
        return false;
    }

    *packet = (dhcp_packet_t) {
        .hdr = hdr,
        .options_len = udp_len - sizeof(*udp) - DHCP_HDR_LEN,
        .src_ip = ip->src_ip,
        .dst_ip = ip->dst_ip,
    };
    return true;
}

static bool options_read_field(const uint8_t *field, size_t remaining, bool main, uint8_t *overload,
                               dhcp_option_t *options, size_t count)
{
    while (remaining != 0) {
        uint8_t code = *field++;
        remaining--;
        if (code == DHCP_OPT_END) {
            return true;
        }
        if (code == DHCP_OPT_PAD) {
            continue;
        }
        if (remaining == 0) {
            return false;
        }
        size_t len = *field++;
        remaining--;
        if (len > remaining) {
            return false;
        }
        if (code == DHCP_OPT_OVERLOAD) {
            if (!main || *overload != 0 || len != 1 || field[0] < 1 || field[0] > 3) {
                return false;
            }
            *overload = field[0];
        } else {
            for (size_t i = 0; i < count; i++) {
                dhcp_option_t *option = &options[i];
                if (option->code != code) {
                    continue;
                }
                if (len != 0 && option->len < option->capacity) {
                    size_t copy_len = MIN(len, option->capacity - option->len);
                    memcpy((uint8_t *)option->data + option->len, field, copy_len);
                }
                option->len += len;
                option->present = true;
                break;
            }
        }
        field += len;
        remaining -= len;
    }
    return false;
}

bool dhcp_options_read(const dhcp_packet_t *packet, dhcp_option_t *options, size_t count)
{
    uint8_t overload = 0;
    for (size_t i = 0; i < count; i++) {
        options[i].len = 0;
        options[i].present = false;
    }
    const dhcp_hdr_t *hdr = packet->hdr;
    return options_read_field((const uint8_t *)hdr + DHCP_OPTIONS_OFFSET, packet->options_len, true, &overload, options,
                              count)
        && (!(overload & 1) || options_read_field(hdr->file, sizeof(hdr->file), false, &overload, options, count))
        && (!(overload & 2) || options_read_field(hdr->sname, sizeof(hdr->sname), false, &overload, options, count));
}

dhcp_hdr_t *dhcp_packet_begin(void *data, size_t capacity, uint8_t op, dhcp_option_writer_t *writer)
{
    if (capacity < DHCP_MIN_FRAME_LEN) {
        return NULL;
    }
    uint8_t *bytes = data;
    memset(bytes, 0, DHCP_FRAME_HEADER_LEN + DHCP_HDR_LEN);
    dhcp_hdr_t *hdr = (dhcp_hdr_t *)(bytes + DHCP_FRAME_HEADER_LEN);
    hdr->op = op;
    hdr->htype = DHCP_HTYPE_ETH;
    hdr->hlen = DHCP_HLEN_ETH;
    hdr->magic_cookie = htonl(DHCP_MAGIC_COOKIE);
    *writer = (dhcp_option_writer_t) {
        .next = (uint8_t *)hdr + DHCP_OPTIONS_OFFSET,
        .end = bytes + MIN(capacity, NET_BUFFER_SIZE),
    };
    return hdr;
}

uint8_t *dhcp_option_reserve(dhcp_option_writer_t *writer, uint8_t code, size_t len)
{
    if (len > UINT8_MAX || (size_t)(writer->end - writer->next) < 2 + len + 1) {
        return NULL;
    }
    *writer->next++ = code;
    *writer->next++ = len;
    uint8_t *data = writer->next;
    writer->next += len;
    return data;
}

bool dhcp_option_put(dhcp_option_writer_t *writer, uint8_t code, const void *data, size_t len)
{
    uint8_t *dest = dhcp_option_reserve(writer, code, len);
    if (dest == NULL) {
        return false;
    }
    if (len != 0) {
        memcpy(dest, data, len);
    }
    return true;
}

bool dhcp_option_put_u32(dhcp_option_writer_t *writer, uint8_t code, uint32_t wire_value)
{
    return dhcp_option_put(writer, code, &wire_value, sizeof(wire_value));
}

size_t dhcp_packet_finish(void *data, dhcp_option_writer_t *writer, const uint8_t src_mac[MAC802_BYTES],
                          const uint8_t dst_mac[MAC802_BYTES], uint32_t src_ip, uint32_t dst_ip)
{
    uint8_t *bytes = data;
    *writer->next++ = DHCP_OPT_END;
    size_t len = writer->next - bytes;
    if (len < DHCP_MIN_FRAME_LEN) {
        memset(writer->next, 0, DHCP_MIN_FRAME_LEN - len);
        len = DHCP_MIN_FRAME_LEN;
    }

    eth_hdr_t *eth = data;
    ipv4_hdr_t *ip = (ipv4_hdr_t *)(bytes + ETH_HDR_LEN);
    udp_hdr_t *udp = (udp_hdr_t *)(bytes + ETH_HDR_LEN + IPV4_HDR_LEN_MIN);
    const dhcp_hdr_t *hdr = (const dhcp_hdr_t *)(bytes + DHCP_FRAME_HEADER_LEN);

    memcpy(eth->ethsrc_addr, src_mac, MAC802_BYTES);
    memcpy(eth->ethdst_addr, dst_mac, MAC802_BYTES);
    eth->ethtype = htons(ETH_TYPE_IP);

    bool request = hdr->op == DHCP_OP_BOOTREQUEST;
    size_t udp_len = len - ETH_HDR_LEN - IPV4_HDR_LEN_MIN;
    udp->src_port = htons(request ? DHCP_CLIENT_PORT : DHCP_SERVER_PORT);
    udp->dst_port = htons(request ? DHCP_SERVER_PORT : DHCP_CLIENT_PORT);
    udp->len = htons(udp_len);

    ip->version = 4;
    ip->ihl = IPV4_HDR_LEN_MIN / 4;
    ip->tot_len = htons(len - ETH_HDR_LEN);
    ip->no_frag = 1;
    ip->ttl = 64;
    ip->protocol = IPV4_PROTO_UDP;
    ip->src_ip = src_ip;
    ip->dst_ip = dst_ip;
#ifndef NETWORK_HW_HAS_CHECKSUM
    ip->check = fw_internet_checksum(ip, IPV4_HDR_LEN_MIN);
    udp->check = calculate_transport_checksum(udp, udp_len, IPV4_PROTO_UDP, src_ip, dst_ip);
    if (udp->check == 0) {
        udp->check = UINT16_MAX;
    }
#endif
    return len;
}
