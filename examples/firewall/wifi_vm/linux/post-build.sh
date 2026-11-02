#!/bin/sh
# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

set -eu

# Let the WiFi AP service set up networking, remove default network init scripts
rm -f "$1/etc/init.d/S40network" "$1/etc/init.d/S60hostapd"
chmod 600 "$1/etc/hostapd.conf"
