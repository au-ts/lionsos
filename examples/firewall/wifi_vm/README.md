<!-- Copyright 2026, UNSW -->
<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->

# WiFi Router Setup

Requires building for a ROCK 3B board with a MT7921 radio.
From `examples/firewall`, build the Linux image with Docker, then build the firewall.

```sh
make wifi-vm-linux
make MICROKIT_SDK=/path/to/microkit-sdk-2.3.1 MICROKIT_BOARD=rock3b WIFI_VM=1
```

Set the SSID and passphrase in `wifi_vm/linux/rootfs-overlay/etc/hostapd.conf` before the Linux build.

Note: Image can be customised by setting `WIFI_VM_IMAGES_DIR` to a directory containing `Image` and `rootfs.cpio`.
