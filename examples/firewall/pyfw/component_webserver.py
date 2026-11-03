# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from sdfgen import SystemDescription
from pyfw.component_base import Component
from pyfw.constants import (
    BuildConstants,
    supported_protocols,
)
from config_structs import (
    RegionResource,
    Mac802Bytes,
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
        assert not BuildConstants.interfaces()[
            BuildConstants.webserver_tx_interface_idx()
        ].include_dhcp_client, (
            "The webserver tx interface requires a static address"
        )
        self._interfaces: list[FwWebserverInterfaceConfig] = []
        for iface in BuildConstants.interfaces():
            self._interfaces.append(
                FwWebserverInterfaceConfig(
                    mac_addr=iface.mac_list,
                    ip=iface.ip_int,
                    subnet=iface.subnet_bits or 0,
                    dhcp_client=iface.include_dhcp_client,
                    name=iface.name,
                    filters=[],
                    data=None,
                    rx_free=None,
                    lease_table=RegionResource(vaddr=0, size=0),
                    lease_table_capacity=0,
                    lease_pool_start=0,
                    lease_pool_size=0,
                )
            )

        # Initialise Webserver config class
        FwWebserverConfig.__init__(
            self,
            interfaces=self._interfaces,
            router=None,
            arp_queue=None,
            tx_interface=BuildConstants.webserver_tx_interface_idx(),
            wifi_enabled=False, ap_control_ch=0, wifi_interface=0,
            ap_state=RegionResource(vaddr=0, size=0),
            wifi_link_stats=RegionResource(vaddr=0, size=0),
        )

    def finalise_config(self) -> None:
        assert self.interfaces is not None and len(self.interfaces) == len(BuildConstants.interfaces())
        for iface in self.interfaces:
            assert iface.mac_addr is not None and len(iface.mac_addr) == Mac802Bytes
            assert iface.name is not None and iface.name != ""
            assert iface.filters is not None and len(iface.filters) == len(supported_protocols)
            assert iface.lease_table is not None
            if iface.lease_pool_size:
                assert iface.lease_table.vaddr != 0
                assert 0 < iface.lease_pool_size <= iface.lease_table_capacity
                assert iface.lease_pool_start != 0
            else:
                assert iface.lease_table.vaddr == 0 and iface.lease_table_capacity == 0
