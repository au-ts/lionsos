/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <lions/firewall/ethernet.h>

/* ----------------- DHCP Protocol Definitions --------------------------*/

typedef struct __attribute__((__packed__)) dhcp_hdr {
    /* BOOTREQUEST or BOOTREPLY */
    uint8_t op;
    /* Hardware address type and length */
    uint8_t htype;
    uint8_t hlen;
    /* Relay hop count */
    uint8_t hops;
    /* Client-selected transaction identifier */
    uint32_t xid;
    /* Seconds since the client began address acquisition */
    uint16_t secs;
    uint16_t flags;
    /* Address already held by the client */
    uint32_t ciaddr;
    /* Address assigned to the client */
    uint32_t yiaddr;
    /* Next bootstrap server address */
    uint32_t siaddr;
    /* Relay agent address */
    uint32_t giaddr;
    /* Client hardware address, padded to the fixed BOOTP field size */
    uint8_t chaddr[16];
    /* Legacy BOOTP server name and boot filename */
    uint8_t sname[64];
    uint8_t file[128];
    uint32_t magic_cookie;
} dhcp_hdr_t;

_Static_assert(sizeof(dhcp_hdr_t) == 240, "Unexpected DHCP header size");

#define DHCP_HDR_LEN sizeof(dhcp_hdr_t)
#define DHCP_OPTIONS_OFFSET DHCP_HDR_LEN

/* Minimum DHCP payload length used when padding replies */
#define DHCP_MIN_MSG_LEN 300

/* UDP ports */
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

/* BOOTP operation codes */
#define DHCP_OP_BOOTREQUEST 1
#define DHCP_OP_BOOTREPLY 2

/* Ethernet hardware type and address length */
#define DHCP_HTYPE_ETH 1
#define DHCP_HLEN_ETH MAC802_BYTES

#define DHCP_FLAG_BROADCAST 0x8000
#define DHCP_MAGIC_COOKIE 0x63825363

/* DHCP message types */
#define DHCP_MSG_DISCOVER 1
#define DHCP_MSG_OFFER 2
#define DHCP_MSG_REQUEST 3
#define DHCP_MSG_DECLINE 4
#define DHCP_MSG_ACK 5
#define DHCP_MSG_NAK 6
#define DHCP_MSG_RELEASE 7
#define DHCP_MSG_INFORM 8

/* For logging purposes */
static inline const char *dhcp_message_type_name(uint8_t type)
{
    static const char *const names[] = {
        "DISCOVER", "OFFER", "REQUEST", "DECLINE", "ACK", "NAK", "RELEASE", "INFORM",
    };
    return type >= DHCP_MSG_DISCOVER && type <= DHCP_MSG_INFORM ? names[type - DHCP_MSG_DISCOVER] : "UNKNOWN";
}

/* DHCP option codes */
#define DHCP_OPT_PAD 0
#define DHCP_OPT_SUBNET_MASK 1
#define DHCP_OPT_ROUTER 3
#define DHCP_OPT_DNS 6
#define DHCP_OPT_HOSTNAME 12
#define DHCP_OPT_DOMAIN_NAME 15
#define DHCP_OPT_REQUESTED_IP 50
#define DHCP_OPT_LEASE_TIME 51
#define DHCP_OPT_OVERLOAD 52
#define DHCP_OPT_MSG_TYPE 53
#define DHCP_OPT_SERVER_ID 54
#define DHCP_OPT_PARAM_REQ_LIST 55
#define DHCP_OPT_MAX_MSG_SIZE 57
#define DHCP_OPT_RENEWAL_T1 58
#define DHCP_OPT_REBINDING_T2 59
#define DHCP_OPT_CLIENT_ID 61
#define DHCP_OPT_FQDN 81
#define DHCP_OPT_END 255

#define DHCP_CLIENT_ID_MIN_LEN 2
#define DHCP_CLIENT_ID_MAX_LEN 255

/* Client FQDN option flags */
#define DHCP_FQDN_FLAG_S (1U << 0)
#define DHCP_FQDN_FLAG_O (1U << 1)
#define DHCP_FQDN_FLAG_E (1U << 2)
#define DHCP_FQDN_FLAG_N (1U << 3)

/* Flags followed by two deprecated RCODE bytes */
#define DHCP_FQDN_HDR_LEN 3

#define DHCP_HOSTNAME_MAX_LEN 63

/* ----------------- Firewall Data Types ---------------------------*/

typedef enum {
    DHCP_LEASE_STATE_FREE = 0,
    DHCP_LEASE_STATE_PROBING,
    DHCP_LEASE_STATE_OFFERED,
    DHCP_LEASE_STATE_BOUND,
    DHCP_LEASE_STATE_DECLINED,
} fw_dhcp_lease_state_t;

typedef struct fw_dhcp_lease {
    uint8_t state;
    /* If DHCP option 61 is present, this is true, and we key on client ID, not mac address. */
    bool has_client_id;
    uint8_t client_id_len;
    uint8_t client_id[DHCP_CLIENT_ID_MAX_LEN];
    uint8_t mac_addr[MAC802_BYTES];
    char hostname[DHCP_HOSTNAME_MAX_LEN + 1];
    /* Absolute expiry in nanoseconds since boot */
    uint64_t expiry;
} fw_dhcp_lease_t;
