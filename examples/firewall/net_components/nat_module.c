/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <os/sddf.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <lions/firewall/nat_module.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/tcp.h>
#include <lions/firewall/udp.h>
#include <lions/firewall/checksum.h>
#include <lions/firewall/common.h>

const char *fw_nat_err_str[] = { "Ok.",
                                 "No free ephemeral ports.",
                                 "No port table for protocol." };

void nat_port_table_init(fw_nat_port_table_t *table, uint16_t base_port, uint16_t capacity, bool enabled)
{
    table->enabled = enabled;
    table->size = 0;
    table->largest_index = 0;
    table->base_port = base_port;
    table->capacity = capacity;

    /* Every entry starts on the free list. Adding them from the back leaves
    the list in order, starting at entry 0. */
    table->free_head = NULL;
    for (int i = capacity - 1; i >= 0; i--) {
        table->mappings[i].is_valid = false;
        table->mappings[i].next_free = table->free_head;
        table->free_head = &table->mappings[i];
    }
}

fw_nat_err_t fw_nat_find_ephemeral_port(fw_nat_port_table_t *table,
                                        uint32_t src_ip,
                                        uint16_t src_port,
                                        uint64_t now,
                                        uint16_t *port)
{
    /* Search for an existing mapping. Entries are not necessarily contiguous. */
    for (uint16_t i = 0; i < table->largest_index; i++) {
        fw_nat_port_mapping_t *mapping = &table->mappings[i];
        if (mapping->is_valid && mapping->src_ip == src_ip && mapping->src_port == src_port) {
            mapping->last_used_ts = now;
            *port = htons(table->base_port + i);
            return NAT_ERR_OKAY;
        }
    }

    /* Take an entry from the free list */
    fw_nat_port_mapping_t *mapping = table->free_head;
    if (mapping == NULL) {
        return NAT_ERR_PORT_EXHAUSTED;
    }
    table->free_head = mapping->next_free;
    table->size++;

    mapping->src_ip = src_ip;
    mapping->src_port = src_port;
    mapping->last_used_ts = now;
    mapping->is_valid = true;

    uint16_t index = mapping - table->mappings;
    if (index >= table->largest_index) {
        table->largest_index = index + 1;
    }

    *port = htons(table->base_port + index);
    return NAT_ERR_OKAY;
}

void fw_nat_free_ephemeral_port(fw_nat_port_table_t *table, uint16_t port)
{
    fw_nat_port_mapping_t *mapping = &table->mappings[port - table->base_port];

    mapping->is_valid = false;
    mapping->next_free = table->free_head;
    table->free_head = mapping;
    table->size--;
}

void fw_nat_free_expired_mappings(fw_nat_port_table_t *table, uint64_t timeout, uint64_t now)
{
    for (uint16_t i = 0; i < table->largest_index; i++) {
        fw_nat_port_mapping_t *mapping = &table->mappings[i];
        if (mapping->is_valid && mapping->last_used_ts + timeout <= now) {
            fw_nat_free_ephemeral_port(table, table->base_port + i);
        }
    }
}

uint8_t nat_modules_init(nat_module_t *modules,
                         fw_nat_port_table_config_t *configs,
                         uint8_t num_configs,
                         uint32_t interface_ip,
                         bool init_tables)
{
    uint8_t num_modules = 0;
    for (uint8_t i = 0; i < num_configs; i++) {
        nat_module_t *nat = &modules[num_modules];

        if (configs[i].protocol == IPV4_PROTO_TCP) {
            nat->src_port_off = offsetof(tcp_hdr_t, src_port);
            nat->dst_port_off = offsetof(tcp_hdr_t, dst_port);
            nat->check_off = offsetof(tcp_hdr_t, check);
        } else if (configs[i].protocol == IPV4_PROTO_UDP) {
            nat->src_port_off = offsetof(udp_hdr_t, src_port);
            nat->dst_port_off = offsetof(udp_hdr_t, dst_port);
            nat->check_off = offsetof(udp_hdr_t, check);
        } else {
            continue;
        }

        nat->protocol = configs[i].protocol;
        nat->port_table = (fw_nat_port_table_t *)configs[i].port_table.vaddr;
        nat->interface_ip = interface_ip;

        if (init_tables) {
            nat_port_table_init(nat->port_table, configs[i].base_port, configs[i].ports_capacity,
                                configs[i].enabled);
        }
        num_modules++;
    }

    return num_modules;
}

nat_module_t *nat_find_module(nat_module_t *modules, uint8_t num_modules, uint16_t protocol)
{
    for (uint8_t i = 0; i < num_modules; i++) {
        if (modules[i].protocol == protocol) {
            return &modules[i];
        }
    }
    return NULL;
}

/* Recalculate the checksums after the IP address or port has been changed */
static void nat_update_checksums(nat_module_t *nat, ipv4_hdr_t *ip_hdr, char *transport_hdr)
{
    uint16_t *check = (uint16_t *)(transport_hdr + nat->check_off);
    *check = 0;
    *check = calculate_transport_checksum(transport_hdr, htons(ip_hdr->tot_len) - ipv4_header_length(ip_hdr),
                                          nat->protocol, ip_hdr->src_ip, ip_hdr->dst_ip);

    ip_hdr->check = 0;
    ip_hdr->check = fw_internet_checksum(ip_hdr, ipv4_header_length(ip_hdr));
}

fw_nat_err_t nat_module_snat(nat_module_t *nat, uintptr_t pkt_vaddr)
{
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);
    char *transport_hdr = (char *)(pkt_vaddr + transport_layer_offset(ip_hdr));
    uint16_t *src_port = (uint16_t *)(transport_hdr + nat->src_port_off);

    /* TODO: use the timer for this */
    uint64_t now = 0;

    uint16_t ephemeral_port;
    fw_nat_err_t err = fw_nat_find_ephemeral_port(nat->port_table, ip_hdr->src_ip, *src_port, now, &ephemeral_port);
    if (err != NAT_ERR_OKAY) {
        return err;
    }

    LOG_FIREWALL("NAT", "SNAT %s:%u -> %s:%u\n", ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0), htons(*src_port),
                 ipaddr_to_string(nat->interface_ip, ip_addr_buf1), htons(ephemeral_port));

    ip_hdr->src_ip = nat->interface_ip;
    *src_port = ephemeral_port;
    nat_update_checksums(nat, ip_hdr, transport_hdr);

    return NAT_ERR_OKAY;
}

void nat_module_dnat(nat_module_t *nat, uintptr_t pkt_vaddr)
{
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);

    /* Only packets addressed to the interface can be replies to translated packets */
    if (ip_hdr->dst_ip != nat->interface_ip) {
        return;
    }

    char *transport_hdr = (char *)(pkt_vaddr + transport_layer_offset(ip_hdr));
    uint16_t *dst_port = (uint16_t *)(transport_hdr + nat->dst_port_off);

    fw_nat_port_table_t *table = nat->port_table;
    uint16_t port = htons(*dst_port);
    if (port < table->base_port || port >= table->base_port + table->capacity) {
        return;
    }

    fw_nat_port_mapping_t *mapping = &table->mappings[port - table->base_port];
    if (!mapping->is_valid) {
        return;
    }

    /* The Rx virtualiser only has read access to the port table, so DNAT does
    not update last_used_ts. Only outgoing packets keep a mapping alive. */

    LOG_FIREWALL("NAT", "DNAT %s:%u -> %s:%u\n", ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0), port,
                 ipaddr_to_string(mapping->src_ip, ip_addr_buf1), htons(mapping->src_port));

    ip_hdr->dst_ip = mapping->src_ip;
    *dst_port = mapping->src_port;
    nat_update_checksums(nat, ip_hdr, transport_hdr);
}
