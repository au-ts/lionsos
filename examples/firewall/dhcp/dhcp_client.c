/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <string.h>
#include <os/sddf.h>
#include <sddf/network/config.h>
#include <sddf/network/queue.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <sddf/util/si_units.h>
#include <lions/firewall/arp.h>
#include <lions/firewall/common.h>
#include <lions/firewall/config.h>
#include <lions/firewall/queue.h>
#include "dhcp_client_protocol.h"

typedef enum {
    DHCP_CLIENT_INIT,
    DHCP_CLIENT_SELECTING,
    DHCP_CLIENT_REQUESTING,
    DHCP_CLIENT_PROBING,
    DHCP_CLIENT_BOUND,
    DHCP_CLIENT_RENEWING,
    DHCP_CLIENT_REBINDING,
    DHCP_CLIENT_DECLINING,
} dhcp_client_state_t;

typedef struct dhcp_client_lease {
    /* Addresses are in wire byte order. */
    uint32_t ip;
    uint8_t subnet;
    uint32_t server_ip;
    uint32_t gateway;
    uint32_t dns;
    uint64_t t1;
    uint64_t t2;
    uint64_t expiry;
} dhcp_client_lease_t;

typedef struct dhcp_client {
    dhcp_client_state_t state;
    uint32_t random;
    uint32_t xid;
    /* Selected offer, valid in REQUESTING. */
    uint32_t offered_ip;
    uint32_t offered_server;
    uint64_t exchange_start;
    uint64_t request_start;
    /* A packet for the current state was queued. request_start records the first send. */
    bool sent;
    uint8_t retries;
    uint64_t retry_deadline;
    uint64_t retry_interval;
    /* Renewal next hop state, used only in RENEWING. */
    uint32_t next_hop;
    uint8_t next_hop_mac[MAC802_BYTES];
    bool awaiting_arp;
    bool next_hop_resolved;
    /* Probe state applies only to the candidate in PROBING. */
    bool probe_queued;
    uint64_t probe_deadline;
    bool has_lease;
    dhcp_client_lease_t lease;
    /* Validated ACK, held separately while probing or sending DECLINE. */
    dhcp_client_lease_t candidate;
    /* Number of gratuitous ARP announcements to send */
    uint8_t announcements;
    uint64_t announce_deadline;
} dhcp_client_t;

__attribute__((__section__(".net_client_config"))) net_client_config_t net_config;
__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;
__attribute__((__section__(".fw_dhcp_client_config"))) fw_dhcp_client_config_t dhcp_config;

static dhcp_client_t client;
static net_queue_handle_t rx_queue;
static net_queue_handle_t tx_queue;
static fw_queue_t arp_req_queue;
static fw_queue_t arp_resp_queue;
static bool transmitted;
static bool notify_arp;

#define DHCP_RETRY_BASE (4ULL * NS_IN_S)
#define DHCP_RETRY_CAP (64ULL * NS_IN_S)
#define DHCP_REQUEST_ATTEMPTS 4
#define DHCP_QUEUE_RETRY (250ULL * NS_IN_MS)
#define DHCP_PROBE_TIMEOUT (10ULL * NS_IN_S)
#define DHCP_DECLINE_HOLD (10ULL * NS_IN_S)
#define DHCP_NAK_HOLD (2ULL * NS_IN_S)
#define DHCP_RENEW_RETRY_MIN (60ULL * NS_IN_S)
#define DHCP_ANNOUNCE_INTERVAL (2ULL * NS_IN_S)

static const uint8_t broadcast_mac[MAC802_BYTES] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

static void set_state(dhcp_client_state_t state, uint64_t now)
{
    static const char *const names[] = {
        "INIT", "SELECTING", "REQUESTING", "PROBING", "BOUND", "RENEWING", "REBINDING", "DECLINING",
    };
    if (client.state != state) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u t=%lu ms: %s -> %s xid=0x%x\n", dhcp_config.interface,
                     (unsigned long)(now / NS_IN_MS), names[client.state], names[state], client.xid);
    }
    client.state = state;
    client.sent = false;
    client.retries = 0;
    client.retry_interval = DHCP_RETRY_BASE;
    client.retry_deadline = now;
    client.awaiting_arp = false;
    client.next_hop_resolved = false;
    client.probe_queued = false;
}

static bool take_tx_buffer(net_buff_desc_t *buffer)
{
    if (net_queue_empty_free(&tx_queue)) {
        net_request_signal_free(&tx_queue);
        if (net_queue_empty_free(&tx_queue)) {
            return false;
        }
    }
    net_cancel_signal_free(&tx_queue);
    int err = net_dequeue_free(&tx_queue, buffer);
    assert(!err);
    return true;
}

static bool transmit_dhcp(const dhcp_client_request_t *request)
{
    net_buff_desc_t buffer;
    if (!take_tx_buffer(&buffer)) {
        return false;
    }
    void *packet = (uint8_t *)net_config.tx_data.vaddr + buffer.io_or_offset;
    buffer.len = dhcp_client_request_build(packet, NET_BUFFER_SIZE, dhcp_config.mac_addr, request);
    assert(buffer.len != 0);
    int err = net_enqueue_active(&tx_queue, buffer);
    assert(!err);
    transmitted = true;
    return true;
}

static bool announce_address(uint32_t ip)
{
    net_buff_desc_t buffer;
    if (!take_tx_buffer(&buffer)) {
        return false;
    }
    void *packet = (uint8_t *)net_config.tx_data.vaddr + buffer.io_or_offset;
    buffer.len = dhcp_client_announcement_build(packet, NET_BUFFER_SIZE, dhcp_config.mac_addr, ip);
    int err = net_enqueue_active(&tx_queue, buffer);
    assert(!err);
    transmitted = true;
    return true;
}

static bool interface_call(microkit_channel ch, fw_interface_pp_type_t operation, unsigned count)
{
    microkit_ppcall(ch, microkit_msginfo_new(operation, count));
    uint64_t err = microkit_mr_get(FW_INTERFACE_RET_ERR);
    if (err != FW_INTERFACE_ERR_OKAY) {
        LOG_FIREWALL_ERR("DHCP CLIENT", "interface %u: operation %u on channel %u failed: %lu\n", dhcp_config.interface,
                         operation, ch, err);
    }
    return err == FW_INTERFACE_ERR_OKAY;
}

static void update_address(microkit_channel ch, uint32_t ip)
{
    microkit_mr_set(FW_INTERFACE_ARG_IP, ip);
    bool okay = interface_call(ch, FW_INTERFACE_UPDATE, FW_INTERFACE_UPDATE_NUM_ARGS);
    assert(okay);
}

static void deconfigure_interface(void)
{
    bool okay = interface_call(dhcp_config.rx_ch, FW_INTERFACE_QUIESCE, 0);
    assert(okay);
    for (uint8_t i = 0; i < dhcp_config.num_filter_chs; i++) {
        okay = interface_call(dhcp_config.filter_chs[i], FW_INTERFACE_QUIESCE, 0);
        assert(okay);
    }
    okay = interface_call(dhcp_config.router_ch, FW_INTERFACE_DEACTIVATE, 0);
    assert(okay);
    update_address(dhcp_config.arp_requester_ch, 0);
    update_address(dhcp_config.arp_responder_ch, 0);
    update_address(dhcp_config.icmp_ch, 0);
}

static bool configure_interface(const dhcp_client_lease_t *lease, bool changed)
{
    if (changed) {
        deconfigure_interface();
        // Get ARP requester ready first to send ARP requests for router
        update_address(dhcp_config.arp_requester_ch, lease->ip);
    }
    microkit_mr_set(FW_INTERFACE_ARG_IP, lease->ip);
    microkit_mr_set(FW_INTERFACE_ARG_SUBNET, lease->subnet);
    microkit_mr_set(FW_INTERFACE_ARG_GATEWAY, lease->gateway);
    microkit_mr_set(FW_INTERFACE_ARG_DNS, lease->dns);
    microkit_mr_set(FW_INTERFACE_ARG_LEASE_EXPIRY, lease->expiry);
    bool okay = interface_call(dhcp_config.router_ch, changed ? FW_INTERFACE_ACTIVATE : FW_INTERFACE_REFRESH,
                               FW_INTERFACE_LEASE_NUM_ARGS);
    if (!okay) {
        if (changed) {
            update_address(dhcp_config.arp_requester_ch, 0);
        }
        return false;
    }
    if (changed) {
        update_address(dhcp_config.arp_responder_ch, lease->ip);
        update_address(dhcp_config.icmp_ch, lease->ip);
        okay = interface_call(dhcp_config.rx_ch, FW_INTERFACE_ACTIVATE, 0);
        assert(okay);
    }
    return true;
}

static bool request_arp(uint32_t ip, bool fresh)
{
    if (fresh) {
        // We have no address - make the ARP requester drop any cached entries and send a new request
        // Both negative and positive responses should be dropped
        update_address(dhcp_config.arp_requester_ch, 0);
    }
    fw_arp_request_t request = { .ip = ip };
    if (fw_enqueue(&arp_req_queue, &request)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: ARP queue full for %s\n", dhcp_config.interface,
                     ipaddr_to_string(ip, ip_addr_buf0));
        return false;
    }
    LOG_FIREWALL("DHCP CLIENT", "interface %u: queued ARP %s for %s\n", dhcp_config.interface,
                 fresh ? "probe" : "lookup", ipaddr_to_string(ip, ip_addr_buf0));
    notify_arp = true;
    return true;
}

/* Pseudo-random number generator for transaction IDs and retry jitter */
static uint32_t random_next(void)
{
    // https://en.wikipedia.org/wiki/Linear_congruential_generator
    client.random = client.random * 1664525U + 1013904223U;
    return client.random;
}

static void new_exchange(dhcp_client_state_t state, uint64_t now)
{
    client.xid = random_next();
    set_state(state, now);
}

static void discover(uint64_t now)
{
    new_exchange(DHCP_CLIENT_SELECTING, now);
    client.exchange_start = now;
}

static void drop_lease(void)
{
    if (client.has_lease) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: removing lease %s\n", dhcp_config.interface,
                     ipaddr_to_string(client.lease.ip, ip_addr_buf0));
        deconfigure_interface();
        client.has_lease = false;
    }
    client.announcements = 0;
}

static void hold(uint64_t now, uint64_t delay)
{
    set_state(DHCP_CLIENT_INIT, now);
    client.retry_deadline = now + delay;
}

/* Generate a retry delay for acquiring a lease. Each call doubles the back-off, capped at 64s. 
 * As suggested by RFC, delay has +-1s of randomisation
 */
static uint64_t acquisition_retry(void)
{
    uint64_t delay = client.retry_interval - NS_IN_S + random_next() % (2 * NS_IN_S + 1);
    client.retry_interval = MIN(client.retry_interval * 2, DHCP_RETRY_CAP);
    return delay;
}

/* Generate a retry delay for renewing or rebinding a lease. Retry interval is half remaining time until
 * T2 or expiry, with a minimum of 60s.
 */
static uint64_t extension_retry(uint64_t now)
{
    uint64_t end = client.state == DHCP_CLIENT_RENEWING ? client.lease.t2 : client.lease.expiry;
    return MAX((end - now) / 2, DHCP_RENEW_RETRY_MIN);
}

static void bind_lease(uint64_t now)
{
    bool changed = !client.has_lease || client.lease.ip != client.candidate.ip
                || client.lease.subnet != client.candidate.subnet || client.lease.gateway != client.candidate.gateway;
    if (!configure_interface(&client.candidate, changed)) {
        drop_lease();
        hold(now, NS_IN_S);
        return;
    }

    client.lease = client.candidate;
    client.has_lease = true;
    set_state(DHCP_CLIENT_BOUND, now);
    LOG_FIREWALL("DHCP CLIENT", "interface %u: lease active %s/%u gateway=%s expiry_ns=%lu\n", dhcp_config.interface,
                 ipaddr_to_string(client.lease.ip, ip_addr_buf0), client.lease.subnet,
                 ipaddr_to_string(client.lease.gateway, ip_addr_buf1), client.lease.expiry);
    client.retry_deadline = UINT64_MAX;
    if (changed) {
        client.announcements = 2;
        client.announce_deadline = now;
    }
}

/* Verify that an IP is not a network or broadcast address within a subnet.
 * Not relevant for /31 or /32.
 */
static bool subnet_host_usable(uint32_t ip, uint8_t prefix)
{
    if (prefix >= 31) {
        return true;
    }

    uint32_t host_mask = ~subnet_mask(prefix);
    uint32_t host = ip & host_mask;
    return host != 0 && host != host_mask;
}

static bool lease_from_ack(const dhcp_hdr_t *hdr, const dhcp_client_options_t *options, uint64_t now)
{
    uint32_t expected = client.has_lease ? client.lease.ip : client.offered_ip;
    /* A renewal from the same server may omit unchanged configuration. */
    bool same_server = client.has_lease && options->server_ip == client.lease.server_ip;
    dhcp_client_lease_t lease = {
        .ip = expected,
        .subnet = options->has_subnet || !same_server ? options->subnet : client.lease.subnet,
        .server_ip = options->server_ip,
        .gateway = options->gateway,
        .dns = options->has_dns || !same_server ? options->dns : client.lease.dns,
    };
    if (!options->has_gateway && same_server && lease.subnet == client.lease.subnet) {
        lease.gateway = client.lease.gateway;
    }
    if (hdr->yiaddr != expected || lease.subnet == 0 || options->lease_time == 0) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected ACK: ip=%s expected=%s prefix=%u lease_s=%u\n",
                     dhcp_config.interface, ipaddr_to_string(hdr->yiaddr, ip_addr_buf0),
                     ipaddr_to_string(expected, ip_addr_buf1), lease.subnet, options->lease_time);
        return false;
    }

    uint32_t mask = subnet_mask(lease.subnet);
    if (!subnet_host_usable(expected, lease.subnet)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected ACK: network or broadcast address\n",
                     dhcp_config.interface);
        return false;
    }
    if (lease.gateway != 0
        && (lease.gateway == expected || (lease.gateway & mask) != (expected & mask)
            || !subnet_host_usable(lease.gateway, lease.subnet))) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected ACK: invalid gateway %s\n", dhcp_config.interface,
                     ipaddr_to_string(lease.gateway, ip_addr_buf0));
        return false;
    }

    if (options->lease_time != UINT32_MAX) {
        uint64_t duration = (uint64_t)options->lease_time * NS_IN_S;
        uint64_t t1 = options->t1 != 0 ? (uint64_t)options->t1 * NS_IN_S : duration / 2;
        uint64_t t2 = options->t2 != 0 ? (uint64_t)options->t2 * NS_IN_S : duration / 8 * 7;
        if (t1 >= t2 || t2 >= duration) {
            t1 = duration / 2;
            t2 = duration / 8 * 7;
        }
        lease.t1 = client.request_start + t1;
        lease.t2 = client.request_start + t2;
        lease.expiry = client.request_start + duration;
        if (now >= lease.expiry) {
            LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected ACK: lease already expired\n", dhcp_config.interface);
            return false;
        }
    }
    client.candidate = lease;
    return true;
}

/* Handle lease expiration/extension events. */
static void advance(uint64_t now)
{
    if (client.has_lease && client.lease.expiry != 0) {
        if (now >= client.lease.expiry) {
            LOG_FIREWALL("DHCP CLIENT", "interface %u: lease expired\n", dhcp_config.interface);
            drop_lease();
            discover(now);
        } else if (now >= client.lease.t2 && client.state != DHCP_CLIENT_REBINDING) {
            if (client.state == DHCP_CLIENT_BOUND) {
                client.exchange_start = now;
            }
            new_exchange(DHCP_CLIENT_REBINDING, now);
        } else if (now >= client.lease.t1 && client.state == DHCP_CLIENT_BOUND) {
            new_exchange(DHCP_CLIENT_RENEWING, now);
            client.exchange_start = now;
            uint32_t mask = subnet_mask(client.lease.subnet);
            client.next_hop = (client.lease.server_ip & mask) == (client.lease.ip & mask) ? client.lease.server_ip
                                                                                          : client.lease.gateway;
        }
    }

    if (client.state == DHCP_CLIENT_PROBING
        && ((client.candidate.expiry != 0 && now >= client.candidate.expiry) || now >= client.probe_deadline)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: ARP probe or candidate lease timed out\n", dhcp_config.interface);
        discover(now);
    }
}

static void send_request(uint64_t now)
{
    dhcp_client_request_t request = {
        .xid = client.xid,
        .secs = MIN((now - client.exchange_start) / NS_IN_S, UINT16_MAX),
        .dst_ip = htonl(UINT32_MAX),
        .dst_mac = broadcast_mac,
    };
    switch (client.state) {
    case DHCP_CLIENT_SELECTING:
        request.msg_type = DHCP_MSG_DISCOVER;
        break;
    case DHCP_CLIENT_REQUESTING:
        request.msg_type = DHCP_MSG_REQUEST;
        request.requested_ip = client.offered_ip;
        request.server_ip = client.offered_server;
        break;
    case DHCP_CLIENT_RENEWING:
        // To renew, we first need to know the next hop MAC address so that we can send the request directly
        if (!client.next_hop_resolved) {
            if (client.next_hop == 0) {
                client.retry_deadline = now + extension_retry(now);
            } else if (request_arp(client.next_hop, false)) {
                client.awaiting_arp = true;
                client.retry_deadline = now + extension_retry(now);
            } else {
                client.retry_deadline = now + DHCP_QUEUE_RETRY;
            }
            return;
        }
        request.dst_ip = client.lease.server_ip;
        request.dst_mac = client.next_hop_mac;
        // Fall through
    case DHCP_CLIENT_REBINDING:
        request.msg_type = DHCP_MSG_REQUEST;
        request.ciaddr = client.lease.ip;
        break;
    case DHCP_CLIENT_DECLINING:
        request.msg_type = DHCP_MSG_DECLINE;
        request.requested_ip = client.candidate.ip;
        request.server_ip = client.candidate.server_ip;
        break;
    default:
        return;
    }

    if (!transmit_dhcp(&request)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: no TX buffer for %s, retrying in 250 ms\n", dhcp_config.interface,
                     dhcp_message_type_name(request.msg_type));
        client.retry_deadline = now + DHCP_QUEUE_RETRY;
        return;
    }
    if (!client.sent) {
        client.request_start = now;
        client.sent = true;
    }
    switch (client.state) {
    case DHCP_CLIENT_SELECTING:
    case DHCP_CLIENT_REQUESTING:
        client.retry_deadline = now + acquisition_retry();
        if (client.state == DHCP_CLIENT_REQUESTING) {
            client.retries++;
        }
        break;
    case DHCP_CLIENT_DECLINING:
        hold(now, DHCP_DECLINE_HOLD);
        break;
    default:
        // Drop our cached next hop MAC (we will re-resolve it if we need it again)
        // ARP requester can still cache it, we don't want our own cache expiry separate to ARP requester
        client.next_hop_resolved = false;
        client.retry_deadline = now + extension_retry(now);
        break;
    }
    LOG_FIREWALL("DHCP CLIENT", "interface %u: queued %s xid=0x%x dst=%s next_attempt_ms=%lu\n", dhcp_config.interface,
                 dhcp_message_type_name(request.msg_type), request.xid, ipaddr_to_string(request.dst_ip, ip_addr_buf0),
                 (unsigned long)(client.retry_deadline / NS_IN_MS));
}

static void process_pending(uint64_t now)
{
    advance(now);
    if (now >= client.retry_deadline) {
        if (client.state == DHCP_CLIENT_INIT
            || (client.state == DHCP_CLIENT_REQUESTING && client.retries == DHCP_REQUEST_ATTEMPTS)) {
            discover(now);
        }
        if (client.state == DHCP_CLIENT_PROBING) {
            client.probe_queued = request_arp(client.candidate.ip, true);
            client.retry_deadline = client.probe_queued ? UINT64_MAX : now + DHCP_QUEUE_RETRY;
        } else {
            send_request(now);
        }
    }

    if (client.announcements != 0 && now >= client.announce_deadline) {
        if (announce_address(client.lease.ip)) {
            client.announcements--;
            client.announce_deadline = now + DHCP_ANNOUNCE_INTERVAL;
        } else {
            client.announce_deadline = now + DHCP_QUEUE_RETRY;
        }
    }
}

static void client_init(uint64_t now)
{
    client = (dhcp_client_t) { .random = now ^ (now >> 32) };
    for (size_t i = 0; i < MAC802_BYTES; i++) {
        client.random = client.random * 33U + dhcp_config.mac_addr[i];
    }
    client.retry_deadline = now + random_next() % (NS_IN_S + 1);
    LOG_FIREWALL("DHCP CLIENT", "interface %u: INIT t=%lu ms first_attempt_ms=%lu rx_ch=%u tx_ch=%u timer_ch=%u\n",
                 dhcp_config.interface, (unsigned long)(now / NS_IN_MS),
                 (unsigned long)(client.retry_deadline / NS_IN_MS), net_config.rx.id, net_config.tx.id,
                 timer_config.driver_id);
}

static uint64_t next_deadline(void)
{
    uint64_t deadline = client.retry_deadline;
    if (client.has_lease && client.lease.expiry != 0) {
        deadline = MIN(deadline, client.lease.expiry);
        if (client.state == DHCP_CLIENT_BOUND) {
            deadline = MIN(deadline, client.lease.t1);
        } else if (client.state == DHCP_CLIENT_RENEWING) {
            deadline = MIN(deadline, client.lease.t2);
        }
    }
    if (client.state == DHCP_CLIENT_PROBING) {
        deadline = MIN(deadline, client.probe_deadline);
        if (client.candidate.expiry != 0) {
            deadline = MIN(deadline, client.candidate.expiry);
        }
    }
    if (client.announcements != 0) {
        deadline = MIN(deadline, client.announce_deadline);
    }
    return deadline;
}

static void receive_packet(const void *data, size_t len, uint64_t now)
{
    // Handle any pending events before processing the next incoming packet
    // e.g. This could expire the current lease so we don't process a packet for an expired lease
    advance(now);

    dhcp_packet_t packet;
    dhcp_client_options_t options;
    if (!dhcp_packet_parse(data, len, DHCP_OP_BOOTREPLY, &packet)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected RX packet: invalid headers/checksum, len=%lu\n",
                     dhcp_config.interface, (unsigned long)len);
        return;
    }
    if (ntohl(packet.hdr->xid) != client.xid) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored RX xid=0x%x, expected 0x%x\n", dhcp_config.interface,
                     ntohl(packet.hdr->xid), client.xid);
        return;
    }
    if (memcmp(packet.hdr->chaddr, dhcp_config.mac_addr, MAC802_BYTES) != 0) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored RX: client MAC mismatch\n", dhcp_config.interface);
        return;
    }
    if (!dhcp_client_options_parse(&packet, dhcp_config.mac_addr, &options)) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: rejected RX: invalid options/client ID or missing server ID\n",
                     dhcp_config.interface);
        return;
    }
    LOG_FIREWALL("DHCP CLIENT", "interface %u: received %s xid=0x%x server=%s offered=%s\n", dhcp_config.interface,
                 dhcp_message_type_name(options.msg_type), client.xid,
                 ipaddr_to_string(options.server_ip, ip_addr_buf0), ipaddr_to_string(packet.hdr->yiaddr, ip_addr_buf1));

    // Determine expected client address
    uint32_t ip = client.has_lease                      ? client.lease.ip
                : client.state == DHCP_CLIENT_SELECTING ? packet.hdr->yiaddr
                                                        : client.offered_ip;
    uint8_t subnet = options.has_subnet || !client.has_lease ? options.subnet : client.lease.subnet;
    // Verify packet is targeting the expected address or is broadcast
    if (packet.dst_ip != htonl(UINT32_MAX) && packet.dst_ip != ip
        && (subnet == 0 || packet.dst_ip != (ip | ~subnet_mask(subnet)))) {
        LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored reply to unexpected destination %s\n", dhcp_config.interface,
                     ipaddr_to_string(packet.dst_ip, ip_addr_buf0));
        return;
    }

    if (options.msg_type == DHCP_MSG_OFFER) {
        if (client.state != DHCP_CLIENT_SELECTING || !client.sent || !dhcp_client_address_usable(packet.hdr->yiaddr)) {
            LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored OFFER: unexpected state or unusable address\n",
                         dhcp_config.interface);
            return;
        }
        client.offered_ip = packet.hdr->yiaddr;
        client.offered_server = options.server_ip;
        set_state(DHCP_CLIENT_REQUESTING, now);
    } else {
        // Handle ACK and NAK (option decode only accepts OFFER, ACK and NAK)
        if ((client.state != DHCP_CLIENT_REQUESTING && client.state != DHCP_CLIENT_RENEWING
             && client.state != DHCP_CLIENT_REBINDING)
            || !client.sent) {
            LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored %s: no matching request in this state\n",
                         dhcp_config.interface, dhcp_message_type_name(options.msg_type));
            return;
        }
        uint32_t server = client.has_lease ? client.lease.server_ip : client.offered_server;
        if (client.state != DHCP_CLIENT_REBINDING && options.server_ip != server) {
            LOG_FIREWALL("DHCP CLIENT", "interface %u: ignored reply from unexpected server\n", dhcp_config.interface);
            return;
        }
        if (options.msg_type == DHCP_MSG_NAK) {
            drop_lease();
            hold(now, DHCP_NAK_HOLD);
        } else if (lease_from_ack(packet.hdr, &options, now)) {
            if (client.has_lease) {
                // We already hold the lease, safe to update expiry etc
                bind_lease(now);
            } else {
                // Final check that nobody else is using the offered address
                set_state(DHCP_CLIENT_PROBING, now);
                client.probe_deadline = now + DHCP_PROBE_TIMEOUT;
            }
        }
    }
    process_pending(now);
}

static void handle_arp_response(const fw_arp_request_t *response, uint64_t now)
{
    advance(now);
    LOG_FIREWALL("DHCP CLIENT", "interface %u: ARP result for %s state=%u\n", dhcp_config.interface,
                 ipaddr_to_string(response->ip, ip_addr_buf0), response->state);
    if (client.state == DHCP_CLIENT_PROBING && client.probe_queued && response->ip == client.candidate.ip) {
        // We are using ARP to check if the offered IP is in use
        if (response->state == ARP_STATE_REACHABLE) {
            set_state(DHCP_CLIENT_DECLINING, now);
        } else if (response->state == ARP_STATE_UNREACHABLE) {
            bind_lease(now);
        }
    } else if (client.state == DHCP_CLIENT_RENEWING && client.awaiting_arp && response->ip == client.next_hop) {
        // We are using ARP to get the MAC address to send the DHCP renewal request to
        client.awaiting_arp = false;
        if (response->state == ARP_STATE_REACHABLE) {
            memcpy(client.next_hop_mac, response->mac_addr, MAC802_BYTES);
            client.next_hop_resolved = true;
            client.retry_deadline = now;
        }
    }
    process_pending(now);
}

static void receive(void)
{
    bool returned = false;
    while (true) {
        while (!net_queue_empty_active(&rx_queue)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_active(&rx_queue, &buffer);
            assert(!err);
            const void *packet = (uint8_t *)net_config.rx_data.vaddr + buffer.io_or_offset;
            receive_packet(packet, buffer.len, sddf_timer_time_now(timer_config.driver_id));
            err = net_enqueue_free(&rx_queue, buffer);
            assert(!err);
            returned = true;
        }
        net_request_signal_active(&rx_queue);
        if (net_queue_empty_active(&rx_queue)) {
            break;
        }
        net_cancel_signal_active(&rx_queue);
    }
    if (returned && net_require_signal_free(&rx_queue)) {
        net_cancel_signal_free(&rx_queue);
        microkit_notify(net_config.rx.id);
    }
}

static void arm_timer(void)
{
    uint64_t deadline = next_deadline();
    if (deadline != UINT64_MAX) {
        uint64_t now = sddf_timer_time_now(timer_config.driver_id);
        sddf_timer_set_timeout(timer_config.driver_id, deadline > now ? deadline - now : 0);
    }
}

void init(void)
{
    assert(net_config_check_magic(&net_config));
    assert(timer_config_check_magic(&timer_config));
    net_queue_init(&rx_queue, net_config.rx.free_queue.vaddr, net_config.rx.active_queue.vaddr,
                   net_config.rx.num_buffers);
    net_queue_init(&tx_queue, net_config.tx.free_queue.vaddr, net_config.tx.active_queue.vaddr,
                   net_config.tx.num_buffers);
    net_buffers_init(&tx_queue, 0);
    net_request_signal_active(&rx_queue);
    fw_queue_init(&arp_req_queue, dhcp_config.arp_queue.request.vaddr, sizeof(fw_arp_request_t),
                  dhcp_config.arp_queue.capacity);
    fw_queue_init(&arp_resp_queue, dhcp_config.arp_queue.response.vaddr, sizeof(fw_arp_request_t),
                  dhcp_config.arp_queue.capacity);
    client_init(sddf_timer_time_now(timer_config.driver_id));
    arm_timer();
}

void notified(microkit_channel ch)
{
    if (ch == net_config.rx.id) {
        receive();
    } else if (ch == dhcp_config.arp_queue.ch) {
        while (!fw_queue_empty(&arp_resp_queue)) {
            fw_arp_request_t response;
            int err = fw_dequeue(&arp_resp_queue, &response);
            assert(!err);
            handle_arp_response(&response, sddf_timer_time_now(timer_config.driver_id));
        }
    }
    process_pending(sddf_timer_time_now(timer_config.driver_id));
    if (notify_arp) {
        notify_arp = false;
        microkit_notify(dhcp_config.arp_queue.ch);
    }
    if (transmitted && net_require_signal_active(&tx_queue)) {
        net_cancel_signal_active(&tx_queue);
        microkit_deferred_notify(net_config.tx.id);
    }
    transmitted = false;
    arm_timer();
}
