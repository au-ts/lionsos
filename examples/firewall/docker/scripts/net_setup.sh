#!/usr/bin/env bash

# Copyright 2025, UNSW
# SPDX-License-Identifier: BSD-2-Clause

# -- Container script for setting up the network -- #
source /mnt/lionsOS/examples/firewall/docker/scripts/firewall_configuration.sh

for ((idx = 0; idx < "${FW_INTERFACE_COUNT}"; idx++)); do

    # Create bridges to connect namespaces to taps
    ip link add "br${idx}" type bridge
    ip link set "br${idx}" up
    ip addr add "${ROOT_IP[idx]}/${FW_SUBNET[idx]}" dev "br${idx}"

    # Create namespaces
    ip netns add "namespace${idx}"

    # Create veths to connect namespaces to bridges
    ip link add "br-namespace${idx}" type veth peer name "namespace-br${idx}"

    # Attach veth to namespaces and bridges
    ip link set "namespace-br${idx}" netns "namespace${idx}"
    ip link set "br-namespace${idx}" master "br${idx}"

    # Assign ip address on the namespace side of the veths
    ip -n "namespace${idx}" addr add "${HOST_IP[idx]}/${FW_SUBNET[idx]}" dev "namespace-br${idx}"

    # Set the veth interfaces to up
    ip -n "namespace${idx}" link set "namespace-br${idx}" up
    ip link set "br-namespace${idx}" up

    # This also supplies the WAN test host's return route to the LANs (there is no NAT...)
    ip -n "namespace${idx}" route add default via "${FW_IP[idx]}"
done

# TODO: Is this sound?
# Note: Do not join physical ports to the same host bridge if they are bridged by the firewall (will create a layer-2 loop)
primary_port=()
for port in "${!FW_PORT_INTERFACE[@]}"; do
    interface=${FW_PORT_INTERFACE[port]}
    bridge="br${interface}"
    if [ -n "${primary_port[interface]}" ]; then
        bridge="br${interface}_port${port}"
        ip link add "${bridge}" type bridge
        ip link set "${bridge}" up
    fi
    primary_port[interface]=yes
    # Disable bridge/VLAN filtering
    ip link set dev "${bridge}" type bridge stp_state 0 vlan_filtering 0
    ip tuntap add dev "tap${port}" mode tap user "$(id -u)"
    ip link set "tap${port}" master "${bridge}"
    ip link set "tap${port}" up
done

sysctl -w net.bridge.bridge-nf-call-iptables=0

# Set up a DHCP server for the WAN interface and make a static lease for it
if [ "${FW_WAN_DHCP}" = 1 ]; then
    mkdir -p /run/firewall-wan
    dnsmasq --conf-file=/dev/null --port=0 --interface=br0 --bind-interfaces \
        --dhcp-authoritative \
        --dhcp-range="${FW_IP[0]},${FW_IP[0]},${FW_WAN_LEASE_TIME}" \
        --dhcp-host="${FW_MAC[0]},${FW_IP[0]}" \
        --dhcp-option="option:router,${ROOT_IP[0]}" \
        --dhcp-option="option:dns-server,${FW_WAN_DNS}" \
        --dhcp-leasefile=/run/firewall-wan/dnsmasq.leases \
        --pid-file=/run/firewall-wan/dnsmasq.pid \
        --log-dhcp --log-facility=/run/firewall-wan/dnsmasq.log
fi
