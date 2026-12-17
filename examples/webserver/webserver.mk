# Makefile for webserver.
#
# Copyright 2023, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#
# This makefile will be copied into the Build directory and used from there.
#

SUPPORTED_BOARDS := \
	odroidc4 \
	maaxboard \
	qemu_virt_aarch64

TOOLCHAIN ?= clang

IMAGE_FILE := webserver.img
REPORT_FILE := report.txt

all: $(IMAGE_FILE)

# FIXME: We should rework makefiles so that we don't need to 'inject' this
# everywhere, instead sDDF should depend on this intrinsically.
LIBS := libsddf_util_debug.a

MICROPYTHON_EXEC_MODULE := webserver.py
MICROPYTHON_FROZEN_MANIFEST := manifest.py
include ${LIONSOS}/components/lionsos.mk

MICRODOT := ${LIONSOS}/dep/microdot/src

METAPROGRAM := $(WEBSERVER_SRC_DIR)/meta.py

IMAGES := timer_driver.elf eth_driver.elf micropython.elf nfs.elf \
	  network_copy.elf network_virt_rx.elf network_virt_tx.elf \
	  serial_driver.elf serial_virt_tx.elf

SYSTEM_FILE := webserver.system

${IMAGES}: $(LIONS_LIBC)/lib/libc.a libsddf_util_debug.a

manifest.py: webserver.py config.py
webserver.py: $(MICRODOT) config.py

config.py:
	echo "base_dir='$(WEBSITE_DIR)'" > config.py

%.py: ${WEBSERVER_SRC_DIR}/%.py
	cp $< $@

$(SYSTEM_FILE): $(METAPROGRAM) $(IMAGES) $(DTB)
	cp network_copy.elf network_copy_micropython.elf
	cp network_copy.elf network_copy_nfs.elf
	PYTHONPATH=${LIONSOS}:${SDDF}:$$PYTHONPATH $(PYTHON) $(METAPROGRAM) --board $(MICROKIT_BOARD) --dtb $(DTB) --output . --sdf $(SYSTEM_FILE) --nfs-server $(NFS_SERVER) --nfs-dir $(NFS_DIRECTORY)
	$(OBJCOPY) --update-section .device_resources=serial_driver_device_resources.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_driver_config=serial_driver_serial_driver_config.data serial_driver.elf
	$(OBJCOPY) --update-section .serial_virt_tx_config=serial_virt_tx_serial_virt_tx_config.data serial_virt_tx.elf
	$(OBJCOPY) --update-section .device_resources=eth_driver_device_resources.data eth_driver.elf
	$(OBJCOPY) --update-section .net_driver_config=eth_driver_net_driver_config.data eth_driver.elf
	$(OBJCOPY) --update-section .net_virt_rx_config=network_virt_rx_net_virt_rx_config.data network_virt_rx.elf
	$(OBJCOPY) --update-section .net_virt_tx_config=network_virt_tx_net_virt_tx_config.data network_virt_tx.elf
	$(OBJCOPY) --update-section .net_copy_config=network_copy_micropython_net_copy_config.data network_copy_micropython.elf
	$(OBJCOPY) --update-section .net_copy_config=network_copy_nfs_net_copy_config.data network_copy_nfs.elf
	$(OBJCOPY) --update-section .device_resources=timer_driver_device_resources.data timer_driver.elf
	$(OBJCOPY) --update-section .timer_client_config=micropython_timer_client_config.data micropython.elf
	$(OBJCOPY) --update-section .net_client_config=micropython_net_client_config.data micropython.elf
	$(OBJCOPY) --update-section .serial_client_config=micropython_serial_client_config.data micropython.elf
	$(OBJCOPY) --update-section .net_client_config=nfs_net_client_config.data nfs.elf
	$(OBJCOPY) --update-section .timer_client_config=nfs_timer_client_config.data nfs.elf
	$(OBJCOPY) --update-section .serial_client_config=nfs_serial_client_config.data nfs.elf
	$(OBJCOPY) --update-section .fs_server_config=nfs_fs_server_config.data nfs.elf
	$(OBJCOPY) --update-section .fs_client_config=micropython_fs_client_config.data micropython.elf
	$(OBJCOPY) --update-section .nfs_config=nfs_nfs_config.data nfs.elf
	$(OBJCOPY) --update-section .lib_sddf_lwip_config=nfs_lib_sddf_lwip_config.data nfs.elf
	$(OBJCOPY) --update-section .lib_sddf_lwip_config=micropython_lib_sddf_lwip_config.data micropython.elf
	touch $@

$(IMAGE_FILE) $(REPORT_FILE): $(IMAGES) $(SYSTEM_FILE)
	$(MICROKIT_TOOL) $(SYSTEM_FILE) --search-path $(BUILD_DIR) --board $(MICROKIT_BOARD) --config $(MICROKIT_CONFIG) -o $(IMAGE_FILE) -r $(REPORT_FILE)

qemu: ${IMAGE_FILE}
	$(QEMU) -machine virt,virtualization=on \
			-cpu cortex-a53 \
			-serial mon:stdio \
			-device loader,file=$(IMAGE_FILE),addr=0x70000000,cpu-num=0 \
			-m size=2G \
			-nographic \
			-device virtio-net-device,netdev=netdev0,bus=virtio-mmio-bus.0 \
			-netdev user,id=netdev0,hostfwd=tcp::5555-10.0.2.16:80 \
			-global virtio-mmio.force-legacy=false

FORCE: ;

${MICRODOT}:
	cd ${LIONSOS}; git submodule update --init dep/microdot
