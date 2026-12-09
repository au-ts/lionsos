# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause

from dataclasses import dataclass
from typing import List, Optional

from acacia import (Channel, ConfigStruct, Map, MemoryRegion, ProtectionDomain,
                    Subsystem, SubsystemBuildError, System, build_hook)
from acacia_sddf.blk import sDDFBlk
from acacia_sddf.ipstacks import sDDFLWIP
from acacia_sddf.net import sDDFEthernet, sDDFMAC
from acacia_sddf.sddf import RegionResourceFactory
from acacia_sddf.serial import sDDFSerial
from acacia_sddf.timer import sDDFTimer

FS_PROTOCOL_MAGIC = "LionsOS" + chr(0x1)
NFS_PROTOCOL_MAGIC = "LionsOS" + chr(0x2)

FS_DATA_SIZE = 1024 * 1024 * 64
# TODO: do the queue sizes need to be the same?
FS_COMMAND_QUEUE_SIZE = 0x8000
FS_COMPLETION_QUEUE_SIZE = 0x8000
FS_QUEUE_LEN = 512

FAT_WORKER_THREAD_STACK_SIZE = 0x40000

# webserver/kitty previously set this but done here now because
# this is where the server PD is created
NFS_STACK_SIZE = 0x10000


@dataclass(frozen=True)
class _FsConnectionResource:
    command_queue: Map
    completion_queue: Map
    share: Map
    ch_id: int

    def to_config_struct(self) -> ConfigStruct:
        return ConfigStruct(
            {
                "command_queue": RegionResourceFactory(self.command_queue),
                "completion_queue": RegionResourceFactory(self.completion_queue),
                "share": RegionResourceFactory(self.share),
                # TODO: currently unused in the FS implementation
                "queue_len": FS_QUEUE_LEN,
                "id": self.ch_id,
            },
            type_name="fs_connection_resource_t",
        )


class FileSystem(Subsystem):
    """
    Abstract base class for LionsOS file system subsystems.

    Connects a file system PD to a single client PD using the LionsOS file
    system protocol. Use a concrete subclass such as Fat or Nfs, or subclass
    this to add a new file system. The client must have a lower priority than
    the file system PD.
    """

    def __init__(
        self,
        sdf: System,
        fs: ProtectionDomain,
        client: ProtectionDomain,
        data_size: int = FS_DATA_SIZE,
        command_queue_size: int = FS_COMMAND_QUEUE_SIZE,
        completion_queue_size: int = FS_COMPLETION_QUEUE_SIZE,
    ):
        if fs is client:
            raise ValueError(f"Client cannot be the same PD as the file system PD")

        super().__init__(sdf, f"fs_{fs.name}", clients_allowed=False)

        self.fs = fs
        self.client = client
        self.data_size = data_size
        self.command_queue_size = command_queue_size
        self.completion_queue_size = completion_queue_size
        self._server_client_conn: Optional[_FsConnectionResource] = None
        self._client_server_conn: Optional[_FsConnectionResource] = None

    @build_hook
    def connect(self) -> None:
        if self.client.priority >= self.fs.priority:
            raise SubsystemBuildError(
                f"Client {self.client} has a priority greater than or equal to file system's ({self.fs.priority})!"
            )

        fs_command_queue = MemoryRegion(
            self.sdf, f"fs_{self.fs.name}_command_queue", self.command_queue_size
        )
        fs_completion_queue = MemoryRegion(
            self.sdf, f"fs_{self.fs.name}_completion_queue", self.completion_queue_size
        )
        fs_share = MemoryRegion(self.sdf, f"fs_{self.fs.name}_share", self.data_size)

        ch = Channel(
            self.sdf,
            Channel.End(self.fs, can_notify=True, can_pp=False),
            Channel.End(self.client, can_notify=True, can_pp=False),
        )

        self._server_client_conn = _FsConnectionResource(
            command_queue=self.fs.create_automap(fs_command_queue, "rw"),
            completion_queue=self.fs.create_automap(fs_completion_queue, "rw"),
            share=self.fs.create_automap(fs_share, "rw"),
            ch_id=ch.id_for_pd(self.fs),
        )
        self._client_server_conn = _FsConnectionResource(
            command_queue=self.client.create_automap(fs_command_queue, "rw"),
            completion_queue=self.client.create_automap(fs_completion_queue, "rw"),
            share=self.client.create_automap(fs_share, "rw"),
            ch_id=ch.id_for_pd(self.client),
        )

    def generate_config_structs(self) -> List[ConfigStruct]:
        assert self._server_client_conn is not None
        assert self._client_server_conn is not None

        server_config = ConfigStruct(
            {
                "magic": FS_PROTOCOL_MAGIC,
                "client": self._server_client_conn.to_config_struct(),
            },
            type_name="fs_server_config_t",
            section_name="fs_server_config",
            target_file=self.fs.prog_image,
        )
        client_config = ConfigStruct(
            {
                "magic": FS_PROTOCOL_MAGIC,
                "server": self._client_server_conn.to_config_struct(),
            },
            type_name="fs_client_config_t",
            section_name="fs_client_config",
            target_file=self.client.prog_image,
        )
        return [server_config, client_config]


class Fat(FileSystem):
    """
    A FAT file system subsystem backed by a block device partition.

    Pass a client PD and an existing sDDFBlk subsystem with the partition
    number to use. Creates the FAT PD, sets up its worker stacks, and
    connects it to the client and block device.
    """

    def __init__(
        self,
        sdf: System,
        client: ProtectionDomain,
        blk: sDDFBlk,
        partition: int,
        prio: int,
        name: str = "fatfs",
        elf: str = "fat.elf",
        cpu: Optional[int] = None,
    ):
        fs = ProtectionDomain(
            sdf,
            name,
            elf,
            priority=prio,
            cpu=cpu,
        )
        super().__init__(sdf, fs, client)

        blk.add_client(self.fs, partition)

        # TODO: Can probably do all this with a ConfigStruct instead
        for idx, num in enumerate(("one", "two", "three", "four"), start=1):
            stack_mr = MemoryRegion(
                self.sdf,
                f"{self.fs.name}_stack{idx}",
                FAT_WORKER_THREAD_STACK_SIZE,
            )
            stack_map = self.fs.create_automap(
                stack_mr,
                "rw",
            )
            stack_map.setvar_vaddr = f"worker_thread_stack_{num}"


class Nfs(FileSystem):
    """
    An NFS file system subsystem.

    Pass a client PD, existing network (with a copier PD), serial, and timer
    subsystems, and the NFS server and export path. Creates the NFS PD and
    connects it to the client, lwIP, and those subsystems.
    """

    def __init__(
        self,
        sdf: System,
        client: ProtectionDomain,
        net: sDDFEthernet,
        net_copier: ProtectionDomain,
        serial: sDDFSerial,
        timer: sDDFTimer,
        nfs_host: str,
        export_path: str,
        prio: int,
        mac_addr: Optional[sDDFMAC] = None,
        name: str = "nfs",
        elf: str = "nfs.elf",
        cpu: Optional[int] = None,
    ):
        fs = ProtectionDomain(
            sdf,
            name,
            elf,
            priority=prio,
            cpu=cpu,
            stack_size=NFS_STACK_SIZE,
        )
        super().__init__(sdf, fs, client)

        self.nfs_host = nfs_host
        self.export_path = export_path

        # NFS depends on being connected via the network, serial, and timer subsystems.
        net.add_client(self.fs, copier=net_copier, mac_addr=mac_addr)
        sDDFLWIP(net, self.fs)
        serial.add_client(self.fs)
        timer.add_client(self.fs)

    def generate_config_structs(self) -> List[ConfigStruct]:
        nfs_config = ConfigStruct(
            {
                "magic": NFS_PROTOCOL_MAGIC,
                # TODO: components/fs/nfs/config.h calls this "server"
                "server": self.nfs_host,
                "export": self.export_path,
            },
            type_name="nfs_config_t",
            section_name="nfs_config",
            target_file=self.fs.prog_image,
        )
        return super().generate_config_structs() + [nfs_config]
