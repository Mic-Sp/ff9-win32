/* Win32 disc mod override layer: disc<N>/patch.bin (FF9P format).
 * Format: "FF9P" magic + le32 run_count, then run_count * 12 bytes of
 * { img_sector, sector_count, file_offset } relative to FF9.IMG, followed by
 * 2048-byte Mode 2 Form 1 user-data sector payloads.
 * Runs touching relocated code overlays (FF9.IMG directory 0), ISO PVD (LBA 16),
 * or FF9.IMG header sectors (base, base + 1) are rejected at load time. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mod_registry.h"
#include "platform.h"
#include "psx_runtime.h"

typedef struct {
    unsigned int lba;
    unsigned int count;
    unsigned int off;
} ModRun;

static HANDLE mod_file = INVALID_HANDLE_VALUE;
static ModRun *mod_runs;
static unsigned int mod_n_runs;
static int mod_active;
static int mounted_disc;
static unsigned int mounted_img_base;
static int (*mounted_is_overlay)(unsigned int lba);

static unsigned int le32(const unsigned char *p) {
    return (unsigned int)p[0] |
           ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) |
           ((unsigned int)p[3] << 24);
}

static int mod_read_at(HANDLE h, unsigned long long pos, void *buf, unsigned int bytes) {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)pos;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN))
        return 0;
    unsigned char *q = (unsigned char *)buf;
    while (bytes > 0) {
        DWORD got = 0;
        if (!ReadFile(h, q, bytes, &got, NULL) || got == 0)
            return 0;
        q += got;
        bytes -= got;
    }
    return 1;
}

static void mod_reset(void) {
    if (mod_file != INVALID_HANDLE_VALUE) {
        CloseHandle(mod_file);
        mod_file = INVALID_HANDLE_VALUE;
    }
    free(mod_runs);
    mod_runs = NULL;
    mod_n_runs = 0;
    mod_active = 0;
}

int psx_cd_mod_init(int disc, unsigned int ff9img_base, int (*is_overlay_lba)(unsigned int lba)) {
    mounted_disc = disc;
    mounted_img_base = ff9img_base;
    mounted_is_overlay = is_overlay_lba;
    mod_reset();

    char rel[48], path[MOD_REGISTRY_PATH_SIZE];
    snprintf(rel, sizeof(rel), "disc%d/patch.bin", disc);
    if (!mod_registry_resolve(rel, path, sizeof(path)))
        return 0;

    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;

    LARGE_INTEGER li_size;
    if (!GetFileSizeEx(f, &li_size) || li_size.QuadPart < 8) {
        port_log("cd_mods: ignoring invalid %s (too small)\n", path);
        CloseHandle(f);
        return 0;
    }
    unsigned long long file_size = (unsigned long long)li_size.QuadPart;

    unsigned char hdr[8];
    if (!mod_read_at(f, 0, hdr, 8) || memcmp(hdr, "FF9P", 4) != 0) {
        port_log("cd_mods: ignoring %s (bad FF9P header)\n", path);
        CloseHandle(f);
        return 0;
    }

    unsigned int raw_count = le32(hdr + 4);
    if (raw_count == 0 || 8ULL + (unsigned long long)raw_count * 12ULL > file_size) {
        port_log("cd_mods: ignoring %s (invalid run count %u)\n", path, raw_count);
        CloseHandle(f);
        return 0;
    }

    if (ff9img_base == 0) {
        port_log("cd_mods: ignoring %s (FF9.IMG not found)\n", path);
        CloseHandle(f);
        return 0;
    }

    ModRun *runs = (ModRun *)malloc((size_t)raw_count * sizeof(ModRun));
    if (!runs) {
        port_log("cd_mods: out of memory loading %s (%u runs)\n", path, raw_count);
        CloseHandle(f);
        return 0;
    }

    unsigned int kept = 0, skipped = 0;
    for (unsigned int i = 0; i < raw_count; i++) {
        unsigned char ent[12];
        if (!mod_read_at(f, 8ULL + (unsigned long long)i * 12ULL, ent, 12)) {
            port_log("cd_mods: short read in %s run table at entry %u\n", path, i);
            break;
        }
        unsigned int img_sec = le32(ent);
        unsigned int count = le32(ent + 4);
        unsigned int off = le32(ent + 8);

        if (count == 0 || img_sec > ~0u - ff9img_base) {
            port_log("cd_mods: skipping %s run %u (invalid range)\n", path, i);
            skipped++;
            continue;
        }
        unsigned int lba = ff9img_base + img_sec;
        if (count > ~0u - lba) {
            port_log("cd_mods: skipping %s run %u (LBA overflow)\n", path, i);
            skipped++;
            continue;
        }
        unsigned long long end_off = (unsigned long long)off + (unsigned long long)count * 2048ULL;
        if (end_off > file_size) {
            port_log("cd_mods: skipping %s run %u (payload past EOF)\n", path, i);
            skipped++;
            continue;
        }

        unsigned int end_lba = lba + count;
        int bad = 0;
        const char *reason = NULL;
        if (lba <= 16u && 16u < end_lba) {
            bad = 1;
            reason = "ISO PVD (LBA 16)";
        } else if (lba <= ff9img_base && ff9img_base < end_lba) {
            bad = 1;
            reason = "FF9.IMG header";
        } else if (lba <= ff9img_base + 1u && ff9img_base + 1u < end_lba) {
            bad = 1;
            reason = "FF9.IMG file table";
        } else if (is_overlay_lba) {
            for (unsigned int s = lba; s < end_lba; s++) {
                if (is_overlay_lba(s)) {
                    bad = 1;
                    reason = "relocated code overlay";
                    break;
                }
            }
        }
        if (bad) {
            port_log("cd_mods: skipping %s run %u (LBA %u+%u overlaps %s)\n",
                     path, i, lba, count, reason);
            skipped++;
            continue;
        }

        runs[kept].lba = lba;
        runs[kept].count = count;
        runs[kept].off = off;
        kept++;
    }

    if (kept == 0) {
        free(runs);
        CloseHandle(f);
        port_log("cd_mods: no valid runs loaded from %s (skipped %u)\n", path, skipped);
        return 0;
    }

    mod_file = f;
    mod_runs = runs;
    mod_n_runs = kept;
    mod_active = 1;
    port_log("cd_mods: loaded %u runs from %s (skipped %u)\n", kept, path, skipped);
    return 1;
}

/* The game thread also owns the normal disc init and patched-sector reads. */
void psx_cd_mod_reload(void) {
    if (mounted_disc)
        psx_cd_mod_init(mounted_disc, mounted_img_base, mounted_is_overlay);
}

int psx_cd_mod_apply(unsigned int lba, unsigned char *user2048) {
    if (!mod_active)
        return 0;
    for (unsigned int i = 0; i < mod_n_runs; i++) {
        if (lba - mod_runs[i].lba < mod_runs[i].count) {
            unsigned long long pos = (unsigned long long)mod_runs[i].off +
                                     (unsigned long long)(lba - mod_runs[i].lba) * 2048ULL;
            if (!mod_read_at(mod_file, pos, user2048, 2048))
                port_fatal("cd_mods: can't read modded sector %u", lba);
            return 1;
        }
    }
    return 0;
}

int psx_cd_mod_overlaps(unsigned int lba, unsigned int count) {
    if (!mod_active || count == 0)
        return 0;
    for (unsigned int i = 0; i < mod_n_runs; i++) {
        if (lba < mod_runs[i].lba + mod_runs[i].count && mod_runs[i].lba < lba + count)
            return 1;
    }
    return 0;
}
