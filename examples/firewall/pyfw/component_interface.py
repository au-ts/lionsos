# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause
from dataclasses import fields

from os import path
import subprocess

from typing import Optional

from acacia import (
    ConfigStruct,
    Map,
    MemoryRegion,
    ProtectionDomain,
    System,
)

from dep.sddf.acacia_sddf import (
    Board,
    sDDFEthernet,
    RegionResourceFactory,
    DeviceRegionResourceFactory,
)

from pyfw.component_arp import ArpRequester, ArpResponder
from pyfw.component_filter import Filter

from examples.firewall.pyfw.interface_config import FwInterfaceConfig
from pyfw.constants import (
    SysConfig,
    supported_protocols,
    MAX_PRIORITY_FIREWALL_PD,
)

from pyfw.data_structures import (
    dma_buffer_region,
    dma_buffer_queue_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
    FwDataConnectionResourceFactory,
)

# Number of PDs associated with an interface, excluding filters:
# ethernet driver + tx virtualiser + rx virtualiser + arp requester + arp responder
NUM_FIXED_INTERFACE_PDS = 5


class FwInterface(FwInterfaceConfig):

    # TODO: Maybe better way to access this than directly
    _fw_interfaces: dict[int, FwInterface] = {}

    # TODO: Perhaps better way to reason about events in the future
    def fw_interfaces_initialised() -> bool:
        return len(FwInterface._fw_interfaces) == SysConfig.num_interfaces()

    def fw_interfaces_constructed() -> bool:
        return FwInterface.fw_interfaces_initialised() and all(
            iface.fw_interface_constructed()
            for iface in FwInterface._fw_interfaces.values()
        )

    def __init__(
        self,
        sdf: System,
        board: Board,
        iface_config: FwInterfaceConfig,
        iface_idx: int,
    ) -> None:

        super().__init__(
            **{f.name: getattr(iface_config, f.name) for f in fields(iface_config)}
        )

        self.sdf = sdf
        self.board = board
        self.iface_idx = iface_idx
        self._rx_dma_mr = Optional[MemoryRegion]
        self._sddf_net: Optional[sDDFEthernet] = None
        self._arp_requester: Optional[ArpRequester] = None
        self._arp_responder: Optional[ArpResponder] = None
        self._filters: dict[str, Filter] = {}
        self._max_priority: Optional[int] = None
        self._net_client_protocols: list[tuple[int, int]] = []
        self._rx_free_client_configs: list[ConfigStruct] = []
        self._tx_active_client_configs: list[ConfigStruct] = []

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
            higher_priority_pds + self.num_interface_pds < MAX_PRIORITY_FIREWALL_PD + 1
        )

        self._max_priority = MAX_PRIORITY_FIREWALL_PD - higher_priority_pds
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
        self._rx_dma_mr = MemoryRegion(
            self.sdf,
            f"rx_dma_region{self.iface_idx}",
            dma_buffer_region.size,
            physical=True,
        )

        if self.board_ethernet_idx == 0:
            eth_dev_node_name = "ethernet"
        else:
            eth_dev_node_name = f"ethernet{self.board_ethernet_idx}"
        eth_dev_node = self.board.__getattribute__(eth_dev_node_name)

        self._sddf_net = sDDFEthernet(
            sdf=self.sdf,
            dev_compatible=eth_dev_node.compatible,
            dev_dt_path=eth_dev_node.node_path,
            driver_prio=self.ethernet_driver_priority,
            virt_tx_prio=self.tx_virtualiser_priority,
            virt_rx_prio=self.rx_virtualiser_priority,
            rx_buffers=dma_buffer_queue_region.capacity,
            rx_dma_mr=self._rx_dma_mr,
            virt_tx_elf=f"firewall_network_virt_tx{self.iface_idx}.elf",
            virt_rx_elf=f"firewall_network_virt_rx{self.iface_idx}.elf",
            driver_elf=f"eth_driver{self.iface_idx}.elf",
        )

        self._arp_requester = ArpRequester(self.sdf, self, self.arp_requester_priority)
        self._arp_responder = ArpResponder(self.sdf, self, self.arp_responder_priority)

        for protocol in self.filter_config:
            assert protocol in supported_protocols
            self._filters[protocol] = Filter(
                self.sdf,
                self,
                protocol,
                self.filter_config[protocol],
                self.filter_priority(protocol),
            )

    @property
    def out_dir(self) -> str:
        out_path = f"{SysConfig.output_dir()}/net_data{self.iface_idx}"

        if not path.isdir(out_path):
            assert subprocess.run(["mkdir", out_path]).returncode == 0

        return out_path

    def add_net_client(
        self, client: ProtectionDomain, eth_type: int, sub_type: int, tx: bool = False
    ) -> None:
        """
        Add an sDDF net client to the interface. Received traffic matching
        `eth_type` and `sub_type` will be forwarded to the client.
        """
        # Ensure traffic type is unique
        assert (eth_type, sub_type) not in self._net_client_protocols

        self._sddf_net.add_client(client, tx)
        self._net_client_protocols.append((eth_type, sub_type))

    def add_rx_free_client(
        self,
        client: ProtectionDomain,
    ) -> ConfigStruct:
        """
        Add a client that can return Rx DMA buffers. Create a queue for `client`
        to return DMA buffers to the Rx virtualiser. Returns the client's side
        of the connection.
        """
        rx_virt_queue_map, client_queue_map, ch = firewall_queue(
            self._sddf_net.virt_rx,
            client,
            "fw_queue_",
            dma_buffer_queue_region.size,
        )

        self._rx_free_client_configs.append(
            FwConnectionResourceFactory(
                rx_virt_queue_map,
                dma_buffer_queue_region.capacity,
                ch.id_for_pd(self._sddf_net.virt_rx),
            )
        )

        return FwConnectionResourceFactory(
            client_queue_map, dma_buffer_queue_region.capacity, ch.id_for_pd(client)
        )

    def add_tx_active_client(self, client: ProtectionDomain) -> ConfigStruct:
        """
        Add a client that can transmit packets out the interface. Returns the
        client's side of the connection.
        """
        tx_virt_queue_map, client_queue_map, ch = firewall_queue(
            self._sddf_net.virt_tx,
            client,
            "fw_queue_",
            dma_buffer_queue_region.size,
        )

        self._tx_active_client_configs.append(
            FwConnectionResourceFactory(
                tx_virt_queue_map,
                dma_buffer_queue_region.capacity,
                ch.id_for_pd(self.virt_tx),
            )
        )

        return FwConnectionResourceFactory(
            client_queue_map, dma_buffer_queue_region.capacity, ch.id_for_pd(client)
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        assert FwInterface.fw_interfaces_constructed()

        # Ensure all net clients have a corresponding protocol pair, so traffic
        # can be forwarded to them
        assert len(self._net_client_protocols) == len(self._sddf_net.clients)
        fw_rx_virtualiser_config_fields = {
            "interface": self.iface_idx,
            "active_client_ethtypes": [
                eth_type for eth_type, _ in self._net_client_protocols
            ],
            "active_client_subtypes": [
                sub_type for _, sub_type in self._net_client_protocols
            ],
            "free_clients": self._rx_free_client_configs,
            "num_free_clients": len(self._rx_free_client_configs),
        }

        fw_rx_virtualiser_config = ConfigStruct(
            fw_rx_virtualiser_config_fields,
            "fw_net_virt_rx_config_t",
            # TODO: These will need to be updated to PD later
            target_file=self._sddf_net.virt_rx,
            section_name="fw_net_virt_rx_config",
        )

        # Tx virtualiser must have access to all Rx DMA regions, and queues with
        # Rx virtualisers to return buffers
        data_region_configs: list[ConfigStruct] = []
        virt_tx_free_configs: list[ConfigStruct] = []
        for _, iface in self._fw_interfaces:
            data_map = self._sddf_net.virt_tx.create_automap(
                iface._rx_dma_mr, Map.Permissions(r=True, w=True)
            )
            device_region_config = DeviceRegionResourceFactory(
                RegionResourceFactory(data_map), iface._rx_dma_mr.paddr
            )
            data_region_configs.append(device_region_config)
            data_connection_config = FwDataConnectionResourceFactory(
                iface.add_rx_free_client(self._sddf_net.virt_tx),
                device_region_config,
            )
            virt_tx_free_configs.append(data_connection_config)

        virt_tx_config_fields = {
            "interface": self._iface.index,
            "active_clients": self._tx_active_client_configs,
            "num_active_clients": len(self._tx_active_client_configs),
            "data_regions": data_region_configs,
            "num_data_regions": len(data_region_configs),
            "free_clients": virt_tx_free_configs,
            "num_free_clients": len(virt_tx_free_configs),
        }

        virt_tx_config = ConfigStruct(
            virt_tx_config_fields,
            "fw_net_virt_tx_config_t",
            target_file=self.virt_tx.prog_image,
            section_name="fw_net_virt_tx_config",
        )

        return [fw_rx_virtualiser_config, virt_tx_config]
