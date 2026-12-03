/*
 * Copyright 2023, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <stdarg.h>
#include <bits/syscall.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#include <sddf/timer/config.h>
#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>
#include <lions/fs/config.h>

#define MUSLC_HIGHEST_SYSCALL SYS_pkey_free
#define MUSLC_NUM_SYSCALLS (MUSLC_HIGHEST_SYSCALL + 1)

typedef long (*muslcsys_syscall_t)(va_list);

/*
Required socket operations to be implemented by client.
*/
typedef struct {
    int (*socket_allocate)(void);
    int (*tcp_socket_init)(int index);
    int (*tcp_socket_connect)(int index, uint32_t addr, uint16_t port, int flags);
    int (*tcp_socket_close)(int index);
    int (*tcp_socket_dup)(int index);
    ssize_t (*tcp_socket_write)(int index, const char *buf, size_t len, int flags);
    ssize_t (*tcp_socket_recv)(int index, char *buf, size_t len, int flags);
    int (*tcp_socket_readable)(int index);
    int (*tcp_socket_writable)(int index);
    int (*tcp_socket_hup)(int index);
    int (*tcp_socket_err)(int index);
    int (*tcp_socket_listen)(int index, int backlog);
    int (*tcp_socket_accept)(int index, int flags);
    int (*tcp_socket_bind)(int index, uint32_t addr, uint16_t port);
    int (*tcp_socket_getsockname)(int index, uint32_t *addr, uint16_t *port);
    int (*tcp_socket_getpeername)(int index, uint32_t *addr, uint16_t *port);
} libc_socket_config_t;

/* heap and heap_size: memory region to use for malloc/brk/mmap.
   Pass NULL/0 if the component does not need heap allocation. */
void libc_init(libc_socket_config_t *socket_config, void *heap, size_t heap_size,
               timer_client_config_t *timer_config, fs_connection_resource_t *fs_connection,
               serial_queue_handle_t *serial_tx_queue, serial_client_config_t *serial_client_config);
void libc_define_syscall(int syscall_num, muslcsys_syscall_t syscall_func);
int socket_index_of_fd(int fd);
