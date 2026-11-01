# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from dataclasses import dataclass, field
from typing import List, Tuple

from config_structs import FwDnsMaxRecords, FwMaxDomainNameLen


@dataclass
class InterfacePriorities:
    ethernet_driver: int = 101
    bridge: int = 100
    tx_virtualiser: int = 99
    rx_virtualiser: int = 98
    arp_requester: int = 97
    arp_responder: int = 96
    dns_server: int = 95
    dhcp_server: int = 94
    filters: dict[str, int] = field(
        default_factory=lambda: {
            "icmp": 90,
            "udp": 91,
            "tcp": 92,
        }
    )


@dataclass
class NetworkInterface:
    index: int
    name: str
    ports: List[int]
    mac: Tuple[int, ...]
    ip: str
    subnet_bits: int
    include_dhcp_server: bool = False
    dhcp_pool_start: str | None = None
    dhcp_pool_size: int = 0
    dhcp_dns: str | None = None
    dhcp_lease_time: int = 86400
    dhcp_domain: str = "lan"
    dhcp_authoritative: bool = True
    include_dns_server: bool = False
    dns_upstream: str | None = None
    priorities: InterfacePriorities = field(default_factory=InterfacePriorities)

    def __post_init__(self):
        # DNS server requires DHCP server to be present
        assert not self.include_dns_server or self.include_dhcp_server
        if not self.include_dhcp_server:
            return

        from ipaddress import IPv4Address, IPv4Network

        assert self.dhcp_pool_start is not None
        assert 0 < self.dhcp_pool_size <= 0xFFFF

        network = IPv4Network(f"{self.ip}/{self.subnet_bits}", strict=False)
        first = int(IPv4Address(self.dhcp_pool_start))
        last = first + self.dhcp_pool_size - 1
        interface_ip = int(IPv4Address(self.ip))

        assert (
            int(network.network_address)
            < first
            <= last
            < int(network.broadcast_address)
        )
        assert not first <= interface_ip <= last

        if self.include_dns_server:
            assert self.dns_upstream is not None
            upstream = IPv4Address(self.dns_upstream)
            assert not upstream.is_unspecified and not upstream.is_multicast and not upstream.is_loopback
            assert int(upstream) not in (interface_ip, int(network.broadcast_address), 0xFFFFFFFF)
            assert self.dhcp_dns is None or IPv4Address(self.dhcp_dns) == IPv4Address(self.ip)
            assert self.dhcp_pool_size <= FwDnsMaxRecords
            assert self.priorities.dns_server > self.priorities.dhcp_server
        else:
            assert self.dhcp_dns is not None
            IPv4Address(self.dhcp_dns)  # Ensure valid IP

        # Only finite leases are supported, 3 seconds so we can divide it for T1 and T2 timers and still get more than 0
        assert 3 <= self.dhcp_lease_time < 0xFFFFFFFF

        # Validate domain name
        labels = self.dhcp_domain.split(".")
        assert self.dhcp_domain.isascii()
        assert 0 < len(self.dhcp_domain) <= FwMaxDomainNameLen
        assert all(
            label
            and label[0] != "-"
            and label[-1] != "-"
            and all(c.isalnum() or c == "-" for c in label)
            for label in labels
        )

    @staticmethod
    def ip_to_int(ip: str) -> int:
        from ipaddress import IPv4Address

        return int.from_bytes(IPv4Address(ip).packed, "little")

    @property
    def ip_int(self) -> int:
        return self.ip_to_int(self.ip)

    @property
    def netmask_int(self) -> int:
        from ipaddress import IPv4Network

        network = IPv4Network(f"{self.ip}/{self.subnet_bits}", strict=False)
        return self.ip_to_int(str(network.netmask))

    @property
    def mac_list(self) -> List[int]:
        return list(self.mac)

    @property
    def dhcp_dns_int(self) -> int:
        if self.include_dns_server:
            return self.ip_int
        assert self.dhcp_dns is not None
        return self.ip_to_int(self.dhcp_dns)
