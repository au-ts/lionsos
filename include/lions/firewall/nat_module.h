/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <sddf/network/queue.h>
#include <sddf/timer/protocol.h>
#include <lions/firewall/config.h>
#include <lions/firewall/common.h>

typedef enum {
    /* no error */
    NAT_ERR_OKAY = 0,
    /* NAT does not support provided IP protocol */
    NAT_ERR_UNSUPPORTED_PROTOCOL,
    /* all ephemeral port_table in the table are in use */
    NAT_ERR_PORT_EXHAUSTED,
    /* packet has a destination IP not matching the interface IP */
    NAT_ERR_DST_IP_INVALID,
    /* packet's destination port does not map to a valid port mapping */
    NAT_ERR_DST_PORT_INVALID,
} fw_nat_err_t;

/* PP call parameters for webserver to enable/disable NAT on an interface */
typedef enum fw_nat_pp_type {
    NAT_SET_ENABLED = 0,
} fw_nat_pp_type_t;

typedef enum {
    NAT_SET_ENABLED_ARG_ENABLE = 0, /* bool: 1 = enable, 0 = disable */
    NAT_SET_ENABLED_NUM_ARGS,
} fw_nat_set_enabled_args_t;

typedef enum {
    NAT_RET_ERR = 0,
} fw_nat_ret_args_t;

/* NAT timeout interval in nanoseconds */
#define FW_NAT_TIMEOUT_INTERVAL_NS (300 * NS_IN_S)

/* Invalid source IP for unused port maps */
#define FW_NAT_NO_SRC_IP 0

/**
 * Stores original source and destination corresponding to a NAT ephemeral port.
 */
typedef struct fw_nat_port_mapping {
    /* Original source IP of traffic */
    uint32_t src_ip;
    /* Original source port of traffic (network byte order) */
    uint16_t src_port;
    /* Next free node (for nodes in free list only) */
    uint16_t next_free;
    /* SDDF timer timestamp (nanoseconds) for last time a packet was sent/received */
    uint64_t last_used_ts;
} fw_nat_port_mapping_t;

/**
 * Port table that manages ephemeral port allocations
 */
typedef struct fw_nat_port_table
{
    /* IP protocol tracked by this port table */
    uint16_t protocol;
    /* Byte offsets for protocol-specific header parsing */
    uint32_t src_port_offset;
    uint32_t dst_port_offset;
    uint32_t checksum_offset;
    /* Whether NAT is enabled for this protocol */
    bool enabled;
    /* Number of ephemeral port_table in use */
    uint16_t size;
    /* Base port ephemeral port allocation starts from, i.e. ephemeral port with
    index i is translated to port base_port + i */
    uint32_t base_port;
    /* Capacity of mapping table */
    uint16_t capacity;
    /* Head of free nodes */
    uint16_t free;
    fw_nat_port_mapping_t mappings[];
} fw_nat_port_table_t;

/**
 * Find the ephemeral port to use for a source IP and port.
 * Creates a new entry if no matching ephemeral port exists.
 *
 * @param port_table Ephemeral port table
 * @param src_ip Source IP in network byte order
 * @param src_port Source port in network byte order
 * @param now Current timestamp in nanoseconds
 *
 * @return Ephemeral port in network byte order, or 0 if no port available
 */
uint16_t fw_nat_find_ephemeral_port(fw_nat_port_table_t *port_table,
                                    uint32_t src_ip,
                                    uint16_t src_port,
                                    uint64_t now);

/**
 * Free an ephemeral port, prepending it to the head of the free list.
 *
 * @param port_table Ephemeral port table
 * @param port Ephemeral port to be freed in host byte order
 */
void fw_nat_free_ephemeral_port(fw_nat_port_table_t *port_table, uint16_t port_idx);

/**
 * Frees all port mappings older than the timeout duration.
 *
 * @param port_table Ephemeral port table
 * @param now The time now as an SDDF timestamp
 *
 * @return Number of ports freed
 */
uint16_t fw_nat_free_expired_mappings(fw_nat_port_table_t *port_table, uint64_t now);

/**
 * Initialize the NAT module
 *
 * @param port_table Address of the global port table
 * @param port_table_vaddr Allocated address of the port table memory region
 * @param protocol IP protocol (UDP or TCP)
 * @param enabled Whether NAT is initially enabled
 * @param base_port Lowest ephemeral port that can be allocated
 * @param capacity Capacity of port table mapping array
 *
 * @return Success status
 */
fw_nat_err_t fw_nat_module_init(fw_nat_port_table_t **port_table,
                                void *port_table_vaddr,
                                uint16_t protocol,
                                bool enabled,
                                uint32_t base_port,
                                uint16_t capacity);

/**
 * Translate the destination IP and port of a packet based on a port table.
 *
 * @param port_table Ephemeral port table
 * @param pkt_vaddr Address of the packet
 * @param iface_ip IP address of the interface
 *
 * @return Success status
 */
fw_nat_err_t fw_nat_dnat_translate(fw_nat_port_table_t *port_table,
                                   uintptr_t pkt_vaddr,
                                   uint32_t iface_ip);

/**
 * Translate the source IP and port of a packet. If a mapping exists, it is
 * reused, else a new port mapping is created.
 *
 * @param port_table Ephemeral port table
 * @param pkt_vaddr Address of the packet
 * @param iface_ip IP address of the interface
 *
 * @return Success status
 */
fw_nat_err_t fw_nat_snat_translate(fw_nat_port_table_t *port_table,
                                   uintptr_t pkt_vaddr,
                                   uint32_t iface_ip);
