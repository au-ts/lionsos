# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from typing import Dict, Iterator, Optional

from pyfw.component_arp import ArpRequester, ArpResponder
from pyfw.component_base import Component
from pyfw.component_bridge import Bridge
from pyfw.component_dhcp import DhcpClient, DhcpServer
from pyfw.component_dns import DnsServer
from pyfw.component_filter import Filter
from pyfw.component_net_interface import NetworkInterface
from pyfw.component_net_virt import NetVirtRx, NetVirtTx
from pyfw.component_port import FirewallPort
from pyfw.constants import BuildConstants
from pyfw.specs import FirewallMemoryRegion, TrackedNet


class FirewallInterface(NetworkInterface):
    def __init__(self,
                 network_interface: NetworkInterface,
    ) -> None:
        super().__init__(
            index=network_interface.index,
            name=network_interface.name,
            ports=network_interface.ports,
            mac=network_interface.mac,
            ip=network_interface.ip,
            subnet_bits=network_interface.subnet_bits,
            include_dhcp_server=network_interface.include_dhcp_server,
            include_dhcp_client=network_interface.include_dhcp_client,
            include_wifi=network_interface.include_wifi,
            dhcp_pool_start=network_interface.dhcp_pool_start,
            dhcp_pool_size=network_interface.dhcp_pool_size,
            dhcp_dns=network_interface.dhcp_dns,
            dhcp_lease_time=network_interface.dhcp_lease_time,
            dhcp_domain=network_interface.dhcp_domain,
            dhcp_authoritative=network_interface.dhcp_authoritative,
            include_dns_server=network_interface.include_dns_server,
            dns_upstream=network_interface.dns_upstream,
            priorities=network_interface.priorities,
        )

        self._fw_ports: list[FirewallPort] = []
        self._rx_virtualiser: Optional[NetVirtRx] = None
        self._tx_virtualiser: Optional[NetVirtTx] = None
        self._arp_requester: Optional[ArpRequester] = None
        self._arp_responder: Optional[ArpResponder] = None
        self._bridge: Optional[Bridge] = None
        self._dhcp_server: Optional[DhcpServer] = None
        self._dhcp_client: Optional[DhcpClient] = None
        self._dns_server: Optional[DnsServer] = None
        self._filters: Dict[int, Filter] = dict()
        self._rx_dma_region: Optional[FirewallMemoryRegion] = None
        self._net_system: Optional[TrackedNet] = None

    @property
    def fw_ports(self) -> list[FirewallPort]:
        return self._fw_ports
    @fw_ports.setter
    def fw_ports(self, fw_ports: list[FirewallPort]):
        self._fw_ports = fw_ports

    @property
    def rx_virtualiser(self) -> NetVirtRx:
        assert self._rx_virtualiser is not None
        return self._rx_virtualiser

    @rx_virtualiser.setter
    def rx_virtualiser(self, rx_virtualiser: NetVirtRx):
        assert rx_virtualiser is not None
        self._rx_virtualiser = rx_virtualiser

    @property
    def tx_virtualiser(self) -> NetVirtTx:
        assert self._tx_virtualiser is not None
        return self._tx_virtualiser

    @tx_virtualiser.setter
    def tx_virtualiser(self, tx_virtualiser: NetVirtTx):
        assert tx_virtualiser is not None
        self._tx_virtualiser = tx_virtualiser

    @property
    def filters(self) -> Dict[int, Filter]:
        return self._filters

    @filters.setter
    def filters(self, filters: Dict[int, Filter]):
        self._filters = filters

    @property
    def arp_requester(self) -> ArpRequester:
        assert self._arp_requester is not None
        return self._arp_requester

    @arp_requester.setter
    def arp_requester(self, arp_requester: ArpRequester):
        assert arp_requester is not None
        self._arp_requester = arp_requester

    @property
    def arp_responder(self) -> ArpResponder:
        assert self._arp_responder is not None
        return self._arp_responder

    @arp_responder.setter
    def arp_responder(self, arp_responder: ArpResponder):
        assert arp_responder is not None
        self._arp_responder = arp_responder

    @property
    def bridge(self) -> Bridge:
        assert self._bridge is not None
        return self._bridge

    @bridge.setter
    def bridge(self, bridge: Bridge):
        assert bridge is not None
        self._bridge = bridge

    @property
    def dhcp_server(self) -> DhcpServer:
        assert self._dhcp_server is not None
        return self._dhcp_server

    @dhcp_server.setter
    def dhcp_server(self, dhcp_server: DhcpServer):
        assert self.include_dhcp_server
        assert dhcp_server is not None
        self._dhcp_server = dhcp_server

    @property
    def dhcp_client(self) -> DhcpClient:
        assert self._dhcp_client is not None
        return self._dhcp_client

    @dhcp_client.setter
    def dhcp_client(self, dhcp_client: DhcpClient):
        assert self.include_dhcp_client
        self._dhcp_client = dhcp_client

    @property
    def dns_server(self) -> DnsServer:
        assert self._dns_server is not None
        return self._dns_server

    @dns_server.setter
    def dns_server(self, dns_server: DnsServer):
        assert self.include_dns_server
        assert dns_server is not None
        self._dns_server = dns_server

    @property
    def rx_dma_region(self) -> FirewallMemoryRegion:
        assert self._rx_dma_region is not None
        return self._rx_dma_region

    @rx_dma_region.setter
    def rx_dma_region(self, rx_dma_region: FirewallMemoryRegion):
        assert rx_dma_region is not None
        self._rx_dma_region = rx_dma_region

    @property
    def net_system(self) -> TrackedNet:
        assert self._net_system is not None
        return self._net_system

    @net_system.setter
    def net_system(self, net_system: TrackedNet):
        assert net_system is not None
        self._net_system = net_system

    @property
    def out_dir(self) -> str:
        return f"{BuildConstants.output_dir()}/net_data{self.index}"

    def all_components(self) -> Iterator[Component]:
        yield self.rx_virtualiser
        yield self.tx_virtualiser
        yield self.arp_requester
        yield self.arp_responder
        yield self.bridge
        if self.include_dhcp_server:
            yield self.dhcp_server
        if self.include_dhcp_client:
            yield self.dhcp_client
        if self.include_dns_server:
            yield self.dns_server
        for ip_filter in self.filters.values():
            yield ip_filter
