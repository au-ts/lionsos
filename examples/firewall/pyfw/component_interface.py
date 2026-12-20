# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause
from dataclasses import fields

from typing import Optional

from acacia import (
    Channel,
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

from pyfw.configuration import (
    interfaces,
    supported_protocols,
    MAX_PRIORITY_FIREWALL_PD,
    NAT_BASE_PORT_MIN,
    NAT_BASE_PORT_MAX,
    NAT_PORT_TABLE_CAPACITY,
)

from pyfw.data_structures import (
    dma_buffer_region,
    dma_buffer_queue_region,
    nat_port_table_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
    FwDataConnectionResourceFactory,
)

# Number of firewall PDs associated with an interface, excluding filters:
# ethernet driver + tx virtualiser + rx virtualiser + arp requester + arp responder
NUM_FIXED_INTERFACE_PDS = 5

# Number of firewall PDs not associated with an interfaces:
# router + icmp module + webserver
NUM_NON_INTERFACE_PDS = 3


class FwInterface(FwInterfaceConfig):
    def __init__(
        self,
        sdf: System,
        board: Board,
        iface_config: FwInterfaceConfig,
        idx: int,
    ) -> None:

        super().__init__(
            **{f.name: getattr(iface_config, f.name) for f in fields(iface_config)}
        )

        self._sdf = sdf

        # Calculate the highest priority that can be allocated to a PD
        # associated with this interface
        interfaces_by_priority = sorted(
            interfaces,
            key=lambda i: (i.iface_priority, i.ip),
            reverse=True,
        )

        # Count the number of PDs with higher priority than this interface
        higher_priority_pds = 0
        for iface in interfaces_by_priority:
            num_pds = NUM_FIXED_INTERFACE_PDS + len(iface.filter_config)
            if iface == interfaces[idx]:
                break
            higher_priority_pds += num_pds

        # TODO: We currently assume each component can have a unique priority.
        # Re-visit this assumption in the future. Also re-visit when we have
        # multicore support

        # Each firewall PD is assigned a unique priority.
        assert (
            higher_priority_pds + num_pds
            < MAX_PRIORITY_FIREWALL_PD - NUM_NON_INTERFACE_PDS
        )

        self._max_priority = MAX_PRIORITY_FIREWALL_PD - 1 - higher_priority_pds

        # Create a memory region for the network interface to receive packets in
        self._rx_dma_mr = MemoryRegion(
            self._sdf,
            f"rx_dma_region{idx}",
            dma_buffer_region.size(self._sdf),
            physical=True,
        )

        # Create an sDDF net instance for this interface
        if self.board_ethernet_idx == 0:
            eth_dev_node_name = "ethernet"
        else:
            eth_dev_node_name = f"ethernet{self.board_ethernet_idx}"
        eth_dev_node = board.__getattribute__(eth_dev_node_name)

        self.sddf_net = sDDFEthernet(
            sdf=self._sdf,
            dev_compatible=eth_dev_node.compatible,
            dev_dt_path=eth_dev_node.node_path,
            driver_prio=self.ethernet_driver_priority,
            virt_tx_prio=self.tx_virtualiser_priority,
            virt_rx_prio=self.rx_virtualiser_priority,
            rx_buffers=dma_buffer_queue_region.capacity,
            rx_dma_mr=self._rx_dma_mr,
            virt_tx_elf=f"firewall_network_virt_tx.elf",
            virt_rx_elf=f"firewall_network_virt_rx.elf",
            driver_elf=f"eth_driver{idx}.elf",
            ethernet_number=idx,
        )

        self.filters: dict[int, Filter] = {}
        for protocol in self.filter_config:
            assert protocol in supported_protocols
            self.filters[protocol] = Filter(
                self._sdf,
                idx,
                protocol,
                self.filter_priority(protocol),
            )

        self.arp_requester = ArpRequester(self._sdf, idx, self.arp_requester_priority)
        self.arp_responder = ArpResponder(self._sdf, idx, self.arp_responder_priority)

        self._rx_virt_config = {
            "interface": idx,
            "ip": self.ip_int,
            "active_client_ethtypes": [],
            "active_client_subtypes": [],
            "free_clients": [],
            "num_free_clients": 0,
            "nat_configs": [],
            "num_nat_configs": 0,
        }

        # Collect Rx DMA regions the Tx virt has access to here, as we require
        # access to their physical addresses which are only generated at config
        # struct generation time
        self._virt_tx_free_mrs: list[MemoryRegion] = []
        self._tx_virt_config = {
            "interface": idx,
            "ip": self.ip_int,
            "active_clients": [],
            "num_active_clients": 0,
            "data_regions": [],
            "num_data_regions": 0,
            "free_clients": [],
            "num_free_clients": 0,
            "nat_configs": [],
            "num_nat_configs": 0,
            "webserver_ch": None,
        }

        # Create NAT port tables
        self._nat_port_tables = []
        for protocol, base_port in self.nat_config.protocol_base_port:
            assert protocol in supported_protocols
            assert base_port >= NAT_BASE_PORT_MIN and base_port <= NAT_BASE_PORT_MAX

            port_table_mr = MemoryRegion(
                self._sdf,
                f"port_table_{idx}_{protocol}",
                nat_port_table_region.size(self._sdf),
            )
            self._nat_port_tables.append(port_table_mr)

            virt_rx_port_map = self.sddf_net.virt_rx.create_automap(
                port_table_mr,
                Map.Permissions(r=True, w=True),
            )

            self._rx_virt_config["nat_configs"].append(
                ConfigStruct(
                    fields={
                        "port_table": RegionResourceFactory(virt_rx_port_map),
                        "protocol": protocol,
                        "base_port": base_port,
                        "capacity": NAT_PORT_TABLE_CAPACITY,
                        "enabled": self.nat_config.enabled,
                    },
                    type_name="fw_nat_port_table_config_t",
                )
            )
            self._rx_virt_config["num_nat_configs"] += 1

            virt_tx_port_map = self.sddf_net.virt_tx.create_automap(
                port_table_mr,
                Map.Permissions(r=True, w=True),
            )

            self._tx_virt_config["nat_configs"].append(
                ConfigStruct(
                    fields={
                        "port_table": RegionResourceFactory(virt_tx_port_map),
                        "protocol": protocol,
                        "base_port": base_port,
                        "capacity": NAT_PORT_TABLE_CAPACITY,
                        "enabled": self.nat_config.enabled,
                    },
                    type_name="fw_nat_port_table_config_t",
                )
            )
            self._tx_virt_config["num_nat_configs"] += 1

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
        return min(self.filter_priority(protocol) for protocol in self.filters) - 1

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

    def map_rx_dma(
        self, client: ProtectionDomain, perms: Map.Permissions
    ) -> ConfigStruct:
        """
        Map the Rx DMA region into another PD.
        """
        rx_dma_map = client.create_automap(self._rx_dma_mr, perms)

        return RegionResourceFactory(rx_dma_map)

    def map_nat_port_tables(self, webserver: ProtectionDomain) -> list[ConfigStruct]:
        configs = []
        for idx, port_table_mr in enumerate(self._nat_port_tables):

            webserver_map = webserver.create_automap(
                port_table_mr,
                Map.Permissions(r=True, w=False),
            )

            configs.append(
                ConfigStruct(
                    fields={
                        "port_table": RegionResourceFactory(webserver_map),
                        "protocol": self.nat_config.protocol_base_port[idx][0],
                        "base_port": self.nat_config.protocol_base_port[idx][1],
                        "capacity": NAT_PORT_TABLE_CAPACITY,
                        "enabled": self.nat_config.enabled,
                    },
                    type_name="fw_nat_port_table_config_t",
                )
            )

        return configs

    def connect_webserver(self, webserver: ProtectionDomain) -> int:
        """
        Create a channel between the webserver and transmit virtualiser for
        enabling and disabling NAT.
        """
        assert self._tx_virt_config["webserver_ch"] == None

        nat_update_ch = Channel(
            self._sdf,
            Channel.End(self.sddf_net.virt_tx, can_notify=False, can_pp=False),
            Channel.End(webserver, can_notify=False, can_pp=True),
        )

        self._tx_virt_config["webserver_ch"] = nat_update_ch.id_for_pd(
            self.sddf_net.virt_tx
        )

        return nat_update_ch.id_for_pd(webserver)

    def add_net_client(
        self,
        client: ProtectionDomain,
        eth_type: Optional[int] = None,
        sub_type: Optional[int] = None,
        rx: bool = True,
        tx: bool = True,
    ) -> None:
        """
        Add an sDDF net client to the interface. Received traffic matching
        `eth_type` and `sub_type` will be forwarded to the client.
        """
        # Ensure traffic type is unique
        if rx:
            assert eth_type is not None and sub_type is not None
            assert (
                eth_type not in self._rx_virt_config["active_client_ethtypes"]
                or sub_type not in self._rx_virt_config["active_client_subtypes"]
            )
            self._rx_virt_config["active_client_ethtypes"].append(eth_type)
            self._rx_virt_config["active_client_subtypes"].append(sub_type)

        self.sddf_net.add_client(client, rx=rx, tx=tx)

    def add_rx_free_client(
        self,
        client: ProtectionDomain,
    ) -> ConfigStruct:
        """
        Add a client that can return Rx DMA buffers. Create a client queue to
        return DMA buffers to the Rx virtualiser. Returns the client's side of
        the connection.
        """
        rx_virt_queue_map, client_queue_map, ch = firewall_queue(
            self.sddf_net.virt_rx,
            client,
            "fw_queue_",
            dma_buffer_queue_region.size(self._sdf),
        )

        self._rx_virt_config["free_clients"].append(
            FwConnectionResourceFactory(
                rx_virt_queue_map,
                dma_buffer_queue_region.capacity,
                ch.id_for_pd(self.sddf_net.virt_rx),
            )
        )
        self._rx_virt_config["num_free_clients"] += 1

        return FwConnectionResourceFactory(
            client_queue_map, dma_buffer_queue_region.capacity, ch.id_for_pd(client)
        )

    def add_tx_free_return(self, iface: FwInterface) -> ConfigStruct:
        """
        Add a queue to the transmit virtualiser used to return buffers in the
        associated data region.
        """
        data_map = self.sddf_net.virt_tx.create_automap(
            iface._rx_dma_mr, Map.Permissions(r=True, w=True)
        )

        self._virt_tx_free_mrs.append(iface._rx_dma_mr)
        # Temporarily set io_addr to 0 since the physical address has not yet
        # been allocated
        device_region = DeviceRegionResourceFactory(
            RegionResourceFactory(data_map),
            0,
        )
        self._tx_virt_config["data_regions"].append(device_region)
        self._tx_virt_config["num_data_regions"] += 1

        data_conn = FwDataConnectionResourceFactory(
            iface.add_rx_free_client(self.sddf_net.virt_tx),
            device_region,
        )
        self._tx_virt_config["free_clients"].append(data_conn)
        self._tx_virt_config["num_free_clients"] += 1

    def add_tx_active_client(self, client: ProtectionDomain) -> ConfigStruct:
        """
        Add a client that can transmit packets out the interface. Returns the
        client's side of the connection.
        """
        tx_virt_queue_map, client_queue_map, ch = firewall_queue(
            self.sddf_net.virt_tx,
            client,
            "fw_queue_",
            dma_buffer_queue_region.size(self._sdf),
        )

        self._tx_virt_config["active_clients"].append(
            FwConnectionResourceFactory(
                tx_virt_queue_map,
                dma_buffer_queue_region.capacity,
                ch.id_for_pd(self.sddf_net.virt_tx),
            )
        )
        self._tx_virt_config["num_active_clients"] += 1

        return FwConnectionResourceFactory(
            client_queue_map, dma_buffer_queue_region.capacity, ch.id_for_pd(client)
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        fw_rx_virtualiser_config = ConfigStruct(
            self._rx_virt_config,
            "fw_net_virt_rx_config_t",
            section_name="fw_net_virt_rx_config",
            pd=self.sddf_net.virt_rx,
        )

        # Tx virtualisers must have queues to return buffers from all interfaces
        assert len(self._tx_virt_config["free_clients"]) == len(interfaces)
        # Webserver NAT update channel has been created
        assert self._tx_virt_config["webserver_ch"] != None

        # Set the physical address of each Rx DMA region, as it has been
        # generated now
        for idx, mr in enumerate(self._virt_tx_free_mrs):
            self._tx_virt_config["data_regions"][idx].fields["io_addr"] = mr.paddr
            self._tx_virt_config["free_clients"][idx].fields["data"].fields[
                "io_addr"
            ] = mr.paddr

        virt_tx_config = ConfigStruct(
            self._tx_virt_config,
            "fw_net_virt_tx_config_t",
            section_name="fw_net_virt_tx_config",
            pd=self.sddf_net.virt_tx,
        )

        component_configs = (
            self.arp_requester.generate_config_structs()
            + self.arp_responder.generate_config_structs()
        )
        for ip_filter in self.filters.values():
            component_configs += ip_filter.generate_config_structs()

        return [fw_rx_virtualiser_config, virt_tx_config] + component_configs
