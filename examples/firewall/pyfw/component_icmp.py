# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    ConfigStruct,
    ProtectionDomain,
    SchedulingProperties,
    System,
)

from pyfw.interface_config import FwInterfaceConfig

from pyfw.data_structures import (
    icmp_queue_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
)

from typing import Optional


class IcmpModule:
    """Generates ICMP packets on behalf of the router and filters."""

    def __init__(
        self,
        sdf: System,
        interfaces: list[FwInterfaceConfig],
        priority: int = 100,
        budget: int = 20000,
    ) -> None:

        self._interfaces = interfaces
        self._router_config: Optional[ConfigStruct] = None
        self._filter_configs: list[list[ConfigStruct]] = [[] * len(self._interfaces)]

        self.icmp_module = ProtectionDomain(
            sdf,
            "icmp_module",
            "icmp_module.elf",
            scheduling=SchedulingProperties(priority, budget),
        )

    # TODO: Why are these two different methods?
    def connect_router(self, router: ProtectionDomain) -> ConfigStruct:
        """
        Create an ICMP request queue between the router and the ICMP module.
        Returns the router's side of the connection.
        """
        # Router should only be connected once
        assert self._router_config is None

        icmp_queue_map, router_queue_map, ch = firewall_queue(
            self.icmp_module,
            router,
            "fw_queue_",
            icmp_queue_region.size,
        )

        self._router_config = FwConnectionResourceFactory(
            icmp_queue_map, icmp_queue_region.capacity, ch.id_for_pd(self.icmp_module)
        )

        return FwConnectionResourceFactory(
            router_queue_map, icmp_queue_region.capacity, ch.id_for_pd(router)
        )

    def connect_filter(self, filter: ProtectionDomain, iface_idx: int) -> ConfigStruct:
        """
        Create an ICMP request queue between a filter and the ICMP module.
        Returns the filter's side of the connection.
        """
        assert iface_idx < len(self._interfaces)

        icmp_queue_map, filter_queue_map, ch = firewall_queue(
            self.icmp_module,
            filter,
            "fw_queue_",
            icmp_queue_region.size,
        )

        self._filter_configs[iface_idx].append(
            FwConnectionResourceFactory(
                icmp_queue_map,
                icmp_queue_region.capacity,
                ch.id_for_pd(self.icmp_module),
            )
        )

        return FwConnectionResourceFactory(
            filter_queue_map, icmp_queue_region.capacity, ch.id_for_pd(filter)
        )

    def generate_config_structs(self) -> list[ConfigStruct]:
        icmp_config_fields = {
            "interfaces": [
                ConfigStruct(
                    {
                        "mac_addr": iface.mac_list,
                        "ip": iface.ip_int,
                        "filters": self._filter_configs[idx],
                        "num_filters": len(self._filter_configs[idx]),
                    }
                )
                for idx, iface in enumerate(self._interfaces)
            ],
            "num_interfaces": len(self._interfaces),
            "router": self._router_config,
        }

        return [
            ConfigStruct(
                icmp_config_fields,
                "fw_icmp_module_config_t",
                target_file=self.icmp_module.prog_image,
                section_name="fw_icmp_module_config",
            )
        ]
