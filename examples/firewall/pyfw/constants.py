# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from enum import Enum

from pyfw.interface_config import FwInterfaceConfig

from pyfw.util import FwRuleConfigStruct, FwRoutingEntryFactory

### ----------------------------------------------------------------------- ###
### Routing Configuration ###
### ----------------------------------------------------------------------- ###

# Initial routes, in addition to the direct routes for hosts on each interface's subnet
initial_routes: tuple[FwRoutingEntryFactory] = ()

### ----------------------------------------------------------------------- ###
### Filtering Configuration ###
### ----------------------------------------------------------------------- ###

supported_protocols = {0x01: "icmp", 0x06: "tcp", 0x11: "udp"}


class filter_actions(Enum):
    INVALID = 0
    ALLOW = 1
    DROP = 2
    REJECT = 3
    CONNECT = 4


supported_filter_actions = {
    0x01: (
        filter_actions.ALLOW,
        filter_actions.DROP,
        filter_actions.CONNECT,
        filter_actions.REJECT,
    ),
    0x06: (filter_actions.ALLOW, filter_actions.DROP, filter_actions.CONNECT),
    0x11: (
        filter_actions.ALLOW,
        filter_actions.DROP,
        filter_actions.CONNECT,
        filter_actions.REJECT,
    ),
}


### ----------------------------------------------------------------------- ###
### Network interface and system configuration
### ----------------------------------------------------------------------- ###

# Highest priority firewall component
MAX_PRIORITY_FIREWALL_PD = 150

# Network interface configuration
interfaces = [
    FwInterfaceConfig(
        name="external",
        board_ethernet_idx=0,
        ip="172.16.2.1",
        mac=(0x00, 0x01, 0xC0, 0x39, 0xD5, 0x18),
        subnet_bits=16,
        iface_priority=2,
        filter_config={
            0x01: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
        },
    ),
    FwInterfaceConfig(
        name="internal0",
        board_ethernet_idx=1,
        ip="192.168.1.1",
        mac=(0x00, 0x01, 0xC0, 0x39, 0xD5, 0x10),
        subnet_bits=24,
        iface_priority=1,
        filter_config={
            0x01: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
        },
    ),
    FwInterfaceConfig(
        name="internal1",
        board_ethernet_idx=2,
        ip="10.0.2.1",
        mac=(0x00, 0x01, 0xC0, 0x39, 0xD5, 0x12),
        subnet_bits=24,
        iface_priority=0,
        filter_config={
            0x01: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(filter_actions.ALLOW, default=True)],
        },
    ),
]

# TODO: Currently the webserver can only transmit out one interface
WEBSERVER_TX_IFACE_IDX = 1

### ----------------------------------------------------------------------- ###
### Network constants ###
### ----------------------------------------------------------------------- ###

# Ethernet types
ETH_TYPE_IP = 0x0800
ETH_TYPE_ARP = 0x0806

# Ethernet ARP opcodes
ARP_ETH_OPCODE_REQ = 1
ARP_ETH_OPCODE_RES = 2

### ----------------------------------------------------------------------- ###
### Data structure capacities ###
### ----------------------------------------------------------------------- ###

# Number of Rx DMA buffers per network interface
NUM_RX_DMA_BUFFERS = 512

# Capacity of the ARP request and response queues
ARP_QUEUE_CAPACITY = 512
ARP_CACHE_CAPACITY = 512

ICMP_REQ_QUEUE_CAPACITY = 128

ROUTING_TABLE_CAPACITY = 256

FILTER_RULES_CAPACITY = 256
FILTER_INSTANCES_CAPACITY = 256
