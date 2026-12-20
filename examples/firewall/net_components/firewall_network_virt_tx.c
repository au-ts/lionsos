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
#include <lions/firewall/ethernet.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/queue.h>
#include <lions/firewall/nat_module.h>

__attribute__((__section__(".net_virt_tx_config"))) net_virt_tx_config_t config;
__attribute__((__section__(".fw_net_virt_tx_config"))) fw_net_virt_tx_config_t fw_config;

net_queue_handle_t tx_queue_drv;
net_queue_handle_t tx_queue_clients[SDDF_NET_MAX_CLIENTS];

fw_queue_t fw_free_clients[FW_MAX_FW_CLIENTS];
fw_queue_t fw_active_clients[FW_MAX_FW_CLIENTS];

bool nat_enabled;
fw_nat_port_table_t *port_tables[FW_MAX_FILTERS];

uint32_t num_queued_to_driver;

bool notify_net_clients[SDDF_NET_MAX_CLIENTS];
bool notify_fw_clients[SDDF_NET_MAX_CLIENTS];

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

    /* Apply SNAT translation if enabled */
    if (nat_enabled) {
        uint16_t ethtype = htons(((eth_hdr_t *)buffer_vaddr)->ethtype);
        if (ethtype == ETH_TYPE_IP) {
            ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(buffer_vaddr + IPV4_HDR_OFFSET);
            uint16_t protocol = ip_hdr->protocol;

            fw_nat_err_t nat_err = NAT_ERR_UNSUPPORTED_PROTOCOL;
            for (uint8_t i = 0; i < fw_config.num_nat_configs; i++) {
                if (protocol == port_tables[i]->protocol) {
                    nat_err = fw_nat_snat_translate(port_tables[i], buffer_vaddr, fw_config.ip);
                    break;
                }
            }

            /* Drop packet if source translation fails */
            if (nat_err != NAT_ERR_OKAY) {
                LOG_FIREWALL_ERR("VIRT TX", "Could not perform snat, dropping packet! protocol %u, src_ip %s, err %u\n",
                    protocol, ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0), nat_err);
                return false;
            }
        }
    }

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
        notify_net_clients[client] = true;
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

    if(!forward_packet(net_buffer, &fw_config.data_regions[buffer.interface], fw_active_clients[client].capacity)) {
        int free_client = extract_offset_fw_client(&buffer.offset);
        assert(client >= 0);

        err = fw_enqueue(&fw_free_clients[free_client], &buffer);
        assert(!err);
        notify_fw_clients[free_client] = true;
        return false;
    }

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
            notify_net_clients[client] = false;
            net_cancel_signal_free(&tx_queue_clients[client]);
            microkit_notify(config.clients[client].conn.id);
        }
    }

    for (int client = 0; client < fw_config.num_free_clients; client++) {
        if (notify_fw_clients[client]) {
            notify_fw_clients[client] = false;
            microkit_notify(fw_config.free_clients[client].conn.ch);
        }
    }
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    switch (microkit_msginfo_get_label(msginfo)) {
    case NAT_SET_ENABLED: {
        bool enabled = (bool)microkit_mr_get(NAT_SET_ENABLED_ARG_ENABLE);
        for (int i = 0; i < fw_config.num_nat_configs; i++) {
            port_tables[i]->enabled = enabled;
            // LONG TODO: Need to free all allocated ports here if NAT is going from
            // enabled -> disabled
        }
        nat_enabled = enabled;
        microkit_mr_set(NAT_RET_ERR, NAT_ERR_OKAY);
        return microkit_msginfo_new(0, 1);
    }
    default:
        LOG_FIREWALL_ERR("VIRT TX", "unknown request %lu on channel %u\n",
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

     /* Initialise NAT port tables */
    for (int i = 0; i < fw_config.num_nat_configs; i++) {
        fw_nat_port_table_config_t *nat_config = &fw_config.nat_configs[i];
        fw_nat_err_t err = fw_nat_module_init(&port_tables[i], nat_config->port_table.vaddr,
            nat_config->protocol, nat_config->enabled, nat_config->base_port,
            nat_config->capacity);
        assert(err == NAT_ERR_OKAY);
    }
    // LONG TODO
    nat_enabled = port_tables[0]->enabled;

    tx_provide();
}
