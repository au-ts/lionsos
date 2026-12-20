# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    ConfigStruct,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

from pyfw.configuration import WEBSERVER_TX_IFACE_IDX, interfaces


class Webserver(ProtectionDomain):
    """Micropython webserver for configuring firewall rules and routes."""

    def __init__(
        self,
        sdf: System,
        priority: int = 1,
        stack_size: int = 0x10000,
    ) -> None:
        super().__init__(
            sdf,
            name="micropython",
            prog_image="micropython.elf",
            stack_size=stack_size,
            scheduling=SchedulingProperties(priority),
        )

        self.config = {
            "interfaces": [
                {
                    "mac_addr": iface.mac_list,
                    "ip": iface.ip_int,
                    "name": iface.name,
                    "filters": [],
                    "num_filters": 0,
                    "data": None,
                    "rx_free": None,
                    "nat_configs": [],
                    "num_nat_configs": 0,
                    "nat_update_ch": None,
                }
                for iface in interfaces
            ],
            "num_interfaces": len(interfaces),
            "router": None,
            "arp_queue": None,
            "tx_interface": WEBSERVER_TX_IFACE_IDX,
        }

    def generate_config_structs(self):
        assert (
            self.config["router"] is not None and self.config["arp_queue"] is not None
        )
        assert any(
            iface["data"] is not None
            and iface["rx_free"] is not None
            and iface["nat_update_ch"]
            for iface in self.config["interfaces"]
        )
        # Update filter counts for each interface
        for iface in self.config["interfaces"]:
            iface["num_filters"] = len(iface["filters"])

        # Convert interface dictionaries to config structs
        interface_fields = [ConfigStruct(iface) for iface in self.config["interfaces"]]
        self.config["interfaces"] = interface_fields
        return [
            ConfigStruct(
                self.config,
                "fw_webserver_config_t",
                section_name="fw_webserver_config",
                pd=self,
            )
        ]
