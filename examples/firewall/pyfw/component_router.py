# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    Channel,
    ConfigStruct,
    Map,
    MemoryRegion,
    ProtectionDomain,
    SchedulingProperties,
    System,
    Subsystem,
)

from .sddf import RegionResourceFactory

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
)

from pyfw.constants import (
    SysConfig,
    initial_routes,
    arp_packet_queue_buffer,
    arp_packet_queue_region,
    arp_cache_buffer,
    routing_table_buffer,
    routing_table_region,
    dma_buffer_queue,
    dma_buffer_queue_region,
    FwRoutingEntryFactory,
)

from pyfw.component_fw_interface import FirewallInterface

from typing import Optional


def WebserverRouterConfigFactory(
    ch: Channel, pd: ProtectionDomain, routing_table: Map, conn: ConfigStruct
):
    fields = {
        "routing_ch": ch.id_for_pd(pd),
        "routing_table": RegionResourceFactory(routing_table),
        "routing_table_capacity": routing_table_buffer.capacity,
        "rx_active": conn,
    }
    return ConfigStruct(fields, type_name="fw_webserver_router_config_t")


class Router:
    """Routes packets between interfaces."""

    def __init__(
        self,
        sdf: System,
        priority: int = 97,
        budget: int = 20000,
    ) -> None:
        super().__init__(sdf, "routing", clients_allowed=False)

        self._iface_rx_free: list[Optional[ConfigStruct]] = [
            None
        ] * SysConfig.num_interfaces()
        self._iface_tx_active: list[Optional[ConfigStruct]] = [
            None
        ] * SysConfig.num_interfaces()
        self._iface_data: list[Optional[ConfigStruct]] = [
            None
        ] * SysConfig.num_interfaces()
        self._iface_arp_conn: list[Optional[ConfigStruct]] = [
            None
        ] * SysConfig.num_interfaces()
        self._iface_arp_cache: list[Optional[ConfigStruct]] = [
            None
        ] * SysConfig.num_interfaces()
        self._iface_filters: list[list[Optional[ConfigStruct]]] = [
            [] * SysConfig.num_interfaces()
        ]
        self._webserver_config: Optional[Optional[ConfigStruct]] = None
        self._icmp_config: Optional[Optional[ConfigStruct]] = None

        self.router = ProtectionDomain(
            self.sdf,
            "routing",
            "routing.elf",
            scheduling=SchedulingProperties(priority, budget),
        )

        # Create the routing table
        self._routing_table_mr = MemoryRegion(
            self.sdf,
            "routing_table_" + self.router.name,
            routing_table_region.region_size,
        )

        self._routing_table_map = self.router.create_automap(
            self._routing_table_mr, Map.Permissions(r=True, w=True)
        )

        # Initial routes must contain default route
        self._initial_routes = [
            FwRoutingEntryFactory(iface.ip_int, iface.subnet_bits, iface.index, 0)
            for idx, iface in enumerate(SysConfig.interfaces())
        ] + initial_routes

        # Create packet waiting memory pools
        self._iface_pkt_waiting = []
        for idx in range(SysConfig.num_interfaces()):
            packet_waiting_mr = MemoryRegion(
                self.sdf,
                f"arp_packet_queue_{self.router.name}{idx}",
                arp_packet_queue_region.region_size,
            )

            self._iface_pkt_waiting.append(
                RegionResourceFactory(
                    self.router.create_automap(
                        packet_waiting_mr, Map.Permissions(r=True, w=True)
                    )
                )
            )

    def connect_webserver(self, webserver: ProtectionDomain) -> ConfigStruct:
        """
        Connect the webserver to the router. The webserver receives packets
        from the router and is granted read-only access to the routing table.
        Returns the webserver's side of the connection.
        """
        # Webserver should only be connected once
        assert self._webserver_config is None

        # Webserver needs read-only access to routing table
        web_routing_table_map = webserver.create_automap(
            self._routing_table_mr, Map.Permissions(r=True, w=False)
        )

        # Router transmits to the webserver
        router_queue_map, web_queue_map, rx_ch = firewall_queue(
            self.router,
            webserver,
            "fw_queue_",
            dma_buffer_queue_region.region_size,
        )

        # Router needs channel to webserver for routing table updates
        update_ch = Channel(
            self.sdf,
            Channel.End(self.router, can_notify=True, can_pp=False),
            Channel.End(webserver, can_notify=True, can_pp=True),
        )

        self._webserver_config = WebserverRouterConfigFactory(
            update_ch,
            self.router,
            self._routing_table_map,
            FwConnectionResourceFactory(
                router_queue_map,
                dma_buffer_queue.capacity,
                rx_ch.id_for_pd(self.router),
            ),
        )

        return WebserverRouterConfigFactory(
            update_ch,
            webserver,
            web_routing_table_map,
            FwConnectionResourceFactory(
                web_queue_map,
                dma_buffer_queue.capacity,
                rx_ch.id_for_pd(webserver),
            ),
        )

    def set_rx_free(self, idx: int, rx_free: ConfigStruct):
        assert idx < SysConfig.num_interfaces() and self._iface_rx_free[idx] == None
        assert rx_free.type_name == "fw_connection_resource_t"
        self._iface_rx_free[idx] = rx_free

    def set_tx_active(self, idx: int, tx_active: ConfigStruct):
        assert idx < SysConfig.num_interfaces() and self._iface_tx_active[idx] == None
        assert tx_active.type_name == "fw_connection_resource_t"
        self._iface_tx_active[idx] = tx_active

    def set_data(self, idx: int, data: ConfigStruct):
        assert idx < SysConfig.num_interfaces() and self._iface_data[idx] == None
        assert data.type_name == "region_resource_t"
        self._iface_data[idx] = data

    def set_arp_conn(self, idx: int, arp_conn: ConfigStruct):
        assert idx < SysConfig.num_interfaces() and self._iface_arp_conn[idx] == None
        assert arp_conn.type_name == "fw_arp_connection_t"
        self._iface_arp_conn[idx] = arp_conn

    def set_arp_cache(self, idx: int, arp_cache: ConfigStruct):
        assert idx < SysConfig.num_interfaces() and self._iface_arp_cache[idx] == None
        assert arp_cache.type_name == "region_resource_t"
        self._iface_arp_cache[idx] = arp_cache

    def add_filter_conn(self, idx: int, filter_conn: ConfigStruct):
        assert idx < SysConfig.num_interfaces()
        assert filter_conn.type_name == "fw_connection_resource_t"
        assert filter_conn not in self._iface_filters[idx]
        self._iface_filters[idx].append(filter_conn)

    def set_icmp_module_conn(self, conn: ConfigStruct):
        # ICMP module should only be connected once
        assert self._icmp_config == None
        assert conn.type_name == "fw_connection_resource_t"
        self._icmp_config = conn

    def generate_config_structs(self) -> list[ConfigStruct]:
        interface_configs = [
            ConfigStruct(
                {
                    "mac_addr": iface.mac_list,
                    "ip": iface.ip_int,
                    "subnet": iface.subnet_bits,
                    "rx_free": self._iface_rx_free[idx],
                    "tx_active": self._iface_tx_active[idx],
                    "data": self._iface_data[idx],
                    "arp_queue": self._iface_arp_conn[idx],
                    "arp_cache": self._iface_arp_cache[idx],
                    "arp_cache_capacity": arp_cache_buffer.capacity,
                    "filters": self._iface_filters[idx],
                    "num_filters": len(self._iface_filters[idx]),
                    "packet_queue": self._iface_pkt_waiting[idx],
                    "packet_queue_capacity": arp_packet_queue_buffer.capacity,
                },
                "fw_router_interface_t",
            )
            for idx, iface in enumerate(SysConfig.interfaces())
        ]

        router_config_fields = {
            "interfaces": interface_configs,
            "num_interfaces": len(interface_configs),
            "webserver": self._webserver_config,
            "initial_routes": self._initial_routes,
            "num_initial_routes": len(self._initial_routes),
            "icmp_module": self._icmp_config,
        }

        return [
            ConfigStruct(
                router_config_fields,
                "fw_router_config_t",
                target_file=self.router.prog_image,
                section_name="fw_router_config",
            )
        ]
