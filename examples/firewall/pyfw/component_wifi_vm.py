# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from sdfgen import DeviceTree, Sddf, SystemDescription, Vmm
from sdfgen_helper import update_elf_section
from pyfw.constants import BuildConstants


Irq = SystemDescription.IrqConventional

# Extra register regions the PCIe controller needs on the ROCK 3B.
PCIE_REGIONS = (
    ("wifi_vm_pcie_io", 0xf4100000, 0x00100000),
    ("wifi_vm_pcie_mmio", 0xf4200000, 0x01e00000),
    ("wifi_vm_pcie_prefetchable", 0x300000000, 0x40000000),
    ("wifi_vm_pmugrf", 0xfdc20000, 0x00010000),
    ("wifi_vm_pipegrf", 0xfdc50000, 0x00001000),
    ("wifi_vm_grf", 0xfdc60000, 0x00010000),
    ("wifi_vm_pipe_phy_grf2", 0xfdc90000, 0x00001000),
    ("wifi_vm_pmucru", 0xfdd00000, 0x00001000),
    ("wifi_vm_pmu", 0xfdd90000, 0x00001000),
    ("wifi_vm_pipe_qos", 0xfe190000, 0x00001000),
)

PCIE_IRQS = (
    (107, Irq.Trigger.LEVEL),  # PCIe sys
    (106, Irq.Trigger.LEVEL),  # PCIe pmc
    (105, Irq.Trigger.LEVEL),  # PCIe msg
    (104, Irq.Trigger.EDGE),   # PCIe legacy INTx
    (103, Irq.Trigger.LEVEL),  # PCIe err
    (65, Irq.Trigger.LEVEL),   # GPIO0 reference-clock enable
    (68, Irq.Trigger.LEVEL),   # GPIO3 endpoint reset
)


class WifiVm:
    def __init__(
        self,
        dtb: DeviceTree,
        serial: Sddf.Serial,
        *,
        host_dtb: DeviceTree,
        clock_controller: SystemDescription.MemoryRegion,
    ) -> None:
        sdf = BuildConstants.sdf()
        self.pd = SystemDescription.ProtectionDomain(
            "wifi_vm",
            "wifi_vm.elf",
            priority=100,
            budget=1000,
            period=10000,
        )
        self.vm = SystemDescription.VirtualMachine(
            "wifi_linux",
            [SystemDescription.VirtualMachine.Vcpu(id=0)],
            priority=0,
        )
        self.system = Vmm(sdf, self.pd, self.vm, dtb, one_to_one_ram=True)
        for node_path in (
            "pcie@fe260000",
            "phy@fe840000",
            "pinctrl/gpio@fdd60000",
            "pinctrl/gpio@fe760000",
        ):
            node = host_dtb.node(node_path)
            if node is None:
                raise RuntimeError(f"Missing WiFi VM PCIe dependency: {node_path}")
            # The PCIe legacy interrupt is edge triggered, so set up the IRQs below.
            self.system.add_passthrough_device(node, irqs=[])

        for name, paddr, size in PCIE_REGIONS:
            region = SystemDescription.MemoryRegion(sdf, name, size, paddr=paddr)
            sdf.add_mr(region)
            self.vm.add_map(
                SystemDescription.Map(region, paddr, perms="rw", cached=False)
            )
        self.vm.add_map(
            SystemDescription.Map(clock_controller, 0xfdd20000, perms="rw", cached=False)
        )
        for irq, trigger in PCIE_IRQS:
            if not self.system.add_passthrough_irq(Irq(irq, trigger=trigger)):
                raise RuntimeError(f"Failed to assign WiFi VM IRQ {irq}")

        sdf.add_pd(self.pd)
        serial.add_client(self.pd)

    def connect(self, objcopy: str) -> None:
        output = BuildConstants.output_dir()
        if not self.system.connect() or not self.system.serialise_config(output):
            raise RuntimeError("Failed to configure the WiFi VM")
        for section, filename in (
            ("vmm_config", "vmm_wifi_vm.data"),
            ("serial_client_config", "serial_client_wifi_vm.data"),
        ):
            update_elf_section(
                objcopy, self.pd.program_image, section, f"{output}/{filename}"
            )
