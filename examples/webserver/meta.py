# Copyright 2025, UNSW
# SPDX-License-Identifier: BSD-2-Clause
import argparse

from acacia import DeviceTreeBlob, ProtectionDomain, SchedulingProperties, System
from acacia_lionsos import Nfs
from acacia_sddf import BOARDS, sDDFEthernet, sDDFLWIP, sDDFSerial, sDDFTimer


def generate(sdf_path: str, output_dir: str):
    timer = sDDFTimer(
        sdf,
        board.timer.compatible,
        board.timer.node_path,
        driver_prio=101,
    )

    serial = sDDFSerial(
        sdf,
        board.serial.compatible,
        board.serial.node_path,
        driver_prio=100,
        virt_tx_prio=99,
        allow_rx=False,
    )

    ethernet = sDDFEthernet(
        sdf,
        board.ethernet.compatible,
        board.ethernet.node_path,
        driver_prio=101,
        virt_tx_prio=100,
        virt_rx_prio=99,
    )

    micropython = ProtectionDomain(
        sdf,
        "micropython",
        "micropython.elf",
        scheduling=SchedulingProperties(priority=1, budget=20000),
        stack_size=0x10000,
    )
    micropython_net_copier = ProtectionDomain(
        sdf,
        "micropython_net_copier",
        "network_copy_micropython.elf",
        scheduling=SchedulingProperties(priority=97, budget=20000),
    )

    serial.add_client(micropython)
    timer.add_client(micropython)
    ethernet.add_client(micropython, copier=micropython_net_copier)
    # add LWIPs. Don't need to store subsystem object, it registers with Acacia at init
    sDDFLWIP(ethernet, micropython)

    nfs_net_copier = ProtectionDomain(
        sdf,
        "nfs_net_copier",
        "network_copy_nfs.elf",
        scheduling=SchedulingProperties(priority=97, budget=20000),
    )

    Nfs(
        sdf,
        micropython,
        ethernet,
        nfs_net_copier,
        serial,
        timer,
        args.nfs_server,
        args.nfs_dir,
        prio=96,
    )

    sdf.make_config_structs()
    sdf.write_xml_file(f"{output_dir}/{sdf_path}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--dtb", required=True)
    parser.add_argument("--board", required=True, choices=[b.name for b in BOARDS])
    parser.add_argument("--output", required=True)
    parser.add_argument("--sdf", required=True)
    parser.add_argument("--nfs-server", required=True)
    parser.add_argument("--nfs-dir", required=True)

    args = parser.parse_args()

    board = next(filter(lambda b: b.name == args.board, BOARDS))

    dtb = DeviceTreeBlob(args.dtb)
    sdf = System(board.arch, board.paddr_top, dtb)

    generate(args.sdf, args.output)
