/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <stdbool.h>
#include <stdint.h>
#include <os/sddf.h>
#include <sddf/util/util.h>
#include <lions/firewall/nat_module.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/udp.h>
#include <lions/firewall/tcp.h>
#include <lions/firewall/checksum.h>
#include <lions/firewall/common.h>

// LONG TODO: This should return an error if the table is full
uint16_t fw_nat_find_ephemeral_port(fw_nat_port_table_t *port_table,
                                    uint32_t src_ip,
                                    uint16_t src_port,
                                    uint64_t now)
{
    /* Search for an existing mapping */
    for (uint16_t i = 0; i < port_table->capacity; i++) {
        if (port_table->mappings[i].src_ip == src_ip &&
            port_table->mappings[i].src_port == src_port) {
            port_table->mappings[i].last_used_ts = now;
            return htons(port_table->base_port + i);
        }
    }

    if (port_table->size == port_table->capacity) {
        return 0;
    }

    /* Create a new ephemeral port */
    uint16_t free_head_idx = port_table->free;
    fw_nat_port_mapping_t *free_port = &port_table->mappings[free_head_idx];
    free_port->src_ip = src_ip;
    free_port->src_port = src_port;
    free_port->last_used_ts = now;

    port_table->free = free_port->next_free;
    port_table->size++;

    return htons(port_table->base_port + free_head_idx);
}

void fw_nat_free_ephemeral_port(fw_nat_port_table_t *port_table, uint16_t port_idx)
{
    fw_nat_port_mapping_t *port = &port_table->mappings[port_idx];

    port->src_ip = FW_NAT_NO_SRC_IP;
    port->next_free = port_table->free;

    port_table->free = port_idx;
    port_table->size--;
}

uint16_t fw_nat_free_expired_mappings(fw_nat_port_table_t *port_table, uint64_t now)
{
    uint16_t free_count = 0;
    for (uint16_t i = 0; i < port_table->capacity; i++) {
        fw_nat_port_mapping_t *mapping = &port_table->mappings[i];

        if (mapping->src_port != FW_NAT_NO_SRC_IP &&
            now > mapping->last_used_ts + FW_NAT_TIMEOUT_INTERVAL_NS) {
            fw_nat_free_ephemeral_port(port_table, i);
            free_count ++;
        }
    }

    return free_count;
}

fw_nat_err_t fw_nat_module_init(fw_nat_port_table_t **port_table,
                                void *port_table_vaddr,
                                uint16_t protocol,
                                bool enabled,
                                uint32_t base_port,
                                uint16_t capacity)
{
    *port_table = port_table_vaddr;
    switch (protocol) {
        case IPV4_PROTO_UDP: {
            (*port_table)->src_port_offset = offsetof(udp_hdr_t, src_port);
            (*port_table)->dst_port_offset = offsetof(udp_hdr_t, dst_port);
            (*port_table)->checksum_offset = offsetof(udp_hdr_t, check);
            break;
        }
        case IPV4_PROTO_TCP: {
            (*port_table)->src_port_offset = offsetof(tcp_hdr_t, src_port);
            (*port_table)->dst_port_offset = offsetof(tcp_hdr_t, dst_port);
            (*port_table)->checksum_offset = offsetof(tcp_hdr_t, check);
            break;
        }
        default: {
            return NAT_ERR_UNSUPPORTED_PROTOCOL;
        }
    }
    (*port_table)->protocol = protocol;
    (*port_table)->enabled = enabled;
    (*port_table)->size = 0;
    (*port_table)->base_port = base_port;
    (*port_table)->capacity = capacity;
    (*port_table)->free = 0;
    for (uint16_t i = 0; i < capacity; i++) {
        fw_nat_port_mapping_t *mapping = &((*port_table)->mappings[i]);
        mapping->next_free = i + 1;
    }

    return NAT_ERR_OKAY;
}

fw_nat_err_t fw_nat_dnat_translate(fw_nat_port_table_t *port_table,
                                   uintptr_t pkt_vaddr,
                                   uint32_t iface_ip)
{
    assert(port_table->enabled);

    /* Extract IP header */
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);
    assert(ip_hdr->protocol == port_table->protocol);

    if (ip_hdr->dst_ip != iface_ip) {
        return NAT_ERR_DST_IP_INVALID;
    }

    /* Extract transport header */
    uint8_t *transport_hdr = (uint8_t *)(pkt_vaddr + transport_layer_offset(ip_hdr));

    /* Extract destination port and checksum fields */
    uint16_t *dst_port = (uint16_t *)(transport_hdr + port_table->dst_port_offset);
    uint16_t *check = (uint16_t *)(transport_hdr + port_table->checksum_offset);

    LOG_FIREWALL("VIRT RX", "Searching for ephemeral port matching protocol %u, dst port %u\n",
        port_table->protocol, *dst_port);

    // LONG TODO: Need real timestamp
    uint64_t now = 0;
    uint16_t port_idx = ntohs(*dst_port) - port_table->base_port;
    if (port_idx >= port_table->capacity) {
        return NAT_ERR_DST_PORT_INVALID;
    }

    fw_nat_port_mapping_t *mapping = &port_table->mappings[port_idx];
    if (mapping->src_ip == FW_NAT_NO_SRC_IP) {
        return NAT_ERR_DST_PORT_INVALID;
    }

    mapping->last_used_ts = now;
    ip_hdr->dst_ip = mapping->src_ip;
    *dst_port = mapping->src_port;

    LOG_FIREWALL("VIRT RX", "Translated dst ip and port to %s, %u\n",
        ipaddr_to_string(mapping->src_ip, ip_addr_buf0), *dst_port);

    /* Recalculate checksums */
    // LONG TODO: This should be optimised to not have to recalculate the whole checksum, just update it
    ip_hdr->check = 0;
    ip_hdr->check = fw_internet_checksum(ip_hdr, ipv4_header_length(ip_hdr));
    *check = 0;
    *check = calculate_transport_checksum(
        transport_hdr,
        htons(ip_hdr->tot_len) - ipv4_header_length(ip_hdr),
        port_table->protocol,
        ip_hdr->src_ip,
        ip_hdr->dst_ip);

    return NAT_ERR_OKAY;
}

fw_nat_err_t fw_nat_snat_translate(fw_nat_port_table_t *port_table,
                                   uintptr_t pkt_vaddr,
                                   uint32_t iface_ip)
{
    assert(port_table->enabled);

    /* Extract IP header */
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);
    assert(ip_hdr->protocol == port_table->protocol);

    /* Extract transport header */
    uint8_t *transport_hdr = (uint8_t *)(pkt_vaddr + transport_layer_offset(ip_hdr));

    /* Extract source port and checksum fields */
    uint16_t *src_port = (uint16_t *)(transport_hdr + port_table->src_port_offset);
    uint16_t *check = (uint16_t *)(transport_hdr + port_table->checksum_offset);

    LOG_FIREWALL("VIRT TX", "Searching for ephemeral port matching protocol %u, src ip %s, src port %u\n",
        port_table->protocol, ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0), *src_port);

    // LONG TODO: Need real timestamp
    uint64_t now = 0;
    uint16_t ephemeral_port = fw_nat_find_ephemeral_port(port_table, ip_hdr->src_ip, *src_port, now);
    if (ephemeral_port == 0) {
        return NAT_ERR_PORT_EXHAUSTED;
    }

    ip_hdr->src_ip = iface_ip;
    *src_port = ephemeral_port;

    LOG_FIREWALL("VIRT TX", "Translated packet to ephemeral port %u\n", ntohs(ephemeral_port));

    /* Recalculate checksums */
    // LONG TODO: This should be optimised to not have to recalculate the whole checksum, just update it
    ip_hdr->check = 0;
    ip_hdr->check = fw_internet_checksum(ip_hdr, ipv4_header_length(ip_hdr));
    *check = 0;
    *check = calculate_transport_checksum(
        transport_hdr,
        htons(ip_hdr->tot_len) - ipv4_header_length(ip_hdr),
        port_table->protocol,
        ip_hdr->src_ip,
        ip_hdr->dst_ip);

    return NAT_ERR_OKAY;
}
