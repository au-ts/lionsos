/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdint.h>

#define DNS_SERVER_PORT 53
#define DNS_HEADER_LEN 12
#define DNS_LABEL_MAX_LEN 63
/* Wire length, including label lengths and the root label. */
#define DNS_NAME_MAX_LEN 255

#define DNS_FLAG_QR (1U << 15)
#define DNS_FLAG_AA (1U << 10)
#define DNS_FLAG_TC (1U << 9)
#define DNS_FLAG_RD (1U << 8)
#define DNS_FLAG_RA (1U << 7)
#define DNS_FLAG_CD (1U << 4)
#define DNS_FLAG_OPCODE_MASK (0xFU << 11)
#define DNS_FLAG_RCODE_MASK 0xFU

#define DNS_RCODE_OKAY 0
#define DNS_RCODE_FORMAT 1
#define DNS_RCODE_SERVER 2
#define DNS_RCODE_NAME 3
#define DNS_RCODE_NOT_IMPLEMENTED 4

#define DNS_TYPE_A 1
#define DNS_TYPE_NS 2
#define DNS_TYPE_SOA 6
#define DNS_TYPE_PTR 12
#define DNS_TYPE_ANY 255
#define DNS_CLASS_IN 1

/* Reserved for the firewall interface to use as its own hostname */
#define FW_DNS_SERVER_HOSTNAME "lionsos"

typedef struct __attribute__((__packed__)) dns_hdr {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} dns_hdr_t;

_Static_assert(sizeof(dns_hdr_t) == DNS_HEADER_LEN, "Unexpected DNS header size");

/* Struct for DHCP server to write to and DNS server to read from during PPC. */
typedef struct fw_dns_update {
    uint64_t expiry;
    uint8_t hostname_len;
    char hostname[DNS_LABEL_MAX_LEN + 1];
} fw_dns_update_t;

/* PPC operations placed in label. Sole message register used as a lease index into the DHCP server's lease pool. */
typedef enum {
    FW_DNS_UPDATE_UPSERT = 1,
    FW_DNS_UPDATE_DELETE,
} fw_dns_update_type_t;

/* Replies have label zero and one message register containing this result. */
typedef enum {
    FW_DNS_UPDATE_ERR_OKAY = 0,
    FW_DNS_UPDATE_ERR_INVALID,
    FW_DNS_UPDATE_ERR_NOT_IMPLEMENTED,
} fw_dns_update_err_t;
