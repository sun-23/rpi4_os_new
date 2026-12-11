#!/usr/bin/env python3
import os
import struct
import sys

SECTOR_SIZE = 512
PART_START_LBA = 2048          # 1 MiB offset
TOTAL_SIZE_MB = 64
TOTAL_SECTORS = (TOTAL_SIZE_MB * 1024 * 1024) // SECTOR_SIZE
PART_SECTORS = TOTAL_SECTORS - PART_START_LBA

RESERVED_SECTORS = 32
NUM_FATS = 2
SECTORS_PER_CLUSTER = 8        # 4 KB clusters (matches PGSIZE)
ROOT_CLUSTER = 2


def to_83_name(filename: str) -> bytes:
    base = os.path.basename(filename).upper()
    if "." in base:
        name, ext = base.rsplit(".", 1)
    else:
        name, ext = base, ""
    name = name[:8].ljust(8, " ")
    ext = ext[:3].ljust(3, " ")
    return (name + ext).encode("ascii")


def build_sd_image(out_path: str, input_files: list[str]) -> None:
    # Compute FAT32 size in sectors
    # Each FAT32 entry is 4 bytes (128 entries per 512-byte sector)
    approx_clusters = (PART_SECTORS - RESERVED_SECTORS) // SECTORS_PER_CLUSTER
    fat_size_sectors = (approx_clusters * 4 + SECTOR_SIZE - 1) // SECTOR_SIZE

    fat_start_lba = PART_START_LBA + RESERVED_SECTORS
    data_start_lba = fat_start_lba + (NUM_FATS * fat_size_sectors)
    bytes_per_cluster = SECTORS_PER_CLUSTER * SECTOR_SIZE

    # Allocate full 64 MB image in memory (fast, ~64 MB)
    img = bytearray(TOTAL_SECTORS * SECTOR_SIZE)

    # 1. Write MBR at LBA 0 (Partition 1 entry at offset 0x1BE)
    # Status=0x00, CHS_start=0xFFFFFF, Type=0x0C (FAT32 LBA), CHS_end=0xFFFFFF, LBA_start, LBA_len
    mbr_part1 = struct.pack(
        "<B3sB3sII",
        0x00,
        b"\xFE\xFF\xFF",
        0x0C,
        b"\xFE\xFF\xFF",
        PART_START_LBA,
        PART_SECTORS,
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
    struct.pack_into("<I", bpb, 32, PART_SECTORS)       # total_sectors_32
    struct.pack_into("<I", bpb, 36, fat_size_sectors)   # fat_size_32
    struct.pack_into("<H", bpb, 40, 0)                  # ext_flags
    struct.pack_into("<H", bpb, 42, 0)                  # fs_version
    struct.pack_into("<I", bpb, 44, ROOT_CLUSTER)       # root_cluster
    struct.pack_into("<H", bpb, 48, 1)                  # fs_info
    struct.pack_into("<H", bpb, 50, 6)                  # backup_boot_sector
    bpb[64] = 0x80                                      # drive_number
    bpb[66] = 0x29                                      # boot_sig
    struct.pack_into("<I", bpb, 67, 0x20261125)         # volume_id
    bpb[71:82] = b"XV6-RPI4   "                         # volume_label
    bpb[82:90] = b"FAT32   "                            # fs_type
    bpb[510] = 0x55
    bpb[511] = 0xAA
    img[PART_START_LBA * SECTOR_SIZE : (PART_START_LBA + 1) * SECTOR_SIZE] = bpb

    # Helper to write a 32-bit FAT entry into both FAT copies
    def set_fat(cluster: int, value: int) -> None:
        for f in range(NUM_FATS):
            off = (fat_start_lba + f * fat_size_sectors) * SECTOR_SIZE + cluster * 4
            struct.pack_into("<I", img, off, value & 0x0FFFFFFF)

    # Reserve clusters 0, 1, and 2 (Root Directory)
    set_fat(0, 0x0FFFFFF8)
    set_fat(1, 0x0FFFFFFF)
    set_fat(ROOT_CLUSTER, 0x0FFFFFFF)

    next_free_cluster = 3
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

    # Write root directory entries into Cluster 2
    root_off = (data_start_lba + (ROOT_CLUSTER - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE
    img[root_off : root_off + len(root_dir_entries)] = root_dir_entries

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

    print(f"mkfs_fat32: created {out_path} ({TOTAL_SIZE_MB} MB) with {len(input_files)} file(s)")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <output_sd.img> [file1.elf file2.elf ...]")
        sys.exit(1)
    build_sd_image(sys.argv[1], sys.argv[2:])