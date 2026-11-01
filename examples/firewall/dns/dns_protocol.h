/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <lions/firewall/dns.h>

/* Holds an uncompressed DNS name in wire format (not a C string). */
typedef struct dns_name {
    uint16_t len;
    uint8_t wire[DNS_NAME_MAX_LEN];
} dns_name_t;

/* One question in a DNS message. All numbers in host byte order. */
typedef struct dns_question {
    dns_name_t name;
    uint16_t type; // e.g. A, AAAA, CNAME, MX
    uint16_t class; // Typically 1 for IN (Internet)
} dns_question_t;

/* One resource record in a DNS message (from answer, authority or additional).
 * All numbers in host byte order.
 */
typedef struct dns_rr {
    dns_name_t name;
    uint16_t type;
    uint16_t class;
    /* Lifetime in seconds. */
    uint32_t ttl;
    uint16_t rdlength;
    /* Points into the input packet. */
    const uint8_t *rdata;
} dns_rr_t;

typedef struct dns_message {
    dns_hdr_t header;
    /* Present when header.qdcount == 1. */
    dns_question_t question;
    /* Identifies where resource records start. */
    size_t question_end;
} dns_message_t;

typedef enum {
    DNS_PARSE_OKAY,
    /* Too short to obtain a header for an error response. */
    DNS_PARSE_SHORT,
    DNS_PARSE_FORMAT,
    DNS_PARSE_NOT_IMPLEMENTED,
} dns_parse_result_t;

/* Start with len = 0. Failed writes leave len unchanged. */
typedef struct dns_writer {
    uint8_t *data;
    size_t capacity;
    size_t len;
} dns_writer_t;

/* Read a DNS name from the wire format, following pointers */
bool dns_name_read(const uint8_t *data, size_t len, size_t *offset, dns_name_t *name);
bool dns_question_read(const uint8_t *data, size_t len, size_t *offset, dns_question_t *question);
bool dns_rr_read(const uint8_t *data, size_t len, size_t *offset, dns_rr_t *record);

dns_parse_result_t dns_message_parse(const uint8_t *data, size_t len, dns_message_t *message);
dns_parse_result_t dns_message_parse_question(const uint8_t *data, size_t len, dns_message_t *message);

/* Compare two DNS names for equality, ignoring case. */
bool dns_name_equal(const dns_name_t *a, const dns_name_t *b);

/* Write bytes to a DNS message, without concern for alignment - useful as arbitrary length names
 *  break alignment.
 */
bool dns_bytes_write(dns_writer_t *writer, const void *data, size_t len);
bool dns_u16_write(dns_writer_t *writer, uint16_t value);
bool dns_u32_write(dns_writer_t *writer, uint32_t value);
bool dns_header_write(dns_writer_t *writer, const dns_hdr_t *header);
/* Write an uncompressed name, preserving its case and label boundaries. */
bool dns_name_write(dns_writer_t *writer, const dns_name_t *name);
/* Compress against a known name boundary already written in this message. */
bool dns_name_write_pointer(dns_writer_t *writer, size_t offset);
bool dns_question_write(dns_writer_t *writer, const dns_question_t *question);
/* RDATA must already be encoded for the output message. Input RDATA containing
 * compression pointers cannot be transplanted into a different message. */
bool dns_rr_write(dns_writer_t *writer, const dns_rr_t *record);
