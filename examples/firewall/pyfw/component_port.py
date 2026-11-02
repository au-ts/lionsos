# Copyright 2026, UNSW SPDX-License-Identifier: BSD-2-Clause

from dataclasses import dataclass
from pathlib import Path

from config_structs import NetDriverConfig
from sdfgen import SystemDescription
from pyfw.specs import NetworkDevice


@dataclass
class FirewallPort:
    driver: SystemDescription.ProtectionDomain
    out_dir: str
    driver_config: NetDriverConfig
    device_system: NetworkDevice | None = None

    def connect(self) -> None:
        if self.device_system is not None:
            assert self.device_system.connect()
            self.device_system.serialise_config(self.out_dir)
        Path(self.out_dir, "net_driver.data").write_bytes(self.driver_config.serialise())
