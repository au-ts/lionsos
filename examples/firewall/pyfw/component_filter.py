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

from dep.sddf import RegionResourceFactory

from pyfw.constants import supported_filter_actions, supported_protocols

from pyfw.interface_config import NetworkInterface

from pyfw.memory_layout import (
    dma_buffer_queue,
    dma_buffer_queue_region,
    filter_instances_buffer,
    filter_instances_region,
    filter_rules_buffer,
    filter_rules_region,
    filter_rule_bitmap_region,
)

from pyfw.util import (
    firewall_queue,
    FwConnectionResourceFactory,
)

from typing import Optional


def WebserverFilterConfigFactory(
    protocol: int, update_ch: Channel, pd: ProtectionDomain, rules_map: Map
):
    fields = {
        "protocol": protocol,
        "ch": update_ch.id_for_pd(pd),
        "rules": RegionResourceFactory(rules_map),
        "rules_capacity": filter_rules_buffer.capacity,
        "actions": supported_filter_actions[protocol],
    }
    return ConfigStruct(fields, type_name="fw_webserver_filter_config_t")


class Filter:
    """Per-interface, per-protocol filter."""

    # Dictionary of MRs used for connection tracking (instance regions):
    #
    # instance_regions[protocol][iface_idx] =
    #    instance region of `protocol` filter on interface `iface_idx`
    #
    # Instance regions are stored so that they can be mapped into other filters
    # of the same protocol later
    instance_regions: dict[int, dict[int, MemoryRegion]] = {
        protocol: {} for protocol in supported_protocols
    }

    def __init__(
        self,
        sdf: System,
        iface: NetworkInterface,
        protocol: int,
        initial_rules: list[ConfigStruct],
        priority: int,
        budget: int = 20000,
    ) -> None:

        self._iface = iface
        self._protocol = protocol
        self._initial_rules = initial_rules
        self._webserver_config: Optional[ConfigStruct] = None
        self._router_config: Optional[ConfigStruct] = None
        self._icmp_config: Optional[ConfigStruct] = None
        self._external_instances: list[ConfigStruct] = []

        proto_name = supported_protocols[self._protocol]

        assert all(
            rule.action in supported_filter_actions[self._protocol]
            for rule in initial_rules
        )

        self.filter = ProtectionDomain(
            sdf,
            f"{proto_name}_filter{self.iface.iface_idx}",
            f"{proto_name}_filter{self.iface.iface_idx}.elf",
            scheduling=SchedulingProperties(priority, budget),
        )

        # Create local instances region
        local_instance_mr = MemoryRegion(
            sdf,
            "instances_" + self.name,
            filter_instances_region.region_size,
        )
        Filter.instance_regions[self._protocol][
            self.iface.iface_idx
        ] = local_instance_mr

        self._local_instance_map = self.filter.create_automap(
            local_instance_mr, Map.Permissions(r=True, w=True)
        )

        # Create filter rule and rule ID bitmap region
        self._filter_rules_mr = MemoryRegion(
            sdf,
            "filter_rules_" + self.name,
            filter_rules_region.region_size + filter_rule_bitmap_region.region_size,
        )

        self._filter_rules_map = self.filter.create_automap(
            self._filter_rules_mr, Map.Permissions(r=True, w=True)
        )

    def connect_webserver(self, webserver: ProtectionDomain) -> ConfigStruct:
        # Webserver should only be connected once
        assert self._webserver_config == None

        # Map rules region into webserver read-only
        web_rules_map = webserver.create_automap(
            self._filter_rules_mr, Map.Permissions(r=True, w=False)
        )

        # Create filter-webserver update channel
        web_update_ch = Channel(
            self.filter.sdf,
            Channel.End(webserver, can_notify=True, can_pp=True),
            Channel.End(self.filter, can_notify=True, can_pp=False),
        )

        self._webserver_config = WebserverFilterConfigFactory(
            self._protocol, web_update_ch, self.filter, self._filter_rules_mr
        )

        return WebserverFilterConfigFactory(
            self._protocol, web_update_ch, webserver, web_rules_map
        )

    def connect_router(self, router: ProtectionDomain) -> ConfigStruct:
        # Router should only be connected once
        assert self._router_config == None

        # Create tx queue with router
        filter_queue_map, router_queue_map, ch = firewall_queue(
            self.filter,
            router,
            "fw_queue_",
            dma_buffer_queue_region.region_size,
        )

        self._router_config = FwConnectionResourceFactory(
            filter_queue_map, dma_buffer_queue.capacity, ch.id_for_pd(self.filter)
        )

        return FwConnectionResourceFactory(
            router_queue_map, dma_buffer_queue.capacity, ch.id_for_pd(router)
        )

    def set_icmp_module_conn(self, conn: ConfigStruct):
        # ICMP module should only be connected once
        assert self._icmp_config == None
        assert conn.type_name == "fw_connection_resource_t"
        self._icmp_config = conn

    def connect_protocol_filters(self):
        # Create external instance mappings
        for ext_instance in Filter.instance_regions[self._protocol].values():
            ext_instance_map = self.filter.create_automap(
                ext_instance, Map.Permissions(r=True, w=False)
            )
            self._external_instances.append(RegionResourceFactory(ext_instance_map))

    def generate_config_structs(self) -> list[ConfigStruct]:
        assert self._icmp_config is not None

        filter_config_fields = {
            "interface": self.iface.iface_idx,
            "router": self._router_config,
            "internal_instances": RegionResourceFactory(self._local_instance_map),
            "external_instances": self._external_instances,
            "num_external_instances": len(self._external_instances),
            "instances_capacity": filter_instances_buffer.capacity,
            "webserver": self._webserver_config,
            "icmp_module": self._icmp_config,
            "initial_rules": self._initial_rules,
            "num_initial_rules": len(self._initial_rules),
        }

        return [
            ConfigStruct(
                filter_config_fields,
                "fw_filter_config_t",
                section_name="fw_filter_config",
                target_file=self.filter.prog_image,
            )
        ]
