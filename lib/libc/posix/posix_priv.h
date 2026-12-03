/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdint.h>

#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>

#include <lions/fs/config.h>
#include <lions/posix/posix.h>

void libc_init_mem(void *, size_t);
void libc_init_io(void);
void libc_init_console_fds(serial_queue_handle_t *serial_tx_queue, serial_client_config_t *serial_client_config);
void libc_init_file(fs_connection_resource_t *fs_connection);
void libc_init_sock(libc_socket_config_t *);
