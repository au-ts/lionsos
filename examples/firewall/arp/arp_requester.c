/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stdint.h>
#include <os/sddf.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <sddf/network/queue.h>
#include <sddf/network/config.h>
#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <lions/firewall/arp.h>
#include <lions/firewall/common.h>
#include <lions/firewall/config.h>
#include <lions/firewall/ethernet.h>
#include <lions/firewall/queue.h>
#include <string.h>

__attribute__((__section__(".net_client_config"))) net_client_config_t net_config;
__attribute__((__section__(".serial_client_config"))) serial_client_config_t serial_config;
__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;
__attribute__((__section__(".fw_arp_requester_config"))) fw_arp_requester_config_t arp_config;

net_queue_handle_t rx_queue;
net_queue_handle_t tx_queue;

serial_queue_handle_t serial_tx_queue_handle;

/* Queues hold ARP requests/responses for clients */
fw_queue_t arp_req_queue[FW_MAX_ARP_REQUESTER_CLIENTS];
fw_queue_t arp_resp_queue[FW_MAX_ARP_REQUESTER_CLIENTS];

/* ARP table caches ARP request responses */
fw_arp_table_t arp_table;

/* Keep track of whether the tx virt requires notification */
static bool transmitted;

/* Keep track of which clients require notification */
static bool notify_client[FW_MAX_ARP_REQUESTER_CLIENTS] = { false };

#define ARP_RETRY_TIMER_S 1             /* How often to retry an ARP request, in seconds. */
#define ARP_RETRY_TIMER_NS (ARP_RETRY_TIMER_S * NS_IN_S)
#define ARP_CACHE_LIFE_M 5              /* The lifetime of the ARP cache in minutes. After this time elapses, the cache is flushed. */
#define ARP_CACHE_LIFE_NS ((ARP_CACHE_LIFE_M * 60) * NS_IN_S)
#define ARP_TICKS_PER_FLUSH (ARP_CACHE_LIFE_NS / ARP_RETRY_TIMER_NS) /* Number of arp ticks per arp cache flushing. */
#define ARP_UNREACHABLE_LIFE_S 5        /* How often unreachable cache entries are flushed, in seconds. */
#define ARP_TICKS_PER_UNREACHABLE_FLUSH (ARP_UNREACHABLE_LIFE_S / ARP_RETRY_TIMER_S)

/* Time that we will flush the arp queue (to the closest arp retry timer tick). */
uint64_t ticks_to_flush = ARP_TICKS_PER_FLUSH;

/* Time that we will flush unreachable cache entries (to the closest arp retry timer tick). */
uint64_t ticks_to_unreachable_flush = ARP_TICKS_PER_UNREACHABLE_FLUSH;

static void generate_arp(net_buff_desc_t *buffer, uint32_t ip)
{
    uintptr_t pkt_vaddr = (uintptr_t)(net_config.tx_data.vaddr + buffer->io_or_offset);
    eth_hdr_t *eth_hdr = (eth_hdr_t *)pkt_vaddr;

    /* Set the destination MAC address as the broadcast MAC address */
    memset(&eth_hdr->ethdst_addr, 0xFF, MAC802_BYTES);
    memcpy(&eth_hdr->ethsrc_addr, arp_config.mac_addr, MAC802_BYTES);
    eth_hdr->ethtype = htons(ETH_TYPE_ARP);

    arp_pkt_t *request = (arp_pkt_t *)(pkt_vaddr + ARP_PKT_OFFSET);
    request->hwtype = htons(ARP_HWTYPE_ETH);
    request->protocol = htons(ETH_TYPE_IP);
    request->hwlen = MAC802_BYTES;
    request->protolen = ARP_PROTO_LEN_IPV4;
    request->opcode = htons(ARP_ETH_OPCODE_REQUEST);

    memcpy(&request->hwsrc_addr, arp_config.mac_addr, MAC802_BYTES);
    request->ipsrc_addr = arp_config.ip;

    /* Memset the hardware src addr to 0 for ARP requests */
    memset(&request->hwdst_addr, 0, MAC802_BYTES);
    request->ipdst_addr = ip;

    buffer->len = ARP_PKT_LEN;
}

static void process_requests()
{
    for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
        while (!fw_queue_empty(&arp_req_queue[client]) && !net_queue_empty_free(&tx_queue)) {
            fw_arp_request_t request;
            int err = fw_dequeue(&arp_req_queue[client], &request);
            assert(!err);

            /* Check if an arp entry already exists */
            fw_arp_entry_t *entry = fw_arp_table_find_entry(&arp_table, request.ip);
            if (entry != NULL && entry->state != ARP_STATE_PENDING) {
                /* Reply immediately */
                fw_arp_request_t response = fw_arp_response_from_entry(entry);
                fw_enqueue(&arp_resp_queue[client], &response);
                notify_client[client] = true;
                continue;
            } else if (entry != NULL && entry->state == ARP_STATE_PENDING) {
                /* Notify client upon response for existing ARP request */
                entry->client |= BIT(client);
                continue;
            }

            /* Generate ARP request */
            net_buff_desc_t buffer = {};
            err = net_dequeue_free(&tx_queue, &buffer);
            assert(!err);

            generate_arp(&buffer, request.ip);
            err = net_enqueue_active(&tx_queue, buffer);
            assert(!err);

            LOG_FIREWALL("ARP REQUESTER", "processing client %u request for ip %s on interface %u\n", client,
                         ipaddr_to_string(request.ip, ip_addr_buf0), arp_config.interface);

            /* Create arp entry for request to store associated client */
            fw_arp_error_t arp_err = fw_arp_table_add_entry(&arp_table, ARP_STATE_PENDING, request.ip, NULL, client);
            if (arp_err == ARP_ERR_FULL) {
                sddf_dprintf("ARP REQUESTER LOG: Arp cache full, cannot enqueue entry on interface %u!\n",
                             arp_config.interface);
            }

            transmitted = true;
        }
    }
}

static void process_responses()
{
    bool returned = false;
    bool reprocess = true;
    while (reprocess) {
        while (!net_queue_empty_active(&rx_queue)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_active(&rx_queue, &buffer);
            assert(!err);

            uintptr_t pkt_vaddr = (uintptr_t)(net_config.rx_data.vaddr + buffer.io_or_offset);
            eth_hdr_t *eth_hdr = (eth_hdr_t *)pkt_vaddr;

            /* Check if packet is an ARP request */
            if (eth_hdr->ethtype == htons(ETH_TYPE_ARP)) {
                arp_pkt_t *arp_resp = (arp_pkt_t *)(pkt_vaddr + ARP_PKT_OFFSET);
                /* Check if it's a probe, ignore announcements */
                if (arp_resp->opcode == htons(ARP_ETH_OPCODE_REPLY)) {
                    /* Find the arp entry */
                    fw_arp_entry_t *entry = fw_arp_table_find_entry(&arp_table, arp_resp->ipsrc_addr);
                    if (entry != NULL) {
                        /* This was a response to a request we sent, update entry */
                        entry->state = ARP_STATE_REACHABLE;
                        memcpy(&entry->mac_addr, &arp_resp->hwsrc_addr, MAC802_BYTES);

                        /* Send to clients */
                        for (uint8_t client = 0; entry->client && client < arp_config.num_arp_clients; client++) {
                            if (BIT(client) & entry->client) {
                                fw_arp_request_t response = fw_arp_response_from_entry(entry);
                                fw_enqueue(&arp_resp_queue[client], &response);
                                notify_client[client] = true;
                                LOG_FIREWALL("ARP REQUESTER",
                                             "received response for client %u, ip %s. MAC[0] = %x, "
                                             "MAC[5] = %x on interface %u\n",
                                             client, ipaddr_to_string(arp_resp->ipsrc_addr, ip_addr_buf0),
                                             arp_resp->hwsrc_addr[0], arp_resp->hwsrc_addr[5], arp_config.interface);
                            }
                        }
                    } else {
                        /* Create a new entry */
                        fw_arp_error_t arp_err = fw_arp_table_add_entry(&arp_table, ARP_STATE_REACHABLE,
                                                                        arp_resp->ipsrc_addr, arp_resp->hwsrc_addr, 0);
                        if (arp_err == ARP_ERR_FULL) {
                            sddf_dprintf("ARP REQUESTER LOG: Arp cache full, cannot enqueue entry on interface %u!\n",
                                         arp_config.interface);
                        }
                    }
                }
            }

            err = net_enqueue_free(&rx_queue, buffer);
            assert(!err);
            returned = true;
        }

        net_request_signal_active(&rx_queue);
        reprocess = false;

        if (!net_queue_empty_active(&rx_queue)) {
            net_cancel_signal_active(&rx_queue);
            reprocess = true;
        }
    }

    if (returned && net_require_signal_free(&rx_queue)) {
        net_cancel_signal_free(&rx_queue);
        microkit_deferred_notify(net_config.rx.id);
    }
}

static uint8_t entry_max_retries(const fw_arp_entry_t *entry)
{
    uint8_t max_retries = 0;
    for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
        if ((entry->client & BIT(client)) && arp_config.client_max_retries[client] > max_retries) {
            max_retries = arp_config.client_max_retries[client];
        }
    }

    return max_retries;
}

/* Returns the number of ARP entry retries. */
static uint16_t process_retries(void)
{
    uint16_t pending_requests = 0;
    for (uint16_t i = 0; i < arp_table.capacity; i++) {
        fw_arp_entry_t *entry = arp_table.entries + i;
        if (entry->state != ARP_STATE_PENDING) {
            continue;
        }

        if (entry->num_retries >= entry_max_retries(entry)) {
            /* Node is now considered unreachable */
            entry->state = ARP_STATE_UNREACHABLE;

            /* Generate ARP responses */
            for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
                if (BIT(client) & entry->client) {
                    fw_arp_request_t response = fw_arp_response_from_entry(entry);
                    fw_enqueue(&arp_resp_queue[client], &response);
                    notify_client[client] = true;
                }
            }
        } else {
            /* Resend the ARP request out to the network */
            LOG_FIREWALL("ARP REQUESTER", "attempting to resend request for ip %s on interface %u\n",
                         ipaddr_to_string(entry->ip, ip_addr_buf0), arp_config.interface);

            if (!net_queue_empty_free(&tx_queue)) {
                net_buff_desc_t buffer = { 0 };
                int err = net_dequeue_free(&tx_queue, &buffer);
                assert(!err);

                generate_arp(&buffer, entry->ip);
                err = net_enqueue_active(&tx_queue, buffer);
                assert(!err);
                transmitted = true;

                LOG_FIREWALL("ARP REQUESTER", "resent request for ip %s on interface %u\n",
                             ipaddr_to_string(entry->ip, ip_addr_buf0), arp_config.interface);
            }

            /* Increment the number of retries */
            entry->num_retries++;
            pending_requests++;
        }
    }

    return pending_requests;
}

/* Flush negative results separately so we can flush them more frequently.
This is mostly useful for DHCP, as it will use an unreachable entry to hand out
an IP address, which would promptly make it reachable again. */
static uint16_t arp_table_flush_unreachable(void)
{
    uint16_t flushed = 0;
    for (uint16_t i = 0; i < arp_table.capacity; i++) {
        fw_arp_entry_t *entry = arp_table.entries + i;
        if (entry->state != ARP_STATE_UNREACHABLE) {
            continue;
        }

        entry->state = ARP_STATE_INVALID;
        flushed++;
    }

    return flushed;
}

/* Flush all non pending cache entries */
static uint16_t arp_table_flush(void)
{
    uint16_t flushed = 0;
    for (uint16_t i = 0; i < arp_table.capacity; i++) {
        fw_arp_entry_t *entry = arp_table.entries + i;
        if (entry->state == ARP_STATE_INVALID || entry->state == ARP_STATE_PENDING) {
            continue;
        }

        entry->state = ARP_STATE_INVALID;
        flushed++;
    }

    return flushed;
}

static void update_address(uint32_t ip)
{
    arp_config.ip = 0;
    bool returned = fw_net_rx_drain(&rx_queue);
    for (uint16_t i = 0; i < arp_table.capacity; i++) {
        arp_table.entries[i].state = ARP_STATE_INVALID;
    }
    for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
        fw_arp_request_t request;
        while (!fw_queue_empty(&arp_req_queue[client])) {
            int err = fw_dequeue(&arp_req_queue[client], &request);
            assert(!err);
        }
        while (!fw_queue_empty(&arp_resp_queue[client])) {
            int err = fw_dequeue(&arp_resp_queue[client], &request);
            assert(!err);
        }
        notify_client[client] = false;
    }
    arp_config.ip = ip;
    if (returned && net_require_signal_free(&rx_queue)) {
        net_cancel_signal_free(&rx_queue);
        microkit_deferred_notify(net_config.rx.id);
    }
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    fw_interface_err_t err = FW_INTERFACE_ERR_INVALID;
    if (arp_config.update.enabled && ch == arp_config.update.ch
        && microkit_msginfo_get_label(msginfo) == FW_INTERFACE_UPDATE
        && microkit_msginfo_get_count(msginfo) == FW_INTERFACE_UPDATE_NUM_ARGS
        && microkit_mr_get(FW_INTERFACE_ARG_IP) <= UINT32_MAX) {
        update_address(microkit_mr_get(FW_INTERFACE_ARG_IP));
        err = FW_INTERFACE_ERR_OKAY;
    }
    microkit_mr_set(FW_INTERFACE_RET_ERR, err);
    return microkit_msginfo_new(0, 1);
}

void init(void)
{
    assert(net_config_check_magic((void *)&net_config));

    serial_queue_init(&serial_tx_queue_handle, serial_config.tx.queue.vaddr, serial_config.tx.data.size,
                      serial_config.tx.data.vaddr);
    serial_putchar_init(serial_config.tx.id, &serial_tx_queue_handle);

    net_queue_init(&rx_queue, net_config.rx.free_queue.vaddr, net_config.rx.active_queue.vaddr,
                   net_config.rx.num_buffers);
    net_queue_init(&tx_queue, net_config.tx.free_queue.vaddr, net_config.tx.active_queue.vaddr,
                   net_config.tx.num_buffers);
    net_buffers_init(&tx_queue, 0);

    for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
        fw_queue_init(&arp_req_queue[client], arp_config.arp_clients[client].request.vaddr, sizeof(fw_arp_request_t),
                      arp_config.arp_clients[client].capacity);
        fw_queue_init(&arp_resp_queue[client], arp_config.arp_clients[client].response.vaddr, sizeof(fw_arp_request_t),
                      arp_config.arp_clients[client].capacity);
    }

    fw_arp_table_init(&arp_table, (fw_arp_entry_t *)arp_config.arp_cache.vaddr, arp_config.arp_cache_capacity);

    /* Set the first tick */
    sddf_timer_set_timeout(timer_config.driver_id, ARP_RETRY_TIMER_NS);
}

void notified(microkit_channel ch)
{
    if (ch == net_config.rx.id) {
        process_responses();
    } else if (ch == timer_config.driver_id) {
        ticks_to_unreachable_flush--;
        if (ticks_to_unreachable_flush == 0) {
            uint16_t flushed = arp_table_flush_unreachable();

            if (flushed > 0) {
                LOG_FIREWALL("ARP REQUESTER", "flushed %u unreachable entries from cache on interface %u\n", flushed,
                             arp_config.interface);
            }

            ticks_to_unreachable_flush = ARP_TICKS_PER_UNREACHABLE_FLUSH;
        }

        ticks_to_flush--;
        if (ticks_to_flush == 0) {
            uint16_t flushed = arp_table_flush();

            if (flushed > 0) {
                LOG_FIREWALL("ARP REQUESTER", "flushed %u entries from cache on interface %u\n", flushed,
                             arp_config.interface);
            }

            ticks_to_flush = ARP_TICKS_PER_FLUSH;
        }

        uint16_t retries = process_retries();
        if (retries > 0) {
            LOG_FIREWALL("ARP REQUESTER", "processed %u retries for tick %lu on interface %u\n", retries,
                         ticks_to_flush, arp_config.interface);
        }

        sddf_timer_set_timeout(timer_config.driver_id, ARP_RETRY_TIMER_NS);
    }

    // Process requests from all clients
    process_requests();

    if (transmitted && net_require_signal_active(&tx_queue)) {
        transmitted = false;
        net_cancel_signal_active(&tx_queue);
        microkit_deferred_notify(net_config.tx.id);
    }

    for (uint8_t client = 0; client < arp_config.num_arp_clients; client++) {
        if (notify_client[client]) {
            notify_client[client] = false;
            microkit_notify(arp_config.arp_clients[client].ch);
        }
    }
}
