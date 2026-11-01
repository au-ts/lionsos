/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <lions/firewall/config.h>
#include "dns_protocol.h"

typedef struct dns_local_record {
    /* Absolute expiry in nanoseconds - zero for unused slot. */
    uint64_t expiry;
    char hostname[DNS_LABEL_MAX_LEN + 1];
} dns_local_record_t;

typedef struct dns_local {
    const fw_dns_server_config_t *config;
    dns_name_t domain_wire;
    dns_local_record_t records[FW_DNS_MAX_RECORDS];
    uint32_t serial;
} dns_local_t;

typedef enum {
    DNS_LOCAL_EXTERNAL,
    DNS_LOCAL_ANSWER,
    DNS_LOCAL_NXDOMAIN,
    DNS_LOCAL_NODATA,
    DNS_LOCAL_NOT_IMPLEMENTED,
    DNS_LOCAL_NO_SPACE,
} dns_local_result_t;

bool dns_local_init(dns_local_t *local, const fw_dns_server_config_t *config);
fw_dns_update_err_t dns_local_upsert(dns_local_t *local, uint16_t index, const fw_dns_update_t *update);
fw_dns_update_err_t dns_local_delete(dns_local_t *local, uint16_t index);
void dns_local_expire(dns_local_t *local, uint64_t now);

/* Append answer/authority records after a supplied DNS header and question.
 * On failure (or calling this function on an external question), writer->len is unchanged and counts are zero.
 */
dns_local_result_t dns_local_answer(const dns_local_t *local, const dns_question_t *question, uint64_t now,
                                    dns_writer_t *writer, uint16_t *ancount, uint16_t *nscount);
