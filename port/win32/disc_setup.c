/* Zero-dependency First-Run 4-Disc Setup helper (--setup <dir>).
 * Ported from decomp/tools/extract_disc.py with self-contained SHA-1 and
 * Win32 64-bit file I/O (CreateHardLinkA with buffered copy fallback). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <direct.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "disc_setup.h"

enum {
    RAW_SECTOR_SIZE = 2352,
    M2F1_USER_OFFSET = 24,
    M2F1_USER_SIZE = 2048
};

static const char *const NTSC_U_EXES[4] = {
    "SLUS_012.51",
    "SLUS_012.95",
    "SLUS_012.96",
    "SLUS_012.97"
};

static const char *const DISC1_EXE_SHA1 = "e37e8c4dc7c374a06375f312b366f79b8fbd1764";

/* ---- Minimal self-contained FIPS 180-4 SHA-1 ---- */
typedef struct {
    uint32_t h[5];
    uint64_t total_bytes;
    uint8_t buf[64];
    size_t buf_len;
} Sha1Ctx;

static inline uint32_t rol32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static void sha1_init(Sha1Ctx *ctx) {
    ctx->h[0] = 0x67452301u;
    ctx->h[1] = 0xEFCDAB89u;
    ctx->h[2] = 0x98BADCFEu;
    ctx->h[3] = 0x10325476u;
    ctx->h[4] = 0xC3D2E1F0u;
    ctx->total_bytes = 0;
    ctx->buf_len = 0;
}

static void sha1_block(Sha1Ctx *ctx, const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8)  |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1u);
    }

    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3], e = ctx->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t temp = rol32(a, 5u) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30u);
        b = a;
        a = temp;
    }

    ctx->h[0] += a;
    ctx->h[1] += b;
    ctx->h[2] += c;
    ctx->h[3] += d;
    ctx->h[4] += e;
}

static void sha1_update(Sha1Ctx *ctx, const uint8_t *data, size_t len) {
    ctx->total_bytes += (uint64_t)len;
    if (ctx->buf_len > 0) {
        size_t need = 64u - ctx->buf_len;
        if (len < need) {
            memcpy(ctx->buf + ctx->buf_len, data, len);
            ctx->buf_len += len;
            return;
        }
        memcpy(ctx->buf + ctx->buf_len, data, need);
        sha1_block(ctx, ctx->buf);
        data += need;
        len -= need;
        ctx->buf_len = 0;
    }
    while (len >= 64u) {
        sha1_block(ctx, data);
        data += 64u;
        len -= 64u;
    }
    if (len > 0) {
        memcpy(ctx->buf, data, len);
        ctx->buf_len = len;
    }
}

static void sha1_final_hex(Sha1Ctx *ctx, char out_hex[41]) {
    uint64_t total_bits = ctx->total_bytes * 8ULL;
    uint8_t pad = 0x80u;
    sha1_update(ctx, &pad, 1u);
    uint8_t zero = 0;
    while (ctx->buf_len != 56u) {
        sha1_update(ctx, &zero, 1u);
    }
    uint8_t len_be[8];
    for (int i = 0; i < 8; i++) {
        len_be[i] = (uint8_t)(total_bits >> (56 - i * 8));
    }
    sha1_update(ctx, len_be, 8u);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 5; i++) {
        uint32_t v = ctx->h[i];
        for (int j = 0; j < 8; j++) {
            out_hex[i * 8 + j] = hex[(v >> (28 - j * 4)) & 0xFu];
        }
    }
    out_hex[40] = '\0';
}

/* ---- Helpers ---- */
static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int has_image_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    return (_stricmp(dot, ".bin") == 0 || _stricmp(dot, ".img") == 0);
}

static int read_sector_user(HANDLE h, uint32_t lba, uint8_t out[M2F1_USER_SIZE], int check_sync) {
    uint8_t raw[RAW_SECTOR_SIZE];
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)lba * (LONGLONG)RAW_SECTOR_SIZE;
    if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN))
        return 0;
    DWORD got = 0;
    if (!ReadFile(h, raw, (DWORD)sizeof(raw), &got, NULL) || got != (DWORD)sizeof(raw))
        return 0;
    if (check_sync) {
        static const uint8_t sync[12] = {
            0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
        };
        if (memcmp(raw, sync, 12) != 0)
            return 0;
    }
    memcpy(out, raw + M2F1_USER_OFFSET, M2F1_USER_SIZE);
    return 1;
}

typedef struct {
    int found;
    char path[MAX_PATH];
    uint32_t exe_lba;
    uint32_t exe_size;
    uint64_t file_size;
} DiscCandidate;

/* Returns 1..4 if an NTSC-U FF9 disc is identified, 0 if not an FF9 NTSC-U image. */
static int probe_disc_image(const char *path, uint32_t *out_exe_lba, uint32_t *out_exe_size,
                            uint64_t *out_file_size) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < (LONGLONG)RAW_SECTOR_SIZE * 17LL ||
        (fsz.QuadPart % (LONGLONG)RAW_SECTOR_SIZE) != 0) {
        CloseHandle(h);
        return 0;
    }

    uint8_t pvd[M2F1_USER_SIZE];
    if (!read_sector_user(h, 16u, pvd, 1) || memcmp(pvd + 1, "CD001", 5) != 0) {
        CloseHandle(h);
        return 0;
    }

    const uint32_t root_lba = read_le32(pvd + 156 + 2);
    const uint32_t root_size = read_le32(pvd + 156 + 10);
    if (root_size == 0 || root_size > 256u * 1024u) {
        CloseHandle(h);
        return 0;
    }

    const uint32_t root_sectors = (root_size + M2F1_USER_SIZE - 1u) / M2F1_USER_SIZE;
    uint8_t *dir_buf = (uint8_t *)malloc((size_t)root_sectors * M2F1_USER_SIZE);
    if (!dir_buf) {
        CloseHandle(h);
        return 0;
    }

    int ok = 1;
    for (uint32_t s = 0; s < root_sectors; s++) {
        if (!read_sector_user(h, root_lba + s, dir_buf + (size_t)s * M2F1_USER_SIZE, 0)) {
            ok = 0;
            break;
        }
    }
    CloseHandle(h);
    if (!ok) {
        free(dir_buf);
        return 0;
    }

    int matched_disc = 0;
    uint32_t i = 0;
    while (i < root_size) {
        const uint8_t rec_len = dir_buf[i];
        if (rec_len == 0) {
            i = (i / M2F1_USER_SIZE + 1u) * M2F1_USER_SIZE;
            continue;
        }
        if (i + rec_len > root_size || rec_len < 34u)
            break;
        const uint8_t name_len = dir_buf[i + 32];
        if (33u + name_len <= rec_len && name_len > 0) {
            char name[128];
            size_t copy_len = (name_len < sizeof(name) - 1u) ? (size_t)name_len : (sizeof(name) - 1u);
            memcpy(name, dir_buf + i + 33, copy_len);
            name[copy_len] = '\0';
            char *semi = strchr(name, ';');
            if (semi) *semi = '\0';

            for (int d = 0; d < 4; d++) {
                if (_stricmp(name, NTSC_U_EXES[d]) == 0) {
                    matched_disc = d + 1;
                    if (out_exe_lba) *out_exe_lba = read_le32(dir_buf + i + 2);
                    if (out_exe_size) *out_exe_size = read_le32(dir_buf + i + 10);
                    if (out_file_size) *out_file_size = (uint64_t)fsz.QuadPart;
                    break;
                }
            }
            if (matched_disc)
                break;
        }
        i += rec_len;
    }

    free(dir_buf);
    return matched_disc;
}

static int verify_disc1_sha1(const DiscCandidate *c, char out_hex[41]) {
    HANDLE h = CreateFileA(c->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;

    Sha1Ctx sha;
    sha1_init(&sha);
    uint8_t sec[M2F1_USER_SIZE];
    uint32_t remaining = c->exe_size;
    uint32_t lba = c->exe_lba;
    while (remaining > 0) {
        if (!read_sector_user(h, lba++, sec, 0)) {
            CloseHandle(h);
            return 0;
        }
        uint32_t chunk = (remaining < M2F1_USER_SIZE) ? remaining : M2F1_USER_SIZE;
        sha1_update(&sha, sec, (size_t)chunk);
        remaining -= chunk;
    }
    CloseHandle(h);
    sha1_final_hex(&sha, out_hex);
    return strcmp(out_hex, DISC1_EXE_SHA1) == 0;
}

static int mkdir_recursive(const char *path) {
    char tmp[MAX_PATH];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return 0;
    memcpy(tmp, path, len + 1u);

    for (size_t i = 0; i < len; i++) {
        if (tmp[i] == '\\') tmp[i] = '/';
    }
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }

    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            if (i == 2 && tmp[1] == ':')
                continue; /* skip drive root "C:/" */
            tmp[i] = '\0';
            _mkdir(tmp);
            tmp[i] = '/';
        }
    }
    _mkdir(tmp);

    DWORD attr = GetFileAttributesA(tmp);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static int is_same_file(const char *a, const char *b) {
    HANDLE ha = CreateFileA(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (ha == INVALID_HANDLE_VALUE) return 0;
    HANDLE hb = CreateFileA(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hb == INVALID_HANDLE_VALUE) {
        CloseHandle(ha);
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int same = 0;
    if (GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib)) {
        same = (ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                ia.nFileIndexHigh == ib.nFileIndexHigh &&
                ia.nFileIndexLow == ib.nFileIndexLow);
    }
    CloseHandle(ha);
    CloseHandle(hb);
    return same;
}

typedef struct {
    DiscSetupProgress callback;
    void *user;
} Reporter;

static void report(const Reporter *reporter, int disc, enum DiscSetupStatus status,
                   int percent, const char *format, ...) {
    char message[3 * MAX_PATH];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    if (reporter->callback) {
        reporter->callback(reporter->user, disc, status, percent, message);
    } else if (status == DISC_SETUP_INSTALLING) {
        fprintf(stderr, "\rsetup: [%d/4] %s %3d%%", disc, message, percent);
        fflush(stderr);
    } else if (*message) {
        fprintf(stderr, "%s\n", message);
    }
}

static int copy_file_buffered(const char *src, const char *dst, uint64_t total_size,
                              int disc_num, const Reporter *reporter) {
    HANDLE hs = CreateFileA(src, GENERIC_READ, FILE_SHARE_READ,
                            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hs == INVALID_HANDLE_VALUE)
        return 0;
    HANDLE hd = CreateFileA(dst, GENERIC_WRITE, 0,
                            NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hd == INVALID_HANDLE_VALUE) {
        CloseHandle(hs);
        return 0;
    }

    const size_t buf_sz = 1024u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(buf_sz);
    if (!buf) {
        CloseHandle(hs);
        CloseHandle(hd);
        DeleteFileA(dst);
        return 0;
    }

    uint64_t copied = 0;
    int last_pct = -1;
    int ok = 1;
    for (;;) {
        DWORD rd = 0;
        if (!ReadFile(hs, buf, (DWORD)buf_sz, &rd, NULL)) {
            ok = 0;
            break;
        }
        if (rd == 0)
            break;
        DWORD wr = 0;
        if (!WriteFile(hd, buf, rd, &wr, NULL) || wr != rd) {
            ok = 0;
            break;
        }
        copied += (uint64_t)wr;
        if (total_size > 0) {
            int pct = copied >= total_size ? 100 : (int)(copied * 100ULL / total_size);
            if (pct != last_pct && (reporter->callback || pct % 10 == 0)) {
                last_pct = pct;
                report(reporter, disc_num, DISC_SETUP_INSTALLING, pct,
                       "Copying FF9 CD%d.img", disc_num);
            }
        }
    }
    if (!reporter->callback && last_pct >= 0) {
        fputs("\r                                                  \r", stderr);
        fflush(stderr);
    }

    ok = ok && copied == total_size && FlushFileBuffers(hd);
    free(buf);
    CloseHandle(hs);
    CloseHandle(hd);
    if (!ok)
        DeleteFileA(dst);
    return ok;
}

int disc_setup_run(const char *src_dir, const char *data_dir) {
    return disc_setup_run_with_progress(src_dir, data_dir, NULL, NULL);
}

int disc_setup_run_with_progress(const char *src_dir, const char *data_dir,
                                 DiscSetupProgress progress, void *user) {
    const Reporter reporter = {progress, user};
    if (!src_dir || !*src_dir || !data_dir || !*data_dir) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: invalid source or data directory");
        return 0;
    }

    DWORD attr = GetFileAttributesA(src_dir);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: source directory does not exist: %s", src_dir);
        return 0;
    }

    char pattern[MAX_PATH];
    const size_t slen = strlen(src_dir);
    const char *sep = (slen > 0 && (src_dir[slen - 1] == '/' || src_dir[slen - 1] == '\\')) ? "" : "/";
    if (snprintf(pattern, sizeof(pattern), "%s%s*", src_dir, sep) >= (int)sizeof(pattern)) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: source path too long: %s", src_dir);
        return 0;
    }

    report(&reporter, 0, DISC_SETUP_MESSAGE, 0,
           "setup: scanning %s for NTSC-U FF9 disc images (.bin/.img)...", src_dir);

    DiscCandidate discs[4];
    memset(discs, 0, sizeof(discs));

    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: failed to scan directory: %s", src_dir);
        return 0;
    }

    int dup_err = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (!has_image_ext(fd.cFileName))
            continue;

        char full[MAX_PATH];
        if (snprintf(full, sizeof(full), "%s%s%s", src_dir, sep, fd.cFileName) >= (int)sizeof(full))
            continue;

        uint32_t exe_lba = 0, exe_size = 0;
        uint64_t file_size = 0;
        const int disc_num = probe_disc_image(full, &exe_lba, &exe_size, &file_size);
        if (disc_num < 1 || disc_num > 4)
            continue;

        DiscCandidate *slot = &discs[disc_num - 1];
        if (slot->found) {
            report(&reporter, disc_num, DISC_SETUP_INVALID, 0, "setup: duplicate Disc %d (%s) found:\n  1) %s\n  2) %s",
                    disc_num, NTSC_U_EXES[disc_num - 1], slot->path, full);
            dup_err = 1;
            continue;
        }
        slot->found = 1;
        snprintf(slot->path, sizeof(slot->path), "%s", full);
        slot->exe_lba = exe_lba;
        slot->exe_size = exe_size;
        slot->file_size = file_size;
        report(&reporter, disc_num, DISC_SETUP_FOUND, 0, "");
    } while (FindNextFileA(hf, &fd));
    DWORD scan_error = GetLastError();
    FindClose(hf);
    if (scan_error != ERROR_NO_MORE_FILES) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0,
               "setup: directory scan failed (Windows error %lu)", (unsigned long)scan_error);
        return 0;
    }

    int missing = 0;
    for (int d = 0; d < 4; d++) {
        if (!discs[d].found) {
            report(&reporter, d + 1, DISC_SETUP_MISSING, 0, "setup: missing Disc %d (expected raw 2352-byte/sector image containing %s)",
                    d + 1, NTSC_U_EXES[d]);
            missing++;
        }
    }
    if (missing > 0) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0,
               "setup: failed (%d of 4 NTSC-U discs missing in %s)", missing, src_dir);
        return 0;
    }

    if (dup_err)
        return 0;

    report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: verifying the Disc 1 executable SHA-1...");
    char actual_sha1[41];
    actual_sha1[0] = '\0';
    if (!verify_disc1_sha1(&discs[0], actual_sha1)) {
        report(&reporter, 1, DISC_SETUP_INVALID, 0, "setup: Disc 1 (%s) SHA-1 mismatch!\n  expected: %s\n  actual:   %s",
                NTSC_U_EXES[0], DISC1_EXE_SHA1, actual_sha1[0] ? actual_sha1 : "(read error)");
        return 0;
    }

    char raw_dir[MAX_PATH];
    const size_t dlen = strlen(data_dir);
    const char *dsep = (dlen > 0 && (data_dir[dlen - 1] == '/' || data_dir[dlen - 1] == '\\')) ? "" : "/";
    if (snprintf(raw_dir, sizeof(raw_dir), "%s%sraw", data_dir, dsep) >= (int)sizeof(raw_dir)) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: destination path too long: %s", data_dir);
        return 0;
    }
    if (!mkdir_recursive(raw_dir)) {
        report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: failed to create output directory: %s", raw_dir);
        return 0;
    }

    for (int d = 0; d < 4; d++) {
        char dst[MAX_PATH];
        if (snprintf(dst, sizeof(dst), "%s/FF9 CD%d.img", raw_dir, d + 1) >= (int)sizeof(dst)) {
            report(&reporter, 0, DISC_SETUP_MESSAGE, 0, "setup: destination filename too long");
            return 0;
        }
        if (is_same_file(discs[d].path, dst)) {
            report(&reporter, d + 1, DISC_SETUP_READY, 100, "[%d/4] %s OK (already in place)",
                   d + 1, NTSC_U_EXES[d]);
            continue;
        }

        /* Finish each image before replacing an existing installation. */
        char tmp[MAX_PATH];
        if (!GetTempFileNameA(raw_dir, "ff9", 0, tmp) || !DeleteFileA(tmp)) {
            report(&reporter, d + 1, DISC_SETUP_INVALID, 0,
                   "setup: cannot create a temporary file in %s", raw_dir);
            return 0;
        }
        const int linked = CreateHardLinkA(tmp, discs[d].path, NULL) != 0;
        if (!linked && !copy_file_buffered(discs[d].path, tmp, discs[d].file_size, d + 1, &reporter)) {
            report(&reporter, d + 1, DISC_SETUP_INVALID, 0,
                   "setup: failed to copy %s", discs[d].path);
            return 0;
        }
        if (!MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DWORD error = GetLastError();
            DeleteFileA(tmp);
            report(&reporter, d + 1, DISC_SETUP_INVALID, 0,
                   "setup: cannot replace %s (Windows error %lu)", dst, (unsigned long)error);
            return 0;
        }
        report(&reporter, d + 1, DISC_SETUP_READY, 100, "[%d/4] %s OK -> FF9 CD%d.img (%s)",
               d + 1, NTSC_U_EXES[d], d + 1, linked ? "hardlinked" : "copied");
    }

    report(&reporter, 0, DISC_SETUP_MESSAGE, 100, "setup: all 4 NTSC-U discs verified and ready in %s", raw_dir);
    return 1;
}
