# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import ConfigStruct
from dataclasses import dataclass
from typing import List, Tuple


@dataclass
class FwNatConfig:
    enabled: bool
    protocol_base_port: list[Tuple[int, int]]


@dataclass
class FwInterfaceConfig:
    # Name of the interface
    name: str
    board_ethernet_idx: int
    ip: str
    mac: Tuple[int, ...]
    subnet_bits: int
    iface_priority: int
    filter_config: dict[int, list[ConfigStruct]]
    nat_config: FwNatConfig

    @property
    def ip_int(self) -> int:
        import ipaddress

        ip_split = self.ip.split(".")
        ip_split.reverse()
        reversed_ip = ".".join(ip_split)
        return int(ipaddress.IPv4Address(reversed_ip))

    @property
    def mac_list(self) -> List[int]:
        return list(self.mac)
