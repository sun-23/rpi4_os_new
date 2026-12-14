#!/usr/bin/env python3
"""Build a two-partition, Raspberry Pi compatible FAT32 SD-card image.

Layout produced (MBR, 512-byte sectors):

    partition 1  FAT32  boot files   <- read by the Pi firmware, macOS, Windows
    partition 2  FAT32  root files   <- mounted by the kernel as "/"

Both filesystems use 512-byte clusters.  FAT32 requires at least 65525
clusters, so each partition is at least ~34 MiB.  The image is sized to the
payload plus some free space; it is not sized to the whole SD card.  Writing a
small image with dd (or Raspberry Pi Imager) leaves the rest of the card
untouched, exactly like flashing a normal Pi OS image.

Example:

    python3 tools/mkfs_sd.py --output build/sd2.img \
        --boot-file build/boot/kernel8.img --boot-file config.txt \
        --boot-file build/bcm2711.dtb \
        --root-file build/usr/init.elf --root-file build/usr/DOOM.ELF

The kernel prefers the root partition's type-0x0B entry in the MBR and falls
back to the last FAT32 partition, so a single-partition image (the old
build/sd.img) still works unchanged.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
from dataclasses import dataclass

SECTOR_SIZE = 512
PART_ALIGN = 2048               # 1 MiB alignment, required by many tools
RESERVED_SECTORS = 32
NUM_FATS = 2
SECTORS_PER_CLUSTER = 1         # 512-byte clusters keep the cluster count high
ROOT_CLUSTER = 2
FS_INFO_SECTOR = 1
BACKUP_BOOT_SECTOR = 6
BACKUP_FS_INFO_SECTOR = 7
MIN_FAT32_CLUSTERS = 65525      # FAT32 specification minimum
MB = 1024 * 1024

# If a caller does not choose a partition size, use this much space on top of
# the payload.  It keeps room for logs, save files and a few extra programs.
AUTO_SLACK_MB = 8
DEFAULT_BOOT_MB = 40            # comfortably above the FAT32 minimum (~34 MiB)
DEFAULT_ROOT_MB = 64            # minimum auto-sized root volume
# Always leave free slots in the root directory. Without this, a root filled to
# an exact cluster boundary has no 0x00/0xE5 end marker, and creating a file
# fails because the on-disk directory never has an empty entry to reuse.
ROOT_DIR_SLACK_ENTRIES = 8


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def to_83_name(filename: str) -> bytes:
    """Return an 11-byte FAT 8.3 directory name (upper case, space padded)."""
    base = os.path.basename(filename).upper()
    if "." in base:
        name, ext = base.rsplit(".", 1)
    else:
        name, ext = base, ""

    def clean(part: str, limit: int) -> str:
        # FAT 8.3 names cannot contain these characters.  Refuse instead of
        # silently creating a name the kernel would never find again.
        bad = set('"*/:<>?\\|+[],;=')
        for ch in part:
            if ch in bad:
                raise SystemExit(
                    f"mkfs_sd: {filename!r} contains {ch!r}, which is not "
                    "valid in a FAT 8.3 name"
                )
        return part[:limit].ljust(limit)

    return (clean(name, 8) + clean(ext, 3)).encode("ascii")


@dataclass(frozen=True)
class Layout:
    start_lba: int
    total_sectors: int
    fat_sectors: int
    data_start_lba: int
    data_clusters: int


def compute_layout(start_lba: int, total_sectors: int) -> Layout:
    """Compute a valid FAT32 geometry for a volume of total_sectors."""
    fat_sectors = 1
    clusters = 0
    for _ in range(64):
        data_sectors = total_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
        if data_sectors <= 0:
            raise SystemExit(
                f"mkfs_sd: partition at LBA {start_lba} is too small "
                f"({total_sectors * SECTOR_SIZE // MB} MiB)"
            )
        clusters = data_sectors // SECTORS_PER_CLUSTER
        # One FAT sector holds SECTOR_SIZE / 4 entries; +2 for the reserved
        # entries at cluster 0 and 1.
        needed = math.ceil((clusters + 2) * 4 / SECTOR_SIZE)
        if needed <= fat_sectors:
            break
        fat_sectors = needed
    else:
        raise SystemExit("mkfs_sd: could not converge on a FAT32 geometry")

    if clusters < MIN_FAT32_CLUSTERS:
        min_mb = math.ceil(
            (MIN_FAT32_CLUSTERS * SECTORS_PER_CLUSTER * SECTOR_SIZE
             + RESERVED_SECTORS * SECTOR_SIZE) / MB
        ) + 1
        raise SystemExit(
            f"mkfs_sd: partition at LBA {start_lba} has only {clusters} "
            f"clusters; FAT32 needs at least {MIN_FAT32_CLUSTERS} "
            f"(use at least {min_mb} MiB)"
        )

    data_start_lba = start_lba + RESERVED_SECTORS + NUM_FATS * fat_sectors
    return Layout(start_lba, total_sectors, fat_sectors, data_start_lba, clusters)


class Fat32Volume:
    def __init__(self, start_lba: int, size_mb: int, label: str,
                 files: list[str], volume_id: int):
        self.start_lba = start_lba
        self.total_sectors = size_mb * MB // SECTOR_SIZE
        self.label = label.upper().ljust(11)[:11]
        self.volume_id = volume_id
        self.layout = compute_layout(start_lba, self.total_sectors)
        self.files: list[tuple[bytes, bytes, str]] = []
        self._load_files(files)

    def _load_files(self, files: list[str]) -> None:
        seen: dict[bytes, str] = {}
        for path in files:
            if not os.path.isfile(path):
                raise SystemExit(f"mkfs_sd: input file not found: {path}")
            name = to_83_name(path)
            if name in seen:
                raise SystemExit(
                    f"mkfs_sd: {path} and {seen[name]} both map to FAT name "
                    f"{name.decode('ascii').strip()!r}"
                )
            seen[name] = path
            with open(path, "rb") as f:
                data = f.read()
            if len(data) > 0xFFFFFFFF:
                raise SystemExit(f"mkfs_sd: {path} is larger than 4 GiB")
            self.files.append((name, data, path))

        root_clusters = max(
            1,
            math.ceil(
                (len(self.files) + ROOT_DIR_SLACK_ENTRIES) * 32
                / (SECTORS_PER_CLUSTER * SECTOR_SIZE)
            ),
        )
        next_cluster = ROOT_CLUSTER + root_clusters
        for _, data, _ in self.files:
            next_cluster += max(
                1, math.ceil(len(data) / (SECTORS_PER_CLUSTER * SECTOR_SIZE))
            )
        used = next_cluster - 2
        if used > self.layout.data_clusters:
            raise SystemExit(
                f"mkfs_sd: {len(self.files)} files need {used} clusters but "
                f"the {self.total_sectors * SECTOR_SIZE // MB} MiB partition "
                f"only holds {self.layout.data_clusters}"
            )
        self._root_clusters = root_clusters
        self._next_cluster = next_cluster
        self._used_clusters = used

    def _cluster_lba(self, cluster: int) -> int:
        return self.layout.data_start_lba + (cluster - 2) * SECTORS_PER_CLUSTER

    def render(self, image: bytearray) -> None:
        start = self.start_lba
        fat_sectors = self.layout.fat_sectors
        fat_start = start + RESERVED_SECTORS
        bytes_per_cluster = SECTORS_PER_CLUSTER * SECTOR_SIZE

        # --- Volume Boot Record -------------------------------------------
        bpb = bytearray(SECTOR_SIZE)
        bpb[0:3] = b"\xEB\x58\x90"                           # jump
        bpb[3:11] = b"XV6RPI4 "                              # OEM name
        struct.pack_into("<H", bpb, 11, SECTOR_SIZE)         # bytes/sector
        bpb[13] = SECTORS_PER_CLUSTER
        struct.pack_into("<H", bpb, 14, RESERVED_SECTORS)
        bpb[16] = NUM_FATS
        struct.pack_into("<H", bpb, 17, 0)                   # root entries
        struct.pack_into("<H", bpb, 19, 0)                   # total_sectors_16
        bpb[21] = 0xF8                                       # media type
        struct.pack_into("<H", bpb, 22, 0)                   # fat_size_16
        struct.pack_into("<H", bpb, 24, 63)                  # sectors/track
        struct.pack_into("<H", bpb, 26, 255)                 # heads
        struct.pack_into("<I", bpb, 28, start)               # hidden sectors
        struct.pack_into("<I", bpb, 32, self.total_sectors)  # total_sectors_32
        struct.pack_into("<I", bpb, 36, fat_sectors)         # fat_size_32
        struct.pack_into("<H", bpb, 40, 0)                   # ext flags
        struct.pack_into("<H", bpb, 42, 0)                   # fs version
        struct.pack_into("<I", bpb, 44, ROOT_CLUSTER)        # root cluster
        struct.pack_into("<H", bpb, 48, FS_INFO_SECTOR)      # fsinfo sector
        struct.pack_into("<H", bpb, 50, BACKUP_BOOT_SECTOR)  # backup boot
        bpb[64] = 0x80                                       # drive number
        bpb[66] = 0x29                                       # boot signature
        struct.pack_into("<I", bpb, 67, self.volume_id)
        bpb[71:82] = self.label.encode("ascii")
        bpb[82:90] = b"FAT32   "
        bpb[510] = 0x55
        bpb[511] = 0xAA

        def write_at(lba: int, data: bytes) -> None:
            off = lba * SECTOR_SIZE
            image[off:off + len(data)] = data

        write_at(start, bpb)
        write_at(start + BACKUP_BOOT_SECTOR, bpb)

        # --- FAT copies ----------------------------------------------------
        def set_fat(cluster: int, value: int) -> None:
            for copy in range(NUM_FATS):
                off = ((fat_start + copy * fat_sectors) * SECTOR_SIZE
                       + cluster * 4)
                struct.pack_into("<I", image, off, value & 0x0FFFFFFF)

        set_fat(0, 0x0FFFFFF8)
        set_fat(1, 0x0FFFFFFF)

        for i in range(self._root_clusters):
            cluster = ROOT_CLUSTER + i
            set_fat(cluster, 0x0FFFFFFF if i == self._root_clusters - 1
                    else cluster + 1)

        # --- Root directory and file data ----------------------------------
        root_entries = bytearray()
        next_cluster = ROOT_CLUSTER + self._root_clusters

        for name, data, _ in self.files:
            num_clusters = max(1, math.ceil(len(data) / bytes_per_cluster))
            first_cluster = next_cluster

            for i in range(num_clusters):
                cluster = first_cluster + i
                set_fat(cluster, 0x0FFFFFFF if i == num_clusters - 1
                        else cluster + 1)
                chunk = data[i * bytes_per_cluster:(i + 1) * bytes_per_cluster]
                off = self._cluster_lba(cluster) * SECTOR_SIZE
                image[off:off + len(chunk)] = chunk

            next_cluster += num_clusters
            root_entries.extend(struct.pack(
                "<11sBBBHHHHHHHI",
                name,
                0x20,                               # ATTR_ARCHIVE
                0,                                  # nt_res
                0,                                  # creation tenths
                0, 0, 0,                            # crt time, crt date, access
                (first_cluster >> 16) & 0xFFFF,     # first cluster high
                0, 0,                               # write time, write date
                first_cluster & 0xFFFF,             # first cluster low
                len(data),
            ))

        entry_off = 0
        for i in range(self._root_clusters):
            cluster = ROOT_CLUSTER + i
            off = self._cluster_lba(cluster) * SECTOR_SIZE
            chunk = root_entries[entry_off:entry_off + bytes_per_cluster]
            image[off:off + len(chunk)] = chunk
            entry_off += bytes_per_cluster

        # --- FSInfo (primary and backup) -----------------------------------
        free_clusters = self.layout.data_clusters - self._used_clusters
        next_free = next_cluster if next_cluster < self.layout.data_clusters + 2 \
            else 0xFFFFFFFF
        fsinfo = bytearray(SECTOR_SIZE)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)        # lead signature
        struct.pack_into("<I", fsinfo, 484, 0x61417272)      # struct signature
        struct.pack_into("<I", fsinfo, 488, free_clusters)
        struct.pack_into("<I", fsinfo, 492, next_free)
        struct.pack_into("<I", fsinfo, 508, 0xAA550000)      # trail signature
        write_at(start + FS_INFO_SECTOR, fsinfo)
        write_at(start + BACKUP_FS_INFO_SECTOR, fsinfo)


def write_mbr(image: bytearray, partitions: list[tuple[int, int, int]],
              disk_id: int) -> None:
    """partitions: list of (start_lba, sector_count, mbr_type)."""
    for index, (start, count, ptype) in enumerate(partitions):
        entry = bytearray(16)
        entry[0] = 0x00                          # not bootable
        entry[1:4] = b"\xFE\xFF\xFF"             # CHS start (ignored)
        entry[4] = ptype
        entry[5:8] = b"\xFE\xFF\xFF"             # CHS end (ignored)
        struct.pack_into("<II", entry, 8, start, count)
        off = 0x1BE + index * 16
        image[off:off + 16] = entry

    struct.pack_into("<I", image, 0x1B8, disk_id)  # disk signature
    image[510] = 0x55
    image[511] = 0xAA


def auto_size_mb(files: list[str]) -> int:
    payload = sum(os.path.getsize(path) for path in files if os.path.isfile(path))
    return max(DEFAULT_ROOT_MB, math.ceil(payload / MB) + AUTO_SLACK_MB + 1)


def build_image(output: str, boot_files: list[str], root_files: list[str],
                boot_size_mb: int, root_size_mb: int,
                boot_label: str, root_label: str, disk_id: int) -> None:
    if not boot_files:
        raise SystemExit("mkfs_sd: no boot files given")
    if not root_files:
        raise SystemExit("mkfs_sd: no root files given")

    if root_size_mb <= 0:
        root_size_mb = auto_size_mb(root_files)
    if boot_size_mb <= 0:
        boot_size_mb = auto_size_mb(boot_files)

    boot_start = PART_ALIGN
    boot_sectors = boot_size_mb * MB // SECTOR_SIZE
    root_start = align_up(boot_start + boot_sectors, PART_ALIGN)
    root_sectors = root_size_mb * MB // SECTOR_SIZE
    image_sectors = align_up(root_start + root_sectors, PART_ALIGN)

    # QEMU's raspi4b SD controller rejects card sizes that are not a power of
    # two (for example 81 MiB).  Pad the image with unused sectors; the
    # partitions themselves keep the requested sizes.
    if image_sectors & (image_sectors - 1):
        image_sectors = 1 << image_sectors.bit_length()
    image_sectors = max(image_sectors, 2 ** 17)  # at least 64 MiB

    image = bytearray(image_sectors * SECTOR_SIZE)

    # Validate both volumes before writing anything.  The boot partition gets
    # type 0x0C and the root partition type 0x0B; both are FAT32 LBA, and the
    # kernel picks the last one (the root).
    write_mbr(
        image,
        [
            (boot_start, boot_sectors, 0x0C),
            (root_start, root_sectors, 0x0B),
        ],
        disk_id,
    )

    Fat32Volume(boot_start, boot_size_mb, boot_label, boot_files,
                disk_id ^ 0x5A5A5A5A).render(image)
    Fat32Volume(root_start, root_size_mb, root_label, root_files,
                disk_id ^ 0xA5A5A5A5).render(image)

    os.makedirs(os.path.dirname(os.path.abspath(output)), exist_ok=True)
    tmp = output + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(image)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, output)
    except BaseException:
        try:
            os.unlink(tmp)
        except FileNotFoundError:
            pass
        raise

    print(
        f"mkfs_sd: created {output} ({image_sectors * SECTOR_SIZE // MB} MiB)\n"
        f"  boot: LBA {boot_start:>8}  {boot_size_mb:>4} MiB  "
        f"{len(boot_files)} file(s)  label={boot_label.upper()}\n"
        f"  root: LBA {root_start:>8}  {root_size_mb:>4} MiB  "
        f"{len(root_files)} file(s)  label={root_label.upper()}"
    )


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Build a two-partition FAT32 Raspberry Pi SD image."
    )
    parser.add_argument("--output", "-o", required=True,
                        help="output disk image (raw MBR + two FAT32 volumes)")
    parser.add_argument("--boot-file", action="append", default=[],
                        help="file for partition 1 (repeatable)")
    parser.add_argument("--root-file", action="append", default=[],
                        help="file for partition 2 (repeatable)")
    parser.add_argument("--boot-size-mb", type=int, default=DEFAULT_BOOT_MB,
                        help=f"partition 1 size in MiB (default "
                             f"{DEFAULT_BOOT_MB}, minimum ~34)")
    parser.add_argument("--root-size-mb", type=int, default=0,
                        help="partition 2 size in MiB (default: auto)")
    parser.add_argument("--boot-label", default="BOOT")
    parser.add_argument("--root-label", default="ROOTFS")
    parser.add_argument("--disk-id", type=lambda v: int(v, 0),
                        default=0x52414934,
                        help="MBR disk signature (default 0x52414934)")
    args = parser.parse_args()

    build_image(
        output=args.output,
        boot_files=args.boot_file,
        root_files=args.root_file,
        boot_size_mb=args.boot_size_mb,
        root_size_mb=args.root_size_mb,
        boot_label=args.boot_label,
        root_label=args.root_label,
        disk_id=args.disk_id,
    )


if __name__ == "__main__":
    main()
