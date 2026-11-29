#
# Copyright 2024, UNSW
# SPDX-License-Identifier: BSD-2-Clause
#
# NOTES:
# Requires variables passed from micropython.mk:
#   LIONSOS
#   SDDF
#   LWIP
#   LIBMICROKITCO_PATH
#   MICROKIT_SDK
#   MICROKIT_BOARD
#   MICROKIT_CONFIG
#   CFLAGS_ARCH
#   USE_CC
#   USE_LD
#   USE_SIZE
#   MICROPY_MPYCROSS
#   MICROPY_MPYCROSS_DEPENDENCY
#   BUILD
#   LIBMATH
#   MICROPYTHON_LIBC
#
# Optional variables:
#   FROZEN_MANIFEST
#   EXEC_MODULE
#   ENABLE_FRAMEBUFFER
#   ENABLE_VFS_STDIO
#   ENABLE_SERIAL_STDIO
#   MICROPYTHON_USER_C_MODULES

# Path to micropython source code
MICROPYTHON_SRC := $(LIONSOS)/dep/micropython
FROZEN_MANIFEST ?= $(MICROPYTHON_SRC)/extmod/asyncio/manifest.py

# Include the core environment definitions; this will set $(TOP).
include $(MICROPYTHON_SRC)/py/mkenv.mk

# Override mkenv.mk settings.
CC := $(USE_CC)
LD := $(USE_LD)
SIZE := $(USE_SIZE)

# Include py core make definitions.
include $(TOP)/py/py.mk
include $(TOP)/extmod/extmod.mk

BOARD_DIR := $(MICROKIT_SDK)/board/$(MICROKIT_BOARD)/$(MICROKIT_CONFIG)

# Set CFLAGS and libraries.
CFLAGS := \
	-O2 \
	-I. \
	-Ilwip_include \
	-I$(BUILD) \
	-I$(TOP) \
	-I$(SDDF)/include \
	-I$(SDDF)/include/microkit \
	-I$(BOARD_DIR)/include \
	-I$(LIBMICROKITCO_PATH) \
	-I$(LIONSOS)/include \
	-I$(LWIP)/include \
	-I$(LWIP)/include/ipv4 \
	-I$(MICROPYTHON_LIBC)/include \
	-Wno-shift-op-parentheses \
	-DLWIP_TCP_KEEPALIVE=1 \
	-ffreestanding \
	$(CFLAGS_ARCH)

LDFLAGS := -L$(BOARD_DIR)/lib -L$(MICROPYTHON_LIBC)/lib
LIBS := -lmicrokit -Tmicrokit.ld -lc $(BUILD)/libsddf_util_debug.a $(BUILD)/lib_sddf_lwip_mp.a $(BUILD)/libmicrokitco_mp.a

# Define the required source files.
SRC_C = \
	micropython.c \
	mphalport.c \
	modtime.c \
	modinterrupt.c \
	mpfirewallport.c \
	modfs_raw.c \
	vfs_fs_file.c \
	vfs_fs.c \
	fs/helpers.c \
	frozen_content.c \
	extmod/modtime.c \
	extmod/vfs.c \
	extmod/modos.c \
	extmod/vfs_reader.c \
	extmod/modasyncio.c \
	extmod/modselect.c \
	extmod/modlwip.c \
	extmod/modre.c \
	extmod/moddeflate.c \
	extmod/moductypes.c \
	extmod/modjson.c \
	shared/readline/readline.c \
	shared/runtime/gchelper_generic.c \
	shared/runtime/pyexec.c \
	shared/runtime/stdout_helpers.c \
	shared/runtime/interrupt_char.c \
	shared/runtime/sys_stdio_mphal.c \
	shared/timeutils/timeutils.c \
	shared/netutils/netutils.c \
	$(MICROPYTHON_USER_C_MODULES)

# Define source files containung qstrs.
SRC_QSTR += shared/readline/readline.c shared/runtime/pyexec.c vfs_fs_file.c vfs_fs.c modfs_raw.c $(MICROPYTHON_USER_C_MODULES)

# Frozen module to execute; otherwise run REPL
ifdef EXEC_MODULE
CFLAGS += -DEXEC_MODULE=\"$(EXEC_MODULE)\"
endif

# I2C setup
SRC_C += modmachine.c machine_i2c.c extmod/machine_i2c.c
SRC_QSTR += modmachine.c machine_i2c.c

ifdef ENABLE_FRAMEBUFFER
SRC_C += modfb.c extmod/modframebuf.c
SRC_QSTR += modfb.c
CFLAGS += -DENABLE_FRAMEBUFFER
endif

ifdef ENABLE_VFS_STDIO
CFLAGS += -DENABLE_VFS_STDIO
endif

ifdef ENABLE_SERIAL_STDIO
SRC_C += shared/runtime/sys_stdio_mphal.c
CFLAGS += -DENABLE_SERIAL_STDIO
endif

# Define the required object files.
OBJ = $(PY_CORE_O) $(addprefix $(BUILD)/, $(SRC_C:.c=.o))

FS_HELPERS_LIBC := $(MICROPYTHON_LIBC)
include $(LIONSOS)/lib/fs/helpers/fs_helpers.mk

$(BUILD)/libi2c.o: $(SDDF)/i2c/libi2c.c
	${CC} ${CFLAGS} -c -o $@ $<

all: $(BUILD)/micropython.elf

$(BUILD)/micropython.elf: $(OBJ) $(BUILD)/libi2c.o $(BUILD)/tcp_mp.o $(MICROPYTHON_LIBC)/lib/libc.a
	$(ECHO) "LINK $@"
	$(LD) $(LDFLAGS) $^ $(LIBS) -o $@
	$(Q)$(SIZE) $@

# Include remaining core make rules.
include $(TOP)/py/mkrules.mk
