# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause
from dataclasses import fields

from os import path
import subprocess

from typing import Optional

from acacia import (
    MemoryRegion,
    System,
)

from dep.sddf.acacia_sddf import sDDFEthernet

from pyfw.component_arp import ArpRequester, ArpResponder
from pyfw.component_filter import Filter

from examples.firewall.pyfw.interface_config import FwInterfaceConfig
from pyfw.constants import (
    SysConfig,
    supported_protocols,
    max_priority_interface_pd,
    dma_buffer_region,
    dma_buffer_queue,
)

# Number of PDs associated with an interface, excluding filters:
# ethernet driver + tx virtualiser + rx virtualiser + arp requester + arp responder
NUM_FIXED_INTERFACE_PDS = 5


class FwInterface(FwInterfaceConfig):

    # TODO: Maybe better way to access this than directly
    _fw_interfaces: dict[int, FwInterface] = {}

    def fw_interfaces_initialised() -> bool:
        return len(FwInterface._fw_interfaces) == SysConfig.num_interfaces()

    def __init__(
        self,
        sdf: System,
        iface_config: FwInterfaceConfig,
        iface_idx: int,
    ) -> None:

        super().__init__(
            **{f.name: getattr(iface_config, f.name) for f in fields(iface_config)}
        )

        self.sdf = sdf
        self.iface_idx = iface_idx
        self._sddf_net: Optional[sDDFEthernet] = None
        self._arp_requester: Optional[ArpRequester] = None
        self._arp_responder: Optional[ArpResponder] = None
        # TODO: Should have a way of selecting which filter for which interface
        self._filters: dict[str, Optional[Filter]] = {
            protocol: None for protocol in supported_protocols
        }
        self._max_priority: Optional[int] = None
        self.num_interface_pds = NUM_FIXED_INTERFACE_PDS + len(self._filters)

        FwInterface._fw_interfaces[self.iface_idx] = self

    @property
    def max_priority(self):
        assert self.fw_interfaces_initialised()

        if self._max_priority is not None:
            return self._max_priority

        interfaces = sorted(
            [FwInterface._fw_interfaces.values],
            key=lambda i: (i.iface_priority, i.ip),
            reverse=True,
        )

        # Count the number of PDs with higher priority than this interface
        higher_priority_pds = 0
        for iface in interfaces:
            if iface == self:
                break
            higher_priority_pds += iface.num_interface_pds

        # TODO: We currently assume each component can have a unique priority.
        # Re-visit this assumption in the future. Also re-visit when we have
        # multicore support
        assert (
            higher_priority_pds + self.num_interface_pds < max_priority_interface_pd + 1
        )

        self._max_priority = max_priority_interface_pd - higher_priority_pds
        return self._max_priority

    @property
    def ethernet_driver_priority(self) -> int:
        return self._max_priority

    @property
    def tx_virtualiser_priority(self) -> int:
        return self.ethernet_driver_priority - 1

    @property
    def rx_virtualiser_priority(self) -> int:
        return self.tx_virtualiser_priority - 1

    @property
    def arp_requester_priority(self) -> int:
        return self.rx_virtualiser_priority - 1

    @property
    def arp_responder_priority(self) -> int:
        return min(self.filter_priority(protocol) for protocol in self._filters) - 1

    @property
    def filter_priority(self, protocol: int) -> int:
        match protocol:
            case 0x01:
                # ICMP
                priority_offset = 2
            case 0x06:
                # TCP
                priority_offset = 0
            case 0x11:
                # UDP
                priority_offset = 1
            case _:
                priority_offset = 4
        return self.arp_requester_priority - 1 - priority_offset

    def fw_interface_constructed(self) -> bool:
        return self._sddf_net is not None

    def construct_interface(self):
        assert (
            not self.fw_interface_constructed()
        ), "Firewall interfaces must only be constructed once"

        # Create a memory region for the network interface to receive packets in
        rx_dma_mr = MemoryRegion(
            self.sdf,
            f"rx_dma_region{self.iface_idx}",
            dma_buffer_region.region_size,
            physical=True,
        )

        # TODO: fix Xs
        # ethernet_node_path = board.ethernet_node_path(iface.board_ethernet_idx)
        # ethernet_node = dtb.node(ethernet_node_path)
        # assert ethernet_node is not None, (
        #     f"Could not find device tree node: {ethernet_node_path}"
        # )
        X = None
        self._sddf_net = sDDFEthernet(
            self.sdf,
            X,
            X,
            driver_prio=self.ethernet_driver_priority,
            virt_tx_prio=self.tx_virtualiser_priority,
            virt_rx_prio=self.rx_virtualiser_priority,
            rx_buffers=dma_buffer_queue.capacity,
            rx_dma_mr=rx_dma_mr,
            virt_tx_elf=f"firewall_network_virt_tx{self.iface_idx}.elf",
            virt_rx_elf=f"firewall_network_virt_rx{self.iface_idx}.elf",
            driver_elf=f"eth_driver{self.iface_idx}.elf",
        )

        self._arp_requester = ArpRequester(self.sdf, self, self.arp_requester_priority)
        self._arp_responder = ArpResponder(self.sdf, self, self.arp_responder_priority)

        for protocol in self._filters:
            self._filters[protocol] = Filter(
                self.sdf, self.iface_idx, protocol, self.filter_priority(protocol)
            )

    @property
    def out_dir(self) -> str:
        out_path = f"{SysConfig.output_dir()}/net_data{self.iface_idx}"

        if not path.isdir(out_path):
            assert subprocess.run(["mkdir", out_path]).returncode == 0

        return out_path
