/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once
#include <lions/firewall/ap_control.h>

extern ap_state_t ap_state;

bool ap_control_send(const ap_message_t *message);
bool ap_control_set_gate(bool enabled);

void ap_controller_init(const ap_config_t *initial, uint64_t now);
void ap_controller_tick(uint64_t now);
void ap_controller_response(const ap_message_t *message, uint64_t now);
unsigned ap_controller_set(ap_config_t *config, uint64_t now);
void ap_controller_disable(uint64_t now);
void ap_controller_refresh(uint64_t now);
uint64_t ap_controller_deadline(void);
