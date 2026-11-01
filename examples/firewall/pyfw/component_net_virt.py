# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from sdfgen import SystemDescription
from pyfw.component_base import Component
from pyfw.component_net_interface import NetworkInterface
from pyfw.constants import (
    BuildConstants,
    dma_buffer_queue,
    dma_buffer_queue_region,
    eththype_ip,
    ipv4_proto_tcp,
    ipv4_proto_udp,
)
from pyfw.specs import FirewallMemoryRegion, TrackedNet
from config_structs import (
    DeviceRegionResource,
    FwConnectionResource,
    FwDataConnectionResource,
    FwMaxNetMatchRules,
    FwNetMatchRule,
    FwNetVirtRxConfig,
    FwInterfaceUpdate,
    FwNetVirtTxConfig,
    SddfNetMaxClients,
)

SDF_Channel = SystemDescription.Channel

class NetVirtRx(Component, FwNetVirtRxConfig):
    def __init__(self,
                 net_interface: NetworkInterface,
                 sddf_net: TrackedNet,
                 priority: int
    ) -> None:
        # Initialise base component class
        super().__init__(
            f"net_virt_rx{net_interface.index}",
            f"firewall_network_virt_rx{net_interface.index}.elf",
            priority,
        )

        # Store the network interface so sDDF net clients can be added
        self._sddf_net: TrackedNet = sddf_net
        self._active_net_clients: dict[str, tuple[int, bool]] = {}

        # Initialise Rx virtualiser config class
        FwNetVirtRxConfig.__init__(
            self,
            interface=net_interface.index,
            initial_up=not net_interface.include_dhcp_client,
            update=FwInterfaceUpdate(enabled=False, ch=0),
            active_rules=[],
            free_clients=[],
        )

    def add_active_net_client(
        self,
        client: Component,
        ethtype: int,
        subtype: int,
        port: int = 0,
        tx: bool = False,
        dst_ip: int = 0,
        no_ip: bool = False,
    ) -> None:
        assert self.active_rules is not None
        assert len(self.active_rules) < FwMaxNetMatchRules
        assert 0 <= port <= 0xFFFF
        assert 0 <= dst_ip <= 0xFFFFFFFF
        assert dst_ip == 0 or ethtype == eththype_ip
        assert port == 0 or (
            ethtype == eththype_ip and subtype in (ipv4_proto_tcp, ipv4_proto_udp)
        )

        for rule in self.active_rules:
            if rule.ethtype != ethtype or rule.subtype != subtype:
                continue

            same_port = rule.port == port
            same_ip = rule.dst_ip == dst_ip

            ports_overlap = same_port or rule.port == 0 or port == 0
            ips_overlap = same_ip or rule.dst_ip == 0 or dst_ip == 0

            if not ports_overlap or not ips_overlap:
                continue

            assert not (same_port and same_ip), "Duplicate receive rule"

            # A broader rule is allowed (should cover entire last rule and more)
            assert (port == 0 or same_port) and (dst_ip == 0 or same_ip)

        existing = self._active_net_clients.get(client.name)
        if existing is None:
            client_idx = len(self._active_net_clients)
            assert client_idx < SddfNetMaxClients
            self._sddf_net.add_client_with_copier(client.pd, tx=tx)
            self._active_net_clients[client.name] = (client_idx, tx)
        else:
            client_idx, existing_tx = existing
            assert not tx or existing_tx

        self.active_rules.append(
            FwNetMatchRule(
                client=client_idx,
                ethtype=ethtype,
                subtype=subtype,
                port=port,
                dst_ip=dst_ip,
                no_ip=no_ip,
            )
        )

    def add_free_fw_client(self, client: Component) -> FwConnectionResource:
        # Create return queue for DMA buffers
        queue = FirewallMemoryRegion(
            "fw_queue_" + self.name + "_" + client.name,
            dma_buffer_queue_region.region_size,
        )

        # Create channel for notifying upon return
        ch = SDF_Channel(self.pd, client.pd)
        BuildConstants.sdf().add_channel(ch)

        assert self.free_clients is not None
        self.free_clients.append(FwConnectionResource(
            queue=queue.map(self.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_a_id,
        ))

        return FwConnectionResource(
            queue=queue.map(client.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_b_id,
        )

    def finalise_config(self) -> None:
        assert self.active_rules is not None
        assert 0 < len(self.active_rules) <= FwMaxNetMatchRules
        assert all(
            0 <= rule.client < len(self._active_net_clients)
            for rule in self.active_rules
        )


class NetVirtTx(Component, FwNetVirtTxConfig):
    def __init__(
        self,
        net_interface: NetworkInterface,
        priority: int,
        budget: int = 20000,
    ) -> None:
        # Initialise base component class
        super().__init__(
            f"net_virt_tx{net_interface.index}",
            f"firewall_network_virt_tx{net_interface.index}.elf",
            priority,
            budget,
        )

        # Store data region as a dictionary to be sorted into list upon finalisation
        self._data_regions: dict[int, DeviceRegionResource] = {}

        # Initialise Tx virtualiser config class
        FwNetVirtTxConfig.__init__(
            self,
            interface=net_interface.index,
            active_clients=[],
            data_regions=[],
            free_clients=[],
        )

    def add_active_fw_client(self, client: Component) -> FwConnectionResource:
        # Create tx queue
        queue = FirewallMemoryRegion(
            "fw_queue_" + self.name + "_" + client.name,
            dma_buffer_queue_region.region_size,
        )

        # Create channel for notifying upon return
        ch = SDF_Channel(self.pd, client.pd)
        BuildConstants.sdf().add_channel(ch)

        assert self.active_clients is not None
        self.active_clients.append(FwConnectionResource(
            queue=queue.map(self.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_a_id,
        ))

        return FwConnectionResource(
            queue=queue.map(client.pd, "rw"),
            capacity=dma_buffer_queue.capacity,
            ch=ch.pd_b_id,
        )

    # Adds a free firewall client to the Tx virtualiser, allowing it to return
    # buffers to the correct component. Expects queue with the component, along
    # with data region.
    def add_free_fw_client(self,
                        queue: FwConnectionResource,
                        data: FirewallMemoryRegion,
                        interface_idx: int) -> None:

        # Ensure region does not already have a free queue
        assert data.mr.paddr not in (data_map.io_addr for data_map in self._data_regions.values())
        # Add data region to list
        assert interface_idx not in self._data_regions.keys()
        self._data_regions[interface_idx] = data.map_device(self.pd, "r")

        assert self.free_clients is not None
        self.free_clients.append(
            FwDataConnectionResource(
                conn=queue,
                data=self._data_regions[interface_idx],
            )
        )

    def finalise_config(self) -> None:
        assert self.data_regions is not None and len(self.data_regions) == 0
        for i in range(len(self._data_regions)):
            assert i in self._data_regions.keys()
            self.data_regions.append(self._data_regions[i])
