# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    Channel,
    ConfigStruct,
    Map,
    MemoryRegion,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

# TODO: How to import this?
from .sddf import RegionResourceFactory

from pyfw.util import (
    firewall_queue,
)

# TODO: Clean this up
from pyfw.constants import (
    arp_cache_buffer,
    arp_cache_region,
    arp_queue_buffer,
    arp_queue_region,
)

from pyfw.component_net_interface import NetworkInterface


def ArpConnectionFactory(
    req_map: Map, res_map: Map, arp_ch: Channel, pd: ProtectionDomain
):
    fields = (
        {
            "request": RegionResourceFactory(req_map),
            "response": RegionResourceFactory(res_map),
            "capacity": arp_queue_buffer.capacity,
            "ch": arp_ch.id_for_pd(pd),
        },
    )
    return ConfigStruct(fields, type_name="fw_arp_connection_t")


class ArpRequester:
    """
    Firewall component responsible for generating ARP requests, and maintaining
    a cache of ARP replies received.
    """

    def __init__(
        self,
        sdf: System,
        iface: NetworkInterface,
        priority: int,
        budget: int = 20000,
    ) -> None:

        self._iface = iface
        self._client_configs: list[ConfigStruct] = []

        self.arp_requester = ProtectionDomain(
            sdf,
            f"arp_requester{self._iface.index}",
            f"arp_requester{self._iface.index}.elf",
            scheduling=SchedulingProperties(priority, budget),
        )

        # Create an ARP entry cache and map into arp_requester
        self._arp_cache_mr = MemoryRegion(
            sdf,
            "arp_cache_" + self.arp_requester.name,
            arp_cache_region.region_size,
        )

        self._arp_cache_map = self.arp_requester.create_automap(
            self._arp_cache_mr, Map.Permissions(r=True, w=True)
        )

    def create_arp_connection(
        self,
        client: ProtectionDomain,
    ) -> ConfigStruct:
        """
        Add a client to the ARP requester. This allows the client to request the
        arp_requester to send ARP requests on its behalf. Responses will be
        returned via the ARP response queue.
        """
        # Create ARP request queue
        cli_req_map, arp_req_map, arp_ch = firewall_queue(
            client, self.arp_requester, "fw_req_queue_", arp_queue_region.region_size
        )

        # Create ARP response queue (channel shared with request queue)
        cli_res_map, arp_res_map = firewall_queue(
            client,
            self.arp_requester,
            "fw_res_queue_",
            arp_queue_region.region_size,
            create_channel=False,
        )

        self._client_configs.append(
            ArpConnectionFactory(arp_req_map, arp_res_map, arp_ch, self.arp_requester)
        )

        return ArpConnectionFactory(cli_req_map, cli_res_map, arp_ch, client)

    def map_arp_cache(self, client: ProtectionDomain) -> ConfigStruct:
        """
        Map the ARP entry cache read-only into another PD.
        """

        cache_map = client.create_automap(
            self._arp_cache_mr, Map.Permissions(r=True, w=False)
        )

        return RegionResourceFactory(cache_map)

    def generate_config_structs(self) -> list[ConfigStruct]:
        arp_req_config = ConfigStruct(
            {
                "interface": self._iface.index,
                "mac_addr": self._iface.mac_list,
                "ip": self._iface.ip_int,
                "arp_clients": self._client_configs,
                "num_arp_clients": len(self._client_configs),
                "arp_cache": RegionResourceFactory(self._arp_cache_map),
                "arp_cache_capacity": arp_cache_buffer.capacity,
            },
            "fw_arp_requester_config_t",
            target_file=self.arp_requester.prog_image,
            section_name="fw_arp_requester_config",
        )

        return [arp_req_config]


class ArpResponder:
    """
    Firewall component responsible for replying to ARP requests.
    """

    def __init__(
        self,
        sdf: System,
        iface: NetworkInterface,
        priority: int,
        budget: int = 20000,
    ) -> None:

        self._iface = iface

        self.arp_responder = ProtectionDomain(
            sdf,
            f"arp_responder{self._iface.index}",
            f"arp_responder{self._iface.index}.elf",
            scheduling=SchedulingProperties(priority, budget),
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        arp_res_config = ConfigStruct(
            {
                "interface": self._iface.index,
                "mac_addr": self._iface.mac_list,
                "ip": self._iface.ip_int,
            },
            "fw_arp_responder_config_t",
            target_file=self.arp_responder.prog_image,
            section_name="fw_arp_responder_config",
        )

        return [arp_res_config]
