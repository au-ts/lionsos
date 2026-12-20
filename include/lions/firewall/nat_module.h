/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sddf/util/util.h>
#include <sddf/timer/protocol.h>
#include <lions/firewall/config.h>
#include <lions/firewall/common.h>

typedef enum {
    /* no error */
    NAT_ERR_OKAY = 0,
    /* all ephemeral ports in the table are in use */
    NAT_ERR_PORT_EXHAUSTED,
    /* there is no port table for the protocol */
    NAT_ERR_INVALID_PROTOCOL,
} fw_nat_err_t;

extern const char *fw_nat_err_str[];

/* NAT timeout interval in nanoseconds */
#define NAT_TIMEOUT_INTERVAL_NS (60 * NS_IN_S)

/**
 * Stores original source IP and port corresponding to a NAT ephemeral port.
 * This is an endpoint independent mapping since only source address and port are used.
 */
typedef struct fw_nat_port_mapping fw_nat_port_mapping_t;
struct fw_nat_port_mapping {
    /* original source IP of traffic */
    uint32_t src_ip;
    /* original source port of traffic (network byte order) */
    uint16_t src_port;
    /* next free node, only maintained for free nodes and only used by the Tx virtualiser */
    fw_nat_port_mapping_t *next_free;
    /* whether this entry holds a mapping */
    bool is_valid;
    /* sDDF timer timestamp (nanoseconds) for last time a packet was sent with this mapping */
    uint64_t last_used_ts;
};

/**
 * Port table that manages ephemeral port allocations. There is one per protocol
 * per interface, it is in memory shared between the Rx and Tx virtualisers and
 * the webserver. Only the Tx virtualiser writes to it.
 */
typedef struct fw_nat_port_table {
    /* whether NAT is enabled for this protocol */
    bool enabled;
    /* number of valid entries in table */
    uint16_t size;
    /* entries from this index onwards have never been used, so searches can stop here */
    uint16_t largest_index;
    /* port of the first entry in table */
    uint16_t base_port;
    /* capacity of table */
    uint16_t capacity;
    /* head of free nodes */
    fw_nat_port_mapping_t *free_head;
    /* table entries, entry i is for port base_port + i */
    fw_nat_port_mapping_t mappings[];
} fw_nat_port_table_t;

/**
 * NAT module for one protocol on one interface. Local to the component using it.
 */
typedef struct nat_module {
    /* IP protocol number (TCP or UDP) */
    uint16_t protocol;
    /* port table in shared memory */
    fw_nat_port_table_t *port_table;
    /* IP address of the firewall's interface */
    uint32_t interface_ip;
    /* offset of source port in transport header */
    size_t src_port_off;
    /* offset of destination port in transport header */
    size_t dst_port_off;
    /* offset of checksum in transport header */
    size_t check_off;
} nat_module_t;

/**
 * Initialise a port table, setting the port range and putting every entry on
 * the free list. Only called by the Tx virtualiser.
 *
 * @param table address of port table.
 * @param base_port port of the first entry in the table.
 * @param capacity number of entries in the table.
 * @param enabled whether NAT is initially enabled.
 */
void nat_port_table_init(fw_nat_port_table_t *table, uint16_t base_port, uint16_t capacity, bool enabled);

/**
 * Find the ephemeral port to use for a source IP and port. Reuses an existing
 * mapping if there is one, otherwise creates a new one.
 *
 * @param table address of port table.
 * @param src_ip source IP in network byte order.
 * @param src_port source port in network byte order.
 * @param now current time as an sDDF timestamp.
 * @param port address to store the ephemeral port in network byte order.
 *
 * @return error status of operation.
 */
fw_nat_err_t fw_nat_find_ephemeral_port(fw_nat_port_table_t *table,
                                        uint32_t src_ip,
                                        uint16_t src_port,
                                        uint64_t now,
                                        uint16_t *port);

/**
 * Free an ephemeral port, putting it at the head of the free list.
 *
 * @param table address of port table.
 * @param port ephemeral port in host byte order.
 */
void fw_nat_free_ephemeral_port(fw_nat_port_table_t *table, uint16_t port);

/**
 * Free all mappings not used within the timeout duration.
 *
 * @param table address of port table.
 * @param timeout duration in nanoseconds.
 * @param now current time as an sDDF timestamp.
 */
void fw_nat_free_expired_mappings(fw_nat_port_table_t *table, uint64_t timeout, uint64_t now);

/**
 * Initialise a NAT module for each TCP and UDP port table config. Other
 * protocols are skipped. If init_tables is set the port tables are also
 * initialised, this must only be done by the Tx virtualiser.
 *
 * @param modules address of NAT modules to initialise.
 * @param configs port table configs.
 * @param num_configs number of port table configs.
 * @param interface_ip IP address of the interface in network byte order.
 * @param init_tables whether to initialise the port tables.
 *
 * @return number of NAT modules initialised.
 */
uint8_t nat_modules_init(nat_module_t *modules,
                         fw_nat_port_table_config_t *configs,
                         uint8_t num_configs,
                         uint32_t interface_ip,
                         bool init_tables);

/**
 * Find the NAT module for a protocol.
 *
 * @param modules address of NAT modules.
 * @param num_modules number of NAT modules.
 * @param protocol IP protocol number.
 *
 * @return address of matching NAT module or NULL if no match.
 */
nat_module_t *nat_find_module(nat_module_t *modules, uint8_t num_modules, uint16_t protocol);

/**
 * Source NAT, for packets forwarded out of the firewall. Replaces the source IP
 * and port with the interface IP and an ephemeral port.
 *
 * @param nat NAT module for the packet's protocol.
 * @param pkt_vaddr virtual address of packet.
 *
 * @return error status of operation.
 */
fw_nat_err_t nat_module_snat(nat_module_t *nat, uintptr_t pkt_vaddr);

/**
 * Destination NAT, for packets entering the firewall. If the packet is a reply
 * to a translated packet, replaces the destination IP and port with the
 * original source. Other packets are left unchanged.
 *
 * @param nat NAT module for the packet's protocol.
 * @param pkt_vaddr virtual address of packet.
 */
void nat_module_dnat(nat_module_t *nat, uintptr_t pkt_vaddr);
