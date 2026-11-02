/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <microkit.h>
#include <libvmm/libvmm.h>
#include <sddf/serial/config.h>
#include <sddf/serial/queue.h>
#include <sddf/network/config.h>
#include <sddf/network/queue.h>
#include <lions/firewall/queue.h>
#include "guest_platform.h"

__attribute__((__section__(".vmm_config"))) vmm_config_t vmm_config;
__attribute__((__section__(".net_client_config"))) net_client_config_t net_config;
__attribute__((__section__(".serial_client_config"))) serial_client_config_t serial_config;

extern char _guest_kernel_image[], _guest_kernel_image_end[];
extern char _guest_dtb_image[], _guest_dtb_image_end[];
extern char _guest_initrd_image[], _guest_initrd_image_end[];

// The guest console writes to serial and has no input.
static serial_queue_t empty_rx = { .producer_signalled = 1 };
static char empty_rx_data[1];
static serial_queue_handle_t console_rx;
static serial_queue_handle_t console_tx;
static struct virtio_console_device console;
static net_queue_handle_t net_rx;
static net_queue_handle_t net_tx;
static struct virtio_net_device net;
static bool guest_running;

void init(void)
{
    if (!net_config_check_magic(&net_config)) {
        LOG_VMM_ERR("Invalid network configuration\n");
        return;
    }
    net_queue_init(&net_rx, net_config.rx.free_queue.vaddr, net_config.rx.active_queue.vaddr,
                   net_config.rx.num_buffers);
    net_queue_init(&net_tx, net_config.tx.free_queue.vaddr, net_config.tx.active_queue.vaddr,
                   net_config.tx.num_buffers);

    if (!vmm_config_check_magic(&vmm_config) || !serial_config_check_magic(&serial_config)
        || vmm_config.num_irqs > VMM_MAX_IRQS) {
        LOG_VMM_ERR("Invalid VMM or serial configuration\n");
        return;
    }

    arch_guest_init_t args = {
        .num_vcpus = 1,
        .num_guest_ram_regions = 1,
        .guest_ram_regions = {
            {
                .gpa_start = GUEST_RAM_ADDRESS,
                .size = vmm_config.ram_size,
                .vmm_vaddr = (void *)vmm_config.ram,
            },
        },
    };
    if (!guest_init(args)) {
        LOG_VMM_ERR("Failed to initialise guest\n");
        return;
    }

    uintptr_t kernel_pc = linux_setup_images(
        GUEST_RAM_ADDRESS, (uintptr_t)_guest_kernel_image, _guest_kernel_image_end - _guest_kernel_image,
        (uintptr_t)_guest_dtb_image, vmm_config.dtb, _guest_dtb_image_end - _guest_dtb_image,
        (uintptr_t)_guest_initrd_image, vmm_config.initrd, _guest_initrd_image_end - _guest_initrd_image);
    if (!kernel_pc) {
        LOG_VMM_ERR("Failed to load guest images\n");
        return;
    }

    serial_queue_init(&console_rx, &empty_rx, sizeof(empty_rx_data), empty_rx_data);
    serial_queue_init(&console_tx, serial_config.tx.queue.vaddr, serial_config.tx.data.size,
                      serial_config.tx.data.vaddr);
    if (!virtio_mmio_console_init(&console, VIRTIO_CONSOLE_ADDRESS, VIRTIO_CONSOLE_SIZE,
                                  ARM_GIC_IRQ_ROUTE(GUEST_BOOT_VCPU_ID, VIRTIO_CONSOLE_SPI + 32), &console_rx,
                                  &console_tx, serial_config.tx.id, serial_config.tx.id)) {
        LOG_VMM_ERR("Failed to initialise virtio-console\n");
        return;
    }

    if (!virtio_mmio_net_init(&net, VIRTIO_NET_ADDRESS, VIRTIO_NET_SIZE,
                              ARM_GIC_IRQ_ROUTE(GUEST_BOOT_VCPU_ID, VIRTIO_NET_SPI + 32), &net_rx, &net_tx,
                              (uintptr_t)net_config.rx_data.vaddr, (uintptr_t)net_config.tx_data.vaddr,
                              net_config.rx.id, net_config.tx.id, net_config.mac_addr.addr, false)) {
        LOG_VMM_ERR("Failed to initialise virtio-net\n");
        return;
    }

    for (uint8_t i = 0; i < vmm_config.num_irqs; i++) {
        const vmm_config_irq_t *irq = &vmm_config.irqs[i];
        if (!virq_register_passthrough(ARM_GIC_IRQ_ROUTE(GUEST_BOOT_VCPU_ID, irq->irq), irq->id)) {
            LOG_VMM_ERR("Failed to register passthrough IRQ %u\n", irq->irq);
            return;
        }
        microkit_irq_ack(irq->id);
    }

    guest_running = guest_start(kernel_pc, vmm_config.dtb, vmm_config.initrd);
    if (!guest_running) {
        LOG_VMM_ERR("Failed to start guest\n");
    }
}

// The bridge still needs its buffers back if Linux fails to boot or stops.
static void return_rx_buffers(void)
{
    if (net_rx.active && fw_net_rx_drain(&net_rx) && net_require_signal_free(&net_rx)) {
        net_cancel_signal_free(&net_rx);
        microkit_notify(net_config.rx.id);
    }
}

void notified(microkit_channel ch)
{
    if (!guest_running) {
        if (ch == net_config.rx.id) {
            return_rx_buffers();
        }
        return;
    }
    if (ch == serial_config.tx.id) {
        if (!virtio_console_queue_notify(&console)) {
            LOG_VMM_ERR("Failed to service virtio-console\n");
            guest_stop();
            guest_running = false;
            return_rx_buffers();
        }
    } else if (ch == net_config.rx.id) {
        virtio_net_handle_rx(&net);
    } else {
        virq_handle_passthrough(ch);
    }
}

seL4_Bool fault(microkit_child child, microkit_msginfo msginfo, microkit_msginfo *reply_msginfo)
{
    if (fault_handle(child, msginfo)) {
        *reply_msginfo = microkit_msginfo_new(0, 0);
        return seL4_True;
    }
    guest_running = false;
    return_rx_buffers();
    return seL4_False;
}
