# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    ConfigStruct,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

from pyfw.configuration import interfaces

from pyfw.data_structures import (
    icmp_queue_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
)


class IcmpModule(ProtectionDomain):
    """Generates ICMP packets on behalf of the router and filters."""

    def __init__(
        self,
        sdf: System,
        priority: int = 100,
    ) -> None:

        super().__init__(
            sdf,
            name="icmp_module",
            prog_image="icmp_module.elf",
            scheduling=SchedulingProperties(priority),
        )

        self._config = {
            "interfaces": [
                {
                    "mac_addr": iface.mac_list,
                    "ip": iface.ip_int,
                    "filters": [],
                    "num_filters": 0,
                }
                for iface in interfaces
            ],
            "num_interfaces": len(interfaces),
            "router": None,
        }

    def connect_client(
        self, client: ProtectionDomain, idx: int = 0, router: bool = False
    ) -> ConfigStruct:
        """
        Create an ICMP request queue between the client and the ICMP module.
        Returns the client's side of the connection.
        """
        icmp_queue_map, client_queue_map, ch = firewall_queue(
            self,
            client,
            "fw_queue_",
            icmp_queue_region.size(self.sdf),
        )

        icmp_config = FwConnectionResourceFactory(
            icmp_queue_map, icmp_queue_region.capacity, ch.id_for_pd(self)
        )

        if router:
            # Router should only be connected once
            assert self._config["router"] is None
            self._config["router"] = icmp_config
        else:
            self._config["interfaces"][idx]["filters"].append(icmp_config)
            self._config["interfaces"][idx]["num_filters"] += 1

        return FwConnectionResourceFactory(
            client_queue_map, icmp_queue_region.capacity, ch.id_for_pd(client)
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        assert self._config["router"] is not None
        # Convert interface dictionaries to config structs
        interface_fields = [ConfigStruct(iface) for iface in self._config["interfaces"]]
        self._config["interfaces"] = interface_fields
        return [
            ConfigStruct(
                self._config,
                "fw_icmp_module_config_t",
                section_name="fw_icmp_module_config",
                pd=self,
            )
        ]
