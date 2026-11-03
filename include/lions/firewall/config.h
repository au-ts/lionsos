/*
 * Copyright 2025, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <os/sddf.h>
#include <stdbool.h>
#include <stdint.h>
#include <sddf/resources/common.h>
#include <sddf/resources/device.h>
#include <sddf/network/config.h>
#include <sddf/network/constants.h>
#include <lions/firewall/filter.h>
#include <lions/firewall/routing.h>
#include <lions/firewall/common.h>
#include <lions/firewall/interface.h>

#define FW_MAX_INTERFACE_NAME_LEN 63
#define FW_MAX_FW_CLIENTS 61
#define FW_MAX_FILTERS 61
#define FW_MAX_INITIAL_FILTER_RULES 16
#define FW_MAX_INITIAL_ROUTES 16
#define FW_MAX_ARP_REQUESTER_CLIENTS 3
#define FW_BRIDGE_MAX_PORTS 4
#define FW_MAX_DOMAIN_NAME_LEN 63
#define FW_MAX_NET_MATCH_RULES 16
#define FW_DNS_MAX_RECORDS 256
#define FW_DHCP_MAX_LEASES 256

#define FW_FILTER_NUM_ACTIONS 4

typedef struct fw_connection_resource {
    region_resource_t queue;
    uint16_t capacity;
    uint8_t ch;
} fw_connection_resource_t;

typedef struct fw_data_connection_resource {
    fw_connection_resource_t conn;
    device_region_resource_t data;
} fw_data_connection_resource_t;

typedef struct fw_bridge_port {
    net_connection_resource_t rx;
    net_connection_resource_t tx;
    /* Trailing bytes included in driver Rx lengths, such as the Ethernet FCS */
    uint8_t rx_trailer_bytes;
} fw_bridge_port_t;

typedef struct fw_bridge_config {
    uint8_t mac_addr[MAC802_BYTES];
    /* One Rx pool per interface, one Tx pool per Tx client on this interface */
    /* Region zero is this interface's Rx pool. */
    device_region_resource_t data_regions[FW_MAX_INTERFACES + SDDF_NET_MAX_CLIENTS];
    uint8_t num_data_regions;
    net_connection_resource_t local_rx;
    net_connection_resource_t local_tx;
    fw_bridge_port_t ports[FW_BRIDGE_MAX_PORTS];
    uint8_t num_ports;
} fw_bridge_config_t;

/* The bridge uses DMA addresses. virtio-net uses offsets into the VMM's mappings. */
typedef struct fw_wifi_pool {
    uint64_t io_addr;
    uint64_t vmm_offset;
    uint64_t size;
} fw_wifi_pool_t;

typedef struct fw_wifi_link_config {
    net_connection_resource_t vmm_rx;
    net_connection_resource_t vmm_tx;
    /* Pool zero is the LAN Rx pool, the only pool writable by the VMM. */
    fw_wifi_pool_t pools[FW_MAX_INTERFACES + SDDF_NET_MAX_CLIENTS];
    uint8_t num_pools;
    region_resource_t stats;
    uint8_t control_ch;
} fw_wifi_link_config_t;

typedef struct fw_ap_transport_config {
    region_resource_t rx_queue;
    region_resource_t rx_data;
    region_resource_t tx_queue;
    region_resource_t tx_data;
    uint8_t ch;
} fw_ap_transport_config_t;

typedef struct fw_ap_control_config {
    fw_ap_transport_config_t transport;
    region_resource_t state;
    uint8_t webserver_ch;
    uint8_t link_ch;
} fw_ap_control_config_t;

typedef struct fw_net_virt_tx_config {
    uint8_t interface;
    fw_connection_resource_t active_clients[FW_MAX_FW_CLIENTS];
    uint8_t num_active_clients;
    device_region_resource_t data_regions[FW_MAX_INTERFACES];
    uint8_t num_data_regions;
    fw_data_connection_resource_t free_clients[FW_MAX_FW_CLIENTS];
    uint8_t num_free_clients;
} fw_net_virt_tx_config_t;

typedef struct fw_net_match_rule {
    uint8_t client;
    /* Eth-type of traffic to be routed to each client */
    uint16_t ethtype;
    /* Sub-type of traffic to be routed to each client. If ethtype == IPv4, this
    field holds IPv4 protocol numbers. If ethtype == ARP, this field holds ARP
    opcodes */
    uint16_t subtype;
    /* TCP/UDP destination port in host byte order. Zero matches any port. */
    uint16_t port;
    /* IPv4 destination address in wire byte order. Zero matches any address. */
    uint32_t dst_ip;
    /* Allow rule while the interface has no address. */
    bool no_ip;
} fw_net_match_rule_t;

typedef struct fw_net_virt_rx_config {
    uint8_t interface;
    bool initial_up;
    fw_interface_update_t update;
    /* Rules are evaluated in order. One client may have several rules. */
    fw_net_match_rule_t active_rules[FW_MAX_NET_MATCH_RULES];
    uint8_t num_active_rules;
    fw_connection_resource_t free_clients[FW_MAX_FW_CLIENTS];
    uint8_t num_free_clients;
} fw_net_virt_rx_config_t;

typedef struct fw_arp_connection {
    region_resource_t request;
    region_resource_t response;
    uint16_t capacity;
    uint8_t ch;
} fw_arp_connection_t;

typedef struct fw_arp_requester_config {
    uint8_t interface;
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    fw_interface_update_t update;
    fw_arp_connection_t arp_clients[FW_MAX_ARP_REQUESTER_CLIENTS];
    uint8_t num_arp_clients;
    uint8_t client_max_retries[FW_MAX_ARP_REQUESTER_CLIENTS];
    region_resource_t arp_cache;
    uint16_t arp_cache_capacity;
} fw_arp_requester_config_t;

typedef struct fw_arp_responder_config {
    uint8_t interface;
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    fw_interface_update_t update;
} fw_arp_responder_config_t;

typedef struct fw_dhcp_client_config {
    uint8_t interface;
    uint8_t mac_addr[MAC802_BYTES];
    fw_arp_connection_t arp_queue;
    uint8_t rx_ch;
    uint8_t router_ch;
    uint8_t arp_requester_ch;
    uint8_t arp_responder_ch;
    uint8_t icmp_ch;
    uint8_t filter_chs[FW_MAX_FILTERS];
    uint8_t num_filter_chs;
} fw_dhcp_client_config_t;

typedef struct fw_dhcp_server_config {
    uint8_t interface;
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    uint32_t pool_start;
    uint16_t pool_size;
    uint32_t netmask;
    uint32_t router;
    uint32_t dns;
    uint32_t lease_time;
    char domain[FW_MAX_DOMAIN_NAME_LEN + 1];
    bool authoritative;
    bool dns_enabled;
    uint8_t dns_ch;
    /* This region is only mapped in when DNS server is enabled */
    region_resource_t dns_update;
    fw_arp_connection_t arp_queue;
    region_resource_t lease_table;
    uint16_t lease_table_capacity;
} fw_dhcp_server_config_t;

typedef struct fw_dns_server_config {
    uint8_t interface;
    uint8_t num_interfaces;
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    uint32_t upstream;
    uint16_t forward_port;
    char domain[FW_MAX_DOMAIN_NAME_LEN + 1];
    uint32_t lease_pool_start;
    uint16_t lease_pool_size;
    uint8_t dhcp_ch;
    /* Read-only view of the paired DHCP server's published leases */
    region_resource_t dhcp_update;
    fw_connection_resource_t router;
} fw_dns_server_config_t;

typedef struct fw_webserver_router_config {
    uint8_t routing_ch;
    region_resource_t routing_table;
    uint16_t routing_table_capacity;
    fw_connection_resource_t rx_active;
} fw_webserver_router_config_t;

typedef struct fw_router_interface {
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    uint32_t subnet;
    /* DHCP interfaces start with IP/subnet zeroed and no connected route. */
    bool dhcp_client;
    fw_interface_update_t update;
    fw_connection_resource_t rx_free;
    fw_connection_resource_t tx_active;
    region_resource_t data;
    fw_arp_connection_t arp_queue;
    region_resource_t arp_cache;
    uint16_t arp_cache_capacity;
    fw_connection_resource_t filters[FW_MAX_FILTERS];
    uint8_t num_filters;
    fw_connection_resource_t dns_server;
    region_resource_t packet_queue;
    uint16_t packet_queue_capacity;
} fw_router_interface_t;

typedef struct fw_router_config {
    fw_router_interface_t interfaces[FW_MAX_INTERFACES];
    uint8_t num_interfaces;
    fw_webserver_router_config_t webserver;
    fw_routing_entry_t initial_routes[FW_MAX_INITIAL_ROUTES];
    uint8_t num_initial_routes;
    fw_connection_resource_t icmp_module;
} fw_router_config_t;

typedef struct fw_icmp_module_interface_config {
    /* MAC address of interface */
    uint8_t mac_addr[MAC802_BYTES];
    /* IP address of interface */
    uint32_t ip;
    fw_interface_update_t update;
    fw_connection_resource_t filters[FW_MAX_FILTERS];
    uint8_t num_filters;
} fw_icmp_module_interface_config_t;

typedef struct fw_icmp_module_config {
    fw_icmp_module_interface_config_t interfaces[FW_MAX_INTERFACES];
    uint8_t num_interfaces;
    fw_connection_resource_t router;
} fw_icmp_module_config_t;

typedef struct fw_webserver_filter_config {
    uint16_t protocol;
    uint8_t ch;
    region_resource_t rules;
    uint16_t rules_capacity;
    uint8_t actions[FW_FILTER_NUM_ACTIONS];
} fw_webserver_filter_config_t;

typedef struct fw_filter_config {
    uint8_t interface;
    fw_interface_update_t update;
    fw_connection_resource_t router;
    region_resource_t internal_instances;
    region_resource_t external_instances[FW_MAX_INTERFACES];
    uint8_t num_external_instances;
    uint16_t instances_capacity;
    fw_webserver_filter_config_t webserver;
    region_resource_t rule_id_bitmap;
    fw_connection_resource_t icmp_module;
    fw_rule_t initial_rules[FW_MAX_INITIAL_FILTER_RULES];
    uint8_t num_initial_rules;
} fw_filter_config_t;

typedef struct fw_webserver_interface_config {
    uint8_t mac_addr[MAC802_BYTES];
    uint32_t ip;
    uint8_t subnet;
    bool dhcp_client;
    char name[FW_MAX_INTERFACE_NAME_LEN + 1];
    fw_webserver_filter_config_t filters[FW_MAX_FILTERS];
    uint8_t num_filters;
    region_resource_t data;
    fw_connection_resource_t rx_free;
    region_resource_t lease_table;
    uint16_t lease_table_capacity;
    uint32_t lease_pool_start;
    uint16_t lease_pool_size;
} fw_webserver_interface_config_t;

typedef struct fw_webserver_config {
    fw_webserver_interface_config_t interfaces[FW_MAX_INTERFACES];
    uint8_t num_interfaces;
    fw_webserver_router_config_t router;
    fw_arp_connection_t arp_queue;
    // TODO: Temporary work around until webserver transmits via router.
    uint8_t tx_interface;
    bool wifi_enabled;
    uint8_t ap_control_ch;
    uint8_t wifi_interface;
    region_resource_t ap_state;
    region_resource_t wifi_link_stats;
} fw_webserver_config_t;
