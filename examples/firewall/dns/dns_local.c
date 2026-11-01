/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <string.h>
#include <sddf/util/si_units.h>
#include <lions/firewall/hostname.h>
#include "dns_local.h"

#define DNS_LOCAL_TTL 60
#define DNS_LOCAL_NEGATIVE_TTL 0
#define DNS_LOCAL_SERVICE_INDEX UINT16_MAX

bool dns_local_init(dns_local_t *local, const fw_dns_server_config_t *config)
{
    size_t domain_len = strnlen(config->domain, sizeof(config->domain));
    if (domain_len == 0 || domain_len >= sizeof(config->domain) || config->lease_pool_size == 0
        || config->lease_pool_size > FW_DNS_MAX_RECORDS
        || (uint64_t)ntohl(config->lease_pool_start) + config->lease_pool_size - 1 > UINT32_MAX) {
        return false;
    }

    // Turn domain string into wire format, reject invalid formats
    dns_name_t domain = { 0 };
    size_t offset = 0;
    while (offset < domain_len) {
        size_t start = offset;
        while (offset < domain_len && config->domain[offset] != '.') {
            offset++;
        }
        size_t len = offset - start;
        if (!fw_hostname_label_valid(config->domain + start, len) || domain.len + 1 + len >= DNS_NAME_MAX_LEN) {
            return false;
        }
        domain.wire[domain.len++] = len;
        memcpy(domain.wire + domain.len, config->domain + start, len);
        domain.len += len;
        if (offset < domain_len && ++offset == domain_len) {
            return false;
        }
    }
    domain.wire[domain.len++] = 0;
    if (domain.len + 1 + DNS_LABEL_MAX_LEN > DNS_NAME_MAX_LEN) {
        return false;
    }

    memset(local, 0, sizeof(*local));
    local->config = config;
    local->domain_wire = domain;
    // SOA serial - incremented on any change to local records
    local->serial = 1;
    return true;
}

fw_dns_update_err_t dns_local_upsert(dns_local_t *local, uint16_t index, const fw_dns_update_t *update)
{
    size_t len = update->hostname_len;
    if (update->expiry == 0 || !fw_hostname_label_valid(update->hostname, len)
        || fw_ascii_equal(update->hostname, len, FW_DNS_SERVER_HOSTNAME, sizeof(FW_DNS_SERVER_HOSTNAME) - 1)) {
        return FW_DNS_UPDATE_ERR_INVALID;
    }

    // Maybe update the record
    dns_local_record_t *record = &local->records[index];
    if (record->expiry != update->expiry || strlen(record->hostname) != len
        || memcmp(record->hostname, update->hostname, len) != 0) {
        record->expiry = update->expiry;
        memcpy(record->hostname, update->hostname, len);
        memset(record->hostname + len, 0, sizeof(record->hostname) - len);
        local->serial++;
    }
    return FW_DNS_UPDATE_ERR_OKAY;
}

fw_dns_update_err_t dns_local_delete(dns_local_t *local, uint16_t index)
{
    if (local->records[index].expiry != 0) {
        memset(&local->records[index], 0, sizeof(local->records[index]));
        local->serial++;
    }
    return FW_DNS_UPDATE_ERR_OKAY;
}

void dns_local_expire(dns_local_t *local, uint64_t now)
{
    for (uint16_t i = 0; i < local->config->lease_pool_size; i++) {
        if (local->records[i].expiry != 0 && local->records[i].expiry <= now) {
            dns_local_delete(local, i);
        }
    }
}

/* Check if a name ends with a specific suffix (wire format) */
static bool name_suffix(const dns_name_t *name, const dns_name_t *suffix, uint16_t *offset)
{
    uint16_t cursor = 0;
    while (cursor < name->len) {
        if (fw_ascii_equal(name->wire + cursor, name->len - cursor, suffix->wire, suffix->len)) {
            *offset = cursor;
            return true;
        }
        uint8_t len = name->wire[cursor++];
        if (len == 0) {
            return false;
        }
        cursor += len;
    }
    return false;
}

/* Check if a name is a local reverse DNS zone (i.e. ends in "in-addr.arpa.") */
static bool reverse_zone(const dns_local_t *local, const dns_name_t *name, uint16_t *zone_offset, uint16_t *index)
{
    // Check if URL ends in "in=addr.arpa."
    static const dns_name_t suffix = {
        .len = 14,
        .wire = { 7, 'i', 'n', '-', 'a', 'd', 'd', 'r', 4, 'a', 'r', 'p', 'a', 0 },
    };
    uint16_t end;
    if (!name_suffix(name, &suffix, &end)) {
        return false;
    }

    // Extract 4 labels before the suffix (expecting IP bytes)
    uint16_t labels[4] = { 0 };
    uint16_t count = 0;
    for (uint16_t offset = 0; offset < end; offset += 1 + name->wire[offset]) {
        labels[0] = labels[1];
        labels[1] = labels[2];
        labels[2] = labels[3];
        labels[3] = offset;
        count++;
    }
    if (count < 4) {
        return false;
    }

    // Validate and construct IP
    uint32_t ip = 0;
    for (uint8_t i = 0; i < 4; i++) {
        uint8_t len = name->wire[labels[i]];
        if (len == 0 || len > 3) {
            return false;
        }
        uint16_t value = 0;
        for (uint8_t j = 0; j < len; j++) {
            uint8_t c = name->wire[labels[i] + 1 + j];
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + c - '0';
        }
        if (value > 255) {
            return false;
        }
        ip |= (uint32_t)value << (8 * i);
    }

    // Ensure IP is within the lease pool
    uint32_t offset = ip - ntohl(local->config->lease_pool_start);
    if (offset >= local->config->lease_pool_size) {
        return false;
    }

    // Return IP index (for lease lookup)
    *zone_offset = labels[0];
    *index = offset;
    return true;
}

typedef struct local_match {
    dns_local_result_t result;
    /* Position of the owning zone within the question name */
    uint16_t zone_offset;
    /* Index of the matching record in the local database */
    uint16_t index;
    uint16_t type;
    uint32_t ttl;
} local_match_t;

static local_match_t lookup(const dns_local_t *local, const dns_question_t *question, uint64_t now)
{
    // Default to external resolution
    local_match_t match = { .result = DNS_LOCAL_EXTERNAL, .index = DNS_LOCAL_SERVICE_INDEX };

    bool local_query = name_suffix(&question->name, &local->domain_wire, &match.zone_offset);
    if (!local_query && !reverse_zone(local, &question->name, &match.zone_offset, &match.index)) {
        // Should forward
        return match;
    }

    // We only support IN class for local resolution
    if (question->class != DNS_CLASS_IN) {
        match.result = DNS_LOCAL_NOT_IMPLEMENTED;
        return match;
    }

    match.result = DNS_LOCAL_NXDOMAIN;
    match.ttl = DNS_LOCAL_TTL;
    if (match.zone_offset == 0) {
        // Request for local domain itself (e.g. "lan") or for a pool address' reverse name (e.g. "192.168.1.100.in-addr.arpa")
        // Set to NODATA for any type other than known types below
        match.result = DNS_LOCAL_NODATA;
        if (question->type == DNS_TYPE_NS || question->type == DNS_TYPE_SOA || question->type == DNS_TYPE_ANY) {
            match.type = question->type == DNS_TYPE_ANY ? DNS_TYPE_NS : question->type;
        } else if (!local_query && question->type == DNS_TYPE_PTR && local->records[match.index].expiry > now) {
            match.type = DNS_TYPE_PTR;
        }
    } else if (local_query && match.zone_offset == 1 + question->name.wire[0]) {
        // Request for a local hostname (e.g. "host.lan")
        const uint8_t *label = question->name.wire + 1;
        size_t len = question->name.wire[0];
        if (fw_ascii_equal(label, len, FW_DNS_SERVER_HOSTNAME, sizeof(FW_DNS_SERVER_HOSTNAME) - 1)) {
            // Request for the firewall's own hostname
            match.result = DNS_LOCAL_NODATA;
            if (question->type == DNS_TYPE_A || question->type == DNS_TYPE_ANY) {
                match.type = DNS_TYPE_A;
            }
        } else {
            // Check if the hostname is in the lease pool
            for (uint16_t i = 0; i < local->config->lease_pool_size; i++) {
                const dns_local_record_t *record = &local->records[i];
                if (record->expiry > now && fw_ascii_equal(label, len, record->hostname, strlen(record->hostname))) {
                    match.result = DNS_LOCAL_NODATA;
                    match.index = i;
                    if (question->type == DNS_TYPE_A || question->type == DNS_TYPE_ANY) {
                        match.type = DNS_TYPE_A;
                    }
                    break;
                }
            }
        }
    }

    // If any of the above matched, we have set type, and will now set result to ANSWER
    if (match.type != 0) {
        match.result = DNS_LOCAL_ANSWER;
        if ((match.type == DNS_TYPE_A || match.type == DNS_TYPE_PTR) && match.index != DNS_LOCAL_SERVICE_INDEX) {
            uint64_t remaining = (local->records[match.index].expiry - now) / NS_IN_S;
            match.ttl = remaining < DNS_LOCAL_TTL ? remaining : DNS_LOCAL_TTL;
        }
    }
    return match;
}

/* Write hostname.domain in wire format (supporting compression for domain) */
static bool qualified_name_write(dns_writer_t *writer, const dns_local_t *local, const char *label,
                                 uint16_t domain_offset)
{
    uint8_t len = strlen(label);
    return dns_bytes_write(writer, &len, 1) && dns_bytes_write(writer, label, len)
        && (domain_offset == UINT16_MAX ? dns_name_write(writer, &local->domain_wire)
                                        : dns_name_write_pointer(writer, DNS_HEADER_LEN + domain_offset));
}

dns_local_result_t dns_local_answer(const dns_local_t *local, const dns_question_t *question, uint64_t now,
                                    dns_writer_t *writer, uint16_t *ancount, uint16_t *nscount)
{
    // Count of answer records
    *ancount = 0;
    // Count of authority records
    *nscount = 0;
    local_match_t match = lookup(local, question, now);
    if (match.result == DNS_LOCAL_EXTERNAL || match.result == DNS_LOCAL_NOT_IMPLEMENTED) {
        return match.result;
    }

    size_t start = writer->len;
    // At this point only have to deal with ANSWER, NXDOMAIN, NODATA
    bool no_answer = match.result != DNS_LOCAL_ANSWER;
    uint16_t type = no_answer ? DNS_TYPE_SOA : match.type;
    // If we have an answer, the owner is the whole question name
    // Otherwise, owner is the zone name
    size_t owner = DNS_HEADER_LEN + (no_answer ? match.zone_offset : 0);
    uint32_t ttl = no_answer ? DNS_LOCAL_NEGATIVE_TTL : match.ttl;
    // Write resource record header (set rdlength to zero for now)
    if (!dns_name_write_pointer(writer, owner) || !dns_u16_write(writer, type) || !dns_u16_write(writer, DNS_CLASS_IN)
        || !dns_u32_write(writer, ttl) || !dns_u16_write(writer, 0)) {
        writer->len = start;
        return DNS_LOCAL_NO_SPACE;
    }
    // Store position of rdata field (so we can calculate rdlength later)
    size_t rdata = writer->len;
    // Set offset to UINT16_MAX to indicate no compression opportunity for the domain suffix
    uint16_t domain_offset = UINT16_MAX;
    // Check for compression opportunity for the domain suffix
    name_suffix(&question->name, &local->domain_wire, &domain_offset);
    bool okay = false;
    switch (type) {
    case DNS_TYPE_A:
        if (match.index == DNS_LOCAL_SERVICE_INDEX) {
            okay = dns_bytes_write(writer, &local->config->ip, sizeof(local->config->ip));
        } else {
            okay = dns_u32_write(writer, ntohl(local->config->lease_pool_start) + match.index);
        }
        break;
    case DNS_TYPE_PTR:
        okay = qualified_name_write(writer, local, local->records[match.index].hostname, domain_offset);
        break;
    case DNS_TYPE_NS:
        okay = qualified_name_write(writer, local, FW_DNS_SERVER_HOSTNAME, domain_offset);
        break;
    case DNS_TYPE_SOA:
        okay = qualified_name_write(writer, local, FW_DNS_SERVER_HOSTNAME, domain_offset)
            && qualified_name_write(writer, local, "hostmaster", domain_offset) && dns_u32_write(writer, local->serial)
            && dns_u32_write(writer, 3600) && dns_u32_write(writer, 600) && dns_u32_write(writer, 86400)
            && dns_u32_write(writer, DNS_LOCAL_NEGATIVE_TTL);
        break;
    }
    if (!okay) {
        writer->len = start;
        return DNS_LOCAL_NO_SPACE;
    }
    uint16_t rdlength = writer->len - rdata;
    writer->data[rdata - 2] = rdlength >> 8;
    writer->data[rdata - 1] = rdlength & 0xFFU;
    *ancount = no_answer ? 0 : 1;
    *nscount = no_answer ? 1 : 0;
    return match.result;
}
