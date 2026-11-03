# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

import argparse
import subprocess
from os import path
from importlib.metadata import version
from sdfgen_helper import copy_elf, update_elf_section

from sdfgen import SystemDescription, Sddf, DeviceTree

assert version("sdfgen").split(".")[1] == "35", "Unexpected sdfgen version"

from typing import List
from config_structs import FwBridgeMaxPorts, NetDriverConfig
from pyfw.memory_layout import (
    resolve_region_sizes,
)
from pyfw.specs import TrackedNet, FirewallMemoryRegion, NetworkDevice, render_system
from pyfw.component_arp import ArpRequester, ArpResponder
from pyfw.component_bridge import Bridge
from pyfw.component_dhcp import DhcpClient, DhcpServer
from pyfw.component_dns import DnsServer
from pyfw.component_filter import Filter
from pyfw.component_icmp import IcmpModule
from pyfw.component_net_virt import NetVirtRx, NetVirtTx
from pyfw.component_port import FirewallPort
from pyfw.component_router import Router
from pyfw.component_webserver import Webserver
from pyfw.component_wifi_link import WifiLink
from pyfw.component_wifi_vm import WifiVm
from pyfw.component_ap_control import ApControl
from pyfw.constants import (
    BuildConstants,
    BOARDS,
    FILTER_ACTION_REJECT,
    supported_protocols,
    dma_buffer_region,
    ethtype_arp,
    arp_eth_opcode_request,
    arp_eth_opcode_response,
    eththype_ip,
    ipv4_proto_udp,
    dhcp_server_port,
    dhcp_client_port,
    dns_server_port,
    dhcp_arp_probe_retries,
    clock_controller_vaddr,
)
from pyfw.component_fw_interface import FirewallInterface

SDF_ProtectionDomain = SystemDescription.ProtectionDomain
SDF_Channel = SystemDescription.Channel

fw_interfaces: List[FirewallInterface] = []

def generate(sdf_file: str, dtb: DeviceTree, wifi_vm_dtb: DeviceTree | None = None) -> None:
    clock_controller = None
    if board.clock_controller is not None:
        paddr, size = board.clock_controller
        clock_controller = SystemDescription.MemoryRegion(
            BuildConstants.sdf(), "clock_controller", size, paddr=paddr
        )
        BuildConstants.sdf().add_mr(clock_controller)

    wifi_enabled = wifi_vm_dtb is not None
    if wifi_enabled:
        assert sum(iface.include_wifi for iface in BuildConstants.interfaces()) == 1, \
            "The WiFi VM requires exactly one interface with include_wifi=True"

    used_ports = set()
    for net_iface in BuildConstants.interfaces():
        num_ports = len(net_iface.ports) + (wifi_enabled and net_iface.include_wifi)
        assert (
            1 <= num_ports <= FwBridgeMaxPorts
        ), f"Interface {net_iface.name} must have between 1 and {FwBridgeMaxPorts} ports"
        for idx in net_iface.ports:
            assert (
                0 <= idx < len(board.ethernet)
            ), f"Ethernet port {idx} is not available on {board.name}"
            assert (
                idx not in used_ports
            ), f"Ethernet port {idx} is assigned more than once"
            used_ports.add(idx)

    wifi_link = None
    wifi_iface = None
    # Create interfaces and component classes
    for net_iface in BuildConstants.interfaces():
        iface = FirewallInterface(net_iface)
        fw_interfaces.append(iface)

        iface.rx_virtualiser = NetVirtRx(iface, None, iface.priorities.rx_virtualiser)
        iface.tx_virtualiser = NetVirtTx(iface, iface.priorities.tx_virtualiser)
        iface.arp_requester = ArpRequester(iface, iface.priorities.arp_requester)
        iface.arp_responder = ArpResponder(iface, iface.priorities.arp_responder)
        iface.bridge = Bridge(iface, iface.priorities.bridge)
        if iface.include_dhcp_server:
            iface.dhcp_server = DhcpServer(iface, iface.priorities.dhcp_server)
        if iface.include_dhcp_client:
            iface.dhcp_client = DhcpClient(iface, iface.priorities.dhcp_client)
        if iface.include_dns_server:
            iface.dns_server = DnsServer(iface, iface.priorities.dns_server)

        iface.filters = {
            protocol:
                Filter(iface.index, protocol, iface.priorities.filters[supported_protocols[protocol]])
            for protocol in supported_protocols.keys()
        }

        iface.rx_dma_region = FirewallMemoryRegion(
            f"rx_dma_region{iface.index}", dma_buffer_region.region_size, physical=True,
        )
        # First mapped data region should be the Rx region for this interface
        # (Easy for the bridge identify it without another config field)
        iface.bridge.map_data(iface.rx_dma_region.mr)

        # No physical device is set up here, and the virtualisers are connected to the bridge acting in place of a single physical device
        iface.net_system = TrackedNet(
            None,
            iface.bridge.pd,
            iface.tx_virtualiser.pd,
            iface.rx_virtualiser.pd,
            iface.rx_dma_region.mr,
            interface_index=iface.index,
        )

        iface.rx_virtualiser._sddf_net = iface.net_system

        if not path.isdir(iface.out_dir):
            assert subprocess.run(["mkdir", iface.out_dir]).returncode == 0

        for port_index, board_index in enumerate(iface.ports):
            driver = SDF_ProtectionDomain(
                f"ethernet_driver{board_index}",
                f"eth_driver{board_index}.elf",
                priority=iface.priorities.ethernet_driver,
                budget=100,
                period=400,
            )
            if clock_controller is not None:
                driver.add_map(
                    SystemDescription.Map(
                        clock_controller,
                        clock_controller_vaddr,
                        perms="rw",
                        cached=False,
                    )
                )
            device = dtb.node(board.ethernet_node_path(board_index))
            assert device is not None
            device_system = NetworkDevice(device, driver)
            driver_rx, driver_tx = iface.bridge.connect_port(
                driver, board.ethernet_rx_trailer_bytes[board_index]
            )
            port = FirewallPort(
                driver=driver,
                out_dir=f"{iface.out_dir}/port{port_index}",
                driver_config=NetDriverConfig(
                    magic="sDDF\x05", # From dep/sddf/include/sddf/network/config.h
                    virt_rx=driver_rx,
                    virt_tx=driver_tx,
                ),
                device_system=device_system,
            )
            iface.fw_ports.append(port)
            if not path.isdir(port.out_dir):
                assert subprocess.run(["mkdir", port.out_dir]).returncode == 0

        if wifi_enabled and iface.include_wifi:
            wifi_iface = iface
            wifi_link = WifiLink(iface.priorities.ethernet_driver)
            driver_rx, driver_tx = iface.bridge.connect_port(wifi_link.pd, rx_trailer_bytes=0)
            port = FirewallPort(
                driver=wifi_link.pd,
                out_dir=f"{iface.out_dir}/port{len(iface.ports)}",
                driver_config=NetDriverConfig(
                    magic="sDDF\x05", virt_rx=driver_rx, virt_tx=driver_tx,
                ),
            )
            iface.fw_ports.append(port)
            if not path.isdir(port.out_dir):
                assert subprocess.run(["mkdir", port.out_dir]).returncode == 0

    router = Router()
    webserver = Webserver()
    icmp_module = IcmpModule()

    # Create timer and serial subsystems
    serial_node = dtb.node(board.serial)
    assert serial_node is not None
    timer_node = dtb.node(board.timer)
    assert timer_node is not None

    timer_driver = SDF_ProtectionDomain("timer_driver", "timer_driver.elf", priority=101)
    timer_system = Sddf.Timer(BuildConstants.sdf(), timer_node, timer_driver)

    # Add global component timer clients
    timer_system.add_client(webserver.pd)

    serial_driver = SDF_ProtectionDomain("serial_driver", "serial_driver.elf", priority=100)
    serial_virt_tx = SDF_ProtectionDomain("serial_virt_tx", "serial_virt_tx.elf", priority=99)
    serial_system = Sddf.Serial(
        BuildConstants.sdf(),
        serial_node,
        serial_driver,
        serial_virt_tx,
        baud_rate=board.baud_rate,
    )

    # Add global component serial clients
    serial_system.add_client(router.pd)
    serial_system.add_client(webserver.pd)
    serial_system.add_client(icmp_module.pd)

    wifi_vm = None
    if wifi_vm_dtb is not None:
        assert clock_controller is not None
        wifi_vm = WifiVm(
            wifi_vm_dtb, host_dtb=dtb, clock_controller=clock_controller
        )

    ap_control = None
    if wifi_vm is not None:
        ap_control = ApControl(wifi_link, wifi_vm, webserver, wifi_iface.index)
        timer_system.add_client(ap_control.pd)

    # Register all PDs to the sdf
    register_pds(timer_driver, serial_driver, serial_virt_tx, router, webserver, icmp_module)

    # Wire per-interface connections for traffic forwarding
    wire_interface_connections(router, serial_system, timer_system)

    # Wire global component connections
    wire_virtualiser_connections()
    wire_icmp_connections(icmp_module, router)
    webserver_lib_sddf_lwip = wire_webserver_connections(webserver, router)

    # Connect sDDF systems and serialize subsystems
    for iface in fw_interfaces:
        for port in iface.fw_ports:
            port.connect()
        assert iface.net_system.connect()
        assert iface.net_system.serialise_config(iface.out_dir)
        iface.bridge.connect_local(iface.net_system)
        for source in fw_interfaces:
            # No issue with mapping the interface's own Rx region again (bridge map function ignores duplicate mappings)
            iface.bridge.map_data(source.rx_dma_region.mr)

    if wifi_link is not None:
        wifi_link.connect_vmm(wifi_vm.pd, wifi_iface.bridge.data_mrs, obj_copy)

    assert serial_system.connect()
    assert serial_system.serialise_config(BuildConstants.output_dir())
    if wifi_vm is not None:
        wifi_vm.connect(obj_copy)
    assert timer_system.connect()
    assert timer_system.serialise_config(BuildConstants.output_dir())
    if ap_control is not None:
        ap_control.connect(obj_copy)

    assert webserver_lib_sddf_lwip.connect()
    assert webserver_lib_sddf_lwip.serialise_config(BuildConstants.output_dir())

    for iface in fw_interfaces:
        for port in iface.fw_ports:
            if port.device_system is not None:
                update_elf_section(
                    obj_copy,
                    port.driver.program_image,
                    "device_resources",
                    f"{port.out_dir}/{port.driver.name}_device_resources.data",
                )
            update_elf_section(
                obj_copy,
                port.driver.program_image,
                "net_driver_config",
                f"{port.out_dir}/net_driver.data",
            )

    embed_dhcp_configs(obj_copy)
    embed_dns_configs(obj_copy)

    # Serialize firewall configs- this implicitly finalises all configs
    serialize_all_fw_configs(router, webserver, icmp_module, obj_copy)

    # Render SDF
    with open(f"{BuildConstants.output_dir()}/{sdf_file}", "w+") as f:
        # Note that interfaces must be passed in the same order as the interface .connect() loop above
        devices = [
            port.device_system for iface in fw_interfaces for port in iface.fw_ports
            if port.device_system is not None
        ]
        f.write(render_system([iface.net_system for iface in fw_interfaces], devices))


def register_pds(
    timer_driver: SDF_ProtectionDomain,
    serial_driver: SDF_ProtectionDomain,
    serial_virt_tx: SDF_ProtectionDomain,
    router: Router,
    webserver: Webserver,
    icmp_module: IcmpModule,
) -> None:
    """Register all PDs with SDF and copy ELFs for per-interface components."""
    for pd in [timer_driver, serial_driver, serial_virt_tx, webserver.pd, icmp_module.pd, router.pd]:
        BuildConstants.sdf().add_pd(pd)

    for iface in fw_interfaces:
        for port in iface.fw_ports:
            BuildConstants.sdf().add_pd(port.driver)
        for component in [
            iface.tx_virtualiser,
            iface.rx_virtualiser,
            iface.arp_requester,
            iface.arp_responder,
            iface.bridge,
        ]:
            copy_elf(component.pd.program_image[:-5], component.pd.program_image[:-5], iface.index)
            BuildConstants.sdf().add_pd(component.pd)

        if iface.include_dhcp_server:
            copy_elf("dhcp_server", "dhcp_server", iface.index)
            BuildConstants.sdf().add_pd(iface.dhcp_server.pd)
        if iface.include_dhcp_client:
            copy_elf("dhcp_client", "dhcp_client", iface.index)
            BuildConstants.sdf().add_pd(iface.dhcp_client.pd)
        if iface.include_dns_server:
            copy_elf("dns_server", "dns_server", iface.index)
            BuildConstants.sdf().add_pd(iface.dns_server.pd)

        for ip_filter in iface.filters.values():
            copy_elf(ip_filter.pd.program_image[:-5], ip_filter.pd.program_image[:-5], iface.index)
            BuildConstants.sdf().add_pd(ip_filter.pd)


def wire_interface_connections(
    router: Router,
    serial_system: Sddf.Serial,
    timer_system: Sddf.Timer,
) -> None:
    """Connect components which are duplicated per network interface"""
    for iface in fw_interfaces:

        # ARP responder receives and transmits net traffic
        iface.rx_virtualiser.add_active_net_client(
            iface.arp_responder, ethtype_arp, arp_eth_opcode_request, tx = True
        )

        # ARP requester receives and transmits net traffic
        iface.rx_virtualiser.add_active_net_client(
            iface.arp_requester, ethtype_arp, arp_eth_opcode_response, tx = True, no_ip = True
        )

        # Router is an ARP requester client
        assert router.interfaces is not None
        router.interfaces[iface.index].arp_queue = iface.arp_requester.add_arp_client(router)

        # Router needs access to the ARP cache
        router.interfaces[iface.index].arp_cache = iface.arp_requester.share_cache(router)

        if iface.include_dhcp_server:
            iface.rx_virtualiser.add_active_net_client(
                iface.dhcp_server,
                eththype_ip,
                ipv4_proto_udp,
                port=dhcp_server_port,
                tx=True,
            )

            iface.dhcp_server.arp_queue = iface.arp_requester.add_arp_client(
                iface.dhcp_server, max_retries=dhcp_arp_probe_retries
            )

        if iface.include_dhcp_client:
            client = iface.dhcp_client
            iface.rx_virtualiser.add_active_net_client(
                client, eththype_ip, ipv4_proto_udp, port=dhcp_client_port, tx=True, no_ip=True,
            )
            client.arp_queue = iface.arp_requester.add_arp_client(
                client, max_retries=dhcp_arp_probe_retries
            )
            client.rx_ch = client.connect_update(iface.rx_virtualiser, iface.rx_virtualiser.update)
            client.router_ch = client.connect_update(router, router.interfaces[iface.index].update)
            client.arp_requester_ch = client.connect_update(iface.arp_requester, iface.arp_requester.update)
            client.arp_responder_ch = client.connect_update(iface.arp_responder, iface.arp_responder.update)
            timer_system.add_client(client.pd)

        if iface.include_dns_server:
            dns = iface.dns_server
            dns.connect_dhcp_server(iface.dhcp_server)
            router.interfaces[iface.index].dns_server = dns.connect_router(router)
            iface.rx_virtualiser.add_active_net_client(
                dns, eththype_ip, ipv4_proto_udp, port=dns_server_port, tx=True, dst_ip=dns.ip,
            )
            timer_system.add_client(dns.pd)

        # DNS replies may enter via any interface
        for dns_iface in fw_interfaces:
            if dns_iface.include_dns_server:
                dns = dns_iface.dns_server
                iface.rx_virtualiser.add_active_net_client(
                    dns, eththype_ip, ipv4_proto_udp, port=dns.forward_port, dst_ip=dns.ip,
                )

        for protocol, ip_filter in iface.filters.items():
            # Filter receives traffic from the Rx virtualiser
            iface.rx_virtualiser.add_active_net_client(ip_filter, eththype_ip, protocol)

            # Filter transmits traffic to the router
            assert router.interfaces[iface.index].filters is not None
            router.interfaces[iface.index].filters.append(
                ip_filter.connect_router(router)
            )
            if iface.include_dhcp_client:
                iface.dhcp_client.filter_chs.append(
                    iface.dhcp_client.connect_update(ip_filter, ip_filter.update)
                )

        # Router needs access to the Rx DMA region
        router.interfaces[iface.index].data = iface.rx_dma_region.map(router.pd, "rw")

        # Router returns dropped packets to the Rx virtualiser
        router.interfaces[iface.index].rx_free = iface.rx_virtualiser.add_free_fw_client(router)

        # Router transmits packets to the Tx virtualiser
        router.interfaces[iface.index].tx_active = iface.tx_virtualiser.add_active_fw_client(router)

        # Add serial clients
        serial_system.add_client(iface.arp_responder.pd)
        serial_system.add_client(iface.arp_requester.pd)

        # Add timer clients
        timer_system.add_client(iface.arp_requester.pd)
        timer_system.add_client(iface.bridge.pd)
        if iface.include_dhcp_server:
            timer_system.add_client(iface.dhcp_server.pd)


def wire_virtualiser_connections() -> None:
    """Wire Rx DMA region access and DMA buffer return queues between virtualisers."""

    for tx_virtualiser in (interface.tx_virtualiser for interface in fw_interfaces):
        for interface in fw_interfaces:
            # Tx virtualiser returns freed packets to the Rx virtualiser
            free_conn = interface.rx_virtualiser.add_free_fw_client(tx_virtualiser)
            tx_virtualiser.add_free_fw_client(free_conn, interface.rx_dma_region, interface.index)

def wire_icmp_connections(
    icmp_module: IcmpModule,
    router: Router,
) -> None:
    """Wire ICMP module connections."""
    for iface in fw_interfaces:
        iface.net_system.add_client_with_copier(icmp_module.pd, rx=False)
        if iface.include_dhcp_client:
            iface.dhcp_client.icmp_ch = iface.dhcp_client.connect_update(
                icmp_module, icmp_module.interfaces[iface.index].update
            )

        # ICMP module needs to be connected to all filters supporting the reject action
        for ip_filter in iface.filters.values():
            assert ip_filter.webserver is not None
            assert ip_filter.webserver.actions is not None
            ip_filter.icmp_module = icmp_module.connect_filter(ip_filter,
                                                               iface.index,
                                                               ip_filter.webserver.actions[FILTER_ACTION_REJECT - 1])

    router.icmp_module = icmp_module.connect_router(router)

def wire_webserver_connections(
    webserver: Webserver,
    router: Router,
) -> Sddf.Lwip:

    tx_interface = fw_interfaces[BuildConstants.webserver_tx_interface_idx()]

    # Webserver is a transmit net client
    tx_interface.net_system.add_client_with_copier(webserver.pd, rx=False)

    # Webserver uses lib sDDF LWIP
    webserver_lib_sddf_lwip = Sddf.Lwip(BuildConstants.sdf(), tx_interface.net_system._net, webserver.pd)

    # Webserver is an ARP client of its output interface
    webserver.arp_queue = tx_interface.arp_requester.add_arp_client(webserver)

    # Connect Webserver and router
    webserver.router = router.connect_webserver(webserver)

    for iface in fw_interfaces:
        # Webserver needs access to the Rx DMA region
        assert webserver.interfaces is not None
        webserver.interfaces[iface.index].data = iface.rx_dma_region.map(webserver.pd, "rw")

        # Webserver returns buffers to the Rx virtualiser
        webserver.interfaces[iface.index].rx_free = iface.rx_virtualiser.add_free_fw_client(webserver)

        # Webserver observes DHCP leases through a read-only mapping
        if iface.include_dhcp_server:
            dhcp = iface.dhcp_server
            webserver.interfaces[iface.index].lease_table = dhcp.share_lease_table(webserver)
            webserver.interfaces[iface.index].lease_table_capacity = dhcp.lease_table_capacity
            webserver.interfaces[iface.index].lease_pool_start = dhcp.pool_start
            webserver.interfaces[iface.index].lease_pool_size = dhcp.pool_size

        # Webserver needs to be connected to all filters
        for ip_filter in iface.filters.values():
            assert webserver.interfaces[iface.index].filters is not None
            webserver.interfaces[iface.index].filters.append(
                ip_filter.connect_webserver(webserver)
            )

    return webserver_lib_sddf_lwip

def embed_dhcp_configs(obj_copy_path: str) -> None:
    """Embed sDDF resources for the configured DHCP clients and servers."""
    for iface in fw_interfaces:
        components = []
        if iface.include_dhcp_server:
            components.append(iface.dhcp_server)
        if iface.include_dhcp_client:
            components.append(iface.dhcp_client)
        for dhcp in components:
            for section, data_path in (
                ("net_client_config", f"{iface.out_dir}/net_client_{dhcp.name}.data"),
                ("timer_client_config", f"{BuildConstants.output_dir()}/timer_client_{dhcp.name}.data"),
            ):
                update_elf_section(obj_copy_path, dhcp.pd.program_image, section, data_path)


def embed_dns_configs(obj_copy_path: str) -> None:
    """Embed sDDF resources only for DNS servers present in this system."""
    for iface in fw_interfaces:
        if not iface.include_dns_server:
            continue
        dns = iface.dns_server
        for rx_iface in fw_interfaces:
            update_elf_section(
                obj_copy_path, dns.pd.program_image, f"net_config_{rx_iface.index}",
                f"{rx_iface.out_dir}/net_client_{dns.name}.data",
            )
        update_elf_section(
            obj_copy_path, dns.pd.program_image, "timer_client_config",
            f"{BuildConstants.output_dir()}/timer_client_{dns.name}.data",
        )


def serialize_all_fw_configs(
    router: Router,
    webserver: Webserver,
    icmp_module: IcmpModule,
    obj_copy_path: str,
) -> None:
    """Serialize configs to data files and update ELF sections."""
    for iface in fw_interfaces:
        for component in iface.all_components():
            data_path = f"{iface.out_dir}/firewall_config_{component.name}.data"
            with open(data_path, "wb+") as f:
                f.write(component.serialise())
            update_elf_section(obj_copy_path, component.pd.program_image, component.section_name, data_path)

    # Router
    data_path = f"{BuildConstants.output_dir()}/firewall_config_routing.data"
    with open(data_path, "wb+") as f:
        f.write(router.serialise())
    update_elf_section(obj_copy_path, router.pd.program_image, router.section_name, data_path)

    # Webserver
    data_path = f"{BuildConstants.output_dir()}/firewall_config_webserver.data"
    with open(data_path, "wb+") as f:
        f.write(webserver.serialise())
    update_elf_section(obj_copy_path, webserver.pd.program_image, webserver.section_name, data_path)

    # ICMP module
    data_path = f"{BuildConstants.output_dir()}/firewall_icmp_module_config.data"
    with open(data_path, "wb+") as f:
        f.write(icmp_module.serialise())
    update_elf_section(obj_copy_path, icmp_module.pd.program_image, icmp_module.section_name, data_path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--dtb", required=True)
    parser.add_argument("--sddf", required=True)
    parser.add_argument("--board", required=True, choices=[b.name for b in BOARDS])
    parser.add_argument("--output", required=True)
    parser.add_argument("--sdf", required=True)
    parser.add_argument("--objcopy", required=True)
    parser.add_argument("--objdump", required=True)
    parser.add_argument("--num_interfaces", required=True)
    parser.add_argument("--wifi-vm-dtb")
    args = parser.parse_args()

    board = next(filter(lambda b: b.name == args.board, BOARDS))

    BuildConstants.set_output_dir(args.output)
    BuildConstants.set_sdf(SystemDescription(board.arch, board.paddr_top))
    BuildConstants.set_num_interfaces(int(args.num_interfaces))

    sddf = Sddf(args.sddf)

    global obj_copy
    obj_copy = args.objcopy

    with open(args.dtb, "rb") as f:
        dtb = DeviceTree(f.read())

    wifi_vm_dtb = None
    if args.wifi_vm_dtb is not None:
        if board.name != "rock3b":
            parser.error("--wifi-vm-dtb requires --board rock3b")
        with open(args.wifi_vm_dtb, "rb") as f:
            wifi_vm_dtb = DeviceTree(f.read())

    resolve_region_sizes()

    generate(args.sdf, dtb, wifi_vm_dtb)
