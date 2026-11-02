# Makefile for firewall.
#
# Copyright 2025, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#
# This makefile will be copied into the Build directory and used from there.
#
SDDF := $(LIONSOS)/dep/sddf
LIBVMM := $(LIONSOS)/dep/libvmm
LWIP := $(SDDF)/network/ipstacks/lwip/src
LIBMICROKITCO_PATH := $(LIONSOS)/dep/libmicrokitco
TOOLCHAIN ?= clang
SUPPORTED_BOARDS := \
	imx8mp_iotgate \
	qemu_virt_aarch64 \
	rock3b

IMAGE_FILE := firewall.img
REPORT_FILE := report.txt
WIFI_VM ?= 0
WIFI_VM_DIR := $(FIREWALL_SRC_DIR)/wifi_vm
WIFI_VM_IMAGES_DIR ?= $(WIFI_VM_DIR)/linux/build/images
WIFI_VM_IMAGES_DIR := $(abspath $(WIFI_VM_IMAGES_DIR))

ifneq ($(WIFI_VM),0)
ifneq ($(WIFI_VM),1)
$(error WIFI_VM must be 0 or 1)
endif
ifneq ($(MICROKIT_BOARD),rock3b)
$(error WIFI_VM=1 requires MICROKIT_BOARD=rock3b)
endif
endif

CHECK_WIFI_VM_FLAGS := .wifi_vm_flags-$(shell echo -- $(WIFI_VM) $(WIFI_VM_IMAGES_DIR) | shasum | sed 's/ *-//g')

all: $(IMAGE_FILE)

$(CHECK_WIFI_VM_FLAGS):
	rm -f .wifi_vm_flags-*
	touch $@

# Board snippets include driver rules, which need the libc header dependency.
SDDF_LIBC_INCLUDE := $(abspath libc/include)
ifeq ($(WIFI_VM),1)
# libvmm includes the sDDF board and component makefiles itself.
CFLAGS += -I$(LIBVMM)/include
LIBVMM_LIBC_INCLUDE := $(SDDF_LIBC_INCLUDE)
include $(LIBVMM)/vmm.mk
# vmm.mk derives this after its transitive includes, so restore the source path.
LIBVMM_DIR := $(LIBVMM)
else
include ${SDDF}/tools/make/board/common.mk
endif
ETH_DRIV0 := ${ETH_DRIV}
ETH_DRIV1 := ${ETH_DRIV_1}

MICRODOT := $(LIONSOS)/dep/microdot/src
FIREWALL_NET_COMPONENTS := $(FIREWALL_SRC_DIR)/net_components
FIREWALL_FILTERS := $(FIREWALL_SRC_DIR)/filters
FIREWALL_ICMP := $(FIREWALL_SRC_DIR)/icmp
FIREWALL_ROUTING := $(FIREWALL_SRC_DIR)/routing
FIREWALL_ARP := $(FIREWALL_SRC_DIR)/arp
FIREWALL_DHCP := $(FIREWALL_SRC_DIR)/dhcp
FIREWALL_DNS := $(FIREWALL_SRC_DIR)/dns

METAPROGRAM := $(FIREWALL_SRC_DIR)/meta.py

SDFGEN_HELPER := $(FIREWALL_SRC_DIR)/sdfgen_helper.py
PYFW_GENERATED_CONFIG := config_structs.py
# Headers containing config structs and dependencies
FIREWALL_CONFIG_HEADERS := \
	$(SDDF)/include/sddf/resources/common.h \
	$(SDDF)/include/sddf/network/mac802.h \
	$(SDDF)/include/sddf/resources/device.h \
	$(SDDF)/include/sddf/network/constants.h \
	$(SDDF)/include/sddf/network/config.h \
	$(LIONSOS)/include/lions/firewall/common.h \
	$(LIONSOS)/include/lions/firewall/filter.h \
	$(LIONSOS)/include/lions/firewall/routing.h \
	$(LIONSOS)/include/lions/firewall/dns.h \
	$(LIONSOS)/include/lions/firewall/interface.h \
	$(LIONSOS)/include/lions/firewall/config.h

PYFW_CLASS_FILES := $(wildcard $(FIREWALL_SRC_DIR)/pyfw/*)

IMAGES += arp_requester.elf arp_responder.elf routing.elf micropython.elf \
		  dhcp_client.elf dhcp_server.elf dns_server.elf \
		  firewall_bridge.elf firewall_network_virt_rx.elf firewall_network_virt_tx.elf \
		  timer_driver.elf serial_driver.elf serial_virt_tx.elf \
		  icmp_filter.elf udp_filter.elf tcp_filter.elf icmp_module.elf \
		  eth_driver0.elf eth_driver1.elf

ifeq ($(WIFI_VM),1)
include $(FIREWALL_SRC_DIR)/wifi_vm.mk
endif

DEPS := $(IMAGES:.elf=.d) dhcp_protocol.d dhcp_client_protocol.d dns_protocol.d dns_local.d $(WIFI_VM_DEPS)

SYSTEM_FILE := firewall.system

CFLAGS += \
	-Wno-bitwise-op-parentheses \
	-Wno-shift-op-parentheses \
	-I$(LIONSOS)/include \
	-I$(SDDF)/include \
	-I$(SDDF)/include/microkit \
	-I$(LIBMICROKITCO_PATH) \
	-I$(LWIP)/include

include $(LIONSOS)/lib/libc/libc.mk

LDFLAGS := -L$(BOARD_DIR)/lib -L$(LIONS_LIBC)/lib
LIBS := -lmicrokit -Tmicrokit.ld -lc libsddf_util_debug.a

$(ETH_DRIV0) $(ETH_DRIV1) $(IMAGES): $(LIONS_LIBC)/lib/libc.a libsddf_util_debug.a

vpath %.c $(SDDF) $(FIREWALL_SRC_DIR) $(FIREWALL_NET_COMPONENTS) $(FIREWALL_FILTERS) $(FIREWALL_ICMP) $(FIREWALL_ROUTING) $(FIREWALL_ARP) $(FIREWALL_DHCP) $(FIREWALL_DNS)

MICROPYTHON_LIBMATH := $(LIBMATH)
MICROPYTHON_EXEC_MODULE := ui_server.py
MICROPYTHON_FROZEN_MANIFEST := manifest.py
MICROPYTHON_USER_C_MODULES := modfirewall.c

$(MICROPYTHON_FROZEN_MANIFEST): $(MICROPYTHON_EXEC_MODULE)
$(MICROPYTHON_EXEC_MODULE): $(MICRODOT)

include $(LIONSOS)/components/micropython/micropython.mk

%.py: $(FIREWALL_SRC_DIR)/%.py
	cp $< $@

eth_driver0.elf: $(ETH_DRIV0)
	cp $< $@

eth_driver1.elf: $(ETH_DRIV1)
	cp $< $@

%.o: %.c | $(LIONS_LIBC)/include
	$(CC) $(CFLAGS) -c -o $@ $<

# Components that print to serial require libsddf_util.a
arp_requester.elf: arp_requester.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

arp_responder.elf: arp_responder.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

dhcp_client.elf: dhcp_client.o dhcp_client_protocol.o dhcp_protocol.o
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

dhcp_server.elf: dhcp_server.o dhcp_protocol.o
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

dns_server.elf: dns_server.o dns_protocol.o dns_local.o
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

routing.elf: routing.o packet_queue.o routing_table.o libsddf_util.a
	${LD} ${LDFLAGS} -o $@ $^ ${LIBS}

SDDF_MAKEFILES := $(SDDF)/util/util.mk \
		  $(SDDF)/network/components/network_components.mk \
		  ${SDDF}/network/lib_sddf_lwip/lib_sddf_lwip.mk \
		  $(SDDF)/serial/components/serial_components.mk

ifeq ($(WIFI_VM),0)
include $(SDDF_MAKEFILES)
endif
include $(FIREWALL_NET_COMPONENTS)/firewall_network_components.mk

LIBMICROKITCO_LIBC_INCLUDE := $(LIONS_LIBC)/include
include $(LIBMICROKITCO_PATH)/libmicrokitco.mk

$(PYFW_GENERATED_CONFIG): $(SDFGEN_HELPER) $(FIREWALL_CONFIG_HEADERS)
	$(PYTHON) $(SDFGEN_HELPER) \
		--configs "$(FIREWALL_CONFIG_HEADERS)" \
		--output $@

$(SYSTEM_FILE): $(METAPROGRAM) $(IMAGES) $(DTB) $(WIFI_VM_DTB) $(CHECK_FLAGS_BOARD_HASH) $(CHECK_WIFI_VM_FLAGS) $(PYFW_GENERATED_CONFIG) $(PYFW_CLASS_FILES)
	PYTHONPATH=$(BUILD_DIR):$(FIREWALL_SRC_DIR):${SDDF}/tools/meta:$$PYTHONPATH $(PYTHON) $(METAPROGRAM) \
		--sddf $(SDDF) --board $(MICROKIT_BOARD) \
		--dtb $(DTB) --output . --sdf $(SYSTEM_FILE) \
		--objcopy $(OBJCOPY) --objdump $(OBJDUMP) \
		--num_interfaces 2 $(WIFI_VM_META_ARGS)

# Serial configs
	$(OBJCOPY) --update-section .device_resources=serial_driver_device_resources.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_driver_config=serial_driver_config.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_virt_tx_config=serial_virt_tx.data serial_virt_tx.elf

	$(OBJCOPY) --update-section .serial_client_config=serial_client_arp_responder0.data arp_responder0.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_arp_requester0.data arp_requester0.elf

	$(OBJCOPY) --update-section .serial_client_config=serial_client_arp_responder1.data arp_responder1.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_arp_requester1.data arp_requester1.elf

	$(OBJCOPY) --update-section .serial_client_config=serial_client_routing.data routing.elf
	$(OBJCOPY) --update-section .serial_client_config=serial_client_micropython.data micropython.elf

# Timer configs
	$(OBJCOPY) --update-section .device_resources=timer_driver_device_resources.data timer_driver.elf

	$(OBJCOPY) --update-section .timer_client_config=timer_client_arp_requester0.data arp_requester0.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_firewall_bridge0.data firewall_bridge0.elf

	$(OBJCOPY) --update-section .timer_client_config=timer_client_arp_requester1.data arp_requester1.elf
	$(OBJCOPY) --update-section .timer_client_config=timer_client_firewall_bridge1.data firewall_bridge1.elf

	$(OBJCOPY) --update-section .timer_client_config=timer_client_micropython.data micropython.elf

# Interface 0 components
	$(OBJCOPY) --update-section .net_virt_rx_config=net_data0/net_virt_rx.data firewall_network_virt_rx0.elf
	$(OBJCOPY) --update-section .net_virt_tx_config=net_data0/net_virt_tx.data firewall_network_virt_tx0.elf

	$(OBJCOPY) --update-section .net_client_config=net_data0/net_client_arp_requester0.data arp_requester0.elf
	$(OBJCOPY) --update-section .net_client_config=net_data0/net_client_arp_responder0.data arp_responder0.elf
	$(OBJCOPY) --update-section .net_client_config=net_data0/net_client_icmp_filter0.data icmp_filter0.elf
	$(OBJCOPY) --update-section .net_client_config=net_data0/net_client_udp_filter0.data udp_filter0.elf
	$(OBJCOPY) --update-section .net_client_config=net_data0/net_client_tcp_filter0.data tcp_filter0.elf

	$(OBJCOPY) --update-section .net_config_0=net_data0/net_client_icmp_module.data icmp_module.elf

# Interface 1 components
	$(OBJCOPY) --update-section .net_virt_rx_config=net_data1/net_virt_rx.data firewall_network_virt_rx1.elf
	$(OBJCOPY) --update-section .net_virt_tx_config=net_data1/net_virt_tx.data firewall_network_virt_tx1.elf

	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_arp_requester1.data arp_requester1.elf
	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_arp_responder1.data arp_responder1.elf
	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_icmp_filter1.data icmp_filter1.elf
	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_udp_filter1.data udp_filter1.elf
	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_tcp_filter1.data tcp_filter1.elf

	$(OBJCOPY) --update-section .net_config_1=net_data1/net_client_icmp_module.data icmp_module.elf
	$(OBJCOPY) --update-section .net_client_config=net_data1/net_client_micropython.data micropython.elf
	$(OBJCOPY) --update-section .lib_sddf_lwip_config=lib_sddf_lwip_config_micropython.data micropython.elf

	touch $@

$(IMAGE_FILE) $(REPORT_FILE): $(IMAGES) $(SYSTEM_FILE)
	$(MICROKIT_TOOL) $(SYSTEM_FILE) --search-path $(BUILD_DIR) --board $(MICROKIT_BOARD) --config $(MICROKIT_CONFIG) -o $(IMAGE_FILE) -r $(REPORT_FILE)

qemu: $(IMAGE_FILE)
	$(FIREWALL_SRC_DIR)/docker/scripts/qemu.sh $(IMAGE_FILE) $(QEMU)

FORCE: ;

$(LIONSOS)/dep/micropython/py/mkenv.mk $(LIONSOS)/dep/micropython/mpy-cross:
	cd $(LIONSOS); git submodule update --init dep/micropython
	cd $(LIONSOS)/dep/micropython && git submodule update --init lib/micropython-lib

$(LIONSOS)/dep/libmicrokitco/libmicrokitco.mk:
	cd $(LIONSOS); git submodule update --init dep/libmicrokitco

$(MICRODOT):
	cd $(LIONSOS); git submodule update --init dep/microdot

${SDDF}/tools/make/board/common.mk ${SDDF_MAKEFILES} ${LIONSOS}/dep/sddf/include &:
	cd $(LIONSOS); git submodule update --init dep/sddf

-include $(DEPS)
