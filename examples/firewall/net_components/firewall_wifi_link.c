/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <os/sddf.h>
#include <sddf/network/config.h>
#include <sddf/network/queue.h>
#include <sddf/util/fence.h>
#include <lions/firewall/config.h>
#include <lions/firewall/ethernet.h>
#include <lions/firewall/wifi_link.h>

__attribute__((__section__(".net_driver_config"))) net_driver_config_t config;
__attribute__((__section__(".fw_wifi_link_config"))) fw_wifi_link_config_t fw_config;

static net_queue_handle_t bridge_rx;
static net_queue_handle_t bridge_tx;
static net_queue_handle_t vmm_rx;
static net_queue_handle_t vmm_tx;
static wifi_link_stats_t *stats;
static bool queue_failed;

// The bridge uses 512 slots per pool (dma_buffer_queue in constants.py).
#define MAX_BUFFERS 512
typedef struct {
    uint8_t pool;
    uint16_t slot;
} tx_buffer_t;

// virtio-net takes and returns buffers in order on each queue pair.
static uint16_t pending_rx[MAX_BUFFERS];
static tx_buffer_t pending_tx[MAX_BUFFERS];

typedef struct {
    uint16_t issued;
    uint16_t consumed;
    uint16_t returned;
} loans_t;

static loans_t rx_loans;
static loans_t tx_loans;

static bool valid_offset(uint64_t offset, uint64_t size)
{
    return offset % NET_BUFFER_SIZE == 0 && offset < size && size - offset >= NET_BUFFER_SIZE;
}

static void queue_error(void)
{
    stats->queue_errors++;
    queue_failed = true;
    stats->enabled = false;
}

static uint16_t completions(loans_t *loans, net_queue_t *offers, net_queue_t *returns)
{
    if (queue_failed) {
        return 0;
    }
    // Read the return queue first. The VMM must have picked up each buffer
    // before returning it, and can only pick up buffers we have offered.
    uint16_t count = load_acquire_16(&returns->tail) - loans->returned;
    uint16_t head = load_acquire_16(&offers->head);
    if ((uint16_t)(head - loans->consumed) > (uint16_t)(loans->issued - loans->consumed)
        || count > (uint16_t)(head - loans->returned)) {
        queue_error();
        return 0;
    }
    loans->consumed = head;
    return count;
}

// A matching offset completes the loan. On receive we also need the frame length.
static int complete(net_queue_t *q, loans_t *loans, uint32_t capacity, uint64_t expected_offset)
{
    net_buff_desc_t buffer = q->buffers[loans->returned % capacity];
    if (buffer.io_or_offset != expected_offset) {
        queue_error();
        return -1;
    }
    loans->returned++;
    store_release_16(&q->head, loans->returned);
    return buffer.len;
}

static void push(net_queue_t *q, loans_t *loans, uint32_t capacity, net_buff_desc_t buffer)
{
    q->buffers[loans->issued % capacity] = buffer;
    loans->issued++;
    store_release_16(&q->tail, loans->issued);
}

static void notify_free(net_queue_handle_t *q, sddf_channel ch)
{
    if (net_require_signal_free(q)) {
        net_cancel_signal_free(q);
        sddf_notify(ch);
    }
}

static void notify_active(net_queue_handle_t *q, sddf_channel ch)
{
    if (net_require_signal_active(q)) {
        net_cancel_signal_active(q);
        sddf_notify(ch);
    }
}

static void lend_rx_slot(uint16_t slot)
{
    pending_rx[rx_loans.issued % MAX_BUFFERS] = slot;
    net_buff_desc_t buffer = { .io_or_offset = slot * NET_BUFFER_SIZE };
    push(vmm_tx.free, &rx_loans, vmm_tx.capacity, buffer);
}

// Give virtio-net the LAN Rx slots that the bridge assigned to this port.
// It picks up a free slot when Linux kicks its Tx queue.
static void rx_provide(void)
{
    const fw_wifi_pool_t *lan = &fw_config.pools[0];
    net_request_signal_free(&bridge_rx);
    net_buff_desc_t buffer;
    while (!queue_failed && (uint16_t)(rx_loans.issued - rx_loans.returned) < vmm_tx.capacity
           && !net_dequeue_free(&bridge_rx, &buffer)) {
        buffer.io_or_offset -= lan->io_addr;
        assert(valid_offset(buffer.io_or_offset, lan->size));
        lend_rx_slot(buffer.io_or_offset / NET_BUFFER_SIZE);
    }
}

// The VMM has already copied the frame into a LAN buffer.
static void rx_return(void)
{
    const fw_wifi_pool_t *lan = &fw_config.pools[0];
    bool received = false;
    net_request_signal_active(&vmm_tx);
    uint16_t count = completions(&rx_loans, vmm_tx.free, vmm_tx.active);
    if (count > stats->rx.queue_hwm) {
        stats->rx.queue_hwm = count;
    }
    for (uint16_t i = 0; i < count; i++) {
        uint16_t slot = pending_rx[rx_loans.returned % MAX_BUFFERS];
        uint64_t offset = slot * NET_BUFFER_SIZE;
        int len = complete(vmm_tx.active, &rx_loans, vmm_tx.capacity, offset);
        if (len < 0) {
            break;
        }
        if (!stats->enabled) {
            stats->rx.disabled++;
        } else if (len < ETH_HDR_LEN || len > NET_BUFFER_SIZE) {
            stats->rx.invalid++;
        } else {
            net_buff_desc_t buffer = { .io_or_offset = lan->io_addr + offset, .len = len };
            int err = net_enqueue_active(&bridge_rx, buffer);
            assert(!err);
            stats->rx.packets++;
            stats->rx.bytes += buffer.len;
            received = true;
            continue;
        }

        lend_rx_slot(slot);
    }
    if (received) {
        notify_active(&bridge_rx, config.virt_rx.id);
    }
}

// Outgoing frames may come from any interface's Rx pool or a local client's Tx pool.
static bool locate_tx_buffer(uint64_t io_addr, tx_buffer_t *buffer)
{
    for (uint8_t i = 0; i < fw_config.num_pools; i++) {
        const fw_wifi_pool_t *pool = &fw_config.pools[i];
        if (io_addr >= pool->io_addr && valid_offset(io_addr - pool->io_addr, pool->size)) {
            buffer->pool = i;
            buffer->slot = (io_addr - pool->io_addr) / NET_BUFFER_SIZE;
            return true;
        }
    }
    return false;
}

static void tx_provide(void)
{
    bool sent = false;
    bool returned = false;
    net_request_signal_active(&bridge_tx);
    uint16_t count = net_queue_length(bridge_tx.active);
    if (count > stats->tx.queue_hwm) {
        stats->tx.queue_hwm = count;
    }
    net_buff_desc_t buffer;
    while (!net_dequeue_active(&bridge_tx, &buffer)) {
        tx_buffer_t loan;
        if (!locate_tx_buffer(buffer.io_or_offset, &loan)) {
            stats->tx.invalid++;
        } else if (!stats->enabled) {
            stats->tx.disabled++;
        } else if (buffer.len < ETH_HDR_LEN || buffer.len > NET_BUFFER_SIZE) {
            stats->tx.invalid++;
        } else if ((uint16_t)(tx_loans.issued - tx_loans.returned) >= vmm_rx.capacity) {
            stats->tx.no_buffer++;
        } else {
            net_buff_desc_t guest = {
                .io_or_offset = fw_config.pools[loan.pool].vmm_offset + loan.slot * NET_BUFFER_SIZE,
                .len = buffer.len,
            };
            pending_tx[tx_loans.issued % MAX_BUFFERS] = loan;
            push(vmm_rx.active, &tx_loans, vmm_rx.capacity, guest);
            stats->tx.packets++;
            stats->tx.bytes += buffer.len;
            sent = true;
            continue;
        }
        buffer.len = 0;
        int err = net_enqueue_free(&bridge_tx, buffer);
        assert(!err);
        returned = true;
    }
    if (sent) {
        notify_active(&vmm_rx, fw_config.vmm_rx.id);
    }
    if (returned) {
        notify_free(&bridge_tx, config.virt_tx.id);
    }
}

static void tx_return(void)
{
    bool returned = false;
    net_request_signal_free(&vmm_rx);
    uint16_t count = completions(&tx_loans, vmm_rx.active, vmm_rx.free);
    for (uint16_t i = 0; i < count; i++) {
        tx_buffer_t loan = pending_tx[tx_loans.returned % MAX_BUFFERS];
        const fw_wifi_pool_t *pool = &fw_config.pools[loan.pool];
        uint64_t offset = loan.slot * NET_BUFFER_SIZE;
        if (complete(vmm_rx.free, &tx_loans, vmm_rx.capacity, pool->vmm_offset + offset) < 0) {
            break;
        }
        // The bridge keeps the original descriptor and looks it up by DMA address.
        net_buff_desc_t buffer = { .io_or_offset = pool->io_addr + offset };
        int err = net_enqueue_free(&bridge_tx, buffer);
        assert(!err);
        returned = true;
    }
    if (returned) {
        notify_free(&bridge_tx, config.virt_tx.id);
    }
}

void notified(sddf_channel ch)
{
    tx_return();
    rx_return();
    rx_provide();
    tx_provide();
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    unsigned result = 1;
    if (ch == fw_config.control_ch && microkit_msginfo_get_label(msginfo) == WIFI_LINK_SET_ENABLED) {
        bool requested = microkit_mr_get(0);
        // Drop frames that arrived before the port opened.
        stats->enabled = false;
        notified(ch);
        stats->enabled = requested && !queue_failed;
        result = requested && queue_failed;
    }
    microkit_mr_set(0, result);
    return microkit_msginfo_new(0, 1);
}

void init(void)
{
    assert(net_config_check_magic(&config));
    assert(fw_config.pools[0].size <= MAX_BUFFERS * NET_BUFFER_SIZE);
    assert(fw_config.vmm_rx.num_buffers <= MAX_BUFFERS);
    stats = fw_config.stats.vaddr;
    net_queue_init(&bridge_rx, config.virt_rx.free_queue.vaddr, config.virt_rx.active_queue.vaddr,
                   config.virt_rx.num_buffers);
    net_queue_init(&bridge_tx, config.virt_tx.free_queue.vaddr, config.virt_tx.active_queue.vaddr,
                   config.virt_tx.num_buffers);
    net_queue_init(&vmm_rx, fw_config.vmm_rx.free_queue.vaddr, fw_config.vmm_rx.active_queue.vaddr,
                   fw_config.vmm_rx.num_buffers);
    net_queue_init(&vmm_tx, fw_config.vmm_tx.free_queue.vaddr, fw_config.vmm_tx.active_queue.vaddr,
                   fw_config.vmm_tx.num_buffers);
    notified(0);
}
