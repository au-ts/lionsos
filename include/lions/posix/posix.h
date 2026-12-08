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

#define LIONS_LIBC_OPTIONS_V1 1

typedef struct {
   /* Version number.  Incremented when new fields are added so we can catch
      when users forget to initialise new fields. C won't catch this and will
      just zero-initialise missed fields, which might not be what users want. */
   uint32_t version;

   /* socket_config: configuration of networking sockets (TCP). Pass NULL to
      disable these syscalls. */
   libc_socket_config_t *socket_config;
   /* heap/heap_size: a memory region to use for malloc/brk/mmap.
      Pass NULL/0 if you do not need to use heap allocation. */
   void *heap;
   size_t heap_size;
   /* timer_config: access to the timer subsystem for gettime() and nanosleep()
      Pass NULL if you do not want to use these syscalls.
      Requires libmicrokitco. */
   timer_client_config_t *timer_config;
   /* fs_connection: connection to a FS server, usually from 'fs_config.server'
      Pass NULL to disable file system access. */
   fs_connection_resource_t *fs_connection;
   /* serial_tx_queue/serial_client_config: Pass to allow libc printf() to talk
      to a serial driver. Without this (NULL), falls back to seL4 debug printing,
      which only works in debug mode (and is very slow). */
   serial_queue_handle_t *serial_tx_queue;
   serial_client_config_t *serial_config;
} lions_libc_options_t;

void libc_init(lions_libc_options_t *options);
void libc_define_syscall(int syscall_num, muslcsys_syscall_t syscall_func);
int socket_index_of_fd(int fd);
