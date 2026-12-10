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
