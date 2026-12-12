#!/usr/bin/env python3
import os
import struct
import sys

SECTOR_SIZE = 512
PART_START_LBA = 2048          # 1 MiB offset
DEFAULT_SIZE_MB = 64

RESERVED_SECTORS = 32
NUM_FATS = 2
# FAT32 requires at least 65525 clusters. In a 64 MB partition that means the
# cluster size must be 512 bytes; 4 KB clusters yield only ~16k clusters, which
# strict FAT drivers (including the Raspberry Pi bootloader) reject.
SECTORS_PER_CLUSTER = 1
ROOT_CLUSTER = 2
FS_INFO_SECTOR = 1
BACKUP_BOOT_SECTOR = 6
BACKUP_FS_INFO_SECTOR = 7


def to_83_name(filename: str) -> bytes:
    base = os.path.basename(filename).upper()
    if "." in base:
        name, ext = base.rsplit(".", 1)
    else:
        name, ext = base, ""
    name = name[:8].ljust(8, " ")
    ext = ext[:3].ljust(3, " ")
    return (name + ext).encode("ascii")


def build_sd_image(out_path: str, input_files: list[str], total_size_mb: int = DEFAULT_SIZE_MB) -> None:
    total_sectors = (total_size_mb * 1024 * 1024) // SECTOR_SIZE
    part_sectors = total_sectors - PART_START_LBA

    # Compute FAT32 size in sectors
    # Each FAT32 entry is 4 bytes (128 entries per 512-byte sector)
    approx_clusters = (part_sectors - RESERVED_SECTORS) // SECTORS_PER_CLUSTER
    fat_size_sectors = (approx_clusters * 4 + SECTOR_SIZE - 1) // SECTOR_SIZE

    fat_start_lba = PART_START_LBA + RESERVED_SECTORS
    data_start_lba = fat_start_lba + (NUM_FATS * fat_size_sectors)
    bytes_per_cluster = SECTORS_PER_CLUSTER * SECTOR_SIZE
    data_clusters = (part_sectors - RESERVED_SECTORS - NUM_FATS * fat_size_sectors) // SECTORS_PER_CLUSTER

    # Allocate the image in memory
    img = bytearray(total_sectors * SECTOR_SIZE)

    # 1. Write MBR at LBA 0 (Partition 1 entry at offset 0x1BE)
    # Status=0x00, CHS_start=0xFFFFFF, Type=0x0C (FAT32 LBA), CHS_end=0xFFFFFF, LBA_start, LBA_len
    mbr_part1 = struct.pack(
        "<B3sB3sII",
        0x00,
        b"\xFE\xFF\xFF",
        0x0C,
        b"\xFE\xFF\xFF",
        PART_START_LBA,
        part_sectors,
    )
    img[0x1BE : 0x1BE + 16] = mbr_part1
    img[510] = 0x55
    img[511] = 0xAA

    # 2. Write FAT32 Volume Boot Record (BPB) at PART_START_LBA
    bpb = bytearray(SECTOR_SIZE)
    bpb[0:3] = b"\xEB\x58\x90"                          # jmp boot
    bpb[3:11] = b"XV6RPI4 "                             # OEM name
    struct.pack_into("<H", bpb, 11, SECTOR_SIZE)        # bytes_per_sector
    bpb[13] = SECTORS_PER_CLUSTER                       # sectors_per_cluster
    struct.pack_into("<H", bpb, 14, RESERVED_SECTORS)   # reserved_sectors
    bpb[16] = NUM_FATS                                  # num_fats
    struct.pack_into("<H", bpb, 17, 0)                  # root_entries (0 for FAT32)
    struct.pack_into("<H", bpb, 19, 0)                  # total_sectors_16
    bpb[21] = 0xF8                                      # media_type
    struct.pack_into("<H", bpb, 22, 0)                  # fat_size_16
    struct.pack_into("<H", bpb, 24, 63)                 # sectors_per_track
    struct.pack_into("<H", bpb, 26, 255)                # num_heads
    struct.pack_into("<I", bpb, 28, PART_START_LBA)     # hidden_sectors
    struct.pack_into("<I", bpb, 32, part_sectors)       # total_sectors_32
    struct.pack_into("<I", bpb, 36, fat_size_sectors)   # fat_size_32
    struct.pack_into("<H", bpb, 40, 0)                  # ext_flags
    struct.pack_into("<H", bpb, 42, 0)                  # fs_version
    struct.pack_into("<I", bpb, 44, ROOT_CLUSTER)       # root_cluster
    struct.pack_into("<H", bpb, 48, FS_INFO_SECTOR)     # fs_info
    struct.pack_into("<H", bpb, 50, BACKUP_BOOT_SECTOR) # backup_boot_sector
    bpb[64] = 0x80                                      # drive_number
    bpb[66] = 0x29                                      # boot_sig
    struct.pack_into("<I", bpb, 67, 0x20261125)         # volume_id
    bpb[71:82] = b"NO NAME    "                         # volume_label
    bpb[82:90] = b"FAT32   "                            # fs_type
    bpb[510] = 0x55
    bpb[511] = 0xAA
    img[PART_START_LBA * SECTOR_SIZE : (PART_START_LBA + 1) * SECTOR_SIZE] = bpb

    # The backup boot sector must be an exact copy of the primary one.
    backup_boot_lba = PART_START_LBA + BACKUP_BOOT_SECTOR
    img[backup_boot_lba * SECTOR_SIZE : (backup_boot_lba + 1) * SECTOR_SIZE] = bpb

    # Helper to write a 32-bit FAT entry into both FAT copies
    def set_fat(cluster: int, value: int) -> None:
        for f in range(NUM_FATS):
            off = (fat_start_lba + f * fat_size_sectors) * SECTOR_SIZE + cluster * 4
            struct.pack_into("<I", img, off, value & 0x0FFFFFFF)

    # Reserve clusters 0 and 1 (FAT entries), then allocate enough clusters
    # for the root directory. With 512-byte clusters the root needs several
    # clusters once there are more than 16 files.
    set_fat(0, 0x0FFFFFF8)
    set_fat(1, 0x0FFFFFFF)

    root_clusters = max(1, (len(input_files) * 32 + bytes_per_cluster - 1) // bytes_per_cluster)
    for i in range(root_clusters):
        clus = ROOT_CLUSTER + i
        set_fat(clus, 0x0FFFFFFF if i == root_clusters - 1 else clus + 1)

    next_free_cluster = ROOT_CLUSTER + root_clusters
    root_dir_entries = bytearray()

    # 3. Copy files into data clusters and build 32-byte FAT directory entries
    for fpath in input_files:
        with open(fpath, "rb") as f:
            data = f.read()

        file_size = len(data)
        num_clusters = max(1, (file_size + bytes_per_cluster - 1) // bytes_per_cluster)
        first_cluster = next_free_cluster

        for c_idx in range(num_clusters):
            clus = first_cluster + c_idx
            next_c = 0x0FFFFFFF if (c_idx == num_clusters - 1) else (clus + 1)
            set_fat(clus, next_c)

            chunk = data[c_idx * bytes_per_cluster : (c_idx + 1) * bytes_per_cluster]
            clus_lba = data_start_lba + (clus - 2) * SECTORS_PER_CLUSTER
            clus_off = clus_lba * SECTOR_SIZE
            img[clus_off : clus_off + len(chunk)] = chunk

        next_free_cluster += num_clusters

        # Pack 32-byte FatDirEntry
        entry = struct.pack(
            "<11sBBBHHHHHHHI",
            to_83_name(fpath),
            0x20,                               # ATTR_ARCHIVE
            0,                                  # nt_res
            0,                                  # crt_time_tenth
            0, 0, 0,                            # crt_time, crt_date, lst_acc_date
            (first_cluster >> 16) & 0xFFFF,     # fst_clus_hi
            0, 0,                               # wrt_time, wrt_date
            first_cluster & 0xFFFF,             # fst_clus_lo
            file_size,
        )
        root_dir_entries.extend(entry)

    # Write root directory entries across the allocated root cluster chain.
    entry_off = 0
    for i in range(root_clusters):
        clus = ROOT_CLUSTER + i
        root_off = (data_start_lba + (clus - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE
        chunk = root_dir_entries[entry_off:entry_off + bytes_per_cluster]
        img[root_off : root_off + len(chunk)] = chunk
        entry_off += bytes_per_cluster

    # FSInfo: signatures plus a valid free-cluster count/next-free hint. The
    # Pi bootloader is stricter than the kernel's FAT32 parser, so write both
    # the primary (sector 1) and backup (sector 7) copies.
    used_clusters = next_free_cluster - 2
    if used_clusters > data_clusters:
        raise SystemExit("mkfs_fat32: input files exceed the FAT32 data area")
    free_clusters = data_clusters - used_clusters
    fsinfo = bytearray(SECTOR_SIZE)
    struct.pack_into("<I", fsinfo, 0, 0x41615252)        # lead signature
    struct.pack_into("<I", fsinfo, 484, 0x61417272)      # struct signature
    struct.pack_into("<I", fsinfo, 488, free_clusters)   # free cluster count
    struct.pack_into("<I", fsinfo, 492,
                     next_free_cluster if next_free_cluster < data_clusters + 2 else 0xFFFFFFFF)
    struct.pack_into("<I", fsinfo, 508, 0xAA550000)      # trail signature
    for info_lba in (PART_START_LBA + FS_INFO_SECTOR,
                     PART_START_LBA + BACKUP_FS_INFO_SECTOR):
        img[info_lba * SECTOR_SIZE : (info_lba + 1) * SECTOR_SIZE] = fsinfo

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    # Write to a temporary file and rename into place so an interrupted or
    # out-of-space run cannot leave a truncated image that make later reuses.
    tmp_path = out_path + ".tmp"
    try:
        with open(tmp_path, "wb") as out:
            out.write(img)
            out.flush()
            os.fsync(out.fileno())
        os.replace(tmp_path, out_path)
    except BaseException:
        try:
            os.unlink(tmp_path)
        except FileNotFoundError:
            pass
        raise

    print(f"mkfs_fat32: created {out_path} ({total_size_mb} MB) with {len(input_files)} file(s)")


if __name__ == "__main__":
    args = sys.argv[1:]
    size_mb = DEFAULT_SIZE_MB
    if args[:1] == ["--size-mb"]:
        if len(args) < 3:
            print(f"Usage: {sys.argv[0]} [--size-mb N] <output.img> [file1.elf ...]")
            sys.exit(1)
        size_mb = int(args[1])
        args = args[2:]
    if len(args) < 1:
        print(f"Usage: {sys.argv[0]} [--size-mb N] <output.img> [file1.elf ...]")
        sys.exit(1)
    build_sd_image(args[0], args[1:], size_mb)