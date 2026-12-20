# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from enum import Enum
from pyfw.interface_config import FwInterfaceConfig, FwNatConfig
from pyfw.util import FwRuleConfigStruct, FwRoutingEntryFactory

### ----------------------------------------------------------------------- ###
### Routing Configuration ###
### ----------------------------------------------------------------------- ###

# Initial routes, in addition to the direct routes for hosts on each interface's subnet
initial_routes: list[FwRoutingEntryFactory] = []

### ----------------------------------------------------------------------- ###
### Filtering Configuration ###
### ----------------------------------------------------------------------- ###

# IP protocols the firewall can currently filter
supported_protocols = {0x01: "icmp", 0x06: "tcp", 0x11: "udp"}


# All possible actions that filters can apply
class FilterActions(Enum):
    INVALID = 0
    # Traffic can pass through the firewall
    ALLOW = 1
    # Traffic is dropped
    DROP = 2
    # Traffic is dropped and an ICMP reject packet is sent
    REJECT = 3
    # Traffic is permitted, as well as any return traffic
    CONNECT = 4


# Actions supported by each IP filter
supported_filter_actions = {
    0x01: (
        FilterActions.ALLOW,
        FilterActions.DROP,
        FilterActions.CONNECT,
        FilterActions.REJECT,
    ),
    0x06: (FilterActions.ALLOW, FilterActions.DROP, FilterActions.CONNECT),
    0x11: (
        FilterActions.ALLOW,
        FilterActions.DROP,
        FilterActions.CONNECT,
        FilterActions.REJECT,
    ),
}


### ----------------------------------------------------------------------- ###
### Network interface and system configuration ###
### ----------------------------------------------------------------------- ###

# Highest priority firewall interface component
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
            0x01: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
        },
        nat_config=FwNatConfig(
            enabled=True, protocol_base_port=[(0x06, 32768), (0x11, 33280)]
        ),
    ),
    FwInterfaceConfig(
        name="internal0",
        board_ethernet_idx=1,
        ip="192.168.1.1",
        mac=(0x00, 0x01, 0xC0, 0x39, 0xD5, 0x10),
        subnet_bits=24,
        iface_priority=1,
        filter_config={
            0x01: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
        },
        nat_config=FwNatConfig(
            enabled=False, protocol_base_port=[(0x06, 33792), (0x11, 34304)]
        ),
    ),
    FwInterfaceConfig(
        name="internal1",
        board_ethernet_idx=2,
        ip="10.0.2.1",
        mac=(0x00, 0x01, 0xC0, 0x39, 0xD5, 0x12),
        subnet_bits=24,
        iface_priority=0,
        filter_config={
            0x01: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x06: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
            0x11: [FwRuleConfigStruct(FilterActions.ALLOW, default=True)],
        },
        nat_config=FwNatConfig(
            enabled=False, protocol_base_port=[(0x06, 34816), (0x11, 35328)]
        ),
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

# NAT port range limits
NAT_BASE_PORT_MIN = 1024
NAT_BASE_PORT_MAX = 65535

### ----------------------------------------------------------------------- ###
### Data structure capacities ###
### ----------------------------------------------------------------------- ###

# Number of Rx DMA buffers per network interface
NUM_RX_DMA_BUFFERS = 512

# Capacity of the ARP request and response queues
ARP_QUEUE_CAPACITY = 512

# Number of entries that can be stored in the ARP entry cache
ARP_CACHE_CAPACITY = 512

# Capacity of ICMP request queues
ICMP_REQ_QUEUE_CAPACITY = 128

# Number of routes that can be stored in the routing table
ROUTING_TABLE_CAPACITY = 256

# Number of filtering rules each filter can apply
FILTER_RULES_CAPACITY = 256

# Number of connections each filter can track simultaneously
FILTER_INSTANCES_CAPACITY = 256

# Number of NAT port mappings in each port mapping table
NAT_PORT_TABLE_CAPACITY = 512
