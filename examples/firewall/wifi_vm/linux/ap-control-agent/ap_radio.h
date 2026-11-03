/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#include <lions/firewall/ap_protocol.h>

// Read the channel widths and AP capabilities reported by iw.
bool ap_radio_options(ap_capabilities_t *caps, const uint8_t country[2], char *channels, char *information);
