#include <microkit.h>
#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>

#include <stdio.h>
#include <string.h>


__attribute__((__section__(".serial_client_config"))) serial_client_config_t serial_config;

serial_queue_handle_t serial_tx_queue_handle;
serial_queue_handle_t serial_rx_queue_handle;

void init(void) {
    assert(serial_config_check_magic(&serial_config));
    serial_queue_init(&serial_tx_queue_handle, serial_config.tx.queue.vaddr, serial_config.tx.data.size,
                      serial_config.tx.data.vaddr);
    string hello_world = "hello world!\n";
    for (int i = 0; i < 14; ++i) {
        serial_enqueue(&serial_tx_queue_handle, hello_world[i]);
    }
}
