#
# Copyright 2026, UNSW
#
# SPDX-License-Identifier: BSD-2-Clause
#

BUILD_DIR ?= $(abspath build)
BUILDER_IMAGE ?= lionsos-wifi-vm-linux:buildroot-2025.02.16
DOCKER ?= docker
JOBS ?=
LIONSOS_SOURCE := $(abspath ../../../..)
# Keep compiled files on Docker's Linux filesystem, with one cache per output directory.
BUILD_CACHE ?= lionsos-wifi-vm-$(shell printf '%s' "$(abspath $(BUILD_DIR))" | shasum | cut -c1-16)
REBUILD ?= 0

BUILD_IMAGE = $(DOCKER) build --build-context lionsos="$(LIONSOS_SOURCE)" --tag "$(BUILDER_IMAGE)"

all: linux

builder:
	$(BUILD_IMAGE) .

linux:
	mkdir -p "$(BUILD_DIR)"
	$(DOCKER) run --rm \
		--env "JOBS=$(JOBS)" \
		--env "REBUILD=$(REBUILD)" \
		--volume "$(BUILD_CACHE):/work" \
		--volume "$(abspath $(BUILD_DIR)):/output" \
		"$$($(BUILD_IMAGE) --quiet .)"

.PHONY: all builder linux
