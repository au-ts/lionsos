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

from dep.sddf.acacia_sddf import RegionResourceFactory

from pyfw.util import (
    firewall_queue,
)

from examples.firewall.pyfw.data_structures import (
    arp_cache_region,
    arp_queue_region,
)

from pyfw.configuration import interfaces


def ArpConnectionFactory(
    req_map: Map, res_map: Map, arp_ch: Channel, pd: ProtectionDomain
):
    fields = {
        "request": RegionResourceFactory(req_map),
        "response": RegionResourceFactory(res_map),
        "capacity": arp_queue_region.capacity,
        "ch": arp_ch.id_for_pd(pd),
    }
    return ConfigStruct(fields, type_name="fw_arp_connection_t")


class ArpRequester(ProtectionDomain):
    """
    Firewall component responsible for generating ARP requests, and maintaining
    a cache of ARP replies received.
    """

    def __init__(
        self,
        sdf: System,
        idx: int,
        priority: int,
    ) -> None:
        self._idx = idx

        super().__init__(
            sdf,
            name=f"arp_requester{self._idx}",
            prog_image=f"arp_requester.elf",
            scheduling=SchedulingProperties(priority),
        )

        # Create an ARP entry cache and map into arp_requester
        self._arp_cache_mr = MemoryRegion(
            sdf,
            "arp_cache_" + self.name,
            arp_cache_region.size(self.sdf),
        )

        arp_cache_map = self.create_automap(
            self._arp_cache_mr, Map.Permissions(r=True, w=True)
        )

        self._config = {
            "interface": self._idx,
            "mac_addr": interfaces[self._idx].mac_list,
            "ip": interfaces[self._idx].ip_int,
            "arp_clients": [],
            "num_arp_clients": 0,
            "arp_cache": RegionResourceFactory(arp_cache_map),
            "arp_cache_capacity": arp_cache_region.capacity,
        }

    def connect_client(
        self,
        client: ProtectionDomain,
    ) -> ConfigStruct:
        """
        Add a client to the ARP requester. This allows the client to request the
        arp_requester to send ARP requests on its behalf. Responses will be
        returned via an ARP response queue.
        """
        # Create ARP request queue
        cli_req_map, arp_req_map, arp_ch = firewall_queue(
            client, self, "fw_req_queue_", arp_queue_region.size(self.sdf)
        )

        # Create ARP response queue (channel shared with request queue)
        cli_res_map, arp_res_map = firewall_queue(
            client,
            self,
            "fw_res_queue_",
            arp_queue_region.size(self.sdf),
            create_channel=False,
        )

        self._config["arp_clients"].append(
            ArpConnectionFactory(arp_req_map, arp_res_map, arp_ch, self)
        )

        self._config["num_arp_clients"] += 1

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
        assert len(self._config["arp_clients"]) == self._config["num_arp_clients"]

        arp_req_config = ConfigStruct(
            self._config,
            "fw_arp_requester_config_t",
            section_name="fw_arp_requester_config",
            pd=self,
        )

        return [arp_req_config]


class ArpResponder(ProtectionDomain):
    """
    Firewall component responsible for replying to ARP requests.
    """

    def __init__(
        self,
        sdf: System,
        idx: int,
        priority: int,
    ) -> None:
        self._idx = idx

        super().__init__(
            sdf,
            name=f"arp_responder{self._idx}",
            prog_image=f"arp_responder.elf",
            scheduling=SchedulingProperties(priority),
        )

        self._config = {
            "interface": self._idx,
            "mac_addr": interfaces[self._idx].mac_list,
            "ip": interfaces[self._idx].ip_int,
        }

    def generate_config_structs(self) -> list[ConfigStruct]:
        arp_res_config = ConfigStruct(
            self._config,
            "fw_arp_responder_config_t",
            section_name="fw_arp_responder_config",
            pd=self,
        )

        return [arp_res_config]
