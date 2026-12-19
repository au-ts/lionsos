# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    Channel,
    ConfigStruct,
    Map,
    MemoryRegion,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

from dep.sddf.acacia_sddf import RegionResourceFactory
from pyfw.configuration import initial_routes, interfaces

from pyfw.data_structures import (
    arp_cache_region,
    arp_packet_queue_region,
    routing_table_region,
    dma_buffer_queue_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
    FwRoutingEntryFactory,
)

from typing import Optional


def WebserverRouterConfigFactory(
    ch: Channel, pd: ProtectionDomain, routing_table: Map, conn: ConfigStruct
):
    fields = {
        "routing_ch": ch.id_for_pd(pd),
        "routing_table": RegionResourceFactory(routing_table),
        "routing_table_capacity": routing_table_region.capacity,
        "rx_active": conn,
    }
    return ConfigStruct(fields, type_name="fw_webserver_router_config_t")


class Router(ProtectionDomain):
    """Routes packets between interfaces."""

    def __init__(
        self,
        sdf: System,
        priority: int = 97,
    ) -> None:
        super().__init__(
            sdf,
            name="routing",
            prog_image="routing.elf",
            scheduling=SchedulingProperties(priority),
        )

        # Create the routing table
        self._routing_table_mr = MemoryRegion(
            self.sdf,
            "routing_table_" + self.name,
            routing_table_region.size(self.sdf),
        )

        self._routing_table_map = self.create_automap(
            self._routing_table_mr, Map.Permissions(r=True, w=True)
        )

        # Initial routes must contain default route
        initial_routes_default = [
            FwRoutingEntryFactory(iface.ip_int, iface.subnet_bits, idx, 0)
            for idx, iface in enumerate(interfaces)
        ] + initial_routes

        self.config = {
            "interfaces": [
                {
                    "mac_addr": iface.mac_list,
                    "ip": iface.ip_int,
                    "subnet": iface.subnet_bits,
                    "rx_free": None,
                    "tx_active": None,
                    "data": None,
                    "arp_queue": None,
                    "arp_cache": None,
                    "arp_cache_capacity": arp_cache_region.capacity,
                    "filters": [],
                    "num_filters": 0,
                    "packet_queue": None,
                    "packet_queue_capacity": dma_buffer_queue_region.capacity,
                }
                for iface in interfaces
            ],
            "num_interfaces": len(interfaces),
            "webserver": None,
            "initial_routes": initial_routes_default,
            "num_initial_routes": len(initial_routes_default),
            "icmp_module": None,
        }

        # Create packet waiting memory pools
        for idx in range(len(interfaces)):
            packet_waiting_mr = MemoryRegion(
                self.sdf,
                f"arp_packet_queue_{self.name}{idx}",
                arp_packet_queue_region.size(self.sdf),
            )

            self.config["interfaces"][idx]["packet_queue"] = RegionResourceFactory(
                self.create_automap(packet_waiting_mr, Map.Permissions(r=True, w=True))
            )

    def connect_filter(self, filter: ProtectionDomain, idx: int) -> ConfigStruct:
        """
        Connect a filter to the router. Filters transmit packets to the router
        if they are permitted by the filtering rules.
        """
        # Create tx queue with router
        filter_queue_map, router_queue_map, ch = firewall_queue(
            filter,
            self,
            "fw_queue_",
            dma_buffer_queue_region.size(self.sdf),
        )

        self.config["interfaces"][idx]["filters"].append(
            FwConnectionResourceFactory(
                router_queue_map,
                dma_buffer_queue_region.capacity,
                ch.id_for_pd(self),
            )
        )
        self.config["interfaces"][idx]["num_filters"] += 1

        return FwConnectionResourceFactory(
            filter_queue_map, dma_buffer_queue_region.capacity, ch.id_for_pd(filter)
        )

    def connect_webserver(self, webserver: ProtectionDomain) -> ConfigStruct:
        """
        Connect the webserver to the router. The webserver receives packets
        from the router and is granted read-only access to the routing table.
        Returns the webserver's side of the connection.
        """
        # Webserver should only be connected once
        assert self.config["webserver"] is None

        # Webserver needs read-only access to routing table
        web_routing_table_map = webserver.create_automap(
            self._routing_table_mr, Map.Permissions(r=True, w=False)
        )

        # Router transmits to the webserver
        router_queue_map, web_queue_map, rx_ch = firewall_queue(
            self,
            webserver,
            "fw_queue_",
            dma_buffer_queue_region.size(self.sdf),
        )

        # Router needs channel to webserver for routing table updates
        update_ch = Channel(
            self.sdf,
            Channel.End(self, can_notify=True, can_pp=False),
            Channel.End(webserver, can_notify=True, can_pp=True),
        )

        self.config["webserver"] = WebserverRouterConfigFactory(
            update_ch,
            self,
            self._routing_table_map,
            FwConnectionResourceFactory(
                router_queue_map,
                dma_buffer_queue_region.capacity,
                rx_ch.id_for_pd(self),
            ),
        )

        return WebserverRouterConfigFactory(
            update_ch,
            webserver,
            web_routing_table_map,
            FwConnectionResourceFactory(
                web_queue_map,
                dma_buffer_queue_region.capacity,
                rx_ch.id_for_pd(webserver),
            ),
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        assert (
            self.config["webserver"] is not None
            and self.config["icmp_module"] is not None
        )
        assert any(None not in iface.values() for iface in self.config["interfaces"])

        # Convert interface dictionaries to config structs
        interface_fields = [ConfigStruct(iface) for iface in self.config["interfaces"]]
        self.config["interfaces"] = interface_fields
        return [
            ConfigStruct(
                self.config,
                "fw_router_config_t",
                section_name="fw_router_config",
                pd=self,
            )
        ]
