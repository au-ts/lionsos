# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from config_structs import (
    FwConnectionResource,
    FwDnsMaxRecords,
    FwDnsServerConfig,
    Mac802Bytes,
)
from sdfgen import SystemDescription

from pyfw.component_base import Component
from pyfw.component_dhcp import DhcpServer
from pyfw.component_net_interface import NetworkInterface
from pyfw.constants import (
    BuildConstants,
    dhcp_lease_buffer,
    dma_buffer_queue,
    dma_buffer_queue_region,
    dns_forward_port_base,
    dns_update_region,
)
from pyfw.specs import FirewallMemoryRegion

SDF_Channel = SystemDescription.Channel


class DnsServer(Component, FwDnsServerConfig):
    def __init__(
        self, net_interface: NetworkInterface, priority: int, budget: int = 20000
    ) -> None:
        assert net_interface.include_dns_server and net_interface.include_dhcp_server
        assert net_interface.dns_upstream is not None
        assert net_interface.dhcp_pool_start is not None
        assert priority > net_interface.priorities.dhcp_server
        assert (
            0
            < net_interface.dhcp_pool_size
            <= min(dhcp_lease_buffer.capacity, FwDnsMaxRecords)
        )

        super().__init__(
            f"dns_server{net_interface.index}",
            f"dns_server{net_interface.index}.elf",
            priority,
            budget,
        )

        upstream = NetworkInterface.ip_to_int(net_interface.dns_upstream)
        assert upstream not in (
            iface.ip_int for iface in BuildConstants.interfaces()
        ), "The upstream resolver must not be a local interface address"
        forward_port = dns_forward_port_base + net_interface.index
        assert 0 < forward_port <= 0xFFFF

        FwDnsServerConfig.__init__(
            self,
            interface=net_interface.index,
            num_interfaces=len(BuildConstants.interfaces()),
            mac_addr=net_interface.mac_list,
            ip=net_interface.ip_int,
            upstream=upstream,
            forward_port=forward_port,
            domain=net_interface.dhcp_domain,
            lease_pool_start=NetworkInterface.ip_to_int(net_interface.dhcp_pool_start),
            lease_pool_size=net_interface.dhcp_pool_size,
            dhcp_ch=None,
            dhcp_update=None,
            router=None,
        )

    def connect_dhcp_server(self, dhcp_server: DhcpServer) -> None:
        assert self.dhcp_ch is None and dhcp_server.dns_ch is None
        assert self.dhcp_update is None and dhcp_server.dns_update is None
        assert dhcp_server.dns_enabled and dhcp_server.interface == self.interface
        assert dhcp_server.pool_start == self.lease_pool_start
        assert dhcp_server.pool_size == self.lease_pool_size
        assert dhcp_server.domain == self.domain
        update = FirewallMemoryRegion(
            f"fw_dns_update_{dhcp_server.name}_{self.name}",
            dns_update_region.region_size,
        )
        dhcp_server.dns_update = update.map(dhcp_server.pd, "rw")
        self.dhcp_update = update.map(self.pd, "r")
        ch = SDF_Channel(self.pd, dhcp_server.pd, pp_b=True)
        BuildConstants.sdf().add_channel(ch)
        self.dhcp_ch = ch.pd_a_id
        dhcp_server.dns_ch = ch.pd_b_id

    def connect_router(self, router: Component) -> FwConnectionResource:
        assert self.router is None
        queue = FirewallMemoryRegion(
            f"fw_queue_{self.name}_{router.name}",
            dma_buffer_queue_region.region_size,
        )
        ch = SDF_Channel(self.pd, router.pd)
        BuildConstants.sdf().add_channel(ch)
        self.router = FwConnectionResource(
            queue=queue.map(self.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_a_id,
        )
        return FwConnectionResource(
            queue=queue.map(router.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_b_id,
        )

    def finalise_config(self) -> None:
        assert self.mac_addr is not None and len(self.mac_addr) == Mac802Bytes
        assert self.ip is not None and self.ip != 0
        assert self.upstream is not None and self.upstream != 0
        assert self.dhcp_ch is not None and self.router is not None
        assert self.dhcp_update is not None
        assert self.dhcp_update.vaddr != 0
