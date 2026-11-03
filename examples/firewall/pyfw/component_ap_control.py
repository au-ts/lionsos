# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

from pathlib import Path

from config_structs import FwApControlConfig, FwApTransportConfig
from sdfgen import SystemDescription
from sdfgen_helper import update_elf_section

from pyfw.component_base import Component
from pyfw.component_webserver import Webserver
from pyfw.component_wifi_link import WifiLink
from pyfw.component_wifi_vm import WifiVm
from pyfw.constants import BuildConstants
from pyfw.specs import FirewallMemoryRegion


class ApControl(Component, FwApControlConfig):
    def __init__(self, wifi_link: WifiLink, wifi_vm: WifiVm, webserver: Webserver, interface: int) -> None:
        super().__init__("ap_control", "ap_control.elf", 2, budget=1000, period=10000, stack_size=0x8000)
        sdf = BuildConstants.sdf()
        self.vm = wifi_vm.pd

        web = SystemDescription.Channel(webserver.pd, self.pd, pp_a=True, notify_a=False, notify_b=False)
        link = SystemDescription.Channel(self.pd, wifi_link.pd, pp_a=True, notify_a=False, notify_b=False)
        console = SystemDescription.Channel(self.pd, self.vm)
        sdf.add_channel(web)
        sdf.add_channel(link)
        sdf.add_channel(console)

        state = FirewallMemoryRegion("ap_state", 0x1000)
        wifi_link.control_ch = link.pd_b_id
        webserver.wifi_enabled = True
        webserver.ap_control_ch = web.pd_a_id
        webserver.wifi_interface = interface
        webserver.ap_state = state.map(webserver.pd, "r")
        webserver.wifi_link_stats = wifi_link.stats_region.map(webserver.pd, "r")

        request_queue = FirewallMemoryRegion("ap_to_vm_queue", 0x1000)
        requests = FirewallMemoryRegion("ap_to_vm_data", 0x1000)
        reply_queue = FirewallMemoryRegion("vm_to_ap_queue", 0x1000)
        replies = FirewallMemoryRegion("vm_to_ap_data", 0x1000)
        FwApControlConfig.__init__(
            self,
            webserver_ch=web.pd_b_id,
            link_ch=link.pd_a_id,
            state=state.map(self.pd),
            transport=FwApTransportConfig(
                tx_queue=request_queue.map(self.pd), tx_data=requests.map(self.pd),
                rx_queue=reply_queue.map(self.pd), rx_data=replies.map(self.pd, "r"),
                ch=console.pd_a_id,
            ),
        )
        self.vm_transport = FwApTransportConfig(
            rx_queue=request_queue.map(self.vm), rx_data=requests.map(self.vm, "r"),
            tx_queue=reply_queue.map(self.vm), tx_data=replies.map(self.vm),
            ch=console.pd_b_id,
        )
        sdf.add_pd(self.pd)

    def connect(self, objcopy: str) -> None:
        output = Path(BuildConstants.output_dir())
        for pd, config, filename in (
            (self.pd, self, "ap_control.data"),
            (self.vm, self.vm_transport, "ap_transport.data"),
        ):
            path = output / filename
            path.write_bytes(config.serialise())
            update_elf_section(objcopy, pd.program_image, config.section_name, str(path))
        update_elf_section(
            objcopy, self.pd.program_image, "timer_client_config", str(output / "timer_client_ap_control.data")
        )

    def finalise_config(self) -> None:
        pass
