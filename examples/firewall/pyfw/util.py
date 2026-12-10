# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    Channel,
    ConfigStruct,
    Map,
    MemoryRegion,
    ProtectionDomain,
)

from dep.sddf import RegionResourceFactory


def firewall_queue(
    pd_1: ProtectionDomain,
    pd_2: ProtectionDomain,
    queue_name: str,
    queue_region_size: int,
    *,
    create_channel: bool = True,
) -> tuple:
    assert pd_1.sdf == pd_2.sdf

    # Create the queue
    queue_mr = MemoryRegion(
        pd_1.sdf,
        queue_name + pd_1.name + "_" + pd_2.name,
        queue_region_size,
    )

    # Map queue into both protection domains
    pd_1_map = pd_1.create_automap(queue_mr, Map.Permissions(r=True, w=True))

    pd_2_map = pd_2.create_automap(queue_mr, Map.Permissions(r=True, w=True))

    if not create_channel:
        return (pd_1_map, pd_2_map)

    queue_ch = Channel(
        pd_1.sdf,
        Channel.End(pd_1, can_notify=True, can_pp=False),
        Channel.End(pd_2, can_notify=True, can_pp=False),
    )

    return (pd_1_map, pd_2_map, queue_ch)


def FwConnectionResourceFactory(queue: Map, capacity: int, ch: int) -> ConfigStruct:
    return ConfigStruct(
        {"queue": RegionResourceFactory(queue), "capacity": capacity, "ch": ch},
        "fw_connection_resource_t",
    )


def FwDataConnectionResourceFactory(
    fw_connection_config: ConfigStruct, device_region_config: ConfigStruct
) -> ConfigStruct:
    return ConfigStruct(
        {"conn": fw_connection_config, "data": device_region_config},
        "fw_data_connection_resource_t",
    )


# TODO: When this is used, check action is valid and supported by filter
def FwRuleConfigStruct(
    action: int,
    *,
    src_ip: int = 0,
    src_subnet: int = 0,
    src_port: int = 0,
    src_port_any: bool = True,
    dst_ip: int = 0,
    dst_subnet: int = 0,
    dst_port: int = 0,
    dst_port_any: bool = True,
    default: bool = False,
) -> ConfigStruct:

    if default:
        rule_fields = {
            "action": action,
            "src_ip": 0,
            "dst_ip": 0,
            "src_port": 0,
            "dst_port": 0,
            "src_subnet": 0,
            "dst_subnet": 0,
            "src_port_any": True,
            "dst_port_any": True,
            "rule_id": 0,
        }

        return ConfigStruct(rule_fields, type_name="fw_rule_t")

    rule_fields = {
        "action": action,
        "src_ip": src_ip,
        "dst_ip": dst_ip,
        "src_port": src_port,
        "dst_port": dst_port,
        "src_subnet": src_subnet,
        "dst_subnet": dst_subnet,
        "src_port_any": src_port_any,
        "dst_port_any": dst_port_any,
        "rule_id": 0,
    }

    return ConfigStruct(rule_fields, type_name="fw_rule_t")


def FwRoutingEntryFactory(
    ip: int, subnet: int, interface: int, next_hop: int
) -> ConfigStruct:
    return ConfigStruct(
        {"ip": ip, "subnet": subnet, "interface": interface, "next_hop": next_hop},
        "fw_routing_entry_t",
    )


MAX_PORT_NUM = 65535


def htons(portNum: int):
    assert portNum >= 0 and portNum <= MAX_PORT_NUM
    return ((portNum & 0xFF) << 8) | ((portNum & 0xFF00) >> 8)
