#
# Copyright 2023, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#
# This Makefile snippet builds the firewall network components
# (for example, simple RX and TX virtualisers)
# it should be included into your project Makefile
#
# NOTES:
# Generates firewall_network_virt_rx.elf firewall_network_virt_tx.elf
# Requires ${SDDF}/util/util.mk to build the utility library for debug output

NETWORK_COMPONENTS_DIR := $(abspath $(dir $(lastword ${MAKEFILE_LIST})))
NETWORK_IMAGES:= firewall_network_virt_rx.elf firewall_network_virt_tx.elf
network/components/%.o: ${FIREWALL_NET_COMPONENTS}/%.c
	${CC} ${CFLAGS} -c -o $@ $<

NETWORK_COMPONENT_OBJ := $(addprefix network/components/, firewall_network_virt_rx.o firewall_network_virt_tx.o nat_module.o)

CHECK_NETWORK_FLAGS_MD5:=.firewall_network_cflags-$(shell echo -- ${CFLAGS} ${CFLAGS_network} | shasum | sed 's/ *-//')

${CHECK_NETWORK_FLAGS_MD5}:
	-rm -f .firewall_network_cflags-*
	touch $@

#vpath %.c ${SDDF}/network/components


${NETWORK_IMAGES}: LIBS := libsddf_util_debug.a ${LIBS}

${NETWORK_COMPONENT_OBJ}: |network/components $(SDDF_LIBC_INCLUDE)
${NETWORK_COMPONENT_OBJ}: ${CHECK_NETWORK_FLAGS_MD5}
${NETWORK_COMPONENT_OBJ}: CFLAGS+=${CFLAGS_network}

firewall_network_virt_rx.elf: network/components/firewall_network_virt_rx.o network/components/nat_module.o | network/components
	${LD} ${LDFLAGS} $^ ${LIBS} -o $@

firewall_network_virt_tx.elf: network/components/firewall_network_virt_tx.o network/components/nat_module.o | network/components
	${LD} ${LDFLAGS} $^ ${LIBS} -o $@

clean::
	${RM} -f firewall_network_virt_[rt]x.[od]

clobber::
	${RM} -f ${NETWORK_IMAGES}
	rmdir network/components

network/components:
	mkdir -p $@

-include ${NETWORK_COMPONENT_OBJ:.o=.d}
