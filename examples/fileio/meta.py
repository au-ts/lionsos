# Copyright 2025, UNSW
# SPDX-License-Identifier: BSD-2-Clause
import argparse

from acacia import DeviceTreeBlob, ProtectionDomain, System
from acacia_sddf import BOARDS, sDDFBlk, sDDFSerial, sDDFTimer

from acacia_lionsos import Fat


def generate(sdf_path: str, output_dir: str):
    timer_system = sDDFTimer(
        sdf,
        board.timer.compatible,
        board.timer.node_path,
        driver_prio=254,
    )

    serial_system = sDDFSerial(
        sdf,
        board.serial.compatible,
        board.serial.node_path,
        driver_prio=100,
        virt_tx_prio=99,
        virt_rx_prio=99,
        allow_rx=True,
    )

    blk_system = sDDFBlk(
        sdf,
        board.blk.compatible,
        board.blk.node_path,
        driver_prio=200,
        virt_prio=199,
    )

    micropython = ProtectionDomain(
        sdf, "micropython", "micropython.elf", priority=1, stack_size=0x10000
    )

    serial_system.add_client(micropython)
    timer_system.add_client(micropython)

    Fat(
        sdf,
        micropython,
        blk=blk_system,
        partition=board.partition,
        prio=96,
    )

    if board.name == "maaxboard":
        timer_system.add_client(blk_system.driver)

    sdf.make_config_structs()
    sdf.write_xml_file(f"{output_dir}/{sdf_path}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--dtb", required=True)
    parser.add_argument("--board", required=True, choices=[b.name for b in BOARDS])
    parser.add_argument("--output", required=True)
    parser.add_argument("--sdf", required=True)

    args = parser.parse_args()

    board = next(filter(lambda b: b.name == args.board, BOARDS))

    dtb = DeviceTreeBlob(args.dtb)
    sdf = System(board.arch, board.paddr_top, dtb)

    generate(args.sdf, args.output)
