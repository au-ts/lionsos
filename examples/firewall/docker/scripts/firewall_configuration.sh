#!/usr/bin/env bash

# Copyright 2025, UNSW
# SPDX-License-Identifier: BSD-2-Clause

# -- Variables for configuring docker and the firewall -- #

# Docker image name
export DOCKER_IMAGE="firewall_ubuntu"

# Docker container name
export DOCKER_CONTAINER="firewall_container"

# Path to LionsOS repo
export LIONSOS_REPO=

# Host ssh port to container
export HOST_SSH_PORT=2222

# Host ssh public key
export HOST_SSH_PUB_KEY=

# Path to host identity
export HOST_KEY_PATH=

# Host http port to container
export HOST_HTTP_PORT=8080

# -------------- Firewall Network Config -------------- #

# MAC addresses of the firewall's interfaces
export FW_MAC=("00:01:c0:39:d5:18" "00:01:c0:39:d5:10" "00:01:c0:39:d5:12")

# Static addresses, or the address reserved for the DHCP WAN client
export FW_IP=(172.16.2.1 192.168.1.1 10.0.2.1)

# IP address of firewall interface to reach the webserver
export FW_WEBSERVER_IP=192.168.1.1

# Network bits of the firewall's subnets
export FW_SUBNET=(16 24 24)

# Firewall subnet broadcast addresses
export BROADCAST_IP=(172.16.255.255 192.168.1.255 10.0.2.255)

# IP addresses of the root task in each subnet
export ROOT_IP=(172.16.2.2 192.168.1.2 10.0.2.2)

# IP addresses of the testing hosts in each subnet
export HOST_IP=(172.16.2.200 192.168.1.50 10.0.2.100)

# Non-existent host IP addresses
export BAD_HOST_IP=(172.16.2.201 192.168.1.51 10.0.2.101)

# Non-existent net IP addresses
export BAD_NET_IP=(173.16.2.201 193.168.1.51 10.0.3.101)

# Match FIREWALL_INTERFACE_COUNT
export FW_INTERFACE_COUNT="${FW_INTERFACE_COUNT:-2}"

# Physical Ethernet ports belonging to each logical interface, matching pyfw/constants.py
export FW_PORT_INTERFACE=(0 1 1)
case "${FW_INTERFACE_COUNT}" in
    2) ;;
    3) FW_PORT_INTERFACE+=(2) ;;
    *) echo "FW_INTERFACE_COUNT must be 2 or 3" >&2; return 1 ;;
esac

# Set to 0 if you don't want DHCP client on WAN
export FW_WAN_DHCP="${FW_WAN_DHCP:-1}"
export FW_WAN_LEASE_TIME="${FW_WAN_LEASE_TIME:-1h}"
export FW_WAN_DNS="${FW_WAN_DNS:-1.1.1.1}"
