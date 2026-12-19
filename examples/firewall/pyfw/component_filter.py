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

from pyfw.configuration import (
    FilterActions,
    supported_filter_actions,
    supported_protocols,
    interfaces,
)

from pyfw.data_structures import (
    filter_instances_region,
    filter_rules_region,
)


def WebserverFilterConfigFactory(
    protocol: int, update_ch: Channel, pd: ProtectionDomain, rules_map: Map
):
    fields = {
        "protocol": protocol,
        "ch": update_ch.id_for_pd(pd),
        "rules": RegionResourceFactory(rules_map),
        "rules_capacity": filter_rules_region.capacity,
        "actions": [action.value for action in supported_filter_actions[protocol]],
    }
    return ConfigStruct(fields, type_name="fw_webserver_filter_config_t")


class Filter(ProtectionDomain):
    """
    Filter components are responsible for permitting, dropping or tracking
    traffic. Each filter receives traffic from a single interface, of a single
    IP protocol.
    """

    # Dictionary of MRs used for connection tracking (instance regions):
    #
    # instance_regions[protocol][iface_idx] =
    #    instance region of `protocol` filter receiving traffic on interface `iface_idx`
    #
    # Instance regions are stored so that they can be mapped into other filters
    # of the same protocol later
    instance_regions: dict[int, dict[int, MemoryRegion]] = {
        protocol: {} for protocol in supported_protocols
    }

    def __init__(
        self,
        sdf: System,
        idx: int,
        protocol: int,
        priority: int,
    ) -> None:

        self._idx = idx
        self._protocol = protocol
        protocol_name = supported_protocols[self._protocol]

        super().__init__(
            sdf,
            name=f"{protocol_name}_filter{self._idx}",
            prog_image=f"{protocol_name}_filter.elf",
            scheduling=SchedulingProperties(priority),
        )

        initial_rules = interfaces[self._idx].filter_config[self._protocol]
        assert all(
            FilterActions(rule.fields["action"])
            in supported_filter_actions[self._protocol]
            for rule in initial_rules
        )

        # Create local instances region
        instance_mr = MemoryRegion(
            sdf,
            "instances_" + self.name,
            filter_instances_region.size(self.sdf),
        )
        Filter.instance_regions[self._protocol][self._idx] = instance_mr

        instance_map = self.create_automap(instance_mr, Map.Permissions(r=True, w=True))

        # Create filter rule and rule ID bitmap region
        self._rules_mr = MemoryRegion(
            sdf,
            "filter_rules_" + self.name,
            filter_rules_region.size(self.sdf),
        )

        self._rules_map = self.create_automap(
            self._rules_mr, Map.Permissions(r=True, w=True)
        )

        self.config = {
            "interface": self._idx,
            "router": None,
            "internal_instances": RegionResourceFactory(instance_map),
            "external_instances": [],
            "num_external_instances": 0,
            "instances_capacity": filter_instances_region.capacity,
            "webserver": None,
            "icmp_module": None,
            "initial_rules": initial_rules,
            "num_initial_rules": len(initial_rules),
        }

    def connect_webserver(self, webserver: ProtectionDomain) -> ConfigStruct:
        """
        Map the filter rule memory region read-only into the webserver and
        create a channel for the webserver to PPC to update filtering rules.
        Returns the webserver's side of the connection as a ConfigStruct.
        """
        # Webserver should only be connected once
        assert self.config["webserver"] == None

        # Map rules region into webserver read-only
        web_rules_map = webserver.create_automap(
            self._rules_mr, Map.Permissions(r=True, w=False)
        )

        # Create filter-webserver update channel
        web_update_ch = Channel(
            self.sdf,
            Channel.End(webserver, can_notify=False, can_pp=True),
            Channel.End(self, can_notify=False, can_pp=False),
        )

        self.config["webserver"] = WebserverFilterConfigFactory(
            self._protocol, web_update_ch, self, self._rules_map
        )

        return WebserverFilterConfigFactory(
            self._protocol, web_update_ch, webserver, web_rules_map
        )

    def map_instance_regions(self):
        for idx, ext_instance in Filter.instance_regions[self._protocol].items():
            if idx == self._idx:
                continue

            ext_instance_map = self.create_automap(
                ext_instance, Map.Permissions(r=True, w=False)
            )

            self.config["external_instances"].append(
                RegionResourceFactory(ext_instance_map)
            )

            self.config["num_external_instances"] += 1

    def generate_config_structs(self) -> list[ConfigStruct]:
        assert (
            self.config["router"] is not None
            and self.config["webserver"] is not None
            and self.config["num_external_instances"]
            == len(Filter.instance_regions[self._protocol]) - 1
        )

        # Not all filters have an ICMP module connection
        if self.config["icmp_module"] is None:
            self.config["icmp_module"] = ConfigStruct({}, empty=True)

        return [
            ConfigStruct(
                self.config,
                "fw_filter_config_t",
                section_name="fw_filter_config",
                pd=self,
            )
        ]
