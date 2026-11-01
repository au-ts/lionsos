# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from config_structs import (
    FwDhcpClientConfig,
    FwDhcpServerConfig,
    FwInterfaceUpdate,
    Mac802Bytes,
    RegionResource,
)
from sdfgen import SystemDescription

from pyfw.component_base import Component
from pyfw.component_net_interface import NetworkInterface
from pyfw.constants import (
    BuildConstants,
    dhcp_lease_buffer,
    dhcp_lease_region,
)
from pyfw.specs import FirewallMemoryRegion


class DhcpClient(Component, FwDhcpClientConfig):
    def __init__(
        self, net_interface: NetworkInterface, priority: int, budget: int = 20000
    ) -> None:
        super().__init__(
            f"dhcp_client{net_interface.index}",
            f"dhcp_client{net_interface.index}.elf",
            priority,
            budget,
        )
        FwDhcpClientConfig.__init__(
            self,
            interface=net_interface.index,
            mac_addr=net_interface.mac_list,
            arp_queue=None,
            rx_ch=None,
            router_ch=None,
            arp_requester_ch=None,
            arp_responder_ch=None,
            icmp_ch=None,
            filter_chs=[],
        )

    def connect_update(self, recipient: Component, update: FwInterfaceUpdate) -> int:
        """Give the DHCP client PPC access to antother PD"""
        assert (
            self.priority < recipient.priority
        ), f"{self.name} must have lower priority than {recipient.name}"
        ch = SystemDescription.Channel(
            self.pd,
            recipient.pd,
            pp_a=True,
            notify_a=False,
            notify_b=False,
        )
        BuildConstants.sdf().add_channel(ch)
        update.enabled = True
        update.ch = ch.pd_b_id
        return ch.pd_a_id

    def finalise_config(self) -> None:
        assert self.mac_addr is not None and len(self.mac_addr) == Mac802Bytes
        assert self.arp_queue is not None
        assert all(
            ch is not None
            for ch in (
                self.rx_ch,
                self.router_ch,
                self.arp_requester_ch,
                self.arp_responder_ch,
                self.icmp_ch,
            )
        )
        assert (
            self.filter_chs is not None and len(self.filter_chs) == 3
        )  # TCP, UDP, ICMP


class DhcpServer(Component, FwDhcpServerConfig):
    def __init__(
        self,
        net_interface: NetworkInterface,
        priority: int,
        budget: int = 20000,
    ) -> None:
        assert net_interface.include_dhcp_server
        assert net_interface.dhcp_pool_start is not None
        assert 0 <= net_interface.dhcp_pool_size <= dhcp_lease_buffer.capacity

        super().__init__(
            f"dhcp_server{net_interface.index}",
            f"dhcp_server{net_interface.index}.elf",
            priority,
            budget,
        )

        self._dhcp_lease_mr: FirewallMemoryRegion = FirewallMemoryRegion(
            "dhcp_lease_" + self.name,
            dhcp_lease_region.region_size,
        )

        FwDhcpServerConfig.__init__(
            self,
            interface=net_interface.index,
            mac_addr=net_interface.mac_list,
            ip=net_interface.ip_int,
            pool_start=NetworkInterface.ip_to_int(net_interface.dhcp_pool_start),
            pool_size=net_interface.dhcp_pool_size,
            netmask=net_interface.netmask_int,
            router=net_interface.ip_int,
            dns=net_interface.dhcp_dns_int,
            lease_time=net_interface.dhcp_lease_time,
            domain=net_interface.dhcp_domain,
            authoritative=net_interface.dhcp_authoritative,
            dns_enabled=net_interface.include_dns_server,
            dns_ch=None if net_interface.include_dns_server else 0,
            dns_update=(
                None
                if net_interface.include_dns_server
                else RegionResource(vaddr=0, size=0)
            ),
            arp_queue=None,
            lease_table=self._dhcp_lease_mr.map(self.pd, "rw"),
            lease_table_capacity=dhcp_lease_buffer.capacity,
        )

    def share_lease_table(self, client: Component) -> RegionResource:
        return self._dhcp_lease_mr.map(client.pd, "r")

    def finalise_config(self) -> None:
        assert self.mac_addr is not None and len(self.mac_addr) == Mac802Bytes
        assert self.ip is not None and self.ip != 0
        assert self.arp_queue is not None
        assert self.dns_ch is not None
        assert self.dns_update is not None
        if self.dns_enabled:
            assert self.dns_update.vaddr != 0
