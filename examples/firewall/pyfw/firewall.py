# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause
from acacia import (
    ConfigStruct,
    Map,
    Subsystem,
    System,
)

from dep.sddf.acacia_sddf import (
    Board,
    sDDFLWIP,
    sDDFTimer,
    sDDFSerial,
)

from pyfw.component_router import Router
from pyfw.component_webserver import Webserver
from pyfw.component_icmp import IcmpModule
from pyfw.component_interface import FwInterface

from pyfw.configuration import (
    interfaces,
    ETH_TYPE_IP,
    ETH_TYPE_ARP,
    ARP_ETH_OPCODE_REQ,
    ARP_ETH_OPCODE_RES,
    MAX_PRIORITY_FIREWALL_PD,
    FilterActions,
    supported_filter_actions,
    WEBSERVER_TX_IFACE_IDX,
)


class Firewall(Subsystem):
    """
    LionsOS firewall system.
    """

    def __init__(
        self,
        sdf: System,
        board: Board,
        timer: sDDFTimer,
        serial: sDDFSerial,
    ) -> None:
        super().__init__(sdf, "firewall")

        self.router = Router(sdf, self.router_priority)
        self.webserver = Webserver(sdf, self.webserver_priority)
        self.icmp_module = IcmpModule(sdf, self.icmp_module_priority)

        self.fw_interfaces: dict[int, FwInterface] = {}
        for idx, iface_config in enumerate(interfaces):

            # Create firewall interface components for this interface
            iface = FwInterface(sdf, board, iface_config, idx)
            self.fw_interfaces[idx] = iface

            # --------- ARP connections --------- #

            # ARP responder receives external ARP requests and replies
            iface.add_net_client(
                iface.arp_responder,
                eth_type=ETH_TYPE_ARP,
                sub_type=ARP_ETH_OPCODE_REQ,
            )

            # ARP requester sends ARP requests and receives responses
            iface.add_net_client(
                iface.arp_requester,
                eth_type=ETH_TYPE_ARP,
                sub_type=ARP_ETH_OPCODE_RES,
            )

            # Router is a client of the ARP requester
            self.router.config["interfaces"][idx]["arp_queue"] = (
                iface.arp_requester.connect_client(self.router)
            )

            # Router has read access to ARP cache
            self.router.config["interfaces"][idx]["arp_cache"] = (
                iface.arp_requester.map_arp_cache(self.router)
            )

            if idx == WEBSERVER_TX_IFACE_IDX:
                # Webserver is a client of the ARP requester on it's output interface
                self.webserver.config["arp_queue"] = iface.arp_requester.connect_client(
                    self.webserver
                )

            # --------- Filter connections --------- #

            for protocol, ip_filter in iface.filters.items():
                # Filters receive their IP protocol traffic
                iface.add_net_client(
                    ip_filter,
                    eth_type=ETH_TYPE_IP,
                    sub_type=protocol,
                )

                # Filters transmit permitted traffic to the router
                ip_filter.config["router"] = self.router.connect_filter(ip_filter, idx)

                # Filters must be connected to the webserver
                self.webserver.config["interfaces"][idx]["filters"].append(
                    ip_filter.connect_webserver(self.webserver)
                )

                # Filters supporting the ICMP reject action are ICMP clients
                if FilterActions.REJECT in supported_filter_actions[protocol]:
                    ip_filter.config["icmp_module"] = self.icmp_module.connect_client(
                        ip_filter, idx
                    )

            # --------- Router networking connections --------- #

            # Router returns dropped packets
            self.router.config["interfaces"][idx]["rx_free"] = iface.add_rx_free_client(
                self.router
            )

            # Router transmits packets
            self.router.config["interfaces"][idx]["tx_active"] = (
                iface.add_tx_active_client(self.router)
            )

            # Router can read and write to packets on any interface
            self.router.config["interfaces"][idx]["data"] = iface.map_rx_dma(
                self.router, Map.Permissions(r=True, w=True)
            )

            # --------- Webserver networking connections --------- #

            # Webserver can read and modify packets received on any interface
            self.webserver.config["interfaces"][idx]["data"] = iface.map_rx_dma(
                self.webserver, Map.Permissions(r=True, w=True)
            )

            # Webserver returns packets after reading
            self.webserver.config["interfaces"][idx]["rx_free"] = (
                iface.add_rx_free_client(self.webserver)
            )

            # Webserver has access to NAT port mapping tables
            self.webserver.config["interfaces"][idx]["nat_configs"].extend(
                iface.map_nat_port_tables(self.webserver)
            )
            self.webserver.config["interfaces"][idx]["num_nat_configs"] = len(
                self.webserver.config["interfaces"][idx]["nat_configs"]
            )

            # Webserver can PPC to transmit virtualiser to enable/disable NAT
            self.webserver.config["interfaces"][idx]["nat_update_ch"] = (
                iface.connect_webserver(self.webserver)
            )

            if idx == WEBSERVER_TX_IFACE_IDX:
                # Webserver requires LWIP
                sDDFLWIP(iface.sddf_net, self.webserver)

                # Webserver transmits out this interface
                iface.add_net_client(self.webserver, rx=False, tx=True)

            # --------- ICMP module networking connections --------- #
            iface.add_net_client(self.icmp_module, rx=False, tx=True)

            # --------- sDDF interface connections --------- #
            timer.add_client(iface.arp_requester)
            serial.add_client(iface.arp_requester)
            serial.add_client(iface.arp_responder)

        # --------- Webserver, router, ICMP module connections --------- #

        # Webserver receives packets from the router and can update state
        self.webserver.config["router"] = self.router.connect_webserver(self.webserver)

        # Router is an ICMP client
        self.router.config["icmp_module"] = self.icmp_module.connect_client(
            self.router, router=True
        )

        # --------- sDDF connections --------- #
        timer.add_client(self.webserver)
        serial.add_client(self.router)
        serial.add_client(self.webserver)

        # --------- Virtualiser connections --------- #
        # The transmit virtualiser of each interface must share free queues with
        # the receive virtualisers of all interfaces, so transmitted packets can
        # be returned. This can only be done once all interface infrastructure
        # has been created.
        for iface1 in self.fw_interfaces.values():
            for iface2 in self.fw_interfaces.values():
                iface1.add_tx_free_return(iface2)

        # --------- Filter instances connections --------- #
        # Each filter needs access to the instance regions of other filters
        # filtering the same protocol's traffic. This can only be done once all
        # filters have been instantiated.
        for iface in self.fw_interfaces.values():
            for ip_filter in iface.filters.values():
                ip_filter.map_instance_regions()

    def generate_config_structs(self) -> list[ConfigStruct]:
        config_structs = []
        config_structs += self.router.generate_config_structs()
        config_structs += self.webserver.generate_config_structs()
        config_structs += self.icmp_module.generate_config_structs()
        for iface in self.fw_interfaces.values():
            config_structs += iface.generate_config_structs()

        return config_structs

    @property
    def router_priority(self) -> int:
        return MAX_PRIORITY_FIREWALL_PD

    @property
    def webserver_priority(self) -> int:
        return 0

    @property
    def icmp_module_priority(self) -> int:
        return 1
