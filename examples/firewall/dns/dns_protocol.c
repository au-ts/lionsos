/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <string.h>
#include <lions/firewall/hostname.h>
#include "dns_protocol.h"

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)data[0] << 8 | data[1];
}

static uint32_t read_u32(const uint8_t *data)
{
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 | (uint32_t)data[2] << 8 | data[3];
}

bool dns_name_read(const uint8_t *data, size_t len, size_t *offset, dns_name_t *name)
{
    size_t cursor = *offset;
    size_t limit = len;
    size_t next = cursor;
    size_t output = 0;
    bool jumped = false;
    name->len = 0;

    // Each loop iteration reads one label or follows a pointer
    while (cursor < limit) {
        uint8_t label_len = data[cursor];

        // Check for compressed label
        if ((label_len & 0xC0U) == 0xC0U) {
            // Check there is enough space for the pointer
            if (limit - cursor < 2) {
                return false;
            }

            // Check the pointer target is before the current cursor
            size_t target = (size_t)(label_len & 0x3FU) << 8 | data[cursor + 1];
            if (target < DNS_HEADER_LEN || target >= cursor) {
                return false;
            }

            // Follow the pointer (save our place if needed)
            if (!jumped) {
                next = cursor + 2;
                jumped = true;
            }

            // RFC specifies pointers can only refer to prior occurences
            // Pointers also complete the name, so we can stop reading after following a pointer
            // Update the limit to where we are now, to ensure we can't loop
            limit = cursor;
            cursor = target;
            continue;
        }

        // Check for invalid label length
        if ((label_len & 0xC0U) != 0) {
            return false;
        }

        cursor++;
        // If label length is zero, we hit the end of the name
        if (label_len == 0) {
            name->wire[output++] = 0;
            name->len = output;
            *offset = jumped ? next : cursor;
            return true;
        }

        // Ensure we can fit this label, plus a root label in the output buffer
        if (label_len > limit - cursor || output + 1 + label_len >= DNS_NAME_MAX_LEN) {
            return false;
        }

        name->wire[output++] = label_len;
        memcpy(name->wire + output, data + cursor, label_len);
        output += label_len;
        cursor += label_len;
    }
    return false;
}

bool dns_question_read(const uint8_t *data, size_t len, size_t *offset, dns_question_t *question)
{
    size_t cursor = *offset;
    if (!dns_name_read(data, len, &cursor, &question->name) || len - cursor < 4) {
        return false;
    }
    question->type = read_u16(data + cursor);
    question->class = read_u16(data + cursor + 2);
    *offset = cursor + 4;
    return true;
}

bool dns_rr_read(const uint8_t *data, size_t len, size_t *offset, dns_rr_t *record)
{
    size_t cursor = *offset;
    if (!dns_name_read(data, len, &cursor, &record->name) || len - cursor < 10) {
        return false;
    }
    uint16_t rdlength = read_u16(data + cursor + 8);
    if (rdlength > len - cursor - 10) {
        return false;
    }
    record->type = read_u16(data + cursor);
    record->class = read_u16(data + cursor + 2);
    record->ttl = read_u32(data + cursor + 4);
    record->rdlength = rdlength;
    record->rdata = data + cursor + 10;
    *offset = cursor + 10 + rdlength;
    return true;
}

dns_parse_result_t dns_message_parse_question(const uint8_t *data, size_t len, dns_message_t *message)
{
    memset(message, 0, sizeof(*message));
    if (len < DNS_HEADER_LEN) {
        return DNS_PARSE_SHORT;
    }
    message->header = (dns_hdr_t) {
        .id = read_u16(data),
        .flags = read_u16(data + 2),
        .qdcount = read_u16(data + 4),
        .ancount = read_u16(data + 6),
        .nscount = read_u16(data + 8),
        .arcount = read_u16(data + 10),
    };
    // We only support standard queries (opcode 0)
    if (message->header.flags & DNS_FLAG_OPCODE_MASK) {
        return DNS_PARSE_NOT_IMPLEMENTED;
    }
    if (message->header.qdcount > 1) {
        return DNS_PARSE_FORMAT;
    }
    size_t offset = DNS_HEADER_LEN;
    if (message->header.qdcount == 1 && !dns_question_read(data, len, &offset, &message->question)) {
        return DNS_PARSE_FORMAT;
    }
    message->question_end = offset;
    return DNS_PARSE_OKAY;
}

dns_parse_result_t dns_message_parse(const uint8_t *data, size_t len, dns_message_t *message)
{
    dns_parse_result_t result = dns_message_parse_question(data, len, message);
    if (result != DNS_PARSE_OKAY) {
        return result;
    }
    size_t offset = message->question_end;

    // Walk all records to validate them
    uint32_t records = (uint32_t)message->header.ancount + message->header.nscount + message->header.arcount;
    for (uint32_t i = 0; i < records; i++) {
        dns_rr_t record;
        if (!dns_rr_read(data, len, &offset, &record)) {
            return DNS_PARSE_FORMAT;
        }
    }

    // We should have consumed the entire message
    return offset == len ? DNS_PARSE_OKAY : DNS_PARSE_FORMAT;
}

bool dns_name_equal(const dns_name_t *a, const dns_name_t *b)
{
    return fw_ascii_equal(a->wire, a->len, b->wire, b->len);
}

static bool writer_has_space(const dns_writer_t *writer, size_t len)
{
    return len <= writer->capacity - writer->len;
}

bool dns_bytes_write(dns_writer_t *writer, const void *data, size_t len)
{
    if (!writer_has_space(writer, len)) {
        return false;
    }
    if (len != 0) {
        memcpy(writer->data + writer->len, data, len);
    }
    writer->len += len;
    return true;
}

bool dns_u16_write(dns_writer_t *writer, uint16_t value)
{
    uint8_t data[] = { value >> 8, value & 0xFFU };
    return dns_bytes_write(writer, data, sizeof(data));
}

bool dns_u32_write(dns_writer_t *writer, uint32_t value)
{
    uint8_t data[] = { value >> 24, (value >> 16) & 0xFFU, (value >> 8) & 0xFFU, value & 0xFFU };
    return dns_bytes_write(writer, data, sizeof(data));
}

bool dns_header_write(dns_writer_t *writer, const dns_hdr_t *header)
{
    if (!writer_has_space(writer, DNS_HEADER_LEN)) {
        return false;
    }
    return dns_u16_write(writer, header->id) && dns_u16_write(writer, header->flags)
        && dns_u16_write(writer, header->qdcount) && dns_u16_write(writer, header->ancount)
        && dns_u16_write(writer, header->nscount) && dns_u16_write(writer, header->arcount);
}

bool dns_name_write(dns_writer_t *writer, const dns_name_t *name)
{
    return dns_bytes_write(writer, name->wire, name->len);
}

bool dns_name_write_pointer(dns_writer_t *writer, size_t offset)
{
    return dns_u16_write(writer, 0xC000U | (uint16_t)offset);
}

bool dns_question_write(dns_writer_t *writer, const dns_question_t *question)
{
    if (!writer_has_space(writer, (size_t)question->name.len + 4)) {
        return false;
    }
    return dns_name_write(writer, &question->name) && dns_u16_write(writer, question->type)
        && dns_u16_write(writer, question->class);
}

bool dns_rr_write(dns_writer_t *writer, const dns_rr_t *record)
{
    if (!writer_has_space(writer, (size_t)record->name.len + 10 + record->rdlength)) {
        return false;
    }
    return dns_name_write(writer, &record->name) && dns_u16_write(writer, record->type)
        && dns_u16_write(writer, record->class) && dns_u32_write(writer, record->ttl)
        && dns_u16_write(writer, record->rdlength) && dns_bytes_write(writer, record->rdata, record->rdlength);
}
