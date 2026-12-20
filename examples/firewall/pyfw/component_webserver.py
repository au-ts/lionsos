# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from sdfgen import SystemDescription
from pyfw.component_base import Component
from pyfw.constants import (
    BuildConstants,
    supported_protocols,
)
from pyfw.specs import FirewallMemoryRegion
from config_structs import (
    Mac802Bytes,
    FwNatPortTableConfig,
    FwWebserverConfig,
    FwWebserverInterfaceConfig,
)

SDF_Channel = SystemDescription.Channel

class Webserver(Component, FwWebserverConfig):
    def __init__(
        self,
        priority: int = 1,
        budget: int = 20000,
        stack_size: int = 0x10000,
    ) -> None:
        # Initialise base component class
        super().__init__(
            "micropython",
            "micropython.elf",
            priority,
            budget,
            stack_size=stack_size,
        )

        # Create per-interface resources
        self._interfaces: list[FwWebserverInterfaceConfig] = []
        for iface in BuildConstants.interfaces():
            self._interfaces.append(
                FwWebserverInterfaceConfig(
                    mac_addr=iface.mac_list,
                    ip=iface.ip_int,
                    name=iface.name,
                    filters=[],
                    data=None,
                    rx_free=None,
                    nat_configs=[],
                    nat_ch=0,
                )
            )

        # Initialise Webserver config class
        FwWebserverConfig.__init__(
            self,
            interfaces=self._interfaces,
            router=None,
            arp_queue=None,
            tx_interface=BuildConstants.webserver_tx_interface_idx(),
        )

    # The webserver maps the port tables read only so it can read the NAT state
    def add_nat_config(self, interface_idx: int, protocol: int, base_port: int, capacity: int,
                       enabled: bool, port_table_mr: FirewallMemoryRegion) -> None:
        nat_configs = self.interfaces[interface_idx].nat_configs
        assert nat_configs is not None
        nat_configs.append(
            FwNatPortTableConfig(
                protocol=protocol,
                base_port=base_port,
                ports_capacity=capacity,
                enabled=enabled,
                port_table=port_table_mr.map(self.pd, "r"),
            )
        )

    def finalise_config(self) -> None:
        assert self.interfaces is not None and len(self.interfaces) == len(BuildConstants.interfaces())
        for iface in self.interfaces:
            assert iface.mac_addr is not None and len(iface.mac_addr) == Mac802Bytes
            assert iface.ip is not None and iface.ip != 0
            assert iface.name is not None and iface.name != ""
            assert iface.filters is not None and len(iface.filters) == len(supported_protocols)
