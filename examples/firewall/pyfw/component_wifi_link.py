# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from pathlib import Path

from config_structs import (
    FwWifiLinkConfig,
    FwWifiPool,
    MacAddr,
    NetClientConfig,
    RegionResource,
)
from sdfgen import SystemDescription
from sdfgen_helper import update_elf_section

from pyfw.component_base import Component
from pyfw.component_bridge import connect_queues
from pyfw.constants import BuildConstants, wifi_vm_mac
from pyfw.specs import FirewallMemoryRegion, map_region


class WifiLink(Component, FwWifiLinkConfig):
    def __init__(self, priority: int) -> None:
        super().__init__("wifi_link", "wifi_link.elf", priority, budget=100, period=400)
        self.stats_region = FirewallMemoryRegion("wifi_link_stats", 0x1000)
        FwWifiLinkConfig.__init__(self, stats=self.stats_region.map(self.pd))

    def connect_vmm(
        self,
        vmm: SystemDescription.ProtectionDomain,
        source_pools: list[SystemDescription.MemoryRegion],
        objcopy: str,
    ) -> None:
        self.vmm_rx, client_rx = connect_queues("wifi_vm_net_rx", self.pd, vmm)
        self.vmm_tx, client_tx = connect_queues("wifi_vm_net_tx", self.pd, vmm)
        # Incoming frames go into the LAN Rx pool. Outgoing frames can come
        # from any pool, so the VMM only needs write access to the first one.
        mappings = [
            map_region(mr, vmm, "rw" if i == 0 else "r")
            for i, mr in enumerate(source_pools)
        ]
        base = min(mapping.vaddr for mapping in mappings)
        end = max(mapping.vaddr + mapping.size for mapping in mappings)
        for mr, mapping in zip(source_pools, mappings):
            self.pools.append(
                FwWifiPool(
                    io_addr=mr.paddr.value, vmm_offset=mapping.vaddr - base, size=mapping.size
                )
            )

        client = NetClientConfig(
            magic="sDDF\x05",
            rx=client_rx,
            rx_data=RegionResource(vaddr=base, size=end - base),
            tx=client_tx,
            tx_data=mappings[0],
            mac_addr=MacAddr(addr=list(wifi_vm_mac)),
        )
        output = Path(BuildConstants.output_dir())
        for pd, config, filename in (
            (vmm, client, "wifi_vm_net_client.data"),
            (self.pd, self, "wifi_link.data"),
        ):
            data_path = output / filename
            data_path.write_bytes(config.serialise())
            update_elf_section(
                objcopy, pd.program_image, config.section_name, str(data_path)
            )

    def finalise_config(self) -> None:
        pass
