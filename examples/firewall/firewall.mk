# Makefile for firewall.
#
# Copyright 2025, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#
# This makefile will be copied into the Build directory and used from there.
#

TOOLCHAIN ?= clang
SUPPORTED_BOARDS := \
	imx8mp_iotgate \
	qemu_virt_aarch64

IMAGE_FILE := firewall.img
REPORT_FILE := report.txt

all: $(IMAGE_FILE)

# FIXME: We should rework makefiles so that we don't need to 'inject' this
# everywhere, instead sDDF should depend on this intrinsically.
LIBS := libsddf_util_debug.a

MICROPYTHON_EXEC_MODULE := ui_server.py
MICROPYTHON_FROZEN_MANIFEST := manifest.py
MICROPYTHON_USER_C_MODULES := modfirewall.c
include ${LIONSOS}/components/lionsos.mk

ETH_DRIV0 := ${ETH_DRIV}
ETH_DRIV1 := ${ETH_DRIV_1}

# Set the number of interfaces used by the firewall here. This must be <= the
# actual number of interfaces
FIREWALL_INTERFACE_COUNT := 2
ifeq ($(MICROKIT_BOARD),qemu_virt_aarch64)
FIREWALL_INTERFACE_COUNT := 3
ETH_DRIV2 := ${ETH_DRIV}
endif

ifeq (${FIREWALL_INTERFACE_COUNT},3)
IMAGES := eth_driver2.elf
endif

MICRODOT := $(LIONSOS)/dep/microdot/src
FIREWALL_NET_COMPONENTS := $(FIREWALL_SRC_DIR)/net_components
FIREWALL_FILTERS := $(FIREWALL_SRC_DIR)/filters
FIREWALL_ICMP := $(FIREWALL_SRC_DIR)/icmp
FIREWALL_ROUTING := $(FIREWALL_SRC_DIR)/routing
FIREWALL_ARP := $(FIREWALL_SRC_DIR)/arp

METAPROGRAM := $(FIREWALL_SRC_DIR)/meta.py

PYFW_CLASS_FILES := $(wildcard $(FIREWALL_SRC_DIR)/pyfw/*)

IMAGES += arp_requester.elf arp_responder.elf routing.elf micropython.elf \
		  firewall_network_virt_rx.elf firewall_network_virt_tx.elf \
		  timer_driver.elf serial_driver.elf serial_virt_tx.elf \
		  icmp_filter.elf udp_filter.elf tcp_filter.elf icmp_module.elf \
		  eth_driver0.elf eth_driver1.elf

DEPS := $(IMAGES:.elf=.d)

SYSTEM_FILE := firewall.system

$(ETH_DRIV) $(ETH_DRIV1) $(ETH_DRIV2) $(IMAGES): $(LIONS_LIBC)/lib/libc.a libsddf_util_debug.a

vpath %.c $(SDDF) $(FIREWALL_SRC_DIR) $(FIREWALL_NET_COMPONENTS) $(FIREWALL_FILTERS) $(FIREWALL_ICMP) $(FIREWALL_ROUTING) $(FIREWALL_ARP)

$(MICROPYTHON_FROZEN_MANIFEST): $(MICROPYTHON_EXEC_MODULE)
$(MICROPYTHON_EXEC_MODULE): $(MICRODOT)

%.py: $(FIREWALL_SRC_DIR)/%.py
	cp $< $@

eth_driver0.elf: $(ETH_DRIV0)
	cp $< $@

eth_driver1.elf: $(ETH_DRIV1)
	cp $< $@

eth_driver2.elf: $(ETH_DRIV2)
	cp $< $@

%.o: %.c | $(LIONS_LIBC)/include
	$(CC) $(CFLAGS) -c -o $@ $<

# Components that print to serial require libsddf_util.a
arp_requester.elf: arp_requester.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

arp_responder.elf: arp_responder.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

routing.elf: routing.o packet_queue.o routing_table.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

include $(FIREWALL_NET_COMPONENTS)/firewall_network_components.mk

$(SYSTEM_FILE): $(METAPROGRAM) $(IMAGES) $(DTB) $(CHECK_FLAGS_BOARD_MD5) $(PYFW_GENERATED_CONFIG) $(PYFW_CLASS_FILES)
	PYTHONPATH=$(LIONSOS):$(FIREWALL_SRC_DIR):$(PYTHONPATH) $(PYTHON) $(METAPROGRAM) \
		--sddf $(SDDF) --board $(MICROKIT_BOARD) \
		--dtb $(DTB) --output . --sdf $(SYSTEM_FILE)

$(IMAGE_FILE) $(REPORT_FILE): $(IMAGES) $(SYSTEM_FILE)
	$(MICROKIT_TOOL) $(SYSTEM_FILE) --search-path $(BUILD_DIR) --board $(MICROKIT_BOARD) --config $(MICROKIT_CONFIG) -o $(IMAGE_FILE) -r $(REPORT_FILE)

qemu: $(IMAGE_FILE)
	$(FIREWALL_SRC_DIR)/docker/scripts/qemu.sh $(IMAGE_FILE) $(QEMU)

FORCE: ;

$(MICRODOT):
	cd $(LIONSOS); git submodule update --init dep/microdot

-include $(DEPS)
