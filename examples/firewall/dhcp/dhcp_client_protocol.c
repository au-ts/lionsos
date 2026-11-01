/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <string.h>
#include <lions/firewall/common.h>
#include "dhcp_client_protocol.h"
#include <lions/firewall/arp.h>

static const uint8_t dhcp_param_req[] = {
    DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER,     DHCP_OPT_DNS,
    DHCP_OPT_LEASE_TIME,  DHCP_OPT_RENEWAL_T1, DHCP_OPT_REBINDING_T2,
};

#define DHCP_CLIENT_ID_LEN (1 + MAC802_BYTES)
#define DHCP_CLIENT_MAX_MSG_SIZE 576

/* Type, client ID, requested IP, server ID, parameter list, maximum size, END */
_Static_assert(DHCP_HDR_LEN + (2 + 1) + (2 + DHCP_CLIENT_ID_LEN) + 2 * (2 + sizeof(uint32_t))
                       + (2 + sizeof(dhcp_param_req)) + (2 + sizeof(uint16_t)) + 1
                   <= DHCP_MIN_MSG_LEN,
               "Client options exceed the minimum DHCP payload");

bool dhcp_client_address_usable(uint32_t ip)
{
    uint32_t host_ip = ntohl(ip);
    // Exclude this-network, loopback, multicast and reserved/broadcast addresses
    return host_ip >> 24 != 0 && host_ip >> 24 != 127 && host_ip < 0xe0000000U;
}

bool dhcp_client_options_parse(const dhcp_packet_t *packet, const uint8_t mac_addr[MAC802_BYTES],
                               dhcp_client_options_t *options)
{
    uint8_t msg_type = 0;
    uint8_t client_id[DHCP_CLIENT_ID_LEN];
    uint32_t server_ip = 0, mask = 0, gateway = 0, dns = 0, lease_time = 0, t1 = 0, t2 = 0;
    enum { MSG_TYPE, CLIENT_ID, SERVER_ID, MASK, ROUTER, DNS, LEASE_TIME, T1, T2 };
    dhcp_option_t fields[] = {
        [MSG_TYPE] = { .code = DHCP_OPT_MSG_TYPE, .data = &msg_type, .capacity = sizeof(msg_type) },
        [CLIENT_ID] = { .code = DHCP_OPT_CLIENT_ID, .data = client_id, .capacity = sizeof(client_id) },
        [SERVER_ID] = { .code = DHCP_OPT_SERVER_ID, .data = &server_ip, .capacity = sizeof(server_ip) },
        [MASK] = { .code = DHCP_OPT_SUBNET_MASK, .data = &mask, .capacity = sizeof(mask) },
        [ROUTER] = { .code = DHCP_OPT_ROUTER, .data = &gateway, .capacity = sizeof(gateway) },
        [DNS] = { .code = DHCP_OPT_DNS, .data = &dns, .capacity = sizeof(dns) },
        [LEASE_TIME] = { .code = DHCP_OPT_LEASE_TIME, .data = &lease_time, .capacity = sizeof(lease_time) },
        [T1] = { .code = DHCP_OPT_RENEWAL_T1, .data = &t1, .capacity = sizeof(t1) },
        [T2] = { .code = DHCP_OPT_REBINDING_T2, .data = &t2, .capacity = sizeof(t2) },
    };
    if (!dhcp_options_read(packet, fields, ARRAY_SIZE(fields))) {
        return false;
    }
    for (size_t i = 0; i < ARRAY_SIZE(fields); i++) {
        if (!fields[i].present) {
            continue;
        }
        size_t len = fields[i].len;
        bool valid = i == ROUTER || i == DNS ? len != 0 && len % sizeof(uint32_t) == 0 : len == fields[i].capacity;
        if (!valid) {
            return false;
        }
    }

    if (msg_type != DHCP_MSG_OFFER && msg_type != DHCP_MSG_ACK && msg_type != DHCP_MSG_NAK) {
        return false;
    }
    if (fields[CLIENT_ID].present
        && (client_id[0] != DHCP_HTYPE_ETH || memcmp(client_id + 1, mac_addr, MAC802_BYTES) != 0)) {
        return false;
    }
    if (!dhcp_client_address_usable(server_ip) || (fields[ROUTER].present && !dhcp_client_address_usable(gateway))
        || (fields[DNS].present && !dhcp_client_address_usable(dns))) {
        return false;
    }

    uint8_t subnet = 0;
    if (fields[MASK].present) {
        mask = ntohl(mask);
        while (mask & 0x80000000U) {
            subnet++;
            mask <<= 1;
        }
        if (subnet == 0 || mask != 0) {
            return false;
        }
    }

    *options = (dhcp_client_options_t) {
        .msg_type = msg_type,
        .subnet = subnet,
        .has_subnet = fields[MASK].present,
        .has_gateway = fields[ROUTER].present,
        .has_dns = fields[DNS].present,
        .server_ip = server_ip,
        .gateway = gateway,
        .dns = dns,
        .lease_time = ntohl(lease_time),
        .t1 = ntohl(t1),
        .t2 = ntohl(t2),
    };
    return true;
}

size_t dhcp_client_request_build(void *data, size_t capacity, const uint8_t mac_addr[MAC802_BYTES],
                                 const dhcp_client_request_t *request)
{
    dhcp_option_writer_t writer;
    dhcp_hdr_t *hdr = dhcp_packet_begin(data, MIN(capacity, DHCP_CLIENT_REQUEST_LEN), DHCP_OP_BOOTREQUEST, &writer);
    if (hdr == NULL) {
        return 0;
    }
    hdr->xid = htonl(request->xid);
    hdr->secs = htons(request->secs);
    hdr->ciaddr = request->ciaddr;
    memcpy(hdr->chaddr, mac_addr, MAC802_BYTES);
    /* Leave the broadcast flag clear. We receive unicast replies before acquiring an IP. */

    uint8_t client_id[DHCP_CLIENT_ID_LEN] = { DHCP_HTYPE_ETH };
    memcpy(client_id + 1, mac_addr, MAC802_BYTES);
    if (!dhcp_option_put(&writer, DHCP_OPT_MSG_TYPE, &request->msg_type, sizeof(request->msg_type))
        || !dhcp_option_put(&writer, DHCP_OPT_CLIENT_ID, client_id, sizeof(client_id))
        || (request->requested_ip != 0 && !dhcp_option_put_u32(&writer, DHCP_OPT_REQUESTED_IP, request->requested_ip))
        || (request->server_ip != 0 && !dhcp_option_put_u32(&writer, DHCP_OPT_SERVER_ID, request->server_ip))) {
        return 0;
    }
    if (request->msg_type != DHCP_MSG_DECLINE) {
        uint16_t max_size = htons(DHCP_CLIENT_MAX_MSG_SIZE);
        if (!dhcp_option_put(&writer, DHCP_OPT_PARAM_REQ_LIST, dhcp_param_req, sizeof(dhcp_param_req))
            || !dhcp_option_put(&writer, DHCP_OPT_MAX_MSG_SIZE, &max_size, sizeof(max_size))) {
            return 0;
        }
    }

    return dhcp_packet_finish(data, &writer, mac_addr, request->dst_mac, request->ciaddr, request->dst_ip);
}

size_t dhcp_client_announcement_build(void *data, size_t capacity, const uint8_t mac_addr[MAC802_BYTES], uint32_t ip)
{
    if (capacity < ARP_PKT_LEN) {
        return 0;
    }
    memset(data, 0, ARP_PKT_LEN);
    eth_hdr_t *eth = data;
    memset(eth->ethdst_addr, 0xff, MAC802_BYTES);
    memcpy(eth->ethsrc_addr, mac_addr, MAC802_BYTES);
    eth->ethtype = htons(ETH_TYPE_ARP);

    arp_pkt_t *arp = (arp_pkt_t *)((uint8_t *)data + ARP_PKT_OFFSET);
    arp->hwtype = htons(ARP_HWTYPE_ETH);
    arp->protocol = htons(ETH_TYPE_IP);
    arp->hwlen = MAC802_BYTES;
    arp->protolen = ARP_PROTO_LEN_IPV4;
    arp->opcode = htons(ARP_ETH_OPCODE_REQUEST);
    memcpy(arp->hwsrc_addr, mac_addr, MAC802_BYTES);
    arp->ipsrc_addr = ip;
    arp->ipdst_addr = ip;
    return ARP_PKT_LEN;
}
