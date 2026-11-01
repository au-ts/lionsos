/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <os/sddf.h>
#include <sddf/network/config.h>
#include <sddf/network/queue.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <sddf/util/si_units.h>
#include <sddf/util/util.h>
#include <lions/firewall/checksum.h>
#include <lions/firewall/config.h>
#include <lions/firewall/dns.h>
#include <lions/firewall/ethernet.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/queue.h>
#include <lions/firewall/udp.h>
#include "dns_local.h"

__attribute__((__section__(".fw_dns_server_config"))) fw_dns_server_config_t dns_config;
__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;
__attribute__((__section__(".net_config_0"))) net_client_config_t net_config_0;
__attribute__((__section__(".net_config_1"))) net_client_config_t net_config_1;
__attribute__((__section__(".net_config_2"))) net_client_config_t net_config_2;
__attribute__((__section__(".net_config_3"))) net_client_config_t net_config_3;

// TODO: Make this dynamic
_Static_assert(FW_MAX_INTERFACES == 4, "DNS network config sections must follow FW_MAX_INTERFACES");

static net_client_config_t *net_configs[FW_MAX_INTERFACES] = {
    &net_config_0,
    &net_config_1,
    &net_config_2,
    &net_config_3,
};
static net_queue_handle_t rx_queues[FW_MAX_INTERFACES];
static net_queue_handle_t tx_queue;
static fw_queue_t router_queue;
static dns_local_t local;

#define DNS_FORWARD_CAPACITY 64
#define DNS_FORWARD_TIMEOUT_NS (10ULL * NS_IN_S)
#define DNS_EXPIRY_TIMER_NS NS_IN_S
/* RFC 1035 gives DNS over UDP a limit of 512 bytes incl DNS header */
#define DNS_RESPONSE_MAX_LEN 512

typedef struct dns_client {
    uint8_t mac[MAC802_BYTES];
    /* Wire byte order */
    uint32_t ip;
    /* Wire byte order */
    uint16_t port;
    /* Host byte order */
    uint16_t id;
} dns_client_t;

typedef struct dns_forward {
    /* Expiry of zero identifies an unused slot. */
    uint64_t expiry;
    uint16_t upstream_id;
    dns_client_t client;
    bool has_question;
    dns_question_t question;
} dns_forward_t;

typedef struct dns_packet {
    eth_hdr_t *eth;
    ipv4_hdr_t *ip;
    udp_hdr_t *udp;
    uint8_t *data;
    uint16_t len;
} dns_packet_t;

static dns_forward_t forwards[DNS_FORWARD_CAPACITY];
static uint16_t next_id;
static bool notify_router;
static bool transmitted;
static bool returned[FW_MAX_INTERFACES];

static bool packet_read(void *data, size_t len, dns_packet_t *packet)
{
    if (len < ETH_HDR_LEN + IPV4_HDR_LEN_MIN + sizeof(udp_hdr_t) + DNS_HEADER_LEN || len > NET_BUFFER_SIZE) {
        return false;
    }
    eth_hdr_t *eth = data;
    if (eth->ethtype != htons(ETH_TYPE_IP)) {
        return false;
    }
    ipv4_hdr_t *ip = (ipv4_hdr_t *)((uint8_t *)data + ETH_HDR_LEN);
    size_t ip_header_len = ip->ihl * 4;
    size_t ip_len = ntohs(ip->tot_len);
    if (ip->version != 4 || ip->protocol != IPV4_PROTO_UDP || ip_header_len < IPV4_HDR_LEN_MIN
        || ip_len > len - ETH_HDR_LEN || ip_len < ip_header_len + sizeof(udp_hdr_t) + DNS_HEADER_LEN || ip->more_frag
        || ip->frag_offset1 != 0 || ip->frag_offset2 != 0) {
        return false;
    }
    if (fw_internet_checksum(ip, ip_header_len) != 0) {
        return false;
    }
    udp_hdr_t *udp = (udp_hdr_t *)((uint8_t *)ip + ip_header_len);
    size_t udp_len = ntohs(udp->len);
    if (udp_len < sizeof(*udp) + DNS_HEADER_LEN || udp_len > ip_len - ip_header_len) {
        return false;
    }
    if (udp->check != 0 && calculate_transport_checksum(udp, udp_len, IPV4_PROTO_UDP, ip->src_ip, ip->dst_ip) != 0) {
        return false;
    }
    *packet = (dns_packet_t) {
        .eth = eth,
        .ip = ip,
        .udp = udp,
        .data = (uint8_t *)(udp + 1),
        .len = udp_len - sizeof(*udp),
    };
    return true;
}

static bool transmit(const uint8_t *data, uint16_t len, const dns_client_t *client)
{
    if (net_queue_empty_free(&tx_queue)) {
        return false;
    }
    net_buff_desc_t buffer;
    int err = net_dequeue_free(&tx_queue, &buffer);
    assert(!err);
    buffer.len = ETH_HDR_LEN + IPV4_HDR_LEN_MIN + sizeof(udp_hdr_t) + len;
    eth_hdr_t *eth = (eth_hdr_t *)((uint8_t *)net_configs[dns_config.interface]->tx_data.vaddr + buffer.io_or_offset);
    memcpy(eth->ethsrc_addr, dns_config.mac_addr, MAC802_BYTES);
    memcpy(eth->ethdst_addr, client->mac, MAC802_BYTES);
    eth->ethtype = htons(ETH_TYPE_IP);
    ipv4_hdr_t *ip = (ipv4_hdr_t *)((uint8_t *)eth + ETH_HDR_LEN);
    *ip = (ipv4_hdr_t) {
        .version = 4,
        .ihl = IPV4_HDR_LEN_MIN / 4,
        .tot_len = htons(buffer.len - ETH_HDR_LEN),
        .no_frag = 1,
        .ttl = 64,
        .protocol = IPV4_PROTO_UDP,
        .src_ip = dns_config.ip,
        .dst_ip = client->ip,
    };
    udp_hdr_t *udp = (udp_hdr_t *)(ip + 1);
    *udp = (udp_hdr_t) {
        .src_port = htons(DNS_SERVER_PORT),
        .dst_port = client->port,
        .len = htons(sizeof(*udp) + len),
    };
    uint8_t *response = (uint8_t *)(udp + 1);
    memcpy(response, data, len);
    response[0] = client->id >> 8;
    response[1] = client->id & 0xFFU;
#ifndef NETWORK_HW_HAS_CHECKSUM
    udp->check = calculate_transport_checksum(udp, sizeof(*udp) + len, IPV4_PROTO_UDP, ip->src_ip, ip->dst_ip);
    if (udp->check == 0) {
        udp->check = UINT16_MAX;
    }
    ip->check = fw_internet_checksum(ip, IPV4_HDR_LEN_MIN);
#endif
    err = net_enqueue_active(&tx_queue, buffer);
    assert(!err);
    transmitted = true;
    return true;
}

static uint16_t response_flags(const dns_message_t *query)
{
    // Mark response, recursion available
    // Copy opcode, recursion desired, and checking disabled from query
    return DNS_FLAG_QR | DNS_FLAG_RA | (query->header.flags & (DNS_FLAG_OPCODE_MASK | DNS_FLAG_RD | DNS_FLAG_CD));
}

static void send_error(const dns_message_t *query, bool has_question, uint8_t rcode, const dns_client_t *client)
{
    uint8_t response[DNS_HEADER_LEN + DNS_NAME_MAX_LEN + 4];
    dns_writer_t writer = { .data = response, .capacity = sizeof(response) };
    dns_hdr_t header = {
        .id = query->header.id,
        .flags = response_flags(query) | rcode,
        .qdcount = has_question,
    };
    dns_header_write(&writer, &header);
    if (has_question) {
        dns_question_write(&writer, &query->question);
    }
    transmit(response, writer.len, client);
}

static dns_forward_t *forward_find(uint16_t id)
{
    for (uint16_t i = 0; i < DNS_FORWARD_CAPACITY; i++) {
        if (forwards[i].expiry != 0 && forwards[i].upstream_id == id) {
            return &forwards[i];
        }
    }
    return NULL;
}

static dns_forward_t *forward_alloc(uint64_t now)
{
    dns_forward_t *slot = NULL;
    for (uint16_t i = 0; i < DNS_FORWARD_CAPACITY; i++) {
        if (forwards[i].expiry <= now) {
            forwards[i].expiry = 0;
            if (slot == NULL) {
                slot = &forwards[i];
            }
        }
    }
    if (slot != NULL) {
        // TODO: Randomly pick ID and source port at runtime for security
        do {
            next_id++;
        } while (forward_find(next_id) != NULL);
        *slot = (dns_forward_t) { .expiry = now + DNS_FORWARD_TIMEOUT_NS, .upstream_id = next_id };
    }
    return slot;
}

static bool forward_query(net_buff_desc_t buffer, dns_packet_t *packet, const dns_message_t *query,
                          const dns_client_t *client, uint64_t now)
{
    if (fw_queue_full(&router_queue)) {
        return false;
    }
    dns_forward_t *forward = forward_alloc(now);
    if (forward == NULL) {
        return false;
    }
    forward->client = *client;
    forward->has_question = query->header.qdcount == 1;
    if (forward->has_question) {
        forward->question = query->question;
    }

    packet->data[0] = forward->upstream_id >> 8;
    packet->data[1] = forward->upstream_id & 0xFFU;
    ipv4_hdr_t *ip = packet->ip;
    udp_hdr_t *udp = packet->udp;
    ip->src_ip = dns_config.ip;
    ip->dst_ip = dns_config.upstream;
    ip->ttl = 64;
    ip->tot_len = htons(ipv4_header_length(ip) + ntohs(udp->len));
    udp->src_port = htons(dns_config.forward_port);
    udp->dst_port = htons(DNS_SERVER_PORT);
    udp->check = 0;
    ip->check = 0;
#ifndef NETWORK_HW_HAS_CHECKSUM
    udp->check = calculate_transport_checksum(udp, ntohs(udp->len), IPV4_PROTO_UDP, ip->src_ip, ip->dst_ip);
    if (udp->check == 0) {
        udp->check = UINT16_MAX;
    }
    ip->check = fw_internet_checksum(ip, ipv4_header_length(ip));
#endif
    buffer.len = ETH_HDR_LEN + ntohs(ip->tot_len);
    int err = fw_enqueue(&router_queue, &buffer);
    assert(!err);
    notify_router = true;
    return true;
}

/* Handle a query from the client, maybe drop, maybe forward, maybe reply.
 * Returns true if the buffer was forwarded (i.e. ownership transferred to router).
 */
static bool handle_query(net_buff_desc_t buffer, dns_packet_t *packet, const dns_message_t *query,
                         dns_parse_result_t parsed, uint64_t now)
{
    dns_client_t client = { .ip = packet->ip->src_ip, .port = packet->udp->src_port, .id = query->header.id };
    memcpy(client.mac, packet->eth->ethsrc_addr, MAC802_BYTES);
    if (parsed != DNS_PARSE_OKAY) {
        send_error(query, false, parsed == DNS_PARSE_NOT_IMPLEMENTED ? DNS_RCODE_NOT_IMPLEMENTED : DNS_RCODE_FORMAT,
                   &client);
        return false;
    }

    // Standard queries should only have one question
    if (query->header.qdcount == 1) {
        uint8_t response[DNS_RESPONSE_MAX_LEN];
        dns_writer_t writer = { .data = response, .capacity = sizeof(response), .len = DNS_HEADER_LEN };
        dns_question_write(&writer, &query->question);
        size_t question_end = writer.len;
        dns_hdr_t header = { .id = query->header.id, .flags = response_flags(query), .qdcount = 1 };
        uint16_t ancount, nscount;
        dns_local_result_t result = dns_local_answer(&local, &query->question, now, &writer, &ancount, &nscount);
        header.ancount = ancount;
        header.nscount = nscount;
        if (result != DNS_LOCAL_EXTERNAL) {
            if (result == DNS_LOCAL_NOT_IMPLEMENTED) {
                header.flags |= DNS_RCODE_NOT_IMPLEMENTED;
            } else {
                header.flags |= DNS_FLAG_AA;
                if (result == DNS_LOCAL_NXDOMAIN) {
                    header.flags |= DNS_RCODE_NAME;
                } else if (result == DNS_LOCAL_NO_SPACE) {
                    header.flags |= DNS_FLAG_TC;
                    writer.len = question_end;
                }
            }
            dns_writer_t header_writer = { .data = response, .capacity = DNS_HEADER_LEN };
            dns_header_write(&header_writer, &header);
            transmit(response, writer.len, &client);
            return false;
        }
    }
    if (forward_query(buffer, packet, query, &client, now)) {
        return true;
    }

    // Forward failed, and we didn't want to locally answer, so send a server failure response
    send_error(query, query->header.qdcount == 1, DNS_RCODE_SERVER, &client);
    return false;
}

static void handle_response(const dns_packet_t *packet, const dns_message_t *reply, uint64_t now)
{
    dns_forward_t *forward = forward_find(reply->header.id);
    if (forward == NULL || forward->expiry <= now || reply->header.qdcount != forward->has_question) {
        return;
    }
    if (forward->has_question
        && (reply->question.type != forward->question.type || reply->question.class != forward->question.class
            || !dns_name_equal(&reply->question.name, &forward->question.name))) {
        return;
    }
    transmit(packet->data, packet->len, &forward->client);
    forward->expiry = 0;
}

/* Handle a packet from a given interface's Rx virtualiser.
 * Returns true if the buffer was forwarded (i.e. ownership transferred to router).
 */
static bool receive_packet(uint8_t interface, net_buff_desc_t buffer)
{
    void *data = (uint8_t *)net_configs[interface]->rx_data.vaddr + buffer.io_or_offset;
    dns_packet_t packet;
    if (!packet_read(data, buffer.len, &packet) || packet.ip->dst_ip != dns_config.ip) {
        return false;
    }

    bool response = packet.data[2] & (DNS_FLAG_QR >> 8);
    dns_message_t message;
    if (interface == dns_config.interface && packet.udp->dst_port == htons(DNS_SERVER_PORT) && !response) {
        dns_parse_result_t parsed = dns_message_parse(packet.data, packet.len, &message);
        return handle_query(buffer, &packet, &message, parsed, sddf_timer_time_now(timer_config.driver_id));
    }
    if (packet.udp->dst_port == htons(dns_config.forward_port) && packet.udp->src_port == htons(DNS_SERVER_PORT)
        && packet.ip->src_ip == dns_config.upstream && response
        && dns_message_parse_question(packet.data, packet.len, &message) == DNS_PARSE_OKAY) {
        handle_response(&packet, &message, sddf_timer_time_now(timer_config.driver_id));
    }
    return false;
}

static void receive(uint8_t interface)
{
    net_queue_handle_t *queue = &rx_queues[interface];
    while (true) {
        while (!net_queue_empty_active(queue)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_active(queue, &buffer);
            assert(!err);
            // receive_packet returns true if the buffer was forwarded to the router
            // if it was forwarded, we don't need to return it to the free queue (router/Tx virt will do that)
            if (!receive_packet(interface, buffer)) {
                err = net_enqueue_free(queue, buffer);
                assert(!err);
                returned[interface] = true;
            }
        }
        net_request_signal_active(queue);
        if (net_queue_empty_active(queue)) {
            break;
        }
        net_cancel_signal_active(queue);
    }
}

static void notify_pending(void)
{
    for (uint8_t i = 0; i < dns_config.num_interfaces; i++) {
        if (returned[i] && net_require_signal_free(&rx_queues[i])) {
            net_cancel_signal_free(&rx_queues[i]);
            microkit_notify(net_configs[i]->rx.id);
        }
        returned[i] = false;
    }
    if (transmitted && net_require_signal_active(&tx_queue)) {
        net_cancel_signal_active(&tx_queue);
        microkit_deferred_notify(net_configs[dns_config.interface]->tx.id);
    }
    transmitted = false;
    if (notify_router) {
        notify_router = false;
        microkit_notify(dns_config.router.ch);
    }
}

void init(void)
{
    assert(timer_config_check_magic(&timer_config));

    for (uint8_t i = 0; i < dns_config.num_interfaces; i++) {
        assert(net_config_check_magic(net_configs[i]));
        net_connection_resource_t *rx = &net_configs[i]->rx;
        net_queue_init(&rx_queues[i], rx->free_queue.vaddr, rx->active_queue.vaddr, rx->num_buffers);
    }
    net_connection_resource_t *tx = &net_configs[dns_config.interface]->tx;
    net_queue_init(&tx_queue, tx->free_queue.vaddr, tx->active_queue.vaddr, tx->num_buffers);
    net_buffers_init(&tx_queue, 0);
    fw_queue_init(&router_queue, dns_config.router.queue.vaddr, sizeof(net_buff_desc_t), dns_config.router.capacity);

    assert(dns_local_init(&local, &dns_config));
    next_id = (uint16_t)sddf_timer_time_now(timer_config.driver_id);
    sddf_timer_set_timeout(timer_config.driver_id, DNS_EXPIRY_TIMER_NS);

    // Handle any packets that arrived before we were ready
    for (uint8_t i = 0; i < dns_config.num_interfaces; i++) {
        receive(i);
    }
    notify_pending();
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    fw_dns_update_err_t err = FW_DNS_UPDATE_ERR_INVALID;
    seL4_Word count = microkit_msginfo_get_count(msginfo);
    seL4_Word type = microkit_msginfo_get_label(msginfo);
    if (ch == dns_config.dhcp_ch && count == 1 && microkit_mr_get(0) < dns_config.lease_pool_size) {
        uint16_t index = microkit_mr_get(0);
        if (type == FW_DNS_UPDATE_DELETE) {
            err = dns_local_delete(&local, index);
        } else if (type == FW_DNS_UPDATE_UPSERT) {
            fw_dns_update_t update;
            memcpy(&update, dns_config.dhcp_update.vaddr, sizeof(update));
            err = dns_local_upsert(&local, index, &update);
        }
    }
    microkit_mr_set(0, err);
    return microkit_msginfo_new(0, 1);
}

void notified(microkit_channel ch)
{
    if (ch == timer_config.driver_id) {
        uint64_t now = sddf_timer_time_now(timer_config.driver_id);
        dns_local_expire(&local, now);
        for (uint16_t i = 0; i < DNS_FORWARD_CAPACITY; i++) {
            if (forwards[i].expiry <= now) {
                forwards[i].expiry = 0;
            }
        }
        sddf_timer_set_timeout(timer_config.driver_id, DNS_EXPIRY_TIMER_NS);
    } else {
        for (uint8_t i = 0; i < dns_config.num_interfaces; i++) {
            if (ch == net_configs[i]->rx.id) {
                receive(i);
                break;
            }
        }
    }
    notify_pending();
}
