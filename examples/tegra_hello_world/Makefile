#
# Copyright 2026, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#

ifeq ($(strip $(MICROKIT_SDK)),)
$(error MICROKIT_SDK must be specified)
endif
override MICROKIT_SDK:=$(abspath ${MICROKIT_SDK})

export LIONSOS ?= $(abspath ../..)
export MICROKIT_CONFIG ?= benchmark
export BUILD_DIR ?= $(abspath build)
export MICROKIT_BOARD ?= tx2


all: ${IMAGE_FILE}

TOOLCHAIN ?= clang
SUPPORTED_BOARDS := \
	tx2

IMAGES := \
	serial_driver.elf \
	serial_virt_rx.elf \
	serial_virt_tx.elf \
	hello.elf

MICROKIT_TOOL ?= $(MICROKIT_SDK)/bin/microkit

SYSTEM_FILE := hello.system
IMAGE_FILE := loader.img
REPORT_FILE := report.txt

all: ${IMAGE_FILE}

# FIXME: We should rework makefiles so that we don't need to 'inject' this
# everywhere, instead sDDF should depend on this intrinsically.
LIBS := libsddf_util_debug.a

LIB_SDDF_LWIP_CFLAGS := -I${hello_DIR}/lwip_include
LIBMICROKITCO_CFLAGS_hello := -I$(hello_DIR)
include ${LIONSOS}/components/lionsos.mk

METAPROGRAM := $(hello_DIR)/meta.py

CFLAGS += \
	-Wno-unused-function \
	-Wno-tautological-constant-out-of-range-compare \
	-DMAX_FDS=8

${IMAGES}: $(LIONS_LIBC)/lib/libc.a libsddf_util_debug.a

# for libmicrokitco_opts.h and lwipopts.h
tcp.o test_core.o test_file.o test_server.o test_client.o: CFLAGS += $(LIBMICROKITCO_CFLAGS_hello)
tcp.o test_server.o test_client.o: CFLAGS += $(LIB_SDDF_LWIP_CFLAGS)

tcp.o: $(LIONSOS)/lib/sock/tcp.c | $(LIONS_LIBC)/include
	${CC} ${CFLAGS} -c -o $@ $<

test_core.o: $(hello_DIR)/test_core.c | $(LIONS_LIBC)/include
	${CC} ${CFLAGS} -c -o $@ $<

test_core.elf: test_core.o libmicrokitco_hello.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

test_file.o: $(hello_DIR)/test_file.c | $(LIONS_LIBC)/include
	${CC} ${CFLAGS} -c -o $@ $<

test_file.elf: test_file.o libmicrokitco_hello.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

test_server.o: $(hello_DIR)/test_server.c | $(LIONS_LIBC)/include
	${CC} ${CFLAGS} -c -o $@ $<

test_server.elf: test_server.o libmicrokitco_hello.a tcp.o lib_sddf_lwip.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

test_client.o: $(hello_DIR)/test_client.c | $(LIONS_LIBC)/include
	${CC} ${CFLAGS} -c -o $@ $<

test_client.elf: test_client.o libmicrokitco_hello.a tcp.o lib_sddf_lwip.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

FORCE:

$(SYSTEM_FILE): $(METAPROGRAM) $(IMAGES) $(DTB)
	PYTHONPATH=${SDDF}/tools/meta:$$PYTHONPATH $(PYTHON) $(METAPROGRAM) --sddf $(SDDF) --board $(MICROKIT_BOARD) --dtb $(DTB) --output . --sdf $(SYSTEM_FILE)
	$(OBJCOPY) --update-section .device_resources=serial_driver_device_resources.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_driver_config=serial_driver_config.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_virt_tx_config=serial_virt_tx.data serial_virt_tx.elf
	$(OBJCOPY) --update-section .serial_virt_rx_config=serial_virt_rx.data serial_virt_rx.elf
	$(OBJCOPY) --update-section .device_resources=ethernet_driver_device_resources.data eth_driver.elf
	$(OBJCOPY) --update-section .net_driver_config=net_driver.data eth_driver.elf
	$(OBJCOPY) --update-section .net_virt_rx_config=net_virt_rx.data network_virt_rx.elf
	$(OBJCOPY) --update-section .net_virt_tx_config=net_virt_tx.data network_virt_tx.elf
	$(OBJCOPY) --update-section .net_copy_config=net_copy_test_server_copier.data network_copy.elf network_copy_test_server.elf
	$(OBJCOPY) --update-section .net_copy_config=net_copy_test_client_copier.data network_copy.elf network_copy_test_client.elf
	$(OBJCOPY) --update-section .device_resources=timer_driver_device_resources.data timer_driver.elf
	$(OBJCOPY) --update-section .device_resources=blk_driver_device_resources.data blk_driver.elf
	$(OBJCOPY) --update-section .blk_driver_config=blk_driver.data blk_driver.elf
	$(OBJCOPY) --update-section .blk_virt_config=blk_virt.data blk_virt.elf
	$(OBJCOPY) --update-section .blk_client_config=blk_client_fatfs.data fat.elf
	$(OBJCOPY) --update-section .fs_server_config=fs_server_fatfs.data fat.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_test_core.data test_core.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_test_core.data test_core.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_test_file.data test_file.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_test_file.data test_file.elf
	$(OBJCOPY) --update-section .fs_client_config=fs_client_test_file.data test_file.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_test_server.data test_server.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_test_server.data test_server.elf
	$(OBJCOPY) --update-section .lib_sddf_lwip_config=lib_sddf_lwip_config_test_server.data test_server.elf
	$(OBJCOPY) --update-section .net_client_config=net_client_test_server.data test_server.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_test_client.data test_client.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_test_client.data test_client.elf
	$(OBJCOPY) --update-section .lib_sddf_lwip_config=lib_sddf_lwip_config_test_client.data test_client.elf
	$(OBJCOPY) --update-section .net_client_config=net_client_test_client.data test_client.elf

$(IMAGE_FILE) $(REPORT_FILE): $(IMAGES) $(SYSTEM_FILE)
	$(MICROKIT_TOOL) $(SYSTEM_FILE) --search-path $(BUILD_DIR) --board $(MICROKIT_BOARD) --config $(MICROKIT_CONFIG) -o $(IMAGE_FILE) -r $(REPORT_FILE)