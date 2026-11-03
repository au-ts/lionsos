# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

WIFI_VM_LINUX := $(WIFI_VM_IMAGES_DIR)/Image
WIFI_VM_INITRD := $(WIFI_VM_IMAGES_DIR)/rootfs.cpio
WIFI_VM_DTB := wifi_vm.dtb
WIFI_VM_META_ARGS := --wifi-vm-dtb $(WIFI_VM_DTB)

IMAGES += wifi_vm.elf wifi_link.elf ap_control.elf
WIFI_VM_DEPS := firewall_wifi_link.d ap_controller.d ap_protocol.d

vpath %.c $(LIBVMM) $(FIREWALL_SRC_DIR)/ap_control

guest_platform.h: $(WIFI_VM_DIR)/images.py $(WIFI_VM_LINUX) $(WIFI_VM_INITRD) $(CHECK_WIFI_VM_FLAGS)
	$(PYTHON) $(WIFI_VM_DIR)/images.py $(WIFI_VM_LINUX) $(WIFI_VM_INITRD) $@

wifi_vm.dts: $(WIFI_VM_DIR)/linux.dts guest_platform.h
	$(CC) -E -I. -nostdinc -undef -x assembler-with-cpp -P $< -o $@

$(WIFI_VM_DTB): wifi_vm.dts
	$(DTC) -I dts -O dtb $< -o $@

wifi_vm.o: $(WIFI_VM_DIR)/vmm.c guest_platform.h $(CHECK_FLAGS_BOARD_HASH) | $(SDDF_LIBC_INCLUDE)
	$(CC) $(CFLAGS) -I. -c $< -o $@

wifi_vm_images.o: $(LIBVMM)/tools/package_guest_images.S $(WIFI_VM_LINUX) $(WIFI_VM_INITRD) $(WIFI_VM_DTB) $(CHECK_WIFI_VM_FLAGS)
	$(CC) -c -g3 -x assembler-with-cpp -target $(TARGET) \
		-DGUEST_KERNEL_IMAGE_PATH=\"$(WIFI_VM_LINUX)\" \
		-DGUEST_DTB_IMAGE_PATH=\"$(WIFI_VM_DTB)\" \
		-DGUEST_INITRD_IMAGE_PATH=\"$(WIFI_VM_INITRD)\" $< -o $@

wifi_vm.elf: wifi_vm.o wifi_vm_images.o libvmm.a
	$(LD) $(LDFLAGS) -o $@ $^ $(LIBS)

wifi_link.elf: firewall_wifi_link.o
	$(LD) $(LDFLAGS) -o $@ $^ $(LIBS)

$(WIFI_VM_LINUX) $(WIFI_VM_INITRD):
	@echo "wifi-vm: missing $@; run 'make wifi-vm-linux' or set WIFI_VM_IMAGES_DIR" >&2
	@false

ap_control.elf: ap_control.o ap_controller.o ap_protocol.o libsddf_util.a
	$(LD) $(LDFLAGS) -o $@ $^ $(LIBS)
