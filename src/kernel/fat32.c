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
    fat_cache.dirty = true;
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

static bool fat32_init_locked(void)
{
    u8 mbr[SECTOR_SIZE];
    if (!emmc_read_blocks(0, 1, mbr))
    {
        kprintf("fat32: failed to read sector 0\n");
        return false;
    }

    u32 part_start = 0;
    if (mbr[510] == 0x55 && mbr[511] == 0xAA)
    {
        u8 ptype = mbr[0x1BE + 4];
        if (ptype == 0x0B || ptype == 0x0C)
            part_start = *(u32 *)(mbr + 0x1BE + 8);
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

    kprintf("fat32: mounted (part_lba=%u, spc=%u, root_clus=%u)\n",
            fs.part_lba, fs.sectors_per_cluster, fs.root_cluster);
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

    char target[11];
    to_83_name(path, target);

    u8 sec[SECTOR_SIZE];
    u32 clus = fs.root_cluster;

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
                    return true;
                }
            }
        }
        u32 nxt = next_cluster(clus);
        if (nxt >= 0x0FFFFFF8U)
        {
            nxt = alloc_cluster(clus, true);
            fat32_flush_locked();
        }
        clus = nxt;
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

    char target[11];
    to_83_name(path, target);

    u8 sec[SECTOR_SIZE];
    u32 clus = fs.root_cluster;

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
                    out->valid = true;
                    out->dirty = false;
                    out->first_cluster = ((u32)ent[i].fst_clus_hi << 16) | ent[i].fst_clus_lo;
                    out->cur_cluster = out->first_cluster;
                    out->cur_clus_idx = 0;
                    out->size = ent[i].file_size;
                    out->attr = ent[i].attr;
                    out->dir_sector = lba + s;
                    out->dir_offset = i * sizeof(FatDirEntry);
                    return true;
                }
            }
        }
        clus = next_cluster(clus);
    }
    return false;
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

    while (read_total < len && clus >= 2 && clus < 0x0FFFFFF8U)
    {
        u32 lba = cluster_to_lba(clus);
        u32 start_sec = clus_off / SECTOR_SIZE;
        u32 sec_off = clus_off % SECTOR_SIZE;

        // If the read starts mid-sector, fetch that sector separately.
        if (sec_off != 0 && start_sec < fs.sectors_per_cluster)
        {
            if (!emmc_read_blocks(lba + start_sec, 1, sec))
                return -1;
            u32 chunk = SECTOR_SIZE - sec_off;
            if (chunk > len - read_total)
                chunk = len - read_total;
            memcpy(out + read_total, sec + sec_off, chunk);
            read_total += chunk;
            start_sec++;
        }

        // Read the remaining whole sectors of this cluster in one multi-block
        // command. This is the hot path for WAD and ELF loading.
        while (read_total < len && start_sec < fs.sectors_per_cluster)
        {
            u32 avail = (fs.sectors_per_cluster - start_sec) * SECTOR_SIZE;
            u32 want = MIN(avail, len - read_total);
            u32 whole = want / SECTOR_SIZE;

            if (whole)
            {
                if (!emmc_read_blocks(lba + start_sec, whole,
                                      out + read_total))
                    return -1;
                read_total += whole * SECTOR_SIZE;
                start_sec += whole;
            }

            // A final partial sector is read into a bounce buffer so we
            // never write past the caller's length.
            if (read_total < len && start_sec < fs.sectors_per_cluster)
            {
                if (!emmc_read_blocks(lba + start_sec, 1, sec))
                    return -1;
                u32 chunk = MIN((u32)SECTOR_SIZE, len - read_total);
                memcpy(out + read_total, sec, chunk);
                read_total += chunk;
                start_sec++;
            }
        }

        clus_off = 0;

        if (read_total >= len)
            break;

        clus = next_cluster(clus);
        if (clus < 2 || clus >= 0x0FFFFFF8U)
            return -1;
        idx++;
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

static int fat32_read_root_entries_locked(FatDirInfo *out, int max_entries)
{
    if (!fs.mounted || !out || max_entries <= 0)
        return -1;

    u8 sec[SECTOR_SIZE];
    u32 clus = fs.root_cluster;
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

int fat32_read_root_entries(FatDirInfo *out, int max_entries)
{
    acquire(&fat_lock);
    int n = fat32_read_root_entries_locked(out, max_entries);
    release(&fat_lock);
    return n;
}