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
#include <lions/firewall/common.h>
#include <lions/firewall/config.h>
#include <lions/firewall/ethernet.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/queue.h>
#include <lions/firewall/nat_module.h>
#include <lions/firewall/nat_protocol.h>

__attribute__((__section__(".net_virt_tx_config"))) net_virt_tx_config_t config;
__attribute__((__section__(".fw_net_virt_tx_config"))) fw_net_virt_tx_config_t fw_config;

net_queue_handle_t tx_queue_drv;
net_queue_handle_t tx_queue_clients[SDDF_NET_MAX_CLIENTS];

fw_queue_t fw_free_clients[FW_MAX_FW_CLIENTS];
fw_queue_t fw_active_clients[FW_MAX_FW_CLIENTS];

nat_module_t nat_modules[FW_MAX_FILTERS];
uint8_t num_nat_modules;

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

/* Source NAT an IPv4 packet if NAT is enabled for its protocol */
static fw_nat_err_t snat_packet(uintptr_t pkt_vaddr)
{
    if (htons(((eth_hdr_t *)pkt_vaddr)->ethtype) != ETH_TYPE_IP) {
        return NAT_ERR_OKAY;
    }

    ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);
    nat_module_t *nat = nat_find_module(nat_modules, num_nat_modules, ip_hdr->protocol);
    if (nat == NULL || !nat->port_table->enabled) {
        return NAT_ERR_OKAY;
    }

    fw_nat_err_t err = nat_module_snat(nat, pkt_vaddr);
    if (err != NAT_ERR_OKAY) {
        sddf_dprintf("VIRT TX LOG, Interface %u: SNAT failed for protocol %u, dropping packet: %s\n",
                     fw_config.interface, ip_hdr->protocol, fw_nat_err_str[err]);
    }
    return err;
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

    if (buffer.io_or_offset % NET_BUFFER_SIZE
        || buffer.io_or_offset >= NET_BUFFER_SIZE * tx_queue_clients[client].capacity) {
        sddf_dprintf("VIRT TX LOG, Interface %u: Client provided offset %lx which is not buffer aligned or "
                     "outside of buffer region\n",
                     fw_config.interface, buffer.io_or_offset);
        err = net_enqueue_free(&tx_queue_clients[client], buffer);
        assert(!err);
        return false;
    }

    uintptr_t buffer_vaddr = buffer.io_or_offset + (uintptr_t)config.clients[client].regions[0].data.region.vaddr;
    cache_clean(buffer_vaddr, buffer_vaddr + buffer.len);
    buffer.io_or_offset = buffer.io_or_offset + config.clients[client].regions[0].data.io_addr;

    err = net_enqueue_active(&tx_queue_drv, buffer);
    assert(!err);
    num_queued_to_driver++;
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

    assert(buffer.offset % NET_BUFFER_SIZE == 0
           && buffer.offset < NET_BUFFER_SIZE * fw_active_clients[client].capacity);
    assert(buffer.interface < fw_config.num_data_regions);

    uintptr_t buffer_vaddr = buffer.offset + (uintptr_t)fw_config.data_regions[buffer.interface].region.vaddr;
    uintptr_t io_addr = buffer.offset + fw_config.data_regions[buffer.interface].io_addr;

    /* Only packets forwarded by the router are translated. Packets made by
    the firewall itself already have the interface IP as their source. */
    if (snat_packet(buffer_vaddr) != NAT_ERR_OKAY) {
        /* Return the buffer to the component that owns it */
        net_buff_desc_t free_buffer = { .io_or_offset = io_addr, .len = buffer.len };
        int free_client = extract_offset_fw_client(&free_buffer.io_or_offset);
        assert(free_client >= 0);
        err = fw_enqueue(&fw_free_clients[free_client], &free_buffer);
        assert(!err);
        microkit_notify(fw_config.free_clients[free_client].conn.ch);
        return false;
    }

    cache_clean(buffer_vaddr, buffer_vaddr + buffer.len);

    net_buff_desc_t net_buffer = { .io_or_offset = io_addr, .len = buffer.len };
    err = net_enqueue_active(&tx_queue_drv, net_buffer);
    assert(!err);
    num_queued_to_driver++;
    return true;
}

/* Next client to serve in each group */
static uint32_t net_client_cursor;
static uint32_t fw_client_cursor;

/* One buffer per net client, starting from net_client_cursor. */
static bool tx_provide_net_clients_pass(void)
{
    bool enqueued = false;
    for (uint32_t i = 0; i < config.num_clients && driver_queue_has_space(); i++) {
        enqueued |= tx_provide_net_client(net_client_cursor);
        net_client_cursor = (net_client_cursor + 1) % config.num_clients;
    }
    return enqueued;
}

static bool tx_provide_fw_clients_pass(void)
{
    bool enqueued = false;
    for (uint32_t i = 0; i < fw_config.num_active_clients && driver_queue_has_space(); i++) {
        enqueued |= tx_provide_fw_client(fw_client_cursor);
        fw_client_cursor = (fw_client_cursor + 1) % fw_config.num_active_clients;
    }
    return enqueued;
}

static bool clients_have_buffers(void)
{
    for (uint32_t client = 0; client < config.num_clients; client++) {
        if (!net_queue_empty_active(&tx_queue_clients[client])) {
            return true;
        }
    }

    for (uint32_t client = 0; client < fw_config.num_active_clients; client++) {
        if (!fw_queue_empty(&fw_active_clients[client])) {
            return true;
        }
    }

    return false;
}

static void tx_provide(void)
{
    bool enqueued = false;
    bool reprocess = true;

    while (reprocess) {
        while (driver_queue_has_space() && clients_have_buffers()) {
            if (net_clients_go_first) {
                enqueued |= tx_provide_net_clients_pass();
                enqueued |= tx_provide_fw_clients_pass();
            } else {
                enqueued |= tx_provide_fw_clients_pass();
                enqueued |= tx_provide_net_clients_pass();
            }
            net_clients_go_first = !net_clients_go_first;
        }

        reprocess = false;
        for (int client = 0; client < config.num_clients; client++) {
            net_request_signal_active(&tx_queue_clients[client]);
            if (driver_queue_has_space() && !net_queue_empty_active(&tx_queue_clients[client])) {
                net_cancel_signal_active(&tx_queue_clients[client]);
                reprocess = true;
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

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    switch (microkit_msginfo_get_label(msginfo)) {
    case NAT_SET_ENABLED: {
        uint16_t protocol = microkit_mr_get(NAT_SET_ENABLED_ARG_PROTOCOL);
        nat_module_t *nat = nat_find_module(nat_modules, num_nat_modules, protocol);
        if (nat == NULL) {
            microkit_mr_set(NAT_RET_ERR, NAT_ERR_INVALID_PROTOCOL);
            return microkit_msginfo_new(0, 1);
        }

        nat->port_table->enabled = microkit_mr_get(NAT_SET_ENABLED_ARG_ENABLED);
        sddf_dprintf("VIRT TX LOG, Interface %u: NAT %s for protocol %u\n", fw_config.interface,
                     nat->port_table->enabled ? "enabled" : "disabled", protocol);
        microkit_mr_set(NAT_RET_ERR, NAT_ERR_OKAY);
        return microkit_msginfo_new(0, 1);
    }
    default:
        sddf_dprintf("VIRT TX LOG, Interface %u: Unknown request %lu on channel %u\n", fw_config.interface,
                     microkit_msginfo_get_label(msginfo), ch);
        break;
    }

    return microkit_msginfo_new(0, 0);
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

    /* Set up NAT modules and port tables */
    num_nat_modules = nat_modules_init(nat_modules, fw_config.nat_configs, fw_config.num_nat_configs,
                                       fw_config.interface_ip, true);

    tx_provide();
}
