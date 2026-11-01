/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stdint.h>
#include <os/sddf.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <sddf/network/queue.h>
#include <sddf/network/config.h>
#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>
#include <lions/firewall/arp.h>
#include <lions/firewall/checksum.h>
#include <lions/firewall/common.h>
#include <lions/firewall/config.h>
#include <lions/firewall/filter.h>
#include <lions/firewall/icmp.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/queue.h>
#include <lions/firewall/routing.h>
#include <lions/firewall/tcp.h>

__attribute__((__section__(".serial_client_config"))) serial_client_config_t serial_config;
__attribute__((__section__(".fw_router_config"))) fw_router_config_t router_config;

/* Port that the webserver is on. */
#define WEBSERVER_PORT 80

serial_queue_handle_t serial_tx_queue_handle;

/* DMA buffer data structures */
fw_queue_t fw_filters[FW_MAX_INTERFACES][FW_MAX_FILTERS];   /* Filter queues to
                                                             * receive packets */
fw_queue_t dns_servers[FW_MAX_INTERFACES];                  /* Locally originated DNS queries */
fw_queue_t rx_free[FW_MAX_INTERFACES];                      /* Queues to return free rx buffers */
fw_queue_t tx_active[FW_MAX_INTERFACES];                    /* Queues to transmit packets out interfaces */
fw_queue_t webserver;                                       /* Queue to route to webserver */
uintptr_t data_vaddr[FW_MAX_INTERFACES];                    /* Virtual address of rx buffer data regions */
fw_queue_t icmp_queue;                                      /* Queue to transmit ICMP requests to
                                                             * the ICMP module. */

/* Arp request/entry data structures */
fw_queue_t arp_req_queue[FW_MAX_INTERFACES];
fw_queue_t arp_resp_queue[FW_MAX_INTERFACES];
fw_arp_table_t arp_table[FW_MAX_INTERFACES];                /* ARP table holding all known ARP entries */
pkts_waiting_t pkt_waiting_queue[FW_MAX_INTERFACES];        /* Queues holding packets awaiting arp responses */

/* Routing data structures */
fw_routing_table_t *routing_table; /* Table holding next hop data for subnets */

typedef struct interface_state {
    uint32_t ip;
    uint8_t subnet;
    uint32_t gateway;
    uint32_t dns;
    uint64_t expiry;
} interface_state_t;

static interface_state_t interface_state[FW_MAX_INTERFACES];

/* Booleans to keep track of which components need to be notified */
static bool tx_net[FW_MAX_INTERFACES];      /* Packet has been transmitted to the network tx virtualiser */
static bool tx_webserver;                   /* Packet has been transmitted to the webserver */
static bool returned[FW_MAX_INTERFACES];    /* Buffer has been returned to the rx virtualiser */
static bool notify_arp[FW_MAX_INTERFACES];  /* Arp request has been enqueued */
static bool notify_icmp;                    /* Request has been enqueued to ICMP module */
static bool ping_response_enabled[FW_MAX_INTERFACES] = { true, true }; /* Whether to reply to ICMP echo requests */

/* Masks for checking whether it is a broadcast address or not */
#define MULTICAST_IP_MASK 0xf0000000
#define MULTICAST_IP_ADDR 0xe0000000
#define BROADCAST_IP_ADDR 0xffffffff
const uint8_t broadcast_mac_addr[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* Enqueue a request to the ICMP module to transmit a destination unreachable
packet back to source */
static bool enqueue_icmp_unreachable(fw_buff_desc_t buffer, uint32_t next_hop)
{
    uint8_t src_interface = buffer.interface;
    uintptr_t pkt_vaddr = data_vaddr[src_interface] + buffer.offset;

    /* Copy IP header into ICMP request */
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);
    uint8_t code = (next_hop == ip_hdr->dst_ip) ? ICMP_DEST_HOST_UNREACHABLE : ICMP_DEST_NET_UNREACHABLE;
    bool enqueued = icmp_enqueue_error(&icmp_queue, ICMP_DEST_UNREACHABLE, code, pkt_vaddr, src_interface);
    notify_icmp |= enqueued;
    return enqueued;
}

static void transmit_packet(fw_buff_desc_t buffer, uint8_t *mac_addr, uint8_t out_interface)
{
    uintptr_t pkt_vaddr = data_vaddr[buffer.interface] + buffer.offset;
    eth_hdr_t *eth_hdr = (eth_hdr_t *)pkt_vaddr;
    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);

    memcpy(&eth_hdr->ethdst_addr, mac_addr, MAC802_BYTES);
    memcpy(&eth_hdr->ethsrc_addr, router_config.interfaces[out_interface].mac_addr, MAC802_BYTES);

    /* Transmit packet out the NIC */
    LOG_FIREWALL("ROUTING",
                 "sending packet received on interface %u out of interface %u for ip %s with buffer "
                 "number %lu\n",
                 buffer.interface, out_interface, ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0),
                 buffer.offset / NET_BUFFER_SIZE);

    /* Checksum needs to be re-calculated as header has been modified */
    ip_hdr->check = 0;
#ifndef NETWORK_HW_HAS_CHECKSUM
    /* Recalculate IP packet checksum in software */
    ip_hdr->check = fw_internet_checksum(ip_hdr, ipv4_header_length(ip_hdr));
#endif

    int err = fw_enqueue(&tx_active[out_interface], &buffer);
    assert(!err);
    tx_net[out_interface] = true;
}

static void process_arp_waiting(uint8_t out_interface)
{
    while (!fw_queue_empty(&arp_resp_queue[out_interface])) {
        fw_arp_request_t response;
        int err = fw_dequeue(&arp_resp_queue[out_interface], &response);
        assert(!err);

        LOG_FIREWALL("ROUTING", "dequeuing response for ip %s on interface %u and MAC[0]= %x, MAC[5] = %x\n",
                     ipaddr_to_string(response.ip, ip_addr_buf0), out_interface, response.mac_addr[0],
                     response.mac_addr[5]);

        /* Check that we actually have a packet waiting. */
        pkt_waiting_node_t *root = pkt_waiting_find_node(&pkt_waiting_queue[out_interface], response.ip);
        if (!root) {
            LOG_FIREWALL("ROUTING", "received arp response but no corresponding packet is waiting.");
            continue;
        }

        /* Send or drop all matching ip packets */
        if (response.state == ARP_STATE_UNREACHABLE) {
            /* Invalid response, drop packet associated with the IP address */
            pkt_waiting_node_t *node = root;
            for (uint16_t i = 0; i < root->num_children + 1; i++) {
                bool icmp_enqueued = enqueue_icmp_unreachable(node->buffer, root->ip);
                if (!icmp_enqueued) {
                    LOG_FIREWALL("ROUTING", "could not enqueue ICMP unreachable on interface %u!\n",
                                 node->buffer.interface);
                }
                net_buff_desc_t net_buff = { .io_or_offset = node->buffer.offset, .len = node->buffer.len };
                err = fw_enqueue(&rx_free[node->buffer.interface], &net_buff);
                returned[node->buffer.interface] = true;
                assert(!err);
                node = pkts_waiting_next_child(&pkt_waiting_queue[out_interface], node);
            }
        } else {
            /* Substitute the MAC address and send packets out of the NIC */
            pkt_waiting_node_t *node = root;
            for (uint16_t i = 0; i < root->num_children + 1; i++) {
                transmit_packet(node->buffer, response.mac_addr, out_interface);
                node = pkts_waiting_next_child(&pkt_waiting_queue[out_interface], node);
            }
        }
        /* Free the packet waiting nodes */
        fw_routing_err_t routing_err = pkts_waiting_free_parent(&pkt_waiting_queue[out_interface], root);
        assert(routing_err == ROUTING_ERR_OKAY);
    }
}

static void route(void)
{
    for (uint8_t interface = 0; interface < router_config.num_interfaces; interface++) {
        fw_router_interface_t *iface = &router_config.interfaces[interface];
        uint8_t num_sources = iface->num_filters + (iface->dns_server.capacity != 0);
        for (uint8_t source = 0; source < num_sources; source++) {
            fw_queue_t *queue = source < iface->num_filters ? &fw_filters[interface][source] : &dns_servers[interface];
            while (!fw_queue_empty(queue)) {
                net_buff_desc_t buffer;
                int err = fw_dequeue(queue, &buffer);
                assert(!err);

                fw_buff_desc_t fw_buffer = { .offset = buffer.io_or_offset, .len = buffer.len, .interface = interface };
                uintptr_t pkt_vaddr = data_vaddr[interface] + buffer.io_or_offset;
                eth_hdr_t *eth_hdr = (eth_hdr_t *)pkt_vaddr;
                ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);

                LOG_FIREWALL("ROUTING", "received packet on interface %u for ip %s with buffer number %lu\n", interface,
                             ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0), buffer.io_or_offset / NET_BUFFER_SIZE);

                /* Drop packet from an IPless interface */
                if (interface_state[interface].ip == 0) {
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }

                /*
                 * Broadcast traffic should not be transmitted across subnets or
                 * retransmitted, thus it is explicitly dropped. Multicast traffic
                 * is not currently handled by the firewall.
                 */
                if (ip_hdr->dst_ip == BROADCAST_IP_ADDR
                    || !memcmp(eth_hdr->ethdst_addr, broadcast_mac_addr, MAC802_BYTES)
                    || (ip_hdr->dst_ip & MULTICAST_IP_MASK) == MULTICAST_IP_ADDR) {
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }

                if (eth_hdr->ethtype != htons(ETH_TYPE_IP)) {
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }

                /* Check if packet destined for the firewall */
                if (ip_hdr->dst_ip == interface_state[interface].ip) {
                    /* Check for webserver traffic */
                    tcp_hdr_t *tcp_pkt = (tcp_hdr_t *)(pkt_vaddr + transport_layer_offset(ip_hdr));
                    if (ip_hdr->protocol == IPV4_PROTO_TCP && tcp_pkt->dst_port == htons(WEBSERVER_PORT)) {
                        err = fw_enqueue(&webserver, &fw_buffer);
                        assert(!err);
                        tx_webserver = true;

                        LOG_FIREWALL("ROUTING", "transmitted packet from interface %u to webserver\n", interface);
                        continue;
                    }

                    /* Check for ICMP pings */
                    icmp_hdr_t *icmp_hdr = (icmp_hdr_t *)(pkt_vaddr + transport_layer_offset(ip_hdr));
                    if (ip_hdr->protocol == IPV4_PROTO_ICMP && icmp_hdr->type == ICMP_ECHO_REQ
                        && ping_response_enabled[interface]) {
                        notify_icmp |= icmp_enqueue_echo_reply(&icmp_queue, pkt_vaddr, interface);
                    }

                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }

                if (ip_hdr->ttl <= 1) {
                    notify_icmp |= icmp_enqueue_error(&icmp_queue, ICMP_TTL_EXCEED, ICMP_TIME_EXCEEDED_TTL, pkt_vaddr,
                                                      interface);
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }
                ip_hdr->ttl -= 1;

                uint32_t next_hop = ip_hdr->dst_ip;
                uint8_t subnet, out_interface;
                fw_routing_err_t fw_err = fw_routing_find_route(routing_table, &next_hop, &subnet, &out_interface);
                assert(fw_err == ROUTING_ERR_OKAY);

                if (next_hop == FW_ROUTING_NONEXTHOP || interface_state[out_interface].ip == 0
                    || next_hop == interface_state[out_interface].ip) {
                    /* No route or destined for the firewall but received on the wrong interface, drop packet  */
                    LOG_FIREWALL("ROUTING",
                                 "found no route for ip %s or received on the wrong interface, "
                                 "dropping packet\n",
                                 ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0));
                    fw_buff_desc_t fw_buffer = { .offset = buffer.io_or_offset,
                                                 .len = buffer.len,
                                                 .interface = interface };
                    enqueue_icmp_unreachable(fw_buffer, next_hop);
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                } else if ((~subnet_mask(subnet) | next_hop) == ip_hdr->dst_ip) {
                    /* Checks if destination IP address is a subnet broadcast, we do not transmit broadcast traffic across subnets */
                    LOG_FIREWALL("ROUTING", "dropping a subnet broadcast IP packet with destination %s\n",
                                 ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0));
                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                } else {
                    LOG_FIREWALL("ROUTING",
                                 "converted ip %s to next hop ip %s arrived on interface %u, exiting on out "
                                 "interface %u\n",
                                 ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf0),
                                 ipaddr_to_string(next_hop, ip_addr_buf1), interface, out_interface);
                }

                fw_arp_entry_t *arp = fw_arp_table_find_entry(&arp_table[out_interface], next_hop);
                /* destination unreachable or no space to store packet or send ARP
                 * request, drop packet */
                if ((arp != NULL && arp->state == ARP_STATE_UNREACHABLE)
                    || (pkt_waiting_full(&pkt_waiting_queue[out_interface])
                        && (arp == NULL || arp->state == ARP_STATE_PENDING))
                    || (arp == NULL && fw_queue_full(&arp_req_queue[out_interface]))) {

                    if (arp != NULL && arp->state == ARP_STATE_UNREACHABLE) {
                        int icmp_err = enqueue_icmp_unreachable(fw_buffer, next_hop);
                        if (icmp_err) {
                            LOG_FIREWALL("ROUTING", "could not enqueue ICMP unreachable!\n");
                        }
                    } else {
                        LOG_FIREWALL("ROUTING", "waiting packet or ARP request queue full, dropping packet!\n");
                    }

                    err = fw_enqueue(&rx_free[interface], &buffer);
                    assert(!err);
                    returned[interface] = true;
                    continue;
                }

                /* no entry in ARP table or request still pending, store packet
                and send ARP request or await ARP response */
                if (arp == NULL || arp->state == ARP_STATE_PENDING) {
                    pkt_waiting_node_t *root = pkt_waiting_find_node(&pkt_waiting_queue[out_interface], next_hop);
                    if (root) {
                        /* ARP request already enqueued, add node as child. */
                        fw_err = pkt_waiting_push_child(&pkt_waiting_queue[out_interface], root, fw_buffer);
                        assert(fw_err == ROUTING_ERR_OKAY);
                    } else {
                        /* Generate ARP request and enqueue packet. */
                        fw_arp_request_t request = { next_hop, { 0 }, ARP_STATE_INVALID };
                        err = fw_enqueue(&arp_req_queue[out_interface], &request);
                        assert(!err);
                        fw_err = pkt_waiting_push(&pkt_waiting_queue[out_interface], next_hop, fw_buffer);
                        assert(fw_err == ROUTING_ERR_OKAY);
                        notify_arp[out_interface] = true;
                    }

                    continue;
                }

                /* valid arp entry found, transmit packet */
                transmit_packet(fw_buffer, arp->mac_addr, out_interface);
            }
        }
    }
}

void init(void)
{
    serial_queue_init(&serial_tx_queue_handle, serial_config.tx.queue.vaddr, serial_config.tx.data.size,
                      serial_config.tx.data.vaddr);
    serial_putchar_init(serial_config.tx.id, &serial_tx_queue_handle);

    for (uint8_t interface = 0; interface < router_config.num_interfaces; interface++) {
        fw_router_interface_t *iface = &router_config.interfaces[interface];
        interface_state[interface].ip = iface->ip;
        interface_state[interface].subnet = iface->subnet;
        /* Set up firewall filter queues */
        for (int f = 0; f < iface->num_filters; f++) {
            fw_queue_init(&fw_filters[interface][f], iface->filters[f].queue.vaddr, sizeof(net_buff_desc_t),
                          iface->filters[f].capacity);
        }

        /* Maybe set up DNS server queue */
        if (iface->dns_server.capacity != 0) {
            fw_queue_init(&dns_servers[interface], iface->dns_server.queue.vaddr, sizeof(net_buff_desc_t),
                          iface->dns_server.capacity);
        }

        /* Set up virt rx firewall queue */
        fw_queue_init(&rx_free[interface], iface->rx_free.queue.vaddr, sizeof(net_buff_desc_t),
                      iface->rx_free.capacity);

        /* Set up virt tx firewall queue */
        fw_queue_init(&tx_active[interface], iface->tx_active.queue.vaddr, sizeof(fw_buff_desc_t),
                      iface->tx_active.capacity);

        data_vaddr[interface] = (uintptr_t)iface->data.vaddr;

        /* Initialise arp queues */
        fw_queue_init(&arp_req_queue[interface], iface->arp_queue.request.vaddr, sizeof(fw_arp_request_t),
                      iface->arp_queue.capacity);
        fw_queue_init(&arp_resp_queue[interface], iface->arp_queue.response.vaddr, sizeof(fw_arp_request_t),
                      iface->arp_queue.capacity);
        fw_arp_table_init(&arp_table[interface], (fw_arp_entry_t *)iface->arp_cache.vaddr, iface->arp_cache_capacity);

        /* Initialise the packet waiting queue from mapped in memory */
        assert(iface->packet_queue.vaddr != 0);
        pkt_waiting_init(&pkt_waiting_queue[interface], (void *)iface->packet_queue.vaddr,
                         iface->packet_queue_capacity);
    }

    fw_queue_init(&icmp_queue, router_config.icmp_module.queue.vaddr, sizeof(icmp_req_t),
                  router_config.icmp_module.capacity);

    /* Initialise routing table */
    fw_routing_table_init(&routing_table, router_config.webserver.routing_table.vaddr,
                          router_config.webserver.routing_table_capacity, router_config.initial_routes,
                          router_config.num_initial_routes);

    LOG_FIREWALL("ROUTING", "routing table initialized with %u entries:\n", routing_table->size);
    for (uint16_t i = 0; i < routing_table->size; i++) {
        LOG_FIREWALL("ROUTING", "  route %u: ip=%s subnet=%u interface=%u next_hop=%s\n", i,
                     ipaddr_to_string(routing_table->entries[i].ip, ip_addr_buf0), routing_table->entries[i].subnet,
                     routing_table->entries[i].interface,
                     ipaddr_to_string(routing_table->entries[i].next_hop, ip_addr_buf1));
    }

    assert(router_config.webserver.rx_active.queue.vaddr != 0);
    fw_queue_init(&webserver, router_config.webserver.rx_active.queue.vaddr, sizeof(fw_buff_desc_t),
                  router_config.webserver.rx_active.capacity);
}

/* Discard packets waiting on ARP before leaving the interface */
static void flush_waiting(uint8_t interface)
{
    pkts_waiting_t *waiting = &pkt_waiting_queue[interface];
    while (waiting->length != 0) {
        pkt_waiting_node_t *root = waiting->packets + waiting->head;
        pkt_waiting_node_t *node = root;
        for (uint16_t i = 0; i <= root->num_children; i++) {
            net_buff_desc_t buffer = { .io_or_offset = node->buffer.offset, .len = node->buffer.len };
            int err = fw_enqueue(&rx_free[node->buffer.interface], &buffer);
            assert(!err);
            returned[node->buffer.interface] = true;
            if (i < root->num_children) {
                node = pkts_waiting_next_child(waiting, node);
            }
        }
        pkts_waiting_free_parent(waiting, root);
    }
}

static void remove_lease_routes(uint8_t interface)
{
    const interface_state_t *state = &interface_state[interface];
    for (uint16_t i = 0; i < routing_table->size;) {
        const fw_routing_entry_t *entry = &routing_table->entries[i];
        bool connected = state->ip != 0 && entry->subnet == state->subnet
                      && entry->ip == (state->ip & subnet_mask(state->subnet)) && entry->next_hop == 0;
        bool gateway = state->gateway != 0 && entry->subnet == 0 && entry->next_hop == state->gateway;
        if (entry->interface == interface && (connected || gateway)) {
            fw_routing_table_remove_route(routing_table, i);
        } else {
            i++;
        }
    }
}

static void deactivate_interface(uint8_t interface)
{
    remove_lease_routes(interface);
    interface_state[interface] = (interface_state_t) { 0 };
    flush_waiting(interface);

    fw_router_interface_t *iface = &router_config.interfaces[interface];
    uint8_t sources = iface->num_filters + (iface->dns_server.capacity != 0);
    for (uint8_t source = 0; source < sources; source++) {
        fw_queue_t *queue = source < iface->num_filters ? &fw_filters[interface][source] : &dns_servers[interface];
        while (!fw_queue_empty(queue)) {
            net_buff_desc_t buffer;
            int err = fw_dequeue(queue, &buffer);
            assert(!err);
            err = fw_enqueue(&rx_free[interface], &buffer);
            assert(!err);
            returned[interface] = true;
        }
    }
    fw_arp_request_t response;
    while (!fw_queue_empty(&arp_resp_queue[interface])) {
        int err = fw_dequeue(&arp_resp_queue[interface], &response);
        assert(!err);
    }
    notify_arp[interface] = false;
    for (uint8_t i = 0; i < router_config.num_interfaces; i++) {
        if (returned[i]) {
            returned[i] = false;
            microkit_notify(router_config.interfaces[i].rx_free.ch);
        }
    }
}

static fw_interface_err_t activate_interface(uint8_t interface, const interface_state_t *lease)
{
    fw_routing_err_t err = fw_routing_table_add_route(routing_table, interface, lease->ip, lease->subnet, 0);
    if (err == ROUTING_ERR_OKAY && lease->gateway != 0) {
        // TODO: This probably should be a toggle? I don't think this was hardcoded before... (Forces dynamic routing to act as WAN)
        err = fw_routing_table_add_route(routing_table, interface, 0, 0, lease->gateway);
        if (err != ROUTING_ERR_OKAY) {
            // Roll back the other route we just added
            fw_routing_table_remove_route(routing_table, routing_table->size - 1);
        }
    }
    if (err != ROUTING_ERR_OKAY) {
        return err == ROUTING_ERR_FULL ? FW_INTERFACE_ERR_NO_CAPACITY : FW_INTERFACE_ERR_INVALID;
    }
    interface_state[interface] = *lease;
    return FW_INTERFACE_ERR_OKAY;
}

static fw_interface_err_t update_interface(uint8_t interface, microkit_msginfo msginfo)
{
    unsigned count = microkit_msginfo_get_count(msginfo);
    uint64_t label = microkit_msginfo_get_label(msginfo);
    interface_state_t *state = &interface_state[interface];
    if (label == FW_INTERFACE_DEACTIVATE && count == 0) {
        deactivate_interface(interface);
        return FW_INTERFACE_ERR_OKAY;
    }
    if ((label != FW_INTERFACE_ACTIVATE && label != FW_INTERFACE_REFRESH) || count != FW_INTERFACE_LEASE_NUM_ARGS
        || microkit_mr_get(FW_INTERFACE_ARG_IP) == 0 || microkit_mr_get(FW_INTERFACE_ARG_IP) > UINT32_MAX
        || microkit_mr_get(FW_INTERFACE_ARG_SUBNET) == 0 || microkit_mr_get(FW_INTERFACE_ARG_SUBNET) > 32
        || microkit_mr_get(FW_INTERFACE_ARG_GATEWAY) > UINT32_MAX
        || microkit_mr_get(FW_INTERFACE_ARG_DNS) > UINT32_MAX) {
        return FW_INTERFACE_ERR_INVALID;
    }
    interface_state_t lease = {
        .ip = microkit_mr_get(FW_INTERFACE_ARG_IP),
        .subnet = microkit_mr_get(FW_INTERFACE_ARG_SUBNET),
        .gateway = microkit_mr_get(FW_INTERFACE_ARG_GATEWAY),
        .dns = microkit_mr_get(FW_INTERFACE_ARG_DNS),
        .expiry = microkit_mr_get(FW_INTERFACE_ARG_LEASE_EXPIRY),
    };
    if (label == FW_INTERFACE_ACTIVATE) {
        if (state->ip != 0) {
            return FW_INTERFACE_ERR_INVALID;
        }
        return activate_interface(interface, &lease);
    }
    // REFRESH should only change dns or expiry
    if (state->ip != lease.ip || state->subnet != lease.subnet || state->gateway != lease.gateway) {
        return FW_INTERFACE_ERR_INVALID;
    }
    state->dns = lease.dns;
    state->expiry = lease.expiry;
    return FW_INTERFACE_ERR_OKAY;
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    for (uint8_t i = 0; i < router_config.num_interfaces; i++) {
        const fw_interface_update_t *update = &router_config.interfaces[i].update;
        if (update->enabled && ch == update->ch) {
            fw_interface_err_t err = update_interface(i, msginfo);
            microkit_mr_set(FW_INTERFACE_RET_ERR, err);
            return microkit_msginfo_new(0, 1);
        }
    }
    if (ch != router_config.webserver.routing_ch) {
        microkit_mr_set(ROUTER_RET_ERR, ROUTING_ERR_INVALID_ROUTE);
        return microkit_msginfo_new(0, 1);
    }

    switch (microkit_msginfo_get_label(msginfo)) {

    case FW_INTERFACE_STATUS: {
        if (microkit_msginfo_get_count(msginfo) != FW_INTERFACE_STATUS_NUM_ARGS
            || microkit_mr_get(FW_INTERFACE_STATUS_ARG_INTERFACE) >= router_config.num_interfaces) {
            microkit_mr_set(FW_INTERFACE_RET_ERR, FW_INTERFACE_ERR_INVALID);
            return microkit_msginfo_new(0, 1);
        }
        uint8_t interface = microkit_mr_get(FW_INTERFACE_STATUS_ARG_INTERFACE);
        const interface_state_t *state = &interface_state[interface];
        microkit_mr_set(FW_INTERFACE_RET_ERR, FW_INTERFACE_ERR_OKAY);
        microkit_mr_set(FW_INTERFACE_RET_IP, state->ip);
        microkit_mr_set(FW_INTERFACE_RET_SUBNET, state->subnet);
        microkit_mr_set(FW_INTERFACE_RET_GATEWAY, state->gateway);
        microkit_mr_set(FW_INTERFACE_RET_DNS, state->dns);
        microkit_mr_set(FW_INTERFACE_RET_LEASE_EXPIRY, state->expiry);
        return microkit_msginfo_new(0, FW_INTERFACE_NUM_RET);
    }
    case ROUTER_ADD_ROUTE: {
        uint32_t ip = microkit_mr_get(ROUTER_ADD_ARG_IP);
        uint8_t subnet = microkit_mr_get(ROUTER_ADD_ARG_SUBNET);
        uint32_t next_hop = microkit_mr_get(ROUTER_ADD_ARG_NEXT_HOP);
        uint8_t interface = microkit_mr_get(ROUTER_ADD_ARG_INTERFACE);
        assert(interface < router_config.num_interfaces);

        fw_routing_err_t err = fw_routing_table_add_route(routing_table, interface, ip, subnet, next_hop);

        LOG_FIREWALL("ROUTING", "add route. (ip %s, mask %u, next hop %s): %s\n", ipaddr_to_string(ip, ip_addr_buf0),
                     subnet, ipaddr_to_string(next_hop, ip_addr_buf1), fw_routing_err_str[err]);
        microkit_mr_set(ROUTER_RET_ERR, err);
        return microkit_msginfo_new(0, 1);
    }
    case ROUTER_DEL_ROUTE: {
        uint16_t route_id = microkit_mr_get(ROUTER_DELETE_ARG_ROUTE_ID);
        fw_routing_err_t err = fw_routing_table_remove_route(routing_table, route_id);

        LOG_FIREWALL("ROUTING", "delete route %u: %s\n", route_id, fw_routing_err_str[err]);
        microkit_mr_set(ROUTER_RET_ERR, err);
        return microkit_msginfo_new(0, 1);
    }
    case ROUTER_SET_PING_RESPONSE: {
        uint8_t interface = microkit_mr_get(ROUTER_PING_ARG_INTERFACE);
        assert(interface < router_config.num_interfaces);
        bool ping_state = microkit_mr_get(ROUTER_PING_ARG_PING_STATE);

        LOG_FIREWALL("ROUTING", "ping response %s on interface %u\n", ping_state ? "enabled" : "disabled", interface);
        ping_response_enabled[interface] = ping_state;
        microkit_mr_set(ROUTER_RET_ERR, ROUTING_ERR_OKAY);
        return microkit_msginfo_new(0, 1);
    }
    default:
        LOG_FIREWALL_ERR("ROUTING", "unknown request %lu on channel %u\n", microkit_msginfo_get_label(msginfo), ch);
        break;
    }

    return microkit_msginfo_new(0, 0);
}

void notified(microkit_channel ch)
{
    for (uint8_t interface = 0; interface < router_config.num_interfaces; interface++) {
        if (ch == router_config.interfaces[interface].arp_queue.ch) {
            /*
             * This is the channel between the ARP component and the
             * routing component
             */
            process_arp_waiting(interface);
        }
    }

    route();

    for (uint8_t interface = 0; interface < router_config.num_interfaces; interface++) {
        if (notify_arp[interface]) {
            notify_arp[interface] = false;
            microkit_notify(router_config.interfaces[interface].arp_queue.ch);
        }

        if (tx_net[interface]) {
            tx_net[interface] = false;
            microkit_notify(router_config.interfaces[interface].tx_active.ch);
        }

        if (returned[interface]) {
            returned[interface] = false;
            microkit_notify(router_config.interfaces[interface].rx_free.ch);
        }
    }

    if (notify_icmp) {
        notify_icmp = false;
        microkit_notify(router_config.icmp_module.ch);
    }

    if (tx_webserver) {
        tx_webserver = false;
        microkit_notify(router_config.webserver.rx_active.ch);
    }
}
