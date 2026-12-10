# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    ConfigStruct,
    Map,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

from dep.sddf import RegionResourceFactory

from pyfw.interface_config import FwInterfaceConfig

from pyfw.component_interface import FirewallInterface

from pyfw.constants import WEBSERVER_TX_IFACE_IDX

from typing import Optional


class Webserver:
    """Micropython webserver for configuring firewall rules and routes."""

    def __init__(
        self,
        sdf: System,
        interfaces: list[FwInterfaceConfig],
        priority: int = 1,
        budget: int = 20000,
        stack_size: int = 0x10000,
    ) -> None:
        self._interfaces = interfaces
        self._iface_filters: list[list[Optional[ConfigStruct]]] = [
            [] * len(self._interfaces)
        ]
        self._iface_data: list[Optional[ConfigStruct]] = [None] * len(self._interfaces)
        self._iface_rx_free: list[Optional[ConfigStruct]] = [None] * len(
            self._interfaces
        )
        self._router_config: Optional[ConfigStruct] = None
        self._arp_conn: Optional[ConfigStruct] = None

        self.webserver = ProtectionDomain(
            sdf,
            "micropython",
            "micropython.elf",
            stack_size=stack_size,
            scheduling=SchedulingProperties(priority, budget),
        )

    def connect_interface(self, iface: FirewallInterface) -> None:
        """
        Connect the webserver to the components of a firewall interface. The
        webserver manages the rules of the interface's filters and returns
        buffers to its Rx virtualiser. If this is the webserver's transmit
        interface, the webserver also becomes a client of its ARP requester.
        """
        # Each interface should only be connected once
        assert iface.index not in self._interface_configs

        if iface.index == WEBSERVER_TX_IFACE_IDX:
            assert self._arp_queue_config is None
            self._arp_queue_config = iface.arp.add_client(self.webserver)

        # Webserver needs access to the Rx DMA region
        data_map = self.webserver.create_automap(
            iface.rx_dma_region, Map.Permissions(r=True, w=True)
        )

        filters = [f.connect_webserver(self.webserver) for f in iface.filters.values()]

        self._interface_configs[iface.index] = ConfigStruct(
            {
                "mac_addr": iface.mac_list,
                "ip": iface.ip_int,
                "name": iface.name,
                "filters": filters,
                "num_filters": len(filters),
                "data": RegionResourceFactory(data_map),
                "rx_free": iface.rx_virtualiser.add_free_fw_client(self.webserver),
            },
            "fw_webserver_interface_config_t",
        )

    def add_filter_config(self, idx: int, filter_config: ConfigStruct):
        assert idx < len(self._interfaces)
        assert filter_config.type_name == "fw_webserver_filter_config_t"
        assert filter_config not in self._iface_filters[idx]
        self._iface_filters[idx].append(filter_config)

    def set_data(self, idx: int, data: ConfigStruct):
        assert idx < len(self._interfaces) and self._iface_data[idx] == None
        assert data.type_name == "region_resource_t"
        self._iface_data[idx] = data

    def set_rx_free(self, idx: int, rx_free: ConfigStruct):
        assert idx < len(self._interfaces) and self._iface_rx_free[idx] == None
        assert rx_free.type_name == "fw_connection_resource_t"
        self._iface_rx_free[idx] = rx_free

    def set_router_config(self, router: ConfigStruct) -> None:
        assert self._router_config is None
        assert router.type_name == "fw_webserver_router_config_t"
        self._router_config = router

    def set_arp_conn(self, arp_conn: ConfigStruct):
        assert self._arp_conn == None
        assert arp_conn.type_name == "fw_arp_connection_t"
        self._arp_conn = arp_conn

    def generate_config_structs(self):
        interface_configs = [
            ConfigStruct(
                {
                    "mac_addr": iface.mac_list,
                    "ip": iface.ip_int,
                    "subnet": iface.subnet_bits,
                    "filters": self._iface_filters[idx],
                    "num_filters": len(self._iface_filters[idx]),
                    "data": self._iface_rx_free[idx],
                    "rx_free": self._iface_rx_free[idx],
                },
                type_name="fw_webserver_interface_config_t",
            )
            for idx, iface in enumerate(self._interfaces)
        ]

        webserver_config_fields = {
            "interfaces": interface_configs,
            "num_interfaces": len(interface_configs),
            "router": self._router_config,
            "arp_queue": self._arp_conn,
            "tx_interface": WEBSERVER_TX_IFACE_IDX,
        }

        return [
            ConfigStruct(
                webserver_config_fields,
                "fw_webserver_config_t",
                target_file=self.webserver.prog_image,
                section_name="fw_webserver_config",
            )
        ]
