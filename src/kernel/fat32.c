#include "emmc.h"
#include "fat32.h"
#include "kalloc.h"
#include "printf.h"
#include "spinlock.h"
#include "string.h"

typedef struct __attribute__((packed))
{
    u8 jmp[3];
    u8 oem[8];
    u16 bytes_per_sector;
    u8 sectors_per_cluster;
    u16 reserved_sectors;
    u8 num_fats;
    u16 root_entries;
    u16 total_sectors_16;
    u8 media_type;
    u16 fat_size_16;
    u16 sectors_per_track;
    u16 num_heads;
    u32 hidden_sectors;
    u32 total_sectors_32;
    u32 fat_size_32;
    u16 ext_flags;
    u16 fs_version;
    u32 root_cluster;
    u16 fs_info;
    u16 backup_boot_sector;
    u8 reserved[12];
    u8 drive_number;
    u8 reserved1;
    u8 boot_sig;
    u32 volume_id;
    u8 volume_label[11];
    u8 fs_type[8];
} Fat32Bpb;

typedef struct __attribute__((packed))
{
    u8 name[11];
    u8 attr;
    u8 nt_res;
    u8 crt_time_tenth;
    u16 crt_time;
    u16 crt_date;
    u16 lst_acc_date;
    u16 fst_clus_hi;
    u16 wrt_time;
    u16 wrt_date;
    u16 fst_clus_lo;
    u32 file_size;
} FatDirEntry;

static struct
{
    bool mounted;
    u32 part_lba;
    u32 fat_lba;
    u32 data_lba;
    u32 sectors_per_cluster;
    u32 root_cluster;
    u32 bytes_per_cluster;
    u32 fat_sectors;
    u32 max_clusters;
} fs;

static u8 num_fats = 2;
static u32 next_free_hint = 2;

// FAT32 keeps one global sector cache and allocation hint, so every logical
// filesystem operation must be serialized. Block-level emmc_lock is not
// enough: a concurrent read could evict the FAT sector another call is using.
static Spinlock fat_lock;

static bool fat32_open_locked(const char *path, FatFile *out);

// 1-Sector Write-Back Cache สำหรับตาราง FAT (ลดการอ่าน/เขียนซ้ำซ้อน)
static struct
{
    bool valid;
    bool dirty;
    u32 sec_idx; // index นับจากเริ่ม FAT0
    u8 data[SECTOR_SIZE];
} fat_cache;

// Whole-FAT RAM cache. DOOM seeks around the WAD, so the per-file cluster
// cursor often restarts at the first cluster. With only a one-sector cache,
// walking an 8000-cluster chain turns every backward lump read into dozens
// of SD commands. These images have a few-hundred-KB FAT, so keep it
// resident and make chain walks pointer arithmetic instead of I/O.
#define FAT_RAM_MAX_BYTES (2U * 1024U * 1024U)
static u8 fat_ram_storage[FAT_RAM_MAX_BYTES] __attribute__((aligned(64)));
static u8 *fat_ram;
static u32 fat_ram_sectors;

static u32 cluster_to_lba(u32 cluster)
{
    return fs.data_lba + (cluster - 2) * fs.sectors_per_cluster;
}

static void fat32_flush_locked(void)
{
    if (!fat_cache.valid || !fat_cache.dirty)
        return;

    for (u32 f = 0; f < num_fats; f++)
    {
        u32 lba = fs.fat_lba + f * fs.fat_sectors + fat_cache.sec_idx;
        emmc_write_blocks(lba, 1, fat_cache.data);
    }
    fat_cache.dirty = false;
}

void fat32_flush(void)
{
    acquire(&fat_lock);
    fat32_flush_locked();
    release(&fat_lock);
}

static u8 *get_fat_sector(u32 sec_idx)
{
    if (fat_ram && sec_idx < fat_ram_sectors)
        return fat_ram + sec_idx * SECTOR_SIZE;

    if (fat_cache.valid && fat_cache.sec_idx == sec_idx)
        return fat_cache.data;

    fat32_flush_locked();
    if (!emmc_read_blocks(fs.fat_lba + sec_idx, 1, fat_cache.data))
    {
        fat_cache.valid = false;
        return NULL;
    }
    fat_cache.valid = true;
    fat_cache.dirty = false;
    fat_cache.sec_idx = sec_idx;
    return fat_cache.data;
}

static u32 next_cluster(u32 cluster)
{
    u32 fat_offset = cluster * 4;
    u32 sec_idx = fat_offset / SECTOR_SIZE;
    u32 ent_off = fat_offset % SECTOR_SIZE;

    u8 *sec = get_fat_sector(sec_idx);
    if (!sec)
        return 0x0FFFFFFFU;

    return *(u32 *)(sec + ent_off) & 0x0FFFFFFFU;
}

static bool write_fat_entry(u32 cluster, u32 value)
{
    u32 fat_offset = cluster * 4;
    u32 sec_idx = fat_offset / SECTOR_SIZE;
    u32 ent_off = fat_offset % SECTOR_SIZE;

    u8 *sec = get_fat_sector(sec_idx);
    if (!sec)
        return false;

    u32 old = *(u32 *)(sec + ent_off);
    *(u32 *)(sec + ent_off) = (old & 0xF0000000U) | (value & 0x0FFFFFFFU);

    // The RAM FAT is authoritative. Write the modified sector through to
    // both on-disk copies so a crash cannot leave them out of sync.
    if (fat_ram && sec == fat_ram + sec_idx * SECTOR_SIZE)
    {
        for (u32 f = 0; f < num_fats; f++)
        {
            u32 lba = fs.fat_lba + f * fs.fat_sectors + sec_idx;
            if (!emmc_write_blocks(lba, 1, sec))
                return false;
        }
    }
    else
    {
        fat_cache.dirty = true;
    }
    return true;
}

static void to_83_name(const char *src, char out[11])
{
    for (int i = 0; i < 11; i++)
        out[i] = ' ';

    while (*src == '/')
        src++;

    int i = 0;
    while (*src && *src != '.' && *src != '/' && i < 8)
    {
        char c = *src++;
        if (c >= 'a' && c <= 'z')
            c -= 32;
        out[i++] = c;
    }
    while (*src && *src != '.' && *src != '/')
        src++;

    if (*src == '.')
    {
        src++;
        int j = 8;
        while (*src && *src != '/' && j < 11)
        {
            char c = *src++;
            if (c >= 'a' && c <= 'z')
                c -= 32;
            out[j++] = c;
        }
    }
}

static bool name_match(const u8 entry_name[11], const char target[11])
{
    for (int i = 0; i < 11; i++)
    {
        if ((char)entry_name[i] != target[i])
            return false;
    }
    return true;
}

static bool find_entry_in_dir_locked(u32 dir_clus, const char target[11],
                                      FatDirEntry *out, u32 *lba_out,
                                      u32 *idx_out)
{
    u8 sec[SECTOR_SIZE];
    u32 clus = dir_clus;
    while (clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 lba = cluster_to_lba(clus);
        for (u32 s = 0; s < fs.sectors_per_cluster; s++)
        {
            if (!emmc_read_blocks(lba + s, 1, sec))
                return false;
            FatDirEntry *ent = (FatDirEntry *)sec;
            for (u32 i = 0; i < SECTOR_SIZE / sizeof(FatDirEntry); i++)
            {
                if (ent[i].name[0] == 0x00)
                    return false;
                if (ent[i].name[0] == 0xE5 || (ent[i].attr & 0x0F) == 0x0F)
                    continue;
                if (name_match(ent[i].name, target))
                {
                    if (out)
                        *out = ent[i];
                    if (lba_out)
                        *lba_out = lba + s;
                    if (idx_out)
                        *idx_out = i;
                    return true;
                }
            }
        }
        clus = next_cluster(clus);
    }
    return false;
}

static u32 resolve_dir_locked(const char *path)
{
    u32 clus = fs.root_cluster;
    const char *p = path;

    while (*p == '/')
        p++;

    while (*p)
    {
        char comp[13];
        int n = 0;
        while (*p && *p != '/' && n < 12)
            comp[n++] = *p++;
        comp[n] = '\0';
        while (*p == '/')
            p++;

        if (n == 0 || strcmp(comp, ".") == 0)
            continue;

        if (strcmp(comp, "..") == 0)
        {
            if (clus == fs.root_cluster)
                continue;
            char dotdot[11];
            for (int i = 0; i < 11; i++)
                dotdot[i] = ' ';
            dotdot[0] = '.';
            dotdot[1] = '.';
            FatDirEntry ent;
            if (!find_entry_in_dir_locked(clus, dotdot, &ent, NULL, NULL))
                return 0;
            u32 parent = ((u32)ent.fst_clus_hi << 16) | ent.fst_clus_lo;
            clus = (parent >= 2) ? parent : fs.root_cluster;
            continue;
        }

        char target[11];
        to_83_name(comp, target);
        FatDirEntry ent;
        if (!find_entry_in_dir_locked(clus, target, &ent, NULL, NULL))
            return 0;
        if ((ent.attr & 0x10) == 0)
            return 0;
        u32 next = ((u32)ent.fst_clus_hi << 16) | ent.fst_clus_lo;
        if (next < 2)
            return 0;
        clus = next;
    }
    return clus;
}

static void split_parent_path(const char *path, char *parent, usize psz,
                              char *leaf, usize lsz)
{
    int last = -1;
    usize len = strlen(path);
    for (usize i = 0; i < len; i++)
        if (path[i] == '/')
            last = (int)i;

    if (last < 0)
    {
        parent[0] = '/';
        parent[1] = '\0';
        usize i = 0;
        while (path[i] && i + 1 < lsz)
        {
            leaf[i] = path[i];
            i++;
        }
        leaf[i] = '\0';
        return;
    }

    if (last == 0)
    {
        parent[0] = '/';
        parent[1] = '\0';
    }
    else
    {
        usize i = 0;
        while ((int)i < last && i + 1 < psz)
        {
            parent[i] = path[i];
            i++;
        }
        parent[i] = '\0';
    }

    usize j = 0;
    const char *lp = path + last + 1;
    while (*lp && j + 1 < lsz)
        leaf[j++] = *lp++;
    leaf[j] = '\0';
}

static bool lookup_path_locked(const char *path, FatDirEntry *out,
                               u32 *lba_out, u32 *idx_out,
                               u32 *parent_clus_out)
{
    if (!path || path[0] == '\0' || strcmp(path, "/") == 0)
        return false;

    char parent[64], leaf[32];
    split_parent_path(path, parent, sizeof(parent), leaf, sizeof(leaf));
    if (leaf[0] == '\0')
        return false;

    u32 parent_clus = resolve_dir_locked(parent);
    if (parent_clus < 2)
        return false;

    char target[11];
    to_83_name(leaf, target);
    if (!find_entry_in_dir_locked(parent_clus, target, out, lba_out, idx_out))
        return false;
    if (parent_clus_out)
        *parent_clus_out = parent_clus;
    return true;
}

static bool fat32_init_locked(void)
{
    u8 mbr[SECTOR_SIZE];
    if (!emmc_read_blocks(0, 1, mbr))
    {
        kprintf("fat32: failed to read sector 0\n");
        return false;
    }

    // A card produced by tools/mkfs_sd.py has two FAT32 partitions: #1 is
    // the boot partition (firmware, kernel8.img, config.txt, DTB, type 0x0C)
    // and #2 is the root filesystem (type 0x0B). The firmware boots from the
    // first partition; the kernel prefers the type-0x0B root partition and
    // falls back to the last FAT32 partition otherwise. That keeps a
    // single-partition image (and a stock Pi OS boot partition) working.
    // Read the fields byte-wise: -mstrict-align and a possible SCTLR_EL1.A
    // mean unaligned u32 loads must not be used here.
    u32 part_start = 0;
    if (mbr[510] == 0x55 && mbr[511] == 0xAA)
    {
        u32 root_part = 0;
        u32 last_fat32 = 0;
        for (int i = 0; i < 4; i++)
        {
            const u8 *entry = mbr + 0x1BE + i * 16;
            u8 ptype = entry[4];
            if (ptype != 0x0B && ptype != 0x0C)
                continue;
            u32 start = (u32)entry[8] | ((u32)entry[9] << 8) |
                        ((u32)entry[10] << 16) | ((u32)entry[11] << 24);
            u32 count = (u32)entry[12] | ((u32)entry[13] << 8) |
                        ((u32)entry[14] << 16) | ((u32)entry[15] << 24);
            if (start == 0 || count == 0)
                continue;
            if (ptype == 0x0B)
                root_part = start;
            last_fat32 = start;
        }
        part_start = root_part != 0 ? root_part : last_fat32;
    }

    u8 vbr[SECTOR_SIZE];
    if (!emmc_read_blocks(part_start, 1, vbr))
        return false;

    Fat32Bpb *bpb = (Fat32Bpb *)vbr;
    if (bpb->bytes_per_sector != SECTOR_SIZE || bpb->fat_size_32 == 0)
    {
        kprintf("fat32: invalid BPB at LBA %u\n", part_start);
        return false;
    }

    num_fats = bpb->num_fats;
    fs.part_lba = part_start;
    fs.fat_lba = part_start + bpb->reserved_sectors;
    fs.fat_sectors = bpb->fat_size_32;
    fs.data_lba = fs.fat_lba + (num_fats * fs.fat_sectors);
    fs.sectors_per_cluster = bpb->sectors_per_cluster;
    fs.root_cluster = bpb->root_cluster;
    fs.bytes_per_cluster = fs.sectors_per_cluster * SECTOR_SIZE;
    fs.max_clusters = (fs.fat_sectors * SECTOR_SIZE) / 4;
    fs.mounted = true;

    next_free_hint = 2;
    fat_cache.valid = false;
    fat_cache.dirty = false;

    // Keep the whole first FAT copy resident so cluster-chain walks do not
    // turn into thousands of 512-byte SD reads. Read in 4 KB chunks: the
    // BCM2711 EMMC2 ADMA engine stalls on long descriptor chains, while a
    // two-descriptor 4 KB transfer is reliable. Fall back to the one-sector
    // cache if the FAT is larger than the static buffer.
    fat_ram = NULL;
    fat_ram_sectors = 0;
    u32 fat_bytes = fs.fat_sectors * SECTOR_SIZE;
    if (fat_bytes <= sizeof(fat_ram_storage))
    {
        u32 done = 0;
        bool ok = true;
        while (done < fs.fat_sectors)
        {
            u32 chunk = fs.fat_sectors - done;
            if (chunk > 8)
                chunk = 8;
            if (!emmc_read_blocks(fs.fat_lba + done, chunk,
                                  fat_ram_storage + done * SECTOR_SIZE))
            {
                ok = false;
                break;
            }
            done += chunk;
        }
        if (ok)
        {
            fat_ram = fat_ram_storage;
            fat_ram_sectors = fs.fat_sectors;
        }
    }

    kprintf("fat32: mounted (part_lba=%u, spc=%u, root_clus=%u, fat_ram=%s)\n",
            fs.part_lba, fs.sectors_per_cluster, fs.root_cluster,
            fat_ram ? "on" : "off");
    return true;
}

bool fat32_init(void)
{
    initlock(&fat_lock, "fat32");
    acquire(&fat_lock);
    bool ok = fat32_init_locked();
    release(&fat_lock);
    return ok;
}

static void free_cluster_chain(u32 start_clus)
{
    u32 clus = start_clus;
    while (clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 nxt = next_cluster(clus);
        write_fat_entry(clus, 0x00000000U);
        if (clus < next_free_hint)
            next_free_hint = clus;
        clus = nxt;
    }
    fat32_flush_locked();
}

static u32 alloc_cluster(u32 prev_clus, bool zero_fill)
{
    if (fs.max_clusters <= 2)
        return 0;

    u32 total = fs.max_clusters - 2;
    u32 start = next_free_hint;
    if (start < 2 || start >= fs.max_clusters)
        start = 2;

    for (u32 step = 0; step < total; step++)
    {
        u32 c = 2 + ((start - 2 + step) % total);
        if (next_cluster(c) == 0)
        {
            if (!write_fat_entry(c, 0x0FFFFFFFU))
                return 0;
            if (prev_clus >= 2 && prev_clus < 0x0FFFFFF8U)
                write_fat_entry(prev_clus, c);

            next_free_hint = (c + 1 < fs.max_clusters) ? (c + 1) : 2;

            if (zero_fill)
            {
                u8 sec[SECTOR_SIZE];
                for (usize b = 0; b < SECTOR_SIZE; b++)
                    sec[b] = 0;
                u32 lba = cluster_to_lba(c);
                for (u32 s = 0; s < fs.sectors_per_cluster; s++)
                    emmc_write_blocks(lba + s, 1, sec);
            }
            return c;
        }
    }
    return 0;
}

static bool sync_dir_entry(FatFile *file)
{
    u8 sec[SECTOR_SIZE];
    if (!emmc_read_blocks(file->dir_sector, 1, sec))
        return false;
    FatDirEntry *ent = (FatDirEntry *)(sec + file->dir_offset);
    ent->fst_clus_hi = (u16)((file->first_cluster >> 16) & 0xFFFFU);
    ent->fst_clus_lo = (u16)(file->first_cluster & 0xFFFFU);
    ent->file_size = file->size;
    if (!emmc_write_blocks(file->dir_sector, 1, sec))
        return false;
    file->dirty = false;
    return true;
}

static void fat32_close_locked(FatFile *file)
{
    if (!fs.mounted || !file || !file->valid)
        return;
    fat32_flush_locked();
    if (file->dirty)
        sync_dir_entry(file);
}

void fat32_close(FatFile *file)
{
    acquire(&fat_lock);
    fat32_close_locked(file);
    release(&fat_lock);
}

static bool fat32_create_locked(const char *path, bool truncate, FatFile *out)
{
    if (!fs.mounted || !out)
        return false;

    if (fat32_open_locked(path, out))
    {
        if ((out->attr & 0x10) != 0)
        {
            out->valid = false;
            return false;
        }
        if (truncate && out->first_cluster >= 2)
        {
            free_cluster_chain(out->first_cluster);
            out->first_cluster = 0;
            out->cur_cluster = 0;
            out->cur_clus_idx = 0;
            out->size = 0;
            sync_dir_entry(out);
        }
        return true;
    }

    char parent[64], leaf[32];
    split_parent_path(path, parent, sizeof(parent), leaf, sizeof(leaf));
    if (leaf[0] == '\0')
        return false;

    u32 parent_clus = resolve_dir_locked(parent);
    if (parent_clus < 2)
        return false;

    char target[11];
    to_83_name(leaf, target);

    u8 sec[SECTOR_SIZE];
    u32 clus = parent_clus;
    while (clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 lba = cluster_to_lba(clus);
        for (u32 s = 0; s < fs.sectors_per_cluster; s++)
        {
            if (!emmc_read_blocks(lba + s, 1, sec))
                return false;
            FatDirEntry *ent = (FatDirEntry *)sec;
            for (u32 i = 0; i < SECTOR_SIZE / sizeof(FatDirEntry); i++)
            {
                if (ent[i].name[0] == 0x00 || ent[i].name[0] == 0xE5)
                {
                    u8 *raw = (u8 *)&ent[i];
                    for (usize b = 0; b < sizeof(FatDirEntry); b++)
                        raw[b] = 0;
                    for (int k = 0; k < 11; k++)
                        ent[i].name[k] = (u8)target[k];
                    ent[i].attr = 0x20;

                    if (!emmc_write_blocks(lba + s, 1, sec))
                        return false;

                    out->valid = true;
                    out->dirty = false;
                    out->first_cluster = 0;
                    out->cur_cluster = 0;
                    out->cur_clus_idx = 0;
                    out->size = 0;
                    out->attr = 0x20;
                    out->dir_sector = lba + s;
                    out->dir_offset = i * sizeof(FatDirEntry);
                    fat32_flush_locked();
                    return true;
                }
            }
        }

        u32 nxt = next_cluster(clus);
        if (nxt >= 2 && nxt < 0x0FFFFFF8U)
        {
            clus = nxt;
            continue;
        }

        u32 grown = alloc_cluster(clus, true);
        if (grown < 2)
            return false;
        clus = grown;
    }
    return false;
}

bool fat32_create(const char *path, bool truncate, FatFile *out)
{
    acquire(&fat_lock);
    bool ok = fat32_create_locked(path, truncate, out);
    release(&fat_lock);
    return ok;
}

static isize fat32_write_locked(FatFile *file, const void *src, u32 offset, u32 len)
{
    if (!fs.mounted || !file || !file->valid)
        return -1;
    if (len == 0)
        return 0;

    if (file->first_cluster < 2)
    {
        u32 first = alloc_cluster(0, false);
        if (!first)
            return -1;
        file->first_cluster = first;
        file->cur_cluster = first;
        file->cur_clus_idx = 0;
        file->dirty = true;
    }

    const u8 *in = (const u8 *)src;
    u32 target_clus_idx = offset / fs.bytes_per_cluster;
    u32 clus_off = offset % fs.bytes_per_cluster;

    // ใช้ Cursor Cache: ถ้าเขียนต่อจากจุดเดิม ให้เดินต่อจาก cur_cluster ทันที
    u32 clus;
    u32 cur_idx;
    if (file->cur_cluster >= 2 && target_clus_idx >= file->cur_clus_idx)
    {
        clus = file->cur_cluster;
        cur_idx = file->cur_clus_idx;
    }
    else
    {
        clus = file->first_cluster;
        cur_idx = 0;
    }

    while (cur_idx < target_clus_idx)
    {
        u32 nxt = next_cluster(clus);
        if (nxt < 2 || nxt >= 0x0FFFFFF8U)
        {
            nxt = alloc_cluster(clus, false);
            if (!nxt)
                return -1;
        }
        clus = nxt;
        cur_idx++;
    }

    u8 sec[SECTOR_SIZE];
    u32 written = 0;

    while (written < len)
    {
        u32 lba = cluster_to_lba(clus);

        // Fast path: เขียนเต็ม cluster รวดเดียวด้วย Multi-Block Write
        if (clus_off == 0 && (len - written) >= fs.bytes_per_cluster)
        {
            if (!emmc_write_blocks(lba, fs.sectors_per_cluster, in + written))
                return written > 0 ? (isize)written : -1;
            written += fs.bytes_per_cluster;
        }
        else
        {
            u32 start_sec = clus_off / SECTOR_SIZE;
            u32 sec_off = clus_off % SECTOR_SIZE;

            for (u32 s = start_sec; s < fs.sectors_per_cluster && written < len; s++)
            {
                u32 chunk = SECTOR_SIZE - sec_off;
                if (chunk > len - written)
                    chunk = len - written;

                if (sec_off != 0 || chunk != SECTOR_SIZE)
                {
                    if (!emmc_read_blocks(lba + s, 1, sec))
                        return written > 0 ? (isize)written : -1;
                }
                for (u32 b = 0; b < chunk; b++)
                    sec[sec_off + b] = in[written + b];
                if (!emmc_write_blocks(lba + s, 1, sec))
                    return written > 0 ? (isize)written : -1;

                written += chunk;
                sec_off = 0;
            }
        }

        clus_off = 0;
        if (written < len)
        {
            u32 nxt = next_cluster(clus);
            if (nxt < 2 || nxt >= 0x0FFFFFF8U)
            {
                nxt = alloc_cluster(clus, false);
                if (!nxt)
                    break;
            }
            clus = nxt;
            cur_idx++;
        }
    }

    file->cur_cluster = clus;
    file->cur_clus_idx = cur_idx;
    if (offset + written > file->size)
    {
        file->size = offset + written;
        file->dirty = true;
    }
    return (isize)written;
}

isize fat32_write(FatFile *file, const void *src, u32 offset, u32 len)
{
    acquire(&fat_lock);
    isize n = fat32_write_locked(file, src, offset, len);
    release(&fat_lock);
    return n;
}

static void fat32_list_root_locked(void)
{
    if (!fs.mounted)
        return;

    u8 sec[SECTOR_SIZE];
    u32 clus = fs.root_cluster;
    kprintf("fat32: root directory:\n");

    while (clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 lba = cluster_to_lba(clus);
        for (u32 s = 0; s < fs.sectors_per_cluster; s++)
        {
            if (!emmc_read_blocks(lba + s, 1, sec))
                return;
            FatDirEntry *ent = (FatDirEntry *)sec;
            for (u32 i = 0; i < SECTOR_SIZE / sizeof(FatDirEntry); i++)
            {
                if (ent[i].name[0] == 0x00)
                    return;
                if (ent[i].name[0] == 0xE5 || (ent[i].attr & 0x0F) == 0x0F)
                    continue;
                char fname[12];
                for (int k = 0; k < 11; k++)
                    fname[k] = (char)ent[i].name[k];
                fname[11] = '\0';
                kprintf("  %s  (%u bytes)\n", fname, ent[i].file_size);
            }
        }
        clus = next_cluster(clus);
    }
}

void fat32_list_root(void)
{
    acquire(&fat_lock);
    fat32_list_root_locked();
    release(&fat_lock);
}

static bool fat32_open_locked(const char *path, FatFile *out)
{
    if (!fs.mounted || !out)
        return false;

    FatDirEntry ent;
    u32 lba = 0, idx = 0;
    if (!lookup_path_locked(path, &ent, &lba, &idx, NULL))
        return false;

    out->valid = true;
    out->dirty = false;
    out->first_cluster = ((u32)ent.fst_clus_hi << 16) | ent.fst_clus_lo;
    out->cur_cluster = out->first_cluster;
    out->cur_clus_idx = 0;
    out->size = ent.file_size;
    out->attr = ent.attr;
    out->dir_sector = lba;
    out->dir_offset = idx * sizeof(FatDirEntry);
    return true;
}

bool fat32_open(const char *path, FatFile *out)
{
    acquire(&fat_lock);
    bool ok = fat32_open_locked(path, out);
    release(&fat_lock);
    return ok;
}

static isize fat32_read_locked(FatFile *file, void *dst, u32 offset, u32 len)
{
    if (!fs.mounted || !file || !file->valid)
        return -1;
    if (offset >= file->size)
        return 0;
    if (offset + len > file->size)
        len = file->size - offset;

    u8 *out = (u8 *)dst;
    u32 skip_clusters = offset / fs.bytes_per_cluster;
    u32 clus_off = offset % fs.bytes_per_cluster;
    u32 clus;
    u32 idx;

    // Resume from the per-file cluster cursor for forward reads. Doom loads
    // WAD lumps in increasing offset order, so this avoids walking the FAT
    // from the first cluster for every fread().
    if (file->cur_cluster >= 2 && file->cur_cluster < 0x0FFFFFF8U &&
        skip_clusters >= file->cur_clus_idx)
    {
        clus = file->cur_cluster;
        idx = file->cur_clus_idx;
    }
    else
    {
        clus = file->first_cluster;
        idx = 0;
    }

    while (idx < skip_clusters)
    {
        clus = next_cluster(clus);
        if (clus < 2 || clus >= 0x0FFFFFF8U)
            return -1;
        idx++;
    }

    u8 sec[SECTOR_SIZE];
    u32 read_total = 0;

    // A file is a chain of clusters, and on this image each cluster is only
    // 512 bytes, so a 4 KB fread() would otherwise need eight separate
    // one-sector commands. While consecutive clusters are physically
    // contiguous (next_cluster(c) == c + 1, which also makes their LBAs
    // contiguous), read the whole run with one multi-block transfer.
    // 8 sectors (4 KB) matches the page-sized bounce buffer and keeps the
    // ADMA descriptor chain short enough for the BCM2711 EMMC2 engine.
    u32 max_run_secs = 8;

    while (read_total < len && clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 start_sec = clus_off / SECTOR_SIZE;
        u32 sec_off = clus_off % SECTOR_SIZE;

        // If the read starts mid-sector, fetch that sector separately.
        if (sec_off != 0)
        {
            if (!emmc_read_blocks(cluster_to_lba(clus) + start_sec, 1, sec))
                return -1;
            u32 chunk = SECTOR_SIZE - sec_off;
            if (chunk > len - read_total)
                chunk = len - read_total;
            memcpy(out + read_total, sec + sec_off, chunk);
            read_total += chunk;
            start_sec++;
            clus_off = start_sec * SECTOR_SIZE;

            if (read_total >= len)
                break;

            if (start_sec >= fs.sectors_per_cluster)
            {
                clus = next_cluster(clus);
                if (clus < 2 || clus >= 0x0FFFFFF8U)
                    return -1;
                idx++;
                clus_off = 0;
                continue;
            }
        }

        // Sector-aligned: grow the transfer over whole consecutive clusters
        // as long as they are contiguous and inside the requested range.
        u32 run_lba = cluster_to_lba(clus) + start_sec;
        u32 run_secs = 0;
        u32 c = clus;
        u32 s = start_sec;
        u32 i = idx;

        for (;;)
        {
            u32 avail = fs.sectors_per_cluster - s;
            u32 need = (len - read_total) / SECTOR_SIZE;
            u32 remaining = (need > run_secs) ? (need - run_secs) : 0;
            u32 budget = (run_secs < max_run_secs) ? (max_run_secs - run_secs) : 0;
            if (remaining > budget)
                remaining = budget;
            u32 take = MIN(avail, remaining);

            run_secs += take;
            s += take;

            if (take < avail || run_secs >= need || run_secs >= max_run_secs)
                break;

            u32 nxt = next_cluster(c);
            if (nxt != c + 1 || nxt >= 0x0FFFFFF8U)
                break;

            c = nxt;
            s = 0;
            i++;
        }

        if (run_secs)
        {
            if (!emmc_read_blocks(run_lba, run_secs, out + read_total))
                return -1;
            read_total += run_secs * SECTOR_SIZE;
        }

        // Move the cursor to the byte after this transfer.
        if (s >= fs.sectors_per_cluster)
        {
            u32 nxt = next_cluster(c);
            if (nxt < 2 || nxt >= 0x0FFFFFF8U)
            {
                if (read_total < len)
                    return -1;
                clus = nxt;
                idx = i + 1;
                clus_off = 0;
                break;
            }
            clus = nxt;
            idx = i + 1;
            clus_off = 0;
        }
        else
        {
            clus = c;
            idx = i;
            clus_off = s * SECTOR_SIZE;
        }

        if (read_total >= len)
            break;

        // A final partial sector is read into a bounce buffer so we never
        // write past the caller's length. Runs that stopped at a
        // non-contiguous cluster continue from the cursor above.
        u32 remain = len - read_total;
        if (remain < SECTOR_SIZE)
        {
            u32 lba = cluster_to_lba(clus) + clus_off / SECTOR_SIZE;
            if (!emmc_read_blocks(lba, 1, sec))
                return -1;
            memcpy(out + read_total, sec, remain);
            read_total += remain;
            break;
        }
    }

    // Remember the cluster that contains the next byte after this read.
    if (clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u64 end_pos = (u64)offset + read_total;
        u32 want_idx = (u32)(end_pos / fs.bytes_per_cluster);
        while (idx < want_idx)
        {
            clus = next_cluster(clus);
            if (clus < 2 || clus >= 0x0FFFFFF8U)
                break;
            idx++;
        }
        if (clus >= 2 && clus < 0x0FFFFFF8U)
        {
            file->cur_cluster = clus;
            file->cur_clus_idx = idx;
        }
    }

    return (isize)read_total;
}

isize fat32_read(FatFile *file, void *dst, u32 offset, u32 len)
{
    acquire(&fat_lock);
    isize n = fat32_read_locked(file, dst, offset, len);
    release(&fat_lock);
    return n;
}

bool fat32_unlink(const char *path)
{
    acquire(&fat_lock);
    if (!fs.mounted)
    {
        release(&fat_lock);
        return false;
    }

    FatDirEntry ent;
    u32 lba = 0, idx = 0;
    if (!lookup_path_locked(path, &ent, &lba, &idx, NULL))
    {
        release(&fat_lock);
        return false;
    }

    u32 first = ((u32)ent.fst_clus_hi << 16) | ent.fst_clus_lo;
    if (first >= 2)
        free_cluster_chain(first);

    u8 sec[SECTOR_SIZE];
    if (!emmc_read_blocks(lba, 1, sec))
    {
        release(&fat_lock);
        return false;
    }
    FatDirEntry *slot = (FatDirEntry *)sec + idx;
    slot->name[0] = 0xE5;
    bool ok = emmc_write_blocks(lba, 1, sec);
    fat32_flush_locked();
    release(&fat_lock);
    return ok;
}

bool fat32_dir_exists(const char *path)
{
    acquire(&fat_lock);
    bool ok = false;
    if (fs.mounted)
    {
        if (!path || !path[0] || strcmp(path, "/") == 0 || strcmp(path, ".") == 0)
            ok = true;
        else
            ok = resolve_dir_locked(path) >= 2;
    }
    release(&fat_lock);
    return ok;
}

bool fat32_mkdir(const char *path)
{
    acquire(&fat_lock);
    if (!fs.mounted)
    {
        release(&fat_lock);
        return false;
    }

    char parent_path[64], leaf[32];
    split_parent_path(path, parent_path, sizeof(parent_path), leaf, sizeof(leaf));
    if (leaf[0] == '\0')
    {
        release(&fat_lock);
        return false;
    }

    u32 parent_clus = resolve_dir_locked(parent_path);
    if (parent_clus < 2)
    {
        release(&fat_lock);
        return false;
    }

    char target[11];
    to_83_name(leaf, target);

    // Refuse if the name already exists.
    FatDirEntry existing;
    if (find_entry_in_dir_locked(parent_clus, target, &existing, NULL, NULL))
    {
        release(&fat_lock);
        return false;
    }

    // Find a free slot in the parent directory.
    u8 sec[SECTOR_SIZE];
    u32 free_lba = 0, free_idx = 0;
    bool have_free = false;
    u32 clus = parent_clus;
    while (clus >= 2 && clus < 0x0FFFFFF8U && !have_free)
    {
        u32 lba = cluster_to_lba(clus);
        for (u32 s = 0; s < fs.sectors_per_cluster; s++)
        {
            if (!emmc_read_blocks(lba + s, 1, sec))
                goto fail;
            FatDirEntry *ent = (FatDirEntry *)sec;
            for (u32 i = 0; i < SECTOR_SIZE / sizeof(FatDirEntry); i++)
            {
                if (ent[i].name[0] == 0x00 || ent[i].name[0] == 0xE5)
                {
                    free_lba = lba + s;
                    free_idx = i;
                    have_free = true;
                    break;
                }
            }
            if (have_free)
                break;
        }
        clus = next_cluster(clus);
    }
    if (!have_free)
        goto fail;

    u32 dir_clus = alloc_cluster(0, true);
    if (dir_clus < 2)
        goto fail;

    // Write "." and ".." entries.
    {
        u8 dsec[SECTOR_SIZE];
        FatDirEntry dot, dotdot;
        u8 *dp = (u8 *)&dot;
        u8 *dd = (u8 *)&dotdot;
        for (usize b = 0; b < sizeof(FatDirEntry); b++)
        {
            dp[b] = 0;
            dd[b] = 0;
        }
        for (int k = 0; k < 11; k++)
        {
            dot.name[k] = ' ';
            dotdot.name[k] = ' ';
        }
        dot.name[0] = '.';
        dotdot.name[0] = '.';
        dotdot.name[1] = '.';
        dot.attr = 0x10;
        dotdot.attr = 0x10;
        dot.fst_clus_hi = (u16)(dir_clus >> 16);
        dot.fst_clus_lo = (u16)(dir_clus & 0xFFFF);
        u32 parent_link = (parent_clus == fs.root_cluster) ? 0 : parent_clus;
        dotdot.fst_clus_hi = (u16)(parent_link >> 16);
        dotdot.fst_clus_lo = (u16)(parent_link & 0xFFFF);

        for (u32 s = 0; s < fs.sectors_per_cluster; s++)
        {
            for (int k = 0; k < SECTOR_SIZE; k++)
                dsec[k] = 0;
            if (s == 0)
            {
                for (usize b = 0; b < sizeof(FatDirEntry); b++)
                    dsec[b] = dp[b];
                for (usize b = 0; b < sizeof(FatDirEntry); b++)
                    dsec[sizeof(FatDirEntry) + b] = dd[b];
            }
            if (!emmc_write_blocks(cluster_to_lba(dir_clus) + s, 1, dsec))
                goto fail;
        }
    }

    if (!emmc_read_blocks(free_lba, 1, sec))
        goto fail;
    {
        FatDirEntry *ent = (FatDirEntry *)sec + free_idx;
        u8 *raw = (u8 *)ent;
        for (usize b = 0; b < sizeof(FatDirEntry); b++)
            raw[b] = 0;
        for (int k = 0; k < 11; k++)
            ent->name[k] = (u8)target[k];
        ent->attr = 0x10;
        ent->fst_clus_hi = (u16)(dir_clus >> 16);
        ent->fst_clus_lo = (u16)(dir_clus & 0xFFFF);
        ent->file_size = 0;
    }
    if (!emmc_write_blocks(free_lba, 1, sec))
        goto fail;

    fat32_flush_locked();
    release(&fat_lock);
    return true;

fail:
    fat32_flush_locked();
    release(&fat_lock);
    return false;
}

static int fat32_read_dir_entries_locked(const char *path, FatDirInfo *out,
                                          int max_entries)
{
    if (!fs.mounted || !out || max_entries <= 0)
        return -1;

    u32 clus = fs.root_cluster;
    if (path && path[0] && strcmp(path, "/") != 0)
    {
        clus = resolve_dir_locked(path);
        if (clus < 2)
            return -1;
    }

    u8 sec[SECTOR_SIZE];
    int count = 0;

    while (clus >= 2 && clus < 0x0FFFFFF8U && count < max_entries)
    {
        u32 lba = cluster_to_lba(clus);
        for (u32 s = 0; s < fs.sectors_per_cluster && count < max_entries; s++)
        {
            if (!emmc_read_blocks(lba + s, 1, sec))
                return -1;
            FatDirEntry *ent = (FatDirEntry *)sec;
            for (u32 i = 0; i < SECTOR_SIZE / sizeof(FatDirEntry) && count < max_entries; i++)
            {
                if (ent[i].name[0] == 0x00)
                    return count;
                if (ent[i].name[0] == 0xE5 || (ent[i].attr & 0x0F) == 0x0F)
                    continue;
                if (ent[i].name[0] == '.' && (ent[i].name[1] == ' ' || ent[i].name[1] == '.'))
                    continue;
                if ((ent[i].attr & 0x08) != 0) // volume label
                    continue;

                int pos = 0;
                for (int k = 0; k < 8 && ent[i].name[k] != ' '; k++)
                    out[count].name[pos++] = (char)ent[i].name[k];
                if (ent[i].name[8] != ' ')
                {
                    out[count].name[pos++] = '.';
                    for (int k = 8; k < 11 && ent[i].name[k] != ' '; k++)
                        out[count].name[pos++] = (char)ent[i].name[k];
                }
                out[count].name[pos] = '\0';
                out[count].size = ent[i].file_size;
                out[count].attr = ent[i].attr;
                count++;
            }
        }
        clus = next_cluster(clus);
    }
    return count;
}

int fat32_read_dir_entries(const char *path, FatDirInfo *out, int max_entries)
{
    acquire(&fat_lock);
    int n = fat32_read_dir_entries_locked(path, out, max_entries);
    release(&fat_lock);
    return n;
}

int fat32_read_root_entries(FatDirInfo *out, int max_entries)
{
    return fat32_read_dir_entries("/", out, max_entries);
}