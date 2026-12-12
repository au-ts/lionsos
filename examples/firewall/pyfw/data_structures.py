# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from acacia import (
    arch,
)

from pyfw.constants import (
    NUM_RX_DMA_BUFFERS,
    ARP_QUEUE_CAPACITY,
    ARP_CACHE_CAPACITY,
    ICMP_REQ_QUEUE_CAPACITY,
    ROUTING_TABLE_CAPACITY,
    FILTER_RULES_CAPACITY,
    FILTER_INSTANCES_CAPACITY,
)

from typing import Optional


class FirewallDataStructure:
    def __init__(
        self,
        *,
        type_list: list[tuple[str, int]],
        more_bytes: int,
        capacity: Optional[int],
    ) -> None:
        self.type_list = type_list
        self.more_bytes = more_bytes
        if capacity is None and len(type_list) == 1:
            self._capacity = ~type_list[0][1]
        else:
            self._capacity = capacity

        self._size: Optional[int]

    @property
    def capacity(self) -> int:
        assert self._capacity is not None
        return self._capacity

    @property
    def size(self) -> None:
        if self._size is not None:
            return self._size

        size = 0
        for c_type, num in self.type_list:
            # TODO: Find byte size of c_type
            c_type_byte_size = len(c_type)
            total_bytes = c_type_byte_size * num
            size += total_bytes

        self._size = arch.roundup_to_page(size)
        return self._size


### ----------------------------------------------------------------------- ###
### Firewall Data Structures ###
### ----------------------------------------------------------------------- ###

# --------------------------------------------- #
# Firewall queue for passing DMA buffers
dma_buffer_queue_region = FirewallDataStructure(
    type_list=[("fw_queue", 1), ("net_buff_desc", NUM_RX_DMA_BUFFERS)],
    capacity=NUM_RX_DMA_BUFFERS,
)

# --------------------------------------------- #
# Rx DMA buffer memory region
dma_buffer_region = FirewallDataStructure(more_bytes=NUM_RX_DMA_BUFFERS * 2048)

# --------------------------------------------- #
# Firewall queue for passing ARP requests
arp_queue_region = FirewallDataStructure(
    type_list=[("fw_queue", 1), ("fw_arp_request", ARP_QUEUE_CAPACITY)],
    capacity=ARP_QUEUE_CAPACITY,
)

# --------------------------------------------- #
# Firewall queue for passing ICMP requests
icmp_queue_region = FirewallDataStructure(
    type_list=[("fw_queue", 1), ("icmp_req", ICMP_REQ_QUEUE_CAPACITY)],
    capacity=ICMP_REQ_QUEUE_CAPACITY,
)

# --------------------------------------------- #
# ARP entry cache table
arp_cache_region = FirewallDataStructure(
    type_list=[("fw_arp_entry", ARP_CACHE_CAPACITY)]
)

# --------------------------------------------- #
# Router packet waiting linked list node pool
# TODO: We must handle this being full
arp_packet_queue_region = FirewallDataStructure(
    type_list=[("pkt_waiting_node", NUM_RX_DMA_BUFFERS)]
)

# --------------------------------------------- #
# Routing table
routing_table_region = FirewallDataStructure(
    type_list=[("fw_routing_table", 1), ("fw_routing_entry", ROUTING_TABLE_CAPACITY)],
    capacity=ROUTING_TABLE_CAPACITY,
)

# --------------------------------------------- #
# Filter rule table
filter_rules_region = FirewallDataStructure(
    type_list=[("fw_rule_table", 1), ("fw_rule", FILTER_RULES_CAPACITY)],
    capacity=FILTER_RULES_CAPACITY,
)

# --------------------------------------------- #
# Filter instance table
filter_instances_region = FirewallDataStructure(
    type_list=[("fw_instances_table", 1), ("fw_instance", FILTER_INSTANCES_CAPACITY)],
    capacity=FILTER_INSTANCES_CAPACITY,
)
