/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <lions/firewall/dhcp.h>

/* Compare all bytes up to len, ignoring case for ASCII letters. */
static inline bool fw_ascii_equal(const void *a, size_t a_len, const void *b, size_t b_len)
{
    if (a_len != b_len) {
        return false;
    }
    const uint8_t *left = (const uint8_t *)a;
    const uint8_t *right = (const uint8_t *)b;
    for (size_t i = 0; i < a_len; i++) {
        uint8_t ca = left[i];
        uint8_t cb = right[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca += 'a' - 'A';
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb += 'a' - 'A';
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

/* Ensure hostname contains only letters, digits and internal hyphens.
 * Note this is not sound for full DNS names, but is useful for hostnames (i.e. DHCP)
 */
static inline bool fw_hostname_label_valid(const void *data, size_t len)
{
    const uint8_t *label = (const uint8_t *)data;
    if (len == 0 || len > DHCP_HOSTNAME_MAX_LEN || label[0] == '-' || label[len - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t c = label[i];
        if (c != '-' && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) {
            return false;
        }
    }
    return true;
}
