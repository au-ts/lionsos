# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

import argparse

from acacia import (
    DeviceTreeBlob,
    System,
)

from pyfw.firewall import Firewall

from dep.sddf.acacia_sddf import BOARDS, sDDFSerial, sDDFTimer


def generate(sdf_file: str, output_dir: str) -> None:

    # Create timer and serial subsystems
    timer = sDDFTimer(
        sdf, dev_compatible=board.timer.compatible, dev_dt_path=board.timer.node_path
    )

    serial = sDDFSerial(
        sdf,
        dev_compatible=board.serial.compatible,
        dev_dt_path=board.serial.node_path,
        driver_prio=201,
        virt_tx_prio=200,
        allow_rx=False,
        enable_color=True,
        baud_rate=board.baud_rate if board.baud_rate else 115200,
    )

    # Create the firewall
    Firewall(sdf, board, timer, serial)

    out_file = f"{output_dir}/{sdf_file}"
    sdf.write_xml_and_config(out_file)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--dtb", required=True)
    parser.add_argument("--sddf", required=True)
    parser.add_argument("--board", required=True, choices=[b.name for b in BOARDS])
    parser.add_argument("--output", required=True)
    parser.add_argument("--sdf", required=True)

    args = parser.parse_args()

    board = next(filter(lambda b: b.name == args.board, BOARDS))
    dtb = DeviceTreeBlob(args.dtb)
    sdf = System(board.arch, board.paddr_top, dtb)

    generate(args.sdf, args.output)
