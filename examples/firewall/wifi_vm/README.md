<!-- Copyright 2026, UNSW -->
<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->

# WiFi Router Setup

Requires building for a ROCK 3B board with a MT7921 radio.
From `examples/firewall`, build the Linux image with Docker, then build the firewall.

```sh
make wifi-vm-linux
make MICROKIT_SDK=/path/to/microkit-sdk-2.3.1 MICROKIT_BOARD=rock3b WIFI_VM=1
```

Set the initial SSID and passphrase in `ap_control/ap_control.c` before building.

Note: Image can be customised by setting `WIFI_VM_IMAGES_DIR` to a directory containing `Image` and `rootfs.cpio`.

## ROCK 3B Setup

All testing was done on the ROCK 3B booting `firewall.img` from a micro SD card via U-Boot.
U-Boot helps bring up the ethernet ports.
To bring up both ethernet ports and boot the image, copy `firewall.img` to the moutable partition on the U-Boot SD card, and then run the following commands (interrupt auto-boot).

```sh
setenv ethrotate no # stops `dhcp` from trying multiple ports
setenv autoload no  # stops `dhcp` from automatically downloading a boot image
setenv ethact eth0
dhcp
setenv ethact eth1
dhcp

fatload mmc 1:1 0x30000000 firewall.img
go 0x30000000
```

Note that you may need to press `Ctrl+C` once or twice in the serial console to interrupt the DHCP process (for any port not connected to a DHCP server) before the `go` command.
