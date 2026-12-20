/*
 * Copyright 2024, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdint.h>
#include <os/sddf.h>
#include <sddf/network/queue.h>
#include <sddf/network/config.h>
#include <sddf/util/cache.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <sddf/resources/device.h>
#include <lions/firewall/common.h>
#include <lions/firewall/config.h>
#include <lions/firewall/queue.h>

__attribute__((__section__(".net_virt_tx_config"))) net_virt_tx_config_t config;
__attribute__((__section__(".fw_net_virt_tx_config"))) fw_net_virt_tx_config_t fw_config;

net_queue_handle_t tx_queue_drv;
net_queue_handle_t tx_queue_clients[SDDF_NET_MAX_CLIENTS];

fw_queue_t fw_free_clients[FW_MAX_FW_CLIENTS];
fw_queue_t fw_active_clients[FW_MAX_FW_CLIENTS];

uint32_t num_queued_to_driver;

/* Alternate which client group goes first each pass*/
bool net_clients_go_first = true;

static inline bool driver_queue_has_space(void)
{
    return num_queued_to_driver < tx_queue_drv.capacity;
}

static int extract_offset_net_client(uintptr_t *phys)
{
    for (int client = 0; client < config.num_clients; client++) {
        if (*phys >= config.clients[client].regions[0].data.io_addr
            && *phys < config.clients[client].regions[0].data.io_addr + tx_queue_clients[client].capacity * NET_BUFFER_SIZE) {
            *phys = *phys - config.clients[client].regions[0].data.io_addr;
            return client;
        }
    }
    return -1;
}

static int extract_offset_fw_client(uintptr_t *phys)
{
    for (int client = 0; client < fw_config.num_free_clients; client++) {
        if (*phys >= fw_config.free_clients[client].data.io_addr
            && *phys
                   < fw_config.free_clients[client].data.io_addr + fw_free_clients[client].capacity * NET_BUFFER_SIZE) {
            *phys = *phys - fw_config.free_clients[client].data.io_addr;
            return client;
        }
    }
    return -1;
}

static bool forward_packet(net_buff_desc_t buffer, device_region_resource_t *client_data, uint32_t client_capacity)
{
    if (buffer.io_or_offset % NET_BUFFER_SIZE || buffer.io_or_offset >= NET_BUFFER_SIZE * client_capacity) {
        LOG_FIREWALL("VIRT_TX", "Interface %u: Client provided offset %lx which is not buffer aligned or "
                     "outside of buffer region\n", fw_config.interface, buffer.io_or_offset);
        return false;
    }

    uintptr_t buffer_vaddr = buffer.io_or_offset + (uintptr_t)client_data->region.vaddr;
    cache_clean(buffer_vaddr, buffer_vaddr + buffer.len);
    buffer.io_or_offset = buffer.io_or_offset + client_data->io_addr;

    int err = net_enqueue_active(&tx_queue_drv, buffer);
    assert(!err);
    num_queued_to_driver++;
    return true;
}

/* Forwards one buffer for this client, if it has one. The caller must have
already checked driver_queue_has_space(). */
static bool tx_provide_net_client(uint32_t client)
{
    if (net_queue_empty_active(&tx_queue_clients[client])) {
        return false;
    }

    net_buff_desc_t buffer;
    int err = net_dequeue_active(&tx_queue_clients[client], &buffer);
    assert(!err);

    if (!forward_packet(buffer, &config.clients[client].regions[0].data, tx_queue_clients[client].capacity)) {
        err = net_enqueue_free(&tx_queue_clients[client], buffer);
        assert(!err);
        return false;
    }

    return true;
}

static bool tx_provide_fw_client(uint32_t client)
{
    if (fw_queue_empty(&fw_active_clients[client])) {
        return false;
    }

    fw_buff_desc_t buffer;
    int err = fw_dequeue(&fw_active_clients[client], &buffer);
    assert(!err);
    assert(buffer.interface < fw_config.num_data_regions);
    net_buff_desc_t net_buffer = { .io_or_offset = buffer.offset, .len = buffer.len };

    assert(forward_packet(net_buffer, &fw_config.data_regions[buffer.interface], fw_active_clients[client].capacity));
    return true;
}

static void tx_provide(void)
{
    bool enqueued = false;
    bool reprocess = true;

    while (reprocess) {
        bool enqueued_in_pass = true;
        while (driver_queue_has_space() && enqueued_in_pass) {
            enqueued_in_pass = false;
            for (uint8_t client = 0; client < fw_config.num_active_clients && driver_queue_has_space(); client++) {
                enqueued_in_pass |= tx_provide_fw_client(client);
            }
            for (uint8_t client = 0; client < config.num_clients && driver_queue_has_space(); client++) {
                enqueued_in_pass |= tx_provide_net_client(client);
            }
            enqueued |= enqueued_in_pass;
        }

        reprocess = false;
        for (int client = 0; client < config.num_clients; client++) {
            net_request_signal_active(&tx_queue_clients[client]);
            if (driver_queue_has_space() && !net_queue_empty_active(&tx_queue_clients[client])) {
                net_cancel_signal_active(&tx_queue_clients[client]);
                reprocess = true;
                break;
            }
        }
    }

    if (enqueued && net_require_signal_active(&tx_queue_drv)) {
        net_cancel_signal_active(&tx_queue_drv);
        microkit_deferred_notify(config.driver.id);
    }
}

static void tx_return(void)
{
    bool reprocess = true;
    bool notify_net_clients[SDDF_NET_MAX_CLIENTS] = { false };
    bool notify_fw_clients[SDDF_NET_MAX_CLIENTS] = { false };
    while (reprocess) {
        while (!net_queue_empty_free(&tx_queue_drv)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_free(&tx_queue_drv, &buffer);
            assert(!err);
            assert(num_queued_to_driver > 0);
            num_queued_to_driver--;

            int client = extract_offset_net_client(&buffer.io_or_offset);
            if (client >= 0) {
                err = net_enqueue_free(&tx_queue_clients[client], buffer);
                assert(!err);
                notify_net_clients[client] = true;
                continue;
            }
            client = extract_offset_fw_client(&buffer.io_or_offset);
            assert(client >= 0);

            err = fw_enqueue(&fw_free_clients[client], &buffer);
            assert(!err);
            notify_fw_clients[client] = true;
        }

        net_request_signal_free(&tx_queue_drv);
        reprocess = false;

        if (!net_queue_empty_free(&tx_queue_drv)) {
            net_cancel_signal_free(&tx_queue_drv);
            reprocess = true;
        }
    }

    for (int client = 0; client < config.num_clients; client++) {
        if (notify_net_clients[client] && net_require_signal_free(&tx_queue_clients[client])) {
            net_cancel_signal_free(&tx_queue_clients[client]);
            microkit_notify(config.clients[client].conn.id);
        }
    }

    for (int client = 0; client < fw_config.num_free_clients; client++) {
        if (notify_fw_clients[client]) {
            microkit_notify(fw_config.free_clients[client].conn.ch);
        }
    }
}

void notified(microkit_channel ch)
{
    tx_return();
    tx_provide();
}

void init(void)
{
    assert(net_config_check_magic(&config));

    /* Set up driver queues */
    net_queue_init(&tx_queue_drv, config.driver.free_queue.vaddr, config.driver.active_queue.vaddr,
                   config.driver.num_buffers);

    for (int i = 0; i < config.num_clients; i++) {
        net_queue_init(&tx_queue_clients[i], config.clients[i].conn.free_queue.vaddr,
                       config.clients[i].conn.active_queue.vaddr, config.clients[i].conn.num_buffers);
    }

    /* Set up firewall queues */
    for (int i = 0; i < fw_config.num_active_clients; i++) {
        fw_queue_init(&fw_active_clients[i], fw_config.active_clients[i].queue.vaddr, sizeof(fw_buff_desc_t),
                      fw_config.active_clients[i].capacity);
    }

    for (int i = 0; i < fw_config.num_free_clients; i++) {
        fw_queue_init(&fw_free_clients[i], fw_config.free_clients[i].conn.queue.vaddr, sizeof(net_buff_desc_t),
                      fw_config.free_clients[i].conn.capacity);
    }
    tx_provide();
}
