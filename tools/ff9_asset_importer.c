/* tools/ff9_asset_importer.c
 *
 * Pure Win32 C zero-dependency asset importer for Final Fantasy IX (Steam / GOG / Moguri Mod).
 * Parses UnityRaw (v3) / SerializedFile (v15, Unity 5.2.3p2) p0data*.bin archives directly via
 * Win32 memory-mapped I/O, decodes DXT1/DXT5/RGBA32/ARGB32/RGB24 Texture2Ds to PNG, unwraps
 * Square Enix AKB2 audio containers to clean .ogg + loop metadata, extracts TextAssets (.bgs / .bytes),
 * and slices field background atlases into ff9-win32's mods/<mod_id>/backgrounds/<field_id>/bg.json format.
 *
 * Build with CMake for the standalone importer or make win32 for the launcher.
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stddef.h>
#include <stdarg.h>
#include <math.h>
#include <limits.h>
#include "ff9_asset_importer.h"
#include "ff9_field_map_table.h"
#include "../include/ff9_ui_chrome.h"
#define FF9_UI_ASSET_NAMES
#include "../include/ff9_ui_assets.h"
#include <LzmaDec.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

/* =========================================================================
 * 1. Endian-Safe Binary Readers & Path Helpers
 * ========================================================================= */

static uint16_t rd_u16_le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t rd_u64_le(const uint8_t *p) {
    return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}
static uint64_t rd_u64_be(const uint8_t *p) {
    return ((uint64_t)rd_u32_be(p) << 32) | (uint64_t)rd_u32_be(p + 4);
}
static void wr_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v);
}

typedef struct {
    const uint8_t *base;
    size_t size;
    size_t pos;
    int big_endian;
} Reader;

static size_t align4(size_t v) { return (v + 3u) & ~(size_t)3u; }

static uint8_t r_u8(Reader *r) {
    return (r->pos < r->size) ? r->base[r->pos++] : 0;
}
static uint16_t r_u16(Reader *r) {
    if (r->pos + 2 > r->size) { r->pos = r->size; return 0; }
    uint16_t v = r->big_endian
        ? (uint16_t)(((uint16_t)r->base[r->pos] << 8) | r->base[r->pos + 1])
        : rd_u16_le(r->base + r->pos);
    r->pos += 2;
    return v;
}
static uint32_t r_u32(Reader *r) {
    if (r->pos + 4 > r->size) { r->pos = r->size; return 0; }
    uint32_t v = r->big_endian ? rd_u32_be(r->base + r->pos) : rd_u32_le(r->base + r->pos);
    r->pos += 4;
    return v;
}
static int32_t r_i32(Reader *r) { return (int32_t)r_u32(r); }
static uint64_t r_u64(Reader *r) {
    if (r->pos + 8 > r->size) { r->pos = r->size; return 0; }
    uint64_t v = r->big_endian ? rd_u64_be(r->base + r->pos) : rd_u64_le(r->base + r->pos);
    r->pos += 8;
    return v;
}
static int r_cstr(Reader *r, char *out, size_t cap) {
    size_t i = 0;
    while (r->pos < r->size) {
        uint8_t c = r->base[r->pos++];
        if (c == 0) {
            if (cap > 0) out[i < cap ? i : cap - 1] = '\0';
            return 1;
        }
        if (i + 1 < cap) out[i] = (char)c;
        i++;
    }
    if (cap > 0) out[0] = '\0';
    return 0;
}

/* Create directory hierarchy recursively (UTF-8 path -> Win32 Wide) */
static void ensure_parent_dirs(const char *utf8_file_path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", utf8_file_path);
    for (char *p = tmp; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (strlen(tmp) > 0 && tmp[strlen(tmp) - 1] != ':') {
                wchar_t wdir[1024];
                MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wdir, 1024);
                CreateDirectoryW(wdir, NULL);
            }
            *p = '\\';
            (void)saved;
        }
    }
}

static int write_binary_file(const char *utf8_path, const void *data, size_t len) {
    ensure_parent_dirs(utf8_path);
    wchar_t wpath[1024];
    MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, 1024);
    HANDLE hf = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    const uint8_t *ptr = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        DWORD chunk = (rem > 0x4000000u) ? 0x4000000u : (DWORD)rem;
        DWORD written = 0;
        if (!WriteFile(hf, ptr, chunk, &written, NULL) || written != chunk) {
            CloseHandle(hf);
            return 0;
        }
        ptr += chunk;
        rem -= chunk;
    }
    CloseHandle(hf);
    return 1;
}

static void sanitize_rel_path(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 1 < cap; i++) {
        char c = in[i];
        if (c == '\\') c = '/';
        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
        out[j++] = c;
    }
    out[j] = '\0';
}

static int has_suffix(const char *name, const char *suffix) {
    size_t len = strlen(name), suffix_len = strlen(suffix);
    return len >= suffix_len && _stricmp(name + len - suffix_len, suffix) == 0;
}

/* =========================================================================
 * 2. Zero-Dependency Valid PNG Writer (RGBA8 -> Stored Zlib PNG)
 * ========================================================================= */

static uint32_t crc32_calc(const uint8_t *data, size_t len) {
    static uint32_t table[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

static int write_png_rgba8(const char *utf8_path, uint32_t w, uint32_t h, const uint8_t *rgba) {
    if (w == 0 || h == 0 || !rgba) return 0;
    size_t row_bytes = (size_t)w * 4u + 1u; /* +1 filter byte (0) per scanline */
    size_t raw_size  = row_bytes * (size_t)h;
    size_t num_blocks = (raw_size + 65534u) / 65535u;
    size_t idat_len  = 2u + raw_size + num_blocks * 5u + 4u; /* zlib hdr + blocks + adler32 */
    size_t total_cap = 8u + (12u + 13u) + (12u + idat_len) + 12u;

    uint8_t *png = (uint8_t *)malloc(total_cap);
    if (!png) return 0;
    size_t p = 0;

    /* PNG Signature */
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    memcpy(png + p, sig, 8); p += 8;

    /* IHDR Chunk */
    wr_u32_be(png + p, 13); p += 4;
    size_t ihdr_tag = p;
    memcpy(png + p, "IHDR", 4); p += 4;
    wr_u32_be(png + p, w); p += 4;
    wr_u32_be(png + p, h); p += 4;
    png[p++] = 8; /* bit depth */
    png[p++] = 6; /* color type: RGBA */
    png[p++] = 0; png[p++] = 0; png[p++] = 0;
    wr_u32_be(png + p, crc32_calc(png + ihdr_tag, 17)); p += 4;

    /* Build raw filtered scanlines transiently or stream into IDAT */
    uint8_t *raw = (uint8_t *)malloc(raw_size);
    if (!raw) { free(png); return 0; }
    uint32_t s1 = 1, s2 = 0;
    for (uint32_t y = 0; y < h; y++) {
        size_t dst_off = (size_t)y * row_bytes;
        raw[dst_off] = 0; /* Filter type 0 (None) */
        memcpy(raw + dst_off + 1, rgba + (size_t)y * (size_t)w * 4u, (size_t)w * 4u);
    }
    /* Compute Adler-32 over raw filtered stream */
    const uint8_t *ap = raw;
    size_t arem = raw_size;
    while (arem > 0) {
        size_t tlen = arem > 5552u ? 5552u : arem;
        arem -= tlen;
        for (size_t i = 0; i < tlen; i++) { s1 += *ap++; s2 += s1; }
        s1 %= 65521u; s2 %= 65521u;
    }
    uint32_t adler = (s2 << 16) | s1;

    /* IDAT Chunk */
    wr_u32_be(png + p, (uint32_t)idat_len); p += 4;
    size_t idat_tag = p;
    memcpy(png + p, "IDAT", 4); p += 4;
    png[p++] = 0x78; png[p++] = 0x01; /* zlib header (no compression/low) */

    size_t rpos = 0;
    while (rpos < raw_size) {
        uint16_t blen = (raw_size - rpos > 65535u) ? 65535u : (uint16_t)(raw_size - rpos);
        uint8_t bfinal = (rpos + blen >= raw_size) ? 1u : 0u;
        png[p++] = bfinal;
        png[p++] = (uint8_t)(blen & 0xFFu);
        png[p++] = (uint8_t)(blen >> 8);
        uint16_t nlen = (uint16_t)~blen;
        png[p++] = (uint8_t)(nlen & 0xFFu);
        png[p++] = (uint8_t)(nlen >> 8);
        memcpy(png + p, raw + rpos, blen);
        p += blen;
        rpos += blen;
    }
    free(raw);

    wr_u32_be(png + p, adler); p += 4;
    wr_u32_be(png + p, crc32_calc(png + idat_tag, 4u + idat_len)); p += 4;

    /* IEND Chunk */
    wr_u32_be(png + p, 0); p += 4;
    memcpy(png + p, "IEND", 4); p += 4;
    wr_u32_be(png + p, crc32_calc((const uint8_t *)"IEND", 4)); p += 4;

    int ok = write_binary_file(utf8_path, png, p);
    free(png);
    return ok;
}

/* =========================================================================
 * 3. Pure-C DXT1 (BC1), DXT5 (BC3), RGBA32, ARGB32, RGB24 Texture2D Decoder
 *    (Automatically flips Unity's bottom-to-top image rows to top-down PNG)
 * ========================================================================= */

static void rgb565_to_rgb8(uint16_t c, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t rv = (c >> 11) & 31u;
    uint32_t gv = (c >> 5)  & 63u;
    uint32_t bv = (c)       & 31u;
    *r = (uint8_t)((rv << 3) | (rv >> 2));
    *g = (uint8_t)((gv << 2) | (gv >> 4));
    *b = (uint8_t)((bv << 3) | (bv >> 2));
}

/* Unity TextureFormat enum constants (Unity 5.2) */
enum {
    UTEX_ALPHA8   = 1,
    UTEX_ARGB4444 = 2,
    UTEX_RGB24    = 3,
    UTEX_RGBA32   = 4,
    UTEX_ARGB32   = 5,
    UTEX_RGB565   = 7,
    UTEX_DXT1     = 10,
    UTEX_DXT5     = 12,
    UTEX_RGBA4444 = 13,
    UTEX_BGRA32   = 14
};

static uint8_t *decode_unity_texture2d(uint32_t w, uint32_t h, int32_t fmt,
                                       const uint8_t *src, size_t src_len) {
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return NULL;
    size_t out_bytes = (size_t)w * (size_t)h * 4u;
    uint8_t *dst = (uint8_t *)calloc(1, out_bytes);
    if (!dst) return NULL;

    if (fmt == UTEX_RGBA32 || fmt == UTEX_ARGB32 || fmt == UTEX_BGRA32 || fmt == UTEX_RGB24 || fmt == UTEX_RGB565) {
        size_t bpp = fmt == UTEX_RGB565 ? 2u : fmt == UTEX_RGB24 ? 3u : 4u;
        if (src_len < (size_t)w * (size_t)h * bpp) { free(dst); return NULL; }
        for (uint32_t y = 0; y < h; y++) {
            uint32_t dst_y = h - 1u - y; /* Flip vertically */
            const uint8_t *srow = src + (size_t)y * (size_t)w * bpp;
            uint8_t *drow = dst + (size_t)dst_y * (size_t)w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                if (fmt == UTEX_RGBA32) {
                    drow[x*4+0] = srow[x*4+0]; drow[x*4+1] = srow[x*4+1];
                    drow[x*4+2] = srow[x*4+2]; drow[x*4+3] = srow[x*4+3];
                } else if (fmt == UTEX_ARGB32) {
                    drow[x*4+0] = srow[x*4+1]; drow[x*4+1] = srow[x*4+2];
                    drow[x*4+2] = srow[x*4+3]; drow[x*4+3] = srow[x*4+0];
                } else if (fmt == UTEX_BGRA32) {
                    drow[x*4+0] = srow[x*4+2]; drow[x*4+1] = srow[x*4+1];
                    drow[x*4+2] = srow[x*4+0]; drow[x*4+3] = srow[x*4+3];
                } else if (fmt == UTEX_RGB565) {
                    rgb565_to_rgb8(rd_u16_le(srow + x * 2u), drow + x * 4u,
                                   drow + x * 4u + 1, drow + x * 4u + 2);
                    drow[x*4+3] = 255;
                } else { /* RGB24 */
                    drow[x*4+0] = srow[x*3+0]; drow[x*4+1] = srow[x*3+1];
                    drow[x*4+2] = srow[x*3+2]; drow[x*4+3] = 255;
                }
            }
        }
        return dst;
    }

    if (fmt == UTEX_DXT1 || fmt == UTEX_DXT5) {
        uint32_t bw = (w + 3u) / 4u;
        uint32_t bh = (h + 3u) / 4u;
        size_t block_stride = (fmt == UTEX_DXT5) ? 16u : 8u;
        if (src_len < (size_t)bw * (size_t)bh * block_stride) { free(dst); return NULL; }

        const uint8_t *bp = src;
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++, bp += block_stride) {
                uint8_t alpha_lut[8] = {255,255,255,255,255,255,255,255};
                uint64_t alpha_bits = 0;
                const uint8_t *cp = bp;

                if (fmt == UTEX_DXT5) {
                    uint8_t a0 = bp[0], a1 = bp[1];
                    alpha_lut[0] = a0; alpha_lut[1] = a1;
                    if (a0 > a1) {
                        for (int k = 1; k <= 6; k++)
                            alpha_lut[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
                    } else {
                        for (int k = 1; k <= 4; k++)
                            alpha_lut[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5);
                        alpha_lut[6] = 0; alpha_lut[7] = 255;
                    }
                    for (int k = 0; k < 6; k++)
                        alpha_bits |= ((uint64_t)bp[2 + k]) << (8 * k);
                    cp = bp + 8;
                }

                uint16_t c0 = rd_u16_le(cp);
                uint16_t c1 = rd_u16_le(cp + 2);
                uint32_t cbits = rd_u32_le(cp + 4);

                uint8_t pal[4][4];
                rgb565_to_rgb8(c0, &pal[0][0], &pal[0][1], &pal[0][2]); pal[0][3] = 255;
                rgb565_to_rgb8(c1, &pal[1][0], &pal[1][1], &pal[1][2]); pal[1][3] = 255;

                if (fmt == UTEX_DXT5 || c0 > c1) {
                    for (int ch = 0; ch < 3; ch++) {
                        pal[2][ch] = (uint8_t)((2 * pal[0][ch] + pal[1][ch]) / 3);
                        pal[3][ch] = (uint8_t)((pal[0][ch] + 2 * pal[1][ch]) / 3);
                    }
                    pal[2][3] = 255; pal[3][3] = 255;
                } else {
                    for (int ch = 0; ch < 3; ch++)
                        pal[2][ch] = (uint8_t)((pal[0][ch] + pal[1][ch]) / 2);
                    pal[2][3] = 255;
                    pal[3][0] = pal[3][1] = pal[3][2] = 0; pal[3][3] = 0;
                }

                for (uint32_t py = 0; py < 4; py++) {
                    uint32_t sy = by * 4u + py;
                    if (sy >= h) continue;
                    uint32_t dst_y = h - 1u - sy; /* Flip vertically */
                    for (uint32_t px = 0; px < 4; px++) {
                        uint32_t sx = bx * 4u + px;
                        if (sx >= w) continue;
                        uint32_t idx = py * 4u + px;
                        uint32_t ci  = (cbits >> (2u * idx)) & 0x3u;
                        uint8_t *outp = dst + ((size_t)dst_y * (size_t)w + (size_t)sx) * 4u;
                        outp[0] = pal[ci][0];
                        outp[1] = pal[ci][1];
                        outp[2] = pal[ci][2];
                        if (fmt == UTEX_DXT5) {
                            uint32_t ai = (uint32_t)((alpha_bits >> (3u * idx)) & 0x7u);
                            outp[3] = alpha_lut[ai];
                        } else {
                            outp[3] = pal[ci][3];
                        }
                    }
                }
            }
        }
        return dst;
    }

    free(dst);
    return NULL;
}

/* =========================================================================
 * 4. Unity 5.2 TypeTree Built-in Common String Table & TypeTree Parser
 *    (Verified against p0data7.bin & p0data11.bin v15 hex dumps!)
 * ========================================================================= */

/* Unity's built-in common string blob (offsets with bit 31 set: 0x80000000 | off).
 * We only need accurate lookup for common field names & fallback when custom str_buf is used. */
static const char *lookup_unity_common_str(uint32_t raw_off, const char *local_buf, uint32_t local_len) {
    if ((raw_off & 0x80000000u) == 0) {
        return (raw_off < local_len) ? (local_buf + raw_off) : "";
    }
    /* Known key Unity 5.2 common string offsets verified against Unity 5.2.3p2: */
    uint32_t off = raw_off & 0x7FFFFFFFu;
    switch (off) {
        case 0x0000: return "AABB";
        case 0x0037: return "Base";
        case 0x0076: return "char";
        case 0x00DE: return "int";
        case 0x00E2: return " list";
        case 0x0131: return "m_ForcedFallbackFormat";
        case 0x01AB: return "m_Name";
        case 0x01DB: return "m_PathID";
        case 0x01F6: return "m_Script";
        case 0x0234: return "MonoBehaviour";
        case 0x02F9: return "SInt64";
        case 0x0348: return "string";
        case 0x036A: return "Texture2D";
        case 0x039B: return "UInt8";
        default:     return "_builtin_";
    }
}

typedef struct {
    uint16_t version;
    uint8_t  level;
    uint8_t  is_array;
    uint32_t type_str_off;
    uint32_t name_str_off;
    int32_t  byte_size;
    int32_t  index;
    int32_t  meta_flag; /* 0x4000 = AlignBytes */
} TTNode;

typedef struct {
    int32_t  class_id;
    uint32_t node_count;
    TTNode  *nodes;
    char    *str_buf;
    uint32_t str_len;
} UnityTypeDesc;

typedef struct {
    int64_t  path_id;
    uint32_t byte_start;
    uint32_t byte_size;
    int32_t  type_id;
    int32_t  class_id;
    char     container_path[256];
} UnityObj;

static const char *tt_name_str(const UnityTypeDesc *td, uint32_t idx) {
    return lookup_unity_common_str(td->nodes[idx].name_str_off, td->str_buf, td->str_len);
}

/* Parse AssetBundle (ClassID 142) to map path_id -> canonical Unity container path!
 * Binary layout of Unity 5.2 AssetBundle:
 *   string m_Name;
 *   vector<PPtr<Object>> m_PreloadTable;  // [int32 count] + count * [int32 fileID, int64 pathID]
 *   map<string, AssetInfo> m_Container;   // [int32 count] + count * [string key, int32 preloadIdx, int32 preloadSize, int32 fileID, int64 pathID]
 */
static void parse_asset_bundle_container(const uint8_t *obj_buf, size_t obj_len, int big_endian,
                                         UnityObj *objs, uint32_t obj_count) {
    Reader r = { obj_buf, obj_len, 0, big_endian };
    uint32_t name_len = r_u32(&r);
    if (r.pos + name_len > r.size) return;
    r.pos = align4(r.pos + name_len);

    uint32_t preload_cnt = r_u32(&r);
    size_t preload_bytes = (size_t)preload_cnt * 12u; /* int32 fileID + int64 pathID */
    if (r.pos + preload_bytes > r.size) return;
    r.pos += preload_bytes;

    uint32_t container_cnt = r_u32(&r);
    if (container_cnt > 200000) return;

    for (uint32_t i = 0; i < container_cnt && r.pos < r.size; i++) {
        uint32_t klen = r_u32(&r);
        if (klen > 1024 || r.pos + klen > r.size) break;
        char key[256] = {0};
        size_t copy_len = klen < sizeof(key) - 1 ? klen : sizeof(key) - 1;
        memcpy(key, r.base + r.pos, copy_len);
        r.pos = align4(r.pos + klen);

        (void)r_i32(&r); /* preloadIndex */
        (void)r_i32(&r); /* preloadSize */
        int32_t file_id = r_i32(&r);
        int64_t path_id = (int64_t)r_u64(&r);

        if (file_id == 0 && path_id != 0) {
            for (uint32_t j = 0; j < obj_count; j++) {
                if (objs[j].path_id == path_id && objs[j].container_path[0] == '\0') {
                    sanitize_rel_path(key, objs[j].container_path, sizeof(objs[j].container_path));
                    break;
                }
            }
        }
    }
}

/* =========================================================================
 * 5. Texture2D (ClassID 28) & TextAsset / AKB2 / BGS Extractors
 * ========================================================================= */

typedef struct {
    char     name[256];
    int32_t  width;
    int32_t  height;
    int32_t  complete_image_size;
    int32_t  texture_format;
    int32_t  mip_count;
    const uint8_t *image_data;
    uint32_t image_data_len;
} ParsedTexture2D;

/* Exact Unity 5.2.3p2 Texture2D binary layout (verified via TypeTree of p0data11.bin):
 *   string  m_Name (aligned4)
 *   [Unity 5.2 has NO m_ForcedFallbackFormat unless version >= 2017.3; we check TypeTree nodes!]
 *   int32   m_Width
 *   int32   m_Height
 *   int32   m_CompleteImageSize
 *   int32   m_TextureFormat
 *   int32   m_MipCount (or bool m_MipMap in 5.0-5.1; checked via TypeTree!)
 */
static int parse_texture2d_obj(const uint8_t *buf, size_t len, int big_endian,
                               const UnityTypeDesc *td, ParsedTexture2D *out) {
    memset(out, 0, sizeof(*out));
    Reader r = { buf, len, 0, big_endian };

    uint32_t nlen = r_u32(&r);
    if (nlen > 1024 || r.pos + nlen > r.size) return 0;
    size_t clen = nlen < sizeof(out->name) - 1 ? nlen : sizeof(out->name) - 1;
    memcpy(out->name, buf + r.pos, clen);
    r.pos = align4(r.pos + nlen);

    /* Walk top-level (level == 1) fields from TypeTree for 100% version safety! */
    if (td && td->node_count > 2) {
        for (uint32_t idx = 1; idx < td->node_count; ) {
            TTNode *n = &td->nodes[idx];
            if (n->level != 1) { idx++; continue; }
            const char *fname = tt_name_str(td, idx);

            /* Skip m_Name (already read at idx == 1) */
            if (idx == 1) {
                idx++;
                while (idx < td->node_count && td->nodes[idx].level > 1) idx++;
                continue;
            }

            if (strcmp(fname, "image data") == 0) {
                uint32_t dlen = r_u32(&r);
                if (r.pos + dlen > r.size) return 0;
                out->image_data = buf + r.pos;
                out->image_data_len = dlen;
                return 1;
            }

            if (n->byte_size > 0) {
                size_t start_p = r.pos;
                if (strcmp(fname, "m_Width") == 0) out->width = r_i32(&r);
                else if (strcmp(fname, "m_Height") == 0) out->height = r_i32(&r);
                else if (strcmp(fname, "m_CompleteImageSize") == 0) out->complete_image_size = r_i32(&r);
                else if (strcmp(fname, "m_TextureFormat") == 0) out->texture_format = r_i32(&r);
                else if (strcmp(fname, "m_MipCount") == 0) out->mip_count = r_i32(&r);
                r.pos = start_p + (size_t)n->byte_size;
                if (n->meta_flag & 0x4000) r.pos = align4(r.pos);
            } else {
                /* Variable-size sub-struct (e.g. m_StreamData in newer Unity, or string) */
                /* In Unity 5.2 Texture2D, all fields between m_Name and 'image data' have fixed byte_size > 0 */
                break;
            }

            idx++;
            while (idx < td->node_count && td->nodes[idx].level > 1) idx++;
            /* Check if any skipped child had AlignBytes */
            if ((td->nodes[idx - 1].meta_flag & 0x4000) != 0) r.pos = align4(r.pos);
        }
    }

    /* Fallback heuristic for Unity 5.2 if TypeTree is stripped:
     * m_Width, m_Height, m_CompleteImageSize, m_TextureFormat are always the next 4 int32s,
     * and 'image data' sits near the tail [uint32 len == complete_image_size][bytes...] */
    out->width               = r_i32(&r);
    out->height              = r_i32(&r);
    out->complete_image_size = r_i32(&r);
    out->texture_format      = r_i32(&r);
    if (out->complete_image_size > 0 && (size_t)out->complete_image_size + 4u <= len) {
        /* Scan forward from current pos to find [uint32 == complete_image_size] */
        for (size_t scan = align4(r.pos); scan + 4u + (size_t)out->complete_image_size <= len; scan += 4u) {
            uint32_t cand = big_endian ? rd_u32_be(buf + scan) : rd_u32_le(buf + scan);
            if ((int32_t)cand == out->complete_image_size) {
                out->image_data = buf + scan + 4u;
                out->image_data_len = cand;
                return 1;
            }
        }
    }
    return 0;
}

/* Unwrap Square Enix AKB2 container -> embedded Ogg Vorbis + loop points */
static int extract_akb2_ogg(const uint8_t *buf, size_t len, const char *out_base_no_ext) {
    if (len < 0x40 || memcmp(buf, "AKB2", 4) != 0) return 0;

    /* AKB2 header metadata (little-endian):
     * 0x24 / 0x14..0x2C carry sample rate & loop start/end samples depending on AKB2 revision */
    uint32_t sample_rate = rd_u16_le(buf + 0x0E);
    uint32_t loop_start  = rd_u32_le(buf + 0x14);
    uint32_t loop_end    = rd_u32_le(buf + 0x18);
    /* Secondary check for AKB2 v2 offsets (FF9 Steam typically places loop samples at 0x20/0x24 or 0x14/0x18) */
    uint32_t alt_loop_s  = rd_u32_le(buf + 0x20);
    uint32_t alt_loop_e  = rd_u32_le(buf + 0x24);
    if (loop_end == 0 && alt_loop_e > alt_loop_s) {
        loop_start = alt_loop_s;
        loop_end   = alt_loop_e;
    }

    size_t ogg_off = 0;
    for (size_t i = 0x20; i + 4 <= len && i < 0x800; i += 4) {
        if (memcmp(buf + i, "OggS", 4) == 0) { ogg_off = i; break; }
    }
    if (ogg_off == 0) return 0;

    size_t ogg_len = len - ogg_off;
    /* FF9 Steam's 0x130-byte AKB2 header stores a 0x40-byte stream descriptor
     * at 0xE0. Its payload length excludes the container's alignment padding. */
    if (ogg_off == 0x130 && rd_u16_le(buf + 0xE4) == 0x40) {
        uint32_t payload_size = rd_u32_le(buf + 0xE8);
        if (payload_size < 4 || payload_size > ogg_len) return 0;
        ogg_len = payload_size;
        sample_rate = rd_u16_le(buf + 0xE6);
        loop_start = rd_u32_le(buf + 0xF0);
        loop_end = rd_u32_le(buf + 0xF4);
    }

    char ogg_path[1024], meta_path[1024];
    snprintf(ogg_path, sizeof(ogg_path), "%s.ogg", out_base_no_ext);
    snprintf(meta_path, sizeof(meta_path), "%s.loop.json", out_base_no_ext);

    if (!write_binary_file(ogg_path, buf + ogg_off, ogg_len)) return 0;

    char json[512];
    int jlen = snprintf(json, sizeof(json),
        "{\n"
        "  \"format\": \"AKB2_OGG\",\n"
        "  \"akb2_header_size\": %zu,\n"
        "  \"sample_rate_hint\": %u,\n"
        "  \"loop_start_sample\": %u,\n"
        "  \"loop_end_sample\": %u\n"
        "}\n",
        ogg_off, sample_rate, loop_start, loop_end);
    return write_binary_file(meta_path, json, (size_t)jlen);
}

/* =========================================================================
 * 6. Importer Configuration & SerializedFile Processor
 * ========================================================================= */

typedef struct {
    char out_mod_dir[512];
    const char *ps1_data_dir;
    char mod_id[128];
    char filter_substr[128];
    int  is_moguri;
    int  moguri_overlay_only;
    int  no_steam_backfill;
    int  list_only;
    int  dump_raw_bytes;
    int  raw_field;
    int  keep_atlas;
    int  loose_layers;
    int  import_backgrounds;
    int  import_audio;
    int  import_textures;
    int  import_models;
    int  import_battlebg;
    int  import_worldmap;
    int  import_ui;
    int  ui_loose_face;
    int  ui_atlases_found;
    int  ui_failed;
    struct {
        unsigned rect[4];
        int64_t  tex_path_id;
        int      found;
    } qm_sprites[FF9_UI_QM_COUNT + 2];
    int  quiet_stdout;
    int  camera; /* -1 exports every camera */
    volatile int *cancel_requested;
    int  cancelled;
    FF9ImportProgressFn progress_cb;
    void *progress_user;
    uint32_t bundle_index;
    uint32_t bundle_count;
    uint32_t object_index;
    uint32_t object_count;
    char current_bundle[64];
    char current_item[128];
    uint32_t stat_tex_ok;
    uint32_t stat_ogg_ok;
    uint32_t stat_bgs_ok;
    uint32_t stat_bytes_ok;
    uint32_t stat_fields_ok;
    uint32_t stat_fields_failed;
} ImportContext;

static int import_is_cancelled(ImportContext *ctx) {
    if (ctx->cancelled) return 1;
    if (ctx->cancel_requested && *ctx->cancel_requested) {
        ctx->cancelled = 1;
        return 1;
    }
    return 0;
}

static void select_texture_categories(ImportContext *ctx) {
    if (ctx->import_models || ctx->import_battlebg || ctx->import_worldmap || ctx->import_ui)
        ctx->import_textures = 0;
    else if (ctx->import_textures)
        ctx->import_models = ctx->import_battlebg = ctx->import_worldmap = ctx->import_ui = 1;
}

static void import_fill_progress(const ImportContext *ctx, FF9ImportProgress *p) {
    memset(p, 0, sizeof(*p));
    p->bundle_index  = ctx->bundle_index;
    p->bundle_count  = ctx->bundle_count;
    p->object_index  = ctx->object_index;
    p->object_count  = ctx->object_count;
    snprintf(p->current_bundle, sizeof(p->current_bundle), "%s", ctx->current_bundle);
    snprintf(p->current_item, sizeof(p->current_item), "%s", ctx->current_item);
    p->fields_ok     = ctx->stat_fields_ok;
    p->fields_failed = ctx->stat_fields_failed;
    p->ogg_ok        = ctx->stat_ogg_ok;
    p->tex_ok        = ctx->stat_tex_ok;
    p->bgs_ok        = ctx->stat_bgs_ok;
    p->bytes_ok      = ctx->stat_bytes_ok;
    p->cancelled     = ctx->cancelled;
}

static void import_notify(const ImportContext *ctx, const char *log_line) {
    if (!ctx->progress_cb) return;
    FF9ImportProgress p;
    import_fill_progress(ctx, &p);
    ctx->progress_cb(ctx->progress_user, &p, log_line);
}

static void import_logf(const ImportContext *ctx, int is_err, const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!ctx->quiet_stdout) {
        FILE *out = is_err ? stderr : stdout;
        fprintf(out, "%s\n", line);
    }
    import_notify(ctx, line);
}

/* Field background wire records. The Windows target is little-endian. Read
 * with memcpy so serialized offsets need not align to the C types. */
typedef struct {
    uint16_t length, depth_shift, anim_count, overlay_count, light_count, camera_count;
    uint32_t anim_offset, overlay_offset, light_offset, camera_offset;
    int16_t org_z, cur_z, org_x, org_y, cur_x, cur_y;
    int16_t min_x, max_x, min_y, max_y, scr_x, scr_y;
} BGSCENE_DEF;

typedef struct {
    uint32_t flags_depth; /* flags:8, current Z:12, original Z:12 */
    uint16_t width, height;
    int16_t org_x, org_y, cur_x, cur_y, min_x, max_x, min_y, max_y;
    int16_t scr_x, scr_y, scroll_x, scroll_y, frac_x, frac_y;
    uint8_t camera, viewport_flags;
    uint16_t sprite_count;
    uint32_t loc_offset, prm_offset, sprite_work, tpage_work;
} BGOVERLAY_DEF;

typedef struct {
    uint16_t projection;
    int16_t rotation[3][3];
    int32_t translation[3];
    int16_t center_x, center_y, width, height;
    int16_t min_x, max_x, min_y, max_y;
    int32_t depth_offset;
} BGCAM_DEF;

typedef struct { uint32_t position; } BGSPRITE_LOC_DEF; /* Z:12, Y:10, X:10 */
typedef struct { uint32_t page, sprite; } BGSPRITE_DEF;

typedef struct {
    uint32_t flags_count, camera_frame;
    int16_t frame_rate;
    uint16_t counter;
    uint32_t frame_offset;
} BGANIM_DEF;

typedef struct { uint8_t overlay, wait; } BGANIMFRAME_DEF;

_Static_assert(sizeof(BGSCENE_DEF) == 0x34, "invalid BGS scene layout");
_Static_assert(sizeof(BGOVERLAY_DEF) == 0x38, "invalid BGS overlay layout");
_Static_assert(sizeof(BGCAM_DEF) == 0x34, "invalid BGS camera layout");
_Static_assert(sizeof(BGSPRITE_LOC_DEF) == 4, "invalid BGS tile location layout");
_Static_assert(sizeof(BGSPRITE_DEF) == 8, "invalid BGS tile parameter layout");
_Static_assert(sizeof(BGANIM_DEF) == 16 && sizeof(BGANIMFRAME_DEF) == 2, "invalid BGS animation layout");
_Static_assert(offsetof(BGSCENE_DEF, scr_x) == 0x30, "invalid BGS screen offset");
_Static_assert(offsetof(BGCAM_DEF, center_x) == 0x20, "invalid BGS camera center");
_Static_assert(offsetof(BGOVERLAY_DEF, camera) == 0x24 &&
               offsetof(BGOVERLAY_DEF, loc_offset) == 0x28 &&
               offsetof(BGOVERLAY_DEF, prm_offset) == 0x2c, "invalid BGS overlay offsets");

enum {
    BG_TILE_PSX = 16,
    BG_VISIBLE = 0x02,
    BG_RUNTIME_MOTION = 0x01 | 0x04 | 0x08 | 0x20 | 0x40,
    BG_SKEW_LOOP = 0x80,
    BG_MAX_PNG_DIM = 4096,
    BG_MAX_OVERLAYS = 256,
    BG_LOADER_LAYER_LIMIT = 1024,
    BG_ATLAS_PAD = 4, /* One whole texel at the coarsest (4x downsampled) mip. */
    BG_MAX_CAMERA_ATLASES = 16
};

typedef struct {
    int x, y, ot, semi, abr;
    uint32_t atlas_index;
    unsigned overlay;
} BgSliceTile;

typedef struct {
    size_t first, count;
    int x, y, w, h;
} BgSliceLayer;

typedef struct {
    int world_x, world_y, depth;
    unsigned tiles;
    int dynamic;
} BgSliceOverlay;

static const uint8_t *bgs_array(const uint8_t *data, size_t size, size_t offset,
                                size_t count, size_t item_size) {
    return offset <= size && count <= (size - offset) / item_size ? data + offset : NULL;
}

static size_t field_map_start(const char *name) {
    size_t lo = 0, hi = sizeof(ff9_field_map_table) / sizeof(ff9_field_map_table[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (_stricmp(ff9_field_map_table[mid].name, name) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int tile_key_cmp(const BgSliceTile *a, const BgSliceTile *b) {
    if (a->ot != b->ot) return b->ot - a->ot;
    if (a->semi != b->semi) return a->semi - b->semi;
    return a->abr - b->abr;
}

static int tile_sort(const void *a, const void *b) {
    const BgSliceTile *left = a, *right = b;
    int key = tile_key_cmp(left, right);
    if (key) return key;
    return (left->atlas_index > right->atlas_index) - (left->atlas_index < right->atlas_index);
}

static int bgs_animated_overlays(const uint8_t *bgs, const BGSCENE_DEF *scene, uint8_t *animated) {
    const uint8_t *anims = bgs_array(bgs, scene->length, scene->anim_offset,
                                     scene->anim_count, sizeof(BGANIM_DEF));
    if (!anims) return 0;
    for (unsigned i = 0; i < scene->anim_count; i++) {
        BGANIM_DEF anim;
        memcpy(&anim, anims + i * sizeof(anim), sizeof(anim));
        size_t count = anim.flags_count >> 8;
        const uint8_t *frames = bgs_array(bgs, scene->length, anim.frame_offset, count, sizeof(BGANIMFRAME_DEF));
        if (!frames) return 0;
        for (size_t j = 0; j < count; j++) {
            unsigned overlay = frames[j * sizeof(BGANIMFRAME_DEF)];
            if (overlay < scene->overlay_count)
                animated[overlay] = 1;
        }
    }
    return 1;
}

static int layer_bounds(const BgSliceTile *tiles, size_t count, BgSliceLayer *layer) {
    int min_x = tiles[0].x, min_y = tiles[0].y, max_x = min_x, max_y = min_y;
    for (size_t i = 0; i < count; i++) {
        const BgSliceTile *t = tiles + i;
        if (t->x < min_x) min_x = t->x;
        if (t->y < min_y) min_y = t->y;
        if (t->x > max_x) max_x = t->x;
        if (t->y > max_y) max_y = t->y;
        if (t->semi) {
            /* A precomposed quad cannot blend overlapping sprites twice against
             * the scene. Leave such groups in the native sprite path. */
            for (size_t j = 0; j < i; j++)
                if (abs(t->x - tiles[j].x) < BG_TILE_PSX && abs(t->y - tiles[j].y) < BG_TILE_PSX)
                    return 0;
        }
    }
    layer->count = count;
    layer->x = min_x;
    layer->y = min_y;
    layer->w = max_x + BG_TILE_PSX - min_x;
    layer->h = max_y + BG_TILE_PSX - min_y;
    return 1;
}

static int layer_fits(const BgSliceLayer *layer, int scale, int pad) {
    return layer->w * scale <= BG_MAX_PNG_DIM - 2 * pad &&
           layer->h * scale <= BG_MAX_PNG_DIM - 2 * pad;
}

static size_t component_root(size_t *parent, size_t i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

/* Join the tiles, then partition by first component member. Tiles arrive in
 * atlas order and stay in that order within each component. */
static int split_layer(BgSliceTile *tiles, const BgSliceLayer *whole, int scale,
                       BgSliceLayer *layers, size_t *layer_count) {
    size_t n = whole->count;
    size_t *parent = malloc(n * sizeof(*parent));
    size_t *counts = calloc(n, sizeof(*counts));
    size_t *next = malloc(n * sizeof(*next));
    BgSliceTile *sorted = malloc(n * sizeof(*sorted));
    int ok = parent && counts && next && sorted;
    if (ok) {
        BgSliceTile *group = tiles + whole->first;
        for (size_t i = 0; i < n; i++) {
            parent[i] = i;
            for (size_t j = 0; j < i; j++) {
                if (abs(group[i].x - group[j].x) <= 32 && abs(group[i].y - group[j].y) <= 32) {
                    size_t a = component_root(parent, i), b = component_root(parent, j);
                    if (a < b) parent[b] = a;
                    else parent[a] = b;
                }
            }
        }
        for (size_t i = 0; i < n; i++)
            counts[component_root(parent, i)]++;
        size_t pos = 0;
        for (size_t i = 0; i < n; i++) {
            next[i] = pos;
            pos += counts[i];
        }
        for (size_t i = 0; i < n; i++)
            sorted[next[component_root(parent, i)]++] = group[i];

        size_t output = *layer_count;
        for (size_t i = 0; i < n; i++) {
            if (!counts[i]) continue;
            size_t first = next[i] - counts[i];
            BgSliceLayer layer = {.first = whole->first + first};
            if (!layer_bounds(sorted + first, counts[i], &layer) ||
                !layer_fits(&layer, scale, BG_ATLAS_PAD)) {
                /* Keep the whole key native if any one part cannot fit. */
                output = *layer_count;
                break;
            }
            layers[output++] = layer;
        }
        if (output != *layer_count) {
            memcpy(group, sorted, n * sizeof(*sorted));
            *layer_count = output;
        }
    }
    free(sorted);
    free(next);
    free(counts);
    free(parent);
    return ok;
}

static void blit_layer(const BgSliceTile *tiles, const BgSliceLayer *layer, int scale,
                       const uint8_t *atlas, unsigned aw, uint8_t *rgba, size_t stride) {
    /* The Unity image has already been flipped to PNG row order. The sprite
     * ordinal spans all overlays, and any unused atlas rows are at the bottom. */
    unsigned inner = BG_TILE_PSX * (unsigned)scale, pitch = inner + 4;
    unsigned cols = aw / pitch;
    for (size_t j = 0; j < layer->count; j++) {
        const BgSliceTile *t = tiles + layer->first + j;
        unsigned u = 2 + t->atlas_index % cols * pitch;
        unsigned v = 2 + t->atlas_index / cols * pitch;
        uint8_t *dst = rgba + (size_t)(t->y - layer->y) * scale * stride + (size_t)(t->x - layer->x) * scale * 4;
        const uint8_t *src = atlas + ((size_t)v * aw + u) * 4;
        for (unsigned y = 0; y < inner; y++, dst += stride, src += (size_t)aw * 4) {
            for (unsigned x = 0; x < inner; x++) {
                if (src[x * 4 + 3])
                    memcpy(dst + x * 4, src + x * 4, 4);
            }
        }
    }
}

static int dilate_layer_rgb(uint8_t *rgba, size_t stride, unsigned w, unsigned h) {
    uint8_t *distance = calloc((size_t)w * h, 1);
    if (!distance) return 0;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            distance[(size_t)y * w + x] = rgba[y * stride + x * 4u + 3] != 0;

    for (unsigned pass = 1; pass <= 2; pass++) {
        for (int y = 0; y < (int)h; y++) {
            for (int x = 0; x < (int)w; x++) {
                uint8_t *d = distance + (size_t)y * w + x;
                if (*d) continue;
                unsigned rgb[3] = {0}, count = 0;
                for (int yy = y > 0 ? y - 1 : y; yy <= y + 1 && yy < (int)h; yy++) {
                    for (int xx = x > 0 ? x - 1 : x; xx <= x + 1 && xx < (int)w; xx++) {
                        unsigned neighbor = distance[(size_t)yy * w + xx];
                        if (!neighbor || neighbor > pass) continue;
                        const uint8_t *src = rgba + (size_t)yy * stride + xx * 4u;
                        for (int c = 0; c < 3; c++) rgb[c] += src[c];
                        count++;
                    }
                }
                if (count) {
                    uint8_t *dst = rgba + (size_t)y * stride + x * 4u;
                    for (int c = 0; c < 3; c++) dst[c] = (uint8_t)((rgb[c] + count / 2) / count);
                    *d = (uint8_t)(pass + 1);
                }
            }
        }
    }
    free(distance);
    return 1;
}

typedef struct {
    unsigned index, w, h;
} BgShelfItem;

typedef struct {
    unsigned sheet, x, y, w, h;
} BgPackedRect;

typedef struct {
    unsigned width, count;
    unsigned heights[BG_MAX_CAMERA_ATLASES];
} BgAtlasLayout;

static int shelf_order(const void *a, const void *b) {
    const BgShelfItem *left = a, *right = b;
    if (left->h != right->h) return left->h > right->h ? -1 : 1;
    if (left->w != right->w) return left->w > right->w ? -1 : 1;
    return (left->index > right->index) - (left->index < right->index);
}

static int pack_layers(const BgSliceLayer *layers, size_t count, int scale,
                       BgPackedRect *rects, BgAtlasLayout *layout) {
    BgShelfItem *items = malloc(count * sizeof(*items));
    if (!items) return 0;
    uint64_t area = 0;
    unsigned widest = 0;
    for (size_t i = 0; i < count; i++) {
        const unsigned w = (unsigned)(layers[i].w * scale);
        const unsigned h = (unsigned)(layers[i].h * scale);
        items[i] = (BgShelfItem){(unsigned)i, w + 2 * BG_ATLAS_PAD, h + 2 * BG_ATLAS_PAD};
        const unsigned padded_w = (items[i].w + 3u) & ~3u;
        area += (uint64_t)padded_w * ((items[i].h + 3u) & ~3u);
        if (padded_w > widest) widest = padded_w;
    }
    qsort(items, count, sizeof(*items), shelf_order);

    layout->width = 1024;
    while (layout->width < BG_MAX_PNG_DIM &&
           (widest > layout->width || area > (uint64_t)layout->width * BG_MAX_PNG_DIM))
        layout->width *= 2;

    unsigned x = 0, y = 0, shelf_height = 0, sheet = 0;
    for (size_t i = 0; i < count; i++) {
        const BgShelfItem *item = &items[i];
        const unsigned padded_w = (item->w + 3u) & ~3u;
        const unsigned padded_h = (item->h + 3u) & ~3u;
        if (x + padded_w > layout->width) {
            x = 0;
            y += shelf_height;
            shelf_height = 0;
        }
        if (y + padded_h > BG_MAX_PNG_DIM) {
            if (++sheet == BG_MAX_CAMERA_ATLASES) {
                free(items);
                return 0;
            }
            x = y = shelf_height = 0;
        }
        if (!shelf_height) shelf_height = padded_h;
        rects[item->index] = (BgPackedRect){
            sheet, x + BG_ATLAS_PAD, y + BG_ATLAS_PAD,
            item->w - 2 * BG_ATLAS_PAD, item->h - 2 * BG_ATLAS_PAD
        };
        x += padded_w;
        layout->heights[sheet] = (y + shelf_height + 63u) & ~63u;
    }
    layout->count = sheet + 1;
    free(items);
    return 1;
}

static void extrude_atlas_rect(uint8_t *pixels, size_t stride, unsigned w, unsigned h) {
    const size_t pad = BG_ATLAS_PAD * 4;
    for (unsigned y = 0; y < h; y++) {
        uint8_t *row = pixels + y * stride;
        for (unsigned j = 0; j < BG_ATLAS_PAD; j++) {
            memcpy(row - (j + 1) * 4, row, 4);
            memcpy(row + (w + j) * 4, row + (w - 1) * 4, 4);
        }
    }
    uint8_t *top = pixels - pad;
    uint8_t *bottom = top + (h - 1) * stride;
    const size_t width = (w + 2 * BG_ATLAS_PAD) * 4u;
    for (unsigned j = 1; j <= BG_ATLAS_PAD; j++) {
        memcpy(top - j * stride, top, width);
        memcpy(bottom + j * stride, bottom, width);
    }
}

static int write_field_atlases(const char *dir, const BgSliceTile *tiles, const BgSliceLayer *layers,
                               size_t count, int scale, const uint8_t *atlas, unsigned aw,
                               const BgPackedRect *rects, const BgAtlasLayout *layout) {
    const size_t stride = (size_t)layout->width * 4;
    for (unsigned a = 0; a < layout->count; a++) {
        uint8_t *rgba = calloc(layout->heights[a], stride);
        if (!rgba) return 0;
        for (size_t i = 0; i < count; i++) {
            const BgPackedRect *r = &rects[i];
            if (r->sheet != a) continue;
            uint8_t *dst = rgba + r->y * stride + r->x * 4u;
            blit_layer(tiles, layers + i, scale, atlas, aw, dst, stride);
            if (!dilate_layer_rgb(dst, stride, r->w, r->h)) {
                free(rgba);
                return 0;
            }
            extrude_atlas_rect(dst, stride, r->w, r->h);
        }
        char path[600];
        snprintf(path, sizeof(path), "%s/bg_atlas_%u.png", dir, a);
        int ok = write_png_rgba8(path, layout->width, layout->heights[a], rgba);
        free(rgba);
        if (!ok) return 0;
    }
    return 1;
}

static int write_field_layers(const ImportContext *ctx, unsigned id, const BgSliceTile *tiles,
                              const BgSliceLayer *layers, const BgSliceOverlay *overlays,
                              size_t layer_count, int scale, int ofx, int ofy,
                              const uint8_t *atlas, unsigned aw, unsigned camera) {
    char dir[560], path[600];
    if (camera)
        snprintf(dir, sizeof(dir), "%s/backgrounds/%u/cam_%u", ctx->out_mod_dir, id, camera);
    else
        snprintf(dir, sizeof(dir), "%s/backgrounds/%u", ctx->out_mod_dir, id);

    BgAtlasLayout layout = {0};
    BgPackedRect *rects = NULL;
    if (!ctx->loose_layers) {
        rects = malloc(layer_count * sizeof(*rects));
        if (!rects || !pack_layers(layers, layer_count, scale, rects, &layout) ||
            !write_field_atlases(dir, tiles, layers, layer_count, scale, atlas, aw, rects, &layout)) {
            free(rects);
            return 0;
        }
    }

    size_t capacity = 256 + layer_count * 448 + BG_MAX_CAMERA_ATLASES * 120;
    char *json = malloc(capacity);
    if (!json) {
        free(rects);
        return 0;
    }
    /* Reserve room for each line's fixed maximum length. */
    size_t len = snprintf(json, capacity,
        "{\n  \"field_id\": %u,\n  \"camera_id\": %u,\n  \"dump_ofx\": %d,\n  \"dump_ofy\": %d,\n  \"has_overlay_mask\": true,\n",
        id, camera, ofx, ofy);
    if (rects) {
        len += snprintf(json + len, capacity - len, "  \"atlases\": [\n");
        for (unsigned a = 0; a < layout.count; a++)
            len += snprintf(json + len, capacity - len,
                "    {\"id\": %u, \"file\": \"bg_atlas_%u.png\", \"width\": %u, \"height\": %u, \"padding\": %u}%s\n",
                a, a, layout.width, layout.heights[a], BG_ATLAS_PAD, a + 1 == layout.count ? "" : ",");
        len += snprintf(json + len, capacity - len, "  ],\n");
    }
    len += snprintf(json + len, capacity - len, "  \"layers\": [\n");
    int ok = 1;
    for (size_t i = 0; i < layer_count && ok; i++) {
        const BgSliceLayer *layer = &layers[i];
        const BgSliceTile *first = tiles + layer->first;
        const BgSliceOverlay *overlay = &overlays[first->overlay];
        char image[112];
        if (rects) {
            const BgPackedRect *r = &rects[i];
            snprintf(image, sizeof(image), "\"atlas\": %u, \"rect\": [%u, %u, %u, %u]",
                     r->sheet, r->x, r->y, r->w, r->h);
        } else {
            unsigned width = (unsigned)(layer->w * scale), height = (unsigned)(layer->h * scale);
            size_t stride = (size_t)width * 4;
            snprintf(path, sizeof(path), "%s/layer_%u.png", dir, (unsigned)i);
            uint8_t *rgba = calloc(height, stride);
            if (rgba)
                blit_layer(tiles, layer, scale, atlas, aw, rgba, stride);
            ok = rgba && dilate_layer_rgb(rgba, stride, width, height) && write_png_rgba8(path, width, height, rgba);
            free(rgba);
            if (!ok) break;
            snprintf(image, sizeof(image), "\"file\": \"layer_%u.png\"", (unsigned)i);
        }
        len += snprintf(json + len, capacity - len,
            "    {\"index\": %u, %s, \"ot_slot\": %d, \"semi\": %d, \"abr\": %d, "
            "\"origin_x\": %d, \"origin_y\": %d, \"width\": %d, \"height\": %d, \"tiles\": %u, "
            "\"overlay\": %u, \"overlay_tiles\": %u, \"rel_x\": %d, \"rel_y\": %d, \"rel_ot\": %d%s}%s\n",
            (unsigned)i, image, overlay->depth + first->ot, first->semi, first->abr,
            overlay->world_x + layer->x, overlay->world_y + layer->y, layer->w, layer->h,
            (unsigned)layer->count, first->overlay, overlay->tiles, layer->x, layer->y, first->ot,
            overlay->dynamic ? ", \"dynamic\": true" : "", i + 1 == layer_count ? "" : ",");
    }
    if (ok) {
        static const char end[] = "  ]\n}\n";
        snprintf(path, sizeof(path), "%s/bg.json", dir);
        memcpy(json + len, end, sizeof(end));
        ok = write_binary_file(path, json, len + sizeof(end) - 1);
    }
    free(json);
    free(rects);
    return ok;
}

static int slice_camera(ImportContext *ctx, const char *field, const uint8_t *bgs, size_t size,
                        const uint8_t *atlas, unsigned aw, unsigned ah, unsigned camera) {
    size_t first_id = field_map_start(field);
    size_t id_count = sizeof(ff9_field_map_table) / sizeof(ff9_field_map_table[0]);
    if (first_id == id_count || _stricmp(ff9_field_map_table[first_id].name, field))
        return -1;

    BGSCENE_DEF scene;
    if (size < sizeof(scene)) return -1;
    memcpy(&scene, bgs, sizeof(scene));
    if (scene.length < sizeof(scene) || scene.length > size ||
        !scene.overlay_count || scene.overlay_count > BG_MAX_OVERLAYS || camera >= scene.camera_count)
        return -1;

    const uint8_t *overlays = bgs_array(bgs, scene.length, scene.overlay_offset,
                                        scene.overlay_count, sizeof(BGOVERLAY_DEF));
    const uint8_t *cams = bgs_array(bgs, scene.length, scene.camera_offset, scene.camera_count, sizeof(BGCAM_DEF));
    uint8_t animated[BG_MAX_OVERLAYS] = {0};
    if (!overlays || !cams || !bgs_animated_overlays(bgs, &scene, animated))
        return -1;
    BGCAM_DEF cam;
    memcpy(&cam, cams + camera * sizeof(cam), sizeof(cam));
    const int ofx = cam.center_x + (cam.width >> 1) - scene.cur_x + scene.scr_x;
    const int ofy = cam.center_y + (cam.height >> 1) - scene.cur_y + scene.scr_y;
    const int scale = ctx->is_moguri || (aw % 68 == 0 && ah % 68 == 0 && (aw % 36 || ah % 36)) ? 4 : 2;
    const unsigned pitch = BG_TILE_PSX * (unsigned)scale + 4;
    const size_t capacity = (size_t)(aw / pitch) * (ah / pitch);

    size_t total = 0;
    for (unsigned i = 0; i < scene.overlay_count; i++) {
        BGOVERLAY_DEF o;
        memcpy(&o, overlays + i * sizeof(o), sizeof(o));
        total += o.sprite_count;
    }
    if (!total || total > capacity) return -1;
    BgSliceTile *tiles = malloc(total * sizeof(*tiles));
    BgSliceLayer *layers = malloc(total * sizeof(*layers));
    BgSliceOverlay sources[BG_MAX_OVERLAYS] = {0};
    size_t layer_count = 0, baked = 0, camera_tiles = 0, dynamic_tiles = 0;
    int ok = tiles && layers;
    uint32_t ordinal = 0;
    for (unsigned i = 0; ok && i < scene.overlay_count; i++) {
        BGOVERLAY_DEF o;
        memcpy(&o, overlays + i * sizeof(o), sizeof(o));
        const uint32_t first_tile = ordinal;
        ordinal += o.sprite_count;
        if (o.camera != camera || !o.sprite_count) continue;
        camera_tiles += o.sprite_count;
        const unsigned flags = o.flags_depth & 0xff;
        if (flags & BG_SKEW_LOOP) continue;
        const uint8_t *loc = bgs_array(bgs, scene.length, o.loc_offset, o.sprite_count, sizeof(BGSPRITE_LOC_DEF));
        const uint8_t *params = bgs_array(bgs, scene.length, o.prm_offset, o.sprite_count, sizeof(BGSPRITE_DEF));
        if (!loc || !params) {
            ok = 0;
            break;
        }
        sources[i] = (BgSliceOverlay){
            o.cur_x + scene.scr_x - ofx, o.cur_y + scene.scr_y - ofy,
            (uint16_t)scene.cur_z + (int)((o.flags_depth >> 8) & 0xfff), o.sprite_count,
            animated[i] || !(flags & BG_VISIBLE) || (flags & BG_RUNTIME_MOTION)
        };

        /* Keep ownership by overlay so scripts can change visibility, depth
         * or tint even on layers with no authored animation flags. */
        for (unsigned j = 0; j < o.sprite_count; j++) {
            const uint32_t pos = rd_u32_le(loc + j * sizeof(BGSPRITE_LOC_DEF));
            BGSPRITE_DEF sprite;
            memcpy(&sprite, params + j * sizeof(sprite), sizeof(sprite));
            tiles[baked + j] = (BgSliceTile){
                (int)(pos >> 22), (int)((pos >> 12) & 0x3ff), (int)(pos & 0xfff),
                (int)((sprite.sprite >> 28) & 1), (int)((sprite.page >> 22) & 3), first_tile + j, i
            };
        }

        const size_t start_layer = layer_count, end_overlay = baked + o.sprite_count;
        qsort(tiles + baked, o.sprite_count, sizeof(*tiles), tile_sort);
        size_t first = baked;
        while (ok && first < end_overlay) {
            size_t end = first + 1;
            while (end < end_overlay && !tile_key_cmp(tiles + first, tiles + end)) end++;
            BgSliceLayer layer = {.first = first};
            if (!layer_bounds(tiles + first, end - first, &layer))
                break;

            /* Loop wrapping and viewport culling operate on 16px tile anchors.
             * Irregularly aligned tiles need their own atlas rects. */
            int grid_aligned = 1;
            for (size_t j = first; j < end; j++)
                if (((tiles[j].x - layer.x) | (tiles[j].y - layer.y)) & (BG_TILE_PSX - 1))
                    grid_aligned = 0;

            const size_t before = layer_count;
            const int pad = ctx->loose_layers ? 0 : BG_ATLAS_PAD;
            const int fits = layer_fits(&layer, scale, pad);
            const size_t cells = (size_t)(layer.w / BG_TILE_PSX) * (layer.h / BG_TILE_PSX);
            if (!grid_aligned) {
                for (size_t j = first; j < end; j++)
                    layers[layer_count++] = (BgSliceLayer){j, 1, tiles[j].x, tiles[j].y, BG_TILE_PSX, BG_TILE_PSX};
            } else if (!ctx->loose_layers && (!fits ||
                       (layer.count > 1 && cells > 4 && layer.count * 100 < cells * 35))) {
                ok = split_layer(tiles, &layer, scale, layers, &layer_count);
            } else if (fits) {
                layers[layer_count++] = layer;
            }
            if (layer_count == before || layer_count > BG_LOADER_LAYER_LIMIT)
                break;
            first = end;
        }
        if (first == end_overlay) {
            baked += o.sprite_count;
            if (sources[i].dynamic) dynamic_tiles += o.sprite_count;
        } else {
            /* Partial replacement would drop native tiles from this overlay. */
            layer_count = start_layer;
            import_logf(ctx, 0, "  %s camera %u: leaving overlay %u native", field, camera, i);
        }
    }
    for (size_t i = first_id; ok && layer_count && i < id_count && !_stricmp(ff9_field_map_table[i].name, field); i++) {
        unsigned id = ff9_field_map_table[i].id;
        ok = write_field_layers(ctx, id, tiles, layers, sources, layer_count, scale, ofx, ofy, atlas, aw, camera);
        if (ok) {
            ctx->stat_fields_ok++;
            snprintf(ctx->current_item, sizeof(ctx->current_item), "Field %u (Camera %u)", id, camera);
            import_logf(ctx, 0, "  Field %u (camera %u): %u layers, %u/%u atlas tiles (%u dynamic), %dx",
                        id, camera, (unsigned)layer_count, (unsigned)baked,
                        (unsigned)camera_tiles, (unsigned)dynamic_tiles, scale);
        }
    }
    free(layers);
    free(tiles);
    return ok ? layer_count != 0 : -1;
}

static int slice_field(ImportContext *ctx, const char *field, const uint8_t *bgs, size_t size,
                       const uint8_t *atlas, unsigned aw, unsigned ah) {
    if (size < sizeof(BGSCENE_DEF))
        return 0;
    const unsigned count = rd_u16_le(bgs + offsetof(BGSCENE_DEF, camera_count));
    if (!count || count > 256 || ctx->camera >= (int)count)
        return 0;
    const unsigned first = ctx->camera < 0 ? 0 : (unsigned)ctx->camera;
    const unsigned end = ctx->camera < 0 ? count : first + 1;
    int wrote = 0;
    for (unsigned camera = first; camera < end; camera++) {
        int result = slice_camera(ctx, field, bgs, size, atlas, aw, ah, camera);
        if (result < 0)
            return 0;
        if (!result)
            import_logf(ctx, 0, "  %s camera %u: no replaceable layers, keeping native background", field, camera);
        wrote |= result;
    }
    return wrote;
}

static void build_export_stem(const ImportContext *ctx, const UnityObj *obj,
                              const char *fallback_folder, const char *obj_name,
                              char *out_stem, size_t cap) {
    char rel[384] = {0};
    if (obj->container_path[0] != '\0') {
        snprintf(rel, sizeof(rel), "%s", obj->container_path);
        /* Strip known Unity prefix clutter */
        const char *prefixes[] = { "assets/resources/", "assets/", NULL };
        for (int i = 0; prefixes[i]; i++) {
            size_t plen = strlen(prefixes[i]);
            if (_strnicmp(rel, prefixes[i], plen) == 0) {
                memmove(rel, rel + plen, strlen(rel + plen) + 1);
                break;
            }
        }
        /* Strip trailing extension from container path so we attach clean .png / .ogg / .bgs */
        char *slash = strrchr(rel, '/');
        char *dot   = strrchr(rel, '.');
        if (dot && (!slash || dot > slash)) *dot = '\0';
        if (has_suffix(rel, ".bgs") || has_suffix(rel, ".akb"))
            rel[strlen(rel) - 4] = '\0';
    } else {
        char clean_name[128];
        sanitize_rel_path(obj_name[0] ? obj_name : "unnamed", clean_name, sizeof(clean_name));
        snprintf(rel, sizeof(rel), "%s/%s_%lld", fallback_folder, clean_name, (long long)obj->path_id);
    }
    snprintf(out_stem, cap, "%s/%s", ctx->out_mod_dir, rel);
}

/* Unity's weapon textures live in p0data2 under BattleModel/6. Some
 * model textures use a GEO name (or an FBM directory) for the same slot. */
static int model_texture_stem(const ImportContext *ctx, const char *asset,
                              char *stem, size_t capacity) {
    const char *path = asset;
    if (!_strnicmp(path, "assets/resources/", 17)) path += 17;
    int category, model, used = 0;
    if (sscanf(path, "models/%d/%d/%n", &category, &model, &used) != 2 || !used) {
        used = 0;
        if (sscanf(path, "battlemap/battlemodel/%d/%d/%n", &category, &model, &used) != 2 || !used)
            return 0;
    }
    if (category < 1 || category > 6 || (unsigned)model >= 65535)
        return 0;
    const char *file = strrchr(path + used - 1, '/') + 1;
    const char *suffix = strrchr(file, '_');
    char *end;
    long slot = strtol(suffix ? suffix + 1 : file, &end, 10);
    if (end == (suffix ? suffix + 1 : file) || _stricmp(end, ".png") ||
        (!suffix && (category != 6 || slot != model)) || (suffix && (unsigned long)slot > 255))
        return 0;
    /* Trance Garnet's first two Steam pages are in body/head order. */
    if (category == 2 && model == 583 && suffix && slot <= 1)
        slot = 1 - slot;
    snprintf(stem, capacity, "%s/models/%d/%d/%d_%ld", ctx->out_mod_dir, category, model, model, suffix ? slot : 0);
    return 1;
}

static const char *const steam_zidane_textures[] = {
    "dbfile0000_zidane_dagger", "dbfile0001_zidane_dagger"
};

static int battle_bg_texture_stem(const ImportContext *ctx, const char *asset,
                                  char *stem, size_t capacity) {
    const char prefix[] = "battlemap/battlemodel/battlemap_all/bbg_b";
    if (!_strnicmp(asset, "assets/resources/", 17)) asset += 17;
    if (_strnicmp(asset, prefix, sizeof(prefix) - 1)) return 0;
    unsigned id, slot;
    char separator;
    int used = 0;
    if (sscanf(asset + sizeof(prefix) - 1, "%3u%cimage%3u%n", &id, &separator, &slot, &used) != 3 ||
        !used || (separator != '/' && separator != '-') ||
        id > 999 || slot > 255 || _stricmp(asset + sizeof(prefix) - 1 + used, ".png"))
        return 0;
    snprintf(stem, capacity, "%s/battlebg/%u/%u", ctx->out_mod_dir, id, slot);
    return 1;
}

static const struct {
    const char *name, *path;
} world_atlases[] = {
    {"res(1_24)_terrain", "worldmap/atlases/terrain.png"},
    {"res(1_24)_objects", "worldmap/atlases/objects.png"},
};

static int active_world_texture(const char *path) {
    return has_suffix(path, ".png") &&
           (!_strnicmp(path, "textures/", 9) ||
            (!_strnicmp(path, "materials/", 10) && !has_suffix(path, "_clut.png")) ||
            !_strnicmp(path, "effectmodels/", 13));
}

static int asset_matches(const ImportContext *ctx, const char *path, const char *name) {
    if (!ctx->filter_substr[0]) return 1;
    size_t len = strlen(ctx->filter_substr);
    for (const char *p = path; *p; p++)
        if (_strnicmp(p, ctx->filter_substr, len) == 0) return 1;
    for (const char *p = name; *p; p++)
        if (_strnicmp(p, ctx->filter_substr, len) == 0) return 1;
    return 0;
}

static const uint8_t *object_bytes(const uint8_t *sf, size_t size, uint32_t data_offset,
                                  const UnityObj *obj) {
    if (data_offset > size || obj->byte_start > size - data_offset)
        return NULL;
    size_t offset = data_offset + (size_t)obj->byte_start;
    return obj->byte_size <= size - offset ? sf + offset : NULL;
}

/* Steam resources.assets has stripped, little-endian SerializedFile v15 metadata. */
static const uint8_t *find_font_text_asset(const uint8_t *sf, size_t size, size_t *payload_size) {
    static const char name[] = "p_fa.mpc";
    if (size < 20 || rd_u32_be(sf + 8) != 15 || sf[16] != 0)
        return NULL;
    uint32_t metadata_size = rd_u32_be(sf);
    uint32_t data_offset = rd_u32_be(sf + 12);
    if (metadata_size > size - 20 || data_offset > size || data_offset < 20 + metadata_size)
        return NULL;

    Reader r = { sf + 20, metadata_size, 0, 0 };
    if (!r_cstr(&r, NULL, 0) || r.size - r.pos < 9)
        return NULL;
    (void)r_u32(&r); /* target platform */
    if (r_u8(&r) != 0)
        return NULL;
    uint32_t type_count = r_u32(&r);
    for (uint32_t i = 0; i < type_count; ++i) {
        if (r.size - r.pos < 4)
            return NULL;
        size_t hash_size = r_i32(&r) < 0 ? 32 : 16;
        if (hash_size > r.size - r.pos)
            return NULL;
        r.pos += hash_size;
    }
    if (r.size - r.pos < 4)
        return NULL;
    uint32_t obj_count = r_u32(&r);
    for (uint32_t i = 0; i < obj_count; ++i) {
        r.pos = align4(r.pos); /* metadata starts at aligned offset 20 */
        if (r.pos > r.size || r.size - r.pos < 25)
            return NULL;
        UnityObj obj = {0};
        obj.path_id = (int64_t)r_u64(&r);
        obj.byte_start = r_u32(&r);
        obj.byte_size = r_u32(&r);
        obj.type_id = r_i32(&r);
        obj.class_id = r_u16(&r);
        r.pos += 3; /* script type index and stripped flag */
        if (obj.path_id != 3340 || obj.class_id != 49)
            continue;
        const uint8_t *bytes = object_bytes(sf, size, data_offset, &obj);
        size_t length_offset = align4(4 + sizeof(name) - 1);
        if (!bytes || obj.byte_size < length_offset + 4 ||
            rd_u32_le(bytes) != sizeof(name) - 1 || memcmp(bytes + 4, name, sizeof(name) - 1))
            return NULL;
        uint32_t length = rd_u32_le(bytes + length_offset);
        if (length > obj.byte_size - length_offset - 4)
            return NULL;
        *payload_size = length;
        return bytes + length_offset + 4;
    }
    return NULL;
}

static void *font_lzma_alloc(ISzAllocPtr allocator, size_t size) {
    (void)allocator;
    return malloc(size);
}

static void font_lzma_free(ISzAllocPtr allocator, void *address) {
    (void)allocator;
    free(address);
}

static uint8_t *decode_font_bundle(const uint8_t *payload, size_t size, size_t *bundle_size) {
    enum { tail_size = 1024, lzma_header_size = LZMA_PROPS_SIZE + 8 };
    static const ISzAlloc allocator = { font_lzma_alloc, font_lzma_free };
    if (size < 2 * tail_size)
        return NULL;
    size -= tail_size;
    uint8_t *web = (uint8_t *)malloc(size);
    if (!web)
        return NULL;

    /* ByteEncryption stores the real first block in the extra tail block. */
    memcpy(web, payload + size, tail_size);
    memcpy(web + tail_size, payload + tail_size, size - tail_size);

    uint8_t *bundle = NULL;
    Reader r = { web, size, sizeof("UnityWeb"), 1 };
    if (memcmp(web, "UnityWeb", sizeof("UnityWeb")) || r_u32(&r) != 3 ||
        !r_cstr(&r, NULL, 0) || !r_cstr(&r, NULL, 0) || r.size - r.pos < 8)
        goto cleanup;
    (void)r_u32(&r); /* minimum streamed bytes */
    uint32_t header_size = r_u32(&r);
    if (header_size < r.pos || header_size > size || size - header_size <= lzma_header_size)
        goto cleanup;

    const uint8_t *lzma = web + header_size;
    uint64_t unpacked_size = rd_u64_le(lzma + LZMA_PROPS_SIZE);
    if (unpacked_size == UINT64_MAX) {
        /* UnityWeb also stores the output size in the first level's size pair. */
        if (header_size - r.pos < 16)
            goto cleanup;
        (void)r_u32(&r); /* levels needed before streaming */
        if (r_u32(&r) == 0)
            goto cleanup;
        (void)r_u32(&r); /* compressed level size */
        unpacked_size = r_u32(&r);
    }
    if (unpacked_size == 0 || unpacked_size > SIZE_MAX)
        goto cleanup;
    SizeT dest_size = (SizeT)unpacked_size;
    SizeT src_size = size - header_size - lzma_header_size;
    bundle = (uint8_t *)malloc(dest_size);
    if (bundle) {
        ELzmaStatus status;
        if (LzmaDecode(bundle, &dest_size, lzma + lzma_header_size, &src_size,
                       lzma, LZMA_PROPS_SIZE, LZMA_FINISH_END, &status, &allocator) != SZ_OK ||
            dest_size != unpacked_size ||
            (status != LZMA_STATUS_FINISHED_WITH_MARK && status != LZMA_STATUS_MAYBE_FINISHED_WITHOUT_MARK)) {
            free(bundle);
            bundle = NULL;
        } else {
            *bundle_size = dest_size;
        }
    }
cleanup:
    free(web);
    return bundle;
}

static int font_has_sfnt_directory(const uint8_t *font, size_t size) {
    uint32_t signature = rd_u32_be(font);
    if (signature != 0x00010000 && memcmp(font, "OTTO", 4) && memcmp(font, "true", 4))
        return 0;
    uint16_t table_count = (uint16_t)((font[4] << 8) | font[5]);
    if (table_count == 0 || table_count > (size - 12) / 16)
        return 0;
    const uint8_t *table = font + 12;
    for (uint16_t i = 0; i < table_count; ++i, table += 16) {
        uint32_t offset = rd_u32_be(table + 8);
        uint32_t length = rd_u32_be(table + 12);
        if (offset > size || length > size - offset)
            return 0;
    }
    return 1;
}

static const uint8_t *find_bundle_font(const uint8_t *bundle, size_t size, size_t *font_size) {
    static const char name[] = "TBUDGoStd-Bold";
    Reader r = { bundle, size, 0, 1 };
    char cab_name[64];
    if (r_u32(&r) == 0 || !r_cstr(&r, cab_name, sizeof(cab_name)) ||
        strncmp(cab_name, "CAB-", 4) || r.size - r.pos < 8)
        return NULL;
    uint32_t offset = r_u32(&r);
    uint32_t length = r_u32(&r);
    if (offset < r.pos || offset > size || length > size - offset || length < sizeof(name))
        return NULL;

    const uint8_t *cab = bundle + offset;
    for (size_t pos = 0; pos <= length - (sizeof(name) - 1); ++pos) {
        if (cab[pos] != name[0] || memcmp(cab + pos, name, sizeof(name) - 1))
            continue;
        /* m_FontData follows the name and other Unity Font fields. */
        size_t start = align4(pos);
        for (size_t field = start; field <= length - 8 && field - start < 65536; field += 4) {
            uint32_t font_length = rd_u32_le(cab + field);
            if (font_length > 100000 && font_length <= length - field - 4 &&
                font_has_sfnt_directory(cab + field + 4, font_length)) {
                *font_size = font_length;
                return cab + field + 4;
            }
        }
        break;
    }
    return NULL;
}

uint8_t *ff9_importer_extract_hd_font(const wchar_t *resources_path, size_t *font_size) {
    *font_size = 0;
    HANDLE hf = CreateFileW(resources_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return NULL;

    uint8_t *bundle = NULL;
    size_t bundle_size = 0;
    LARGE_INTEGER li;
    if (GetFileSizeEx(hf, &li) && li.QuadPart >= 20 && (uint64_t)li.QuadPart <= SIZE_MAX) {
        HANDLE mapping = CreateFileMappingW(hf, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mapping) {
            const uint8_t *sf = (const uint8_t *)MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
            if (sf) {
                size_t payload_size;
                const uint8_t *payload = find_font_text_asset(sf, (size_t)li.QuadPart, &payload_size);
                if (payload)
                    bundle = decode_font_bundle(payload, payload_size, &bundle_size);
                UnmapViewOfFile(sf);
            }
            CloseHandle(mapping);
        }
    }
    CloseHandle(hf);
    if (!bundle)
        return NULL;

    size_t size = 0;
    const uint8_t *font = find_bundle_font(bundle, bundle_size, &size);
    stbtt_fontinfo info;
    if (!font || !stbtt_InitFont(&info, font, 0)) {
        free(bundle);
        return NULL;
    }
    memmove(bundle, font, size);
    uint8_t *trimmed = (uint8_t *)realloc(bundle, size);
    *font_size = size;
    return trimmed ? trimmed : bundle;
}

/* NTSC-U font inputs. FF9.IMG also uses 2048-byte logical sectors when
 * read from the launcher-installed Mode 2 disc image. */
enum {
    FONT_SECTOR = 2048, FONT_RAW_SECTOR = 2352,
    FONT_GLYPHS = 0xB2, FONT_HEIGHT = 13, FONT_SCALE = 4, FONT_SS = 8,
    FONT_ATLAS_W = 1024, FONT_ATLAS_H = 512, FONT_UI_MAX = 32,
    FONT_UI_TABLE_OFFSET = 0x58ED0, FONT_UI_TABLE_SIZE = 0xE0 * 8
};

typedef struct {
    FILE *file;
    uint32_t lba, size;
    int raw;
} FontDiscFile;

static int font_disc_read(const FontDiscFile *src, uint64_t offset, void *out, size_t size) {
    if (offset > src->size || size > src->size - offset)
        return 0;
    if (!src->raw)
        return !_fseeki64(src->file, offset, SEEK_SET) && fread(out, 1, size, src->file) == size;
    uint8_t *dst = out;
    while (size) {
        size_t in_sector = (size_t)(offset % FONT_SECTOR);
        size_t chunk = FONT_SECTOR - in_sector;
        if (chunk > size) chunk = size;
        uint64_t pos = (src->lba + offset / FONT_SECTOR) * FONT_RAW_SECTOR + 24 + in_sector;
        if (_fseeki64(src->file, pos, SEEK_SET) || fread(dst, 1, chunk, src->file) != chunk)
            return 0;
        offset += chunk;
        dst += chunk;
        size -= chunk;
    }
    return 1;
}

static int font_iso_files(FILE *file, FontDiscFile *img, FontDiscFile *exe) {
    uint8_t sector[FONT_SECTOR];
    FontDiscFile volume = {file, 0, UINT32_MAX, 1};
    if (!font_disc_read(&volume, 16 * FONT_SECTOR, sector, sizeof(sector)) ||
        memcmp(sector, "\1CD001\1", 7))
        return 0;
    FontDiscFile dir = {file, rd_u32_le(sector + 158), rd_u32_le(sector + 166), 1};
    if (dir.size > 256 * 1024) return 0;
    for (uint32_t off = 0; off < dir.size; off += FONT_SECTOR) {
        uint32_t size = dir.size - off;
        if (size > FONT_SECTOR) size = FONT_SECTOR;
        if (!font_disc_read(&dir, off, sector, size)) return 0;
        for (uint32_t i = 0; i < size && sector[i]; i += sector[i]) {
            const uint8_t *rec = sector + i;
            if (rec[0] < 34 || rec[0] > size - i || 33u + rec[32] > rec[0])
                return 0;
            FontDiscFile entry = {file, rd_u32_le(rec + 2), rd_u32_le(rec + 10), 1};
            if (rec[32] == 9 && !memcmp(rec + 33, "FF9.IMG;1", 9)) *img = entry;
            if (rec[32] == 13 && !memcmp(rec + 33, "SLUS_012.51;1", 13)) *exe = entry;
        }
    }
    return img->size && exe->size;
}

static uint8_t *font_read_db(const FontDiscFile *img, size_t *size) {
    uint8_t header[48];
    if (!font_disc_read(img, 0, header, sizeof(header)) ||
        memcmp(header, "FF9 ", 4) || rd_u32_le(header + 8) < 2 || rd_u32_le(header + 32) != 2)
        return NULL;
    uint32_t count = rd_u32_le(header + 36), table = rd_u32_le(header + 40);
    if (count > UINT16_MAX) return NULL;
    size_t table_size = (count + 1) * 8;
    uint8_t *entries = malloc(table_size), *db = NULL;
    if (entries && font_disc_read(img, (uint64_t)table * FONT_SECTOR, entries, table_size)) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *entry = entries + i * 8;
            if (rd_u32_le(entry) != 0x271A) continue;
            uint64_t start = (uint64_t)rd_u32_le(entry + 4) * FONT_SECTOR;
            uint64_t end = (uint64_t)rd_u32_le(entry + 12) * FONT_SECTOR;
            if (end > start && end <= img->size && end - start <= 1024 * 1024) {
                *size = (size_t)(end - start);
                db = malloc(*size);
                if (db && !font_disc_read(img, start, db, *size)) {
                    free(db);
                    db = NULL;
                }
            }
            break;
        }
    }
    free(entries);
    return db;
}

static int font_load_ps1(const ImportContext *ctx, uint8_t **db, size_t *size, uint8_t *sprites) {
    static const uint8_t signature[] = {
        0x00, 0x00, 0x24, 0x38, 0x00, 0x00, 0x1F, 0x00,
        0xE3, 0x15, 0x24, 0x3B, 0x17, 0x0D, 0x1F, 0x00
    };
    wchar_t data_dir[1024] = {0}, env_dir[1024], path[2048];
    if (ctx->ps1_data_dir)
        MultiByteToWideChar(CP_UTF8, 0, ctx->ps1_data_dir, -1, data_dir, 1024);
    DWORD len = GetEnvironmentVariableW(L"FF9_DISKS", env_dir, 1024);
    const wchar_t *roots[] = {
        data_dir, len && len < 1024 ? env_dir : L"",
        L"disks\\us", L"disks", L"data", L"build\\win32\\data", L"."
    };
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
        if (!roots[i][0]) continue;
        static const wchar_t *layouts[] = {L"", L"\\us"};
        for (size_t j = 0; j < sizeof(layouts) / sizeof(*layouts); ++j) {
            swprintf(path, 2048, L"%ls%ls\\disc1\\FF9.IMG", roots[i], layouts[j]);
            FILE *img_file = _wfopen(path, L"rb");
            if (!img_file) {
                swprintf(path, 2048, L"%ls%ls\\FF9.IMG", roots[i], layouts[j]);
                img_file = _wfopen(path, L"rb");
            }
            if (img_file) {
                swprintf(path, 2048, L"%ls%ls\\SLUS_012.51", roots[i], layouts[j]);
                FILE *exe_file = _wfopen(path, L"rb");
                FontDiscFile img = {img_file, 0, UINT32_MAX, 0};
                FontDiscFile exe = {exe_file, 0, UINT32_MAX, 0};
                if (exe_file && font_disc_read(&exe, FONT_UI_TABLE_OFFSET, sprites, FONT_UI_TABLE_SIZE) &&
                    !memcmp(sprites, signature, sizeof(signature)))
                    *db = font_read_db(&img, size);
                if (exe_file) fclose(exe_file);
                fclose(img_file);
                if (*db) return 1;
            }
            swprintf(path, 2048, L"%ls%ls\\raw\\FF9 CD1.img", roots[i], layouts[j]);
            FILE *raw = _wfopen(path, L"rb");
            if (!raw) continue;
            FontDiscFile img = {0}, exe = {0};
            if (font_iso_files(raw, &img, &exe) &&
                font_disc_read(&exe, FONT_UI_TABLE_OFFSET, sprites, FONT_UI_TABLE_SIZE) &&
                !memcmp(sprites, signature, sizeof(signature)))
                *db = font_read_db(&img, size);
            fclose(raw);
            if (*db) return 1;
        }
    }
    return 0;
}

typedef struct {
    const uint8_t *glyphs, *sheet;
    uint8_t *vram;
    int sheet_words, sheet_height;
} FontPs1;

static const uint8_t *font_tim_block(const uint8_t *block, size_t size, uint8_t *vram) {
    if (size < 12) return NULL;
    uint32_t len = rd_u32_le(block);
    int x = rd_u16_le(block + 4), y = rd_u16_le(block + 6);
    int w = rd_u16_le(block + 8), h = rd_u16_le(block + 10);
    if (len < 12 || len > size || !w || !h || x + w > 1024 || y + h > 512 ||
        (size_t)w * h * 2 > len - 12)
        return NULL;
    for (int row = 0; row < h; ++row)
        memcpy(vram + ((y + row) * 1024 + x) * 2, block + 12 + row * w * 2, w * 2);
    return block + len;
}

static int font_parse_db(const uint8_t *db, size_t size, FontPs1 *ps1) {
    if (size < 4 || db[0] != 0xDB || 4u + db[1] * 4 > size) return 0;
    for (unsigned i = 0; i < db[1]; ++i) {
        size_t entry = 4 + 4 * i;
        uint32_t desc = rd_u32_le(db + entry);
        unsigned kind = (desc >> 24) & 0x7F;
        if (kind != 4 && kind != 0xD) continue;
        size_t block = entry + (desc & 0xFFFFFF);
        if (block + 4 > size) return 0;
        unsigned count = db[block + 1];
        size_t offsets = align4(block + 4 + count * 2);
        if (offsets + count * 4 > size) return 0;
        for (unsigned j = 0; j < count; ++j) {
            unsigned id = rd_u16_le(db + block + 4 + j * 2);
            size_t field = offsets + 4 * j;
            size_t pos = field + (rd_u32_le(db + field) & 0xFFFFFF);
            if (kind == 0xD) {
                if (id) continue;
                if (pos + 12 + FONT_GLYPHS * 4 > size || rd_u16_le(db + pos + 8) != FONT_GLYPHS)
                    return 0;
                ps1->glyphs = db + pos + 12;
                continue;
            }
            if (pos + 8 > size || rd_u32_le(db + pos) != 0x10) return 0;
            const uint8_t *pixels = db + pos + 8;
            if (rd_u32_le(db + pos + 4) & 8)
                pixels = font_tim_block(pixels, db + size - pixels, ps1->vram);
            if (!pixels || !font_tim_block(pixels, db + size - pixels, ps1->vram))
                return 0;
            if (!id) {
                if (rd_u32_le(db + pos + 4) & 7) return 0;
                ps1->sheet_words = rd_u16_le(pixels + 8);
                ps1->sheet_height = rd_u16_le(pixels + 10);
                ps1->sheet = pixels + 12;
            }
        }
    }
    return ps1->glyphs && ps1->sheet;
}

/* Separable Lanczos3, as in the reference generator. Round each pass to L8. */
static int font_clamp(int n, int low, int high) {
    if (high < low) return low;
    if (n < low) return low;
    return n > high ? high : n;
}

static void font_resample_axis(const uint8_t *src, int from, int count, int src_step, int src_line,
                               uint8_t *dst, int to, int dst_step, int dst_line) {
    double ratio = (double)from / to;
    double stretch = ratio > 1 ? ratio : 1;
    for (int x = 0; x < to; ++x) {
        double center = (x + 0.5) * ratio - 0.5;
        int first = font_clamp((int)ceil(center - 3 * stretch), 0, from - 1);
        int last = font_clamp((int)floor(center + 3 * stretch), 0, from - 1);
        double weights[FONT_UI_MAX * FONT_SS * 2], total = 0;
        for (int i = first; i <= last; ++i) {
            double t = (i - center) * 3.141592653589793 / stretch;
            double weight = t == 0 ? 1 : sin(t) / t * sin(t / 3) / (t / 3);
            weights[i - first] = weight;
            total += weight;
        }
        for (int line = 0; line < count; ++line) {
            double value = 0;
            for (int i = first; i <= last; ++i)
                value += src[line * src_line + i * src_step] * weights[i - first];
            dst[line * dst_line + x * dst_step] = (uint8_t)font_clamp((int)(value / total + 0.5), 0, 255);
        }
    }
}

static int font_resize(const uint8_t *src, int sw, int sh, int stride, uint8_t *dst, int dw, int dh) {
    uint8_t *tmp = malloc((size_t)dw * sh);
    if (!tmp) return 0;
    font_resample_axis(src, sw, sh, 1, stride, tmp, dw, 1, dw);
    font_resample_axis(tmp, sh, dw, dw, 1, dst, dh, dw, 1);
    free(tmp);
    return 1;
}

typedef struct {
    int x0, y0, x1, y1;
} FontBounds;

static void font_expand_bounds(FontBounds *b, int x, int y) {
    if (x < b->x0) b->x0 = x;
    if (y < b->y0) b->y0 = y;
    if (x >= b->x1) b->x1 = x + 1;
    if (y >= b->y1) b->y1 = y + 1;
}

static float font_cap_scale(const stbtt_fontinfo *font, int target, int ui) {
    int begin = ui ? target * 95 / 100 : target * 11 / 10;
    int end = ui ? target * 17 / 10 + 1 : target * 16 / 10;
    int best = INT_MAX;
    float result = 0;
    for (int size = begin; size <= end; ++size) {
        int top;
        float scale = stbtt_ScaleForMappingEmToPixels(font, (float)size);
        stbtt_GetCodepointBitmapBox(font, 'H', scale, scale, NULL, &top, NULL, NULL);
        int error = abs(-top - target);
        if (error < best) {
            result = scale;
            best = error;
        }
    }
    return result;
}

/* Rasterize a glyph or a short label against a shared baseline at 2x HD. */
static uint8_t *font_rasterize(const stbtt_fontinfo *font, float scale, const uint16_t *text,
                               FontBounds *run) {
    int glyphs[4], origins[4], count = 0, advance = 0;
    *run = (FontBounds){INT_MAX, INT_MAX, INT_MIN, INT_MIN};
    for (; count < 4 && text[count]; ++count) {
        int glyph = stbtt_FindGlyphIndex(font, text[count]);
        if (!glyph) return NULL;
        int x0, y0, x1, y1, width;
        if (count) advance += stbtt_GetGlyphKernAdvance(font, glyphs[count - 1], glyph);
        origins[count] = (int)nearbyint(advance * scale);
        glyphs[count] = glyph;
        stbtt_GetGlyphHMetrics(font, glyph, &width, NULL);
        advance += width;
        stbtt_GetGlyphBitmapBox(font, glyph, scale, scale, &x0, &y0, &x1, &y1);
        if (x1 <= x0 || y1 <= y0) continue;
        font_expand_bounds(run, origins[count] + x0, y0);
        font_expand_bounds(run, origins[count] + x1 - 1, y1 - 1);
    }
    if (run->x0 >= run->x1 || run->y0 >= run->y1) return NULL;
    int w = run->x1 - run->x0, h = run->y1 - run->y0;
    if (w > 512 || h > 256) return NULL;
    uint8_t *mask = calloc((size_t)w, h);
    if (!mask) return NULL;
    for (int i = 0; i < count; ++i) {
        int gw, gh, x0, y0;
        uint8_t *glyph = stbtt_GetGlyphBitmap(font, scale, scale, glyphs[i], &gw, &gh, &x0, &y0);
        if (!glyph) continue;
        for (int y = 0; y < gh; ++y) {
            uint8_t *dst = mask + (y + y0 - run->y0) * w + origins[i] + x0 - run->x0;
            for (int x = 0; x < gw; ++x)
                if (glyph[y * gw + x] > dst[x]) dst[x] = glyph[y * gw + x];
        }
        stbtt_FreeBitmap(glyph, font->userdata);
    }
    return mask;
}

typedef struct {
    int u, v, w, h, row, fill, outline;
} FontSprite;

static unsigned font_ps1_index(const FontPs1 *ps1, const FontSprite *s, int x, int y, int ui) {
    int u = s->u + x, v = s->v + y;
    const uint8_t *pixels = ui ? ps1->vram + ((0x100 + v) * 1024 + 0x3C0) * 2
                               : ps1->sheet + v * ps1->sheet_words * 2;
    unsigned raw = (pixels[u / 2] >> ((u & 1) * 4)) & 15;
    return s->row < 2 ? (raw >> (s->row * 2)) & 3 : raw;
}

static int font_on_baseline(int cp) {
    return (cp < 128 && (isalnum(cp) || strchr("(),.;:!?-_\x60'\"", cp))) ||
           (cp >= 0xC0 && cp <= 0xFF && cp != 0xD7) || cp == 0x152 ||
           cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D;
}

static int font_render_sprite(const FontPs1 *ps1, const FontSprite *s, const stbtt_fontinfo *font,
                               float scale, const uint16_t *text, unsigned indices, int ui,
                               uint8_t *fill, int *vector_count) {
    uint8_t native[FONT_UI_MAX * FONT_UI_MAX], canvas[FONT_UI_MAX * FONT_SS * FONT_UI_MAX * FONT_SS];
    FontBounds optical = {s->w, s->h, 0, 0};
    for (int y = 0; y < s->h; ++y) {
        for (int x = 0; x < s->w; ++x) {
            unsigned idx = font_ps1_index(ps1, s, x, y, ui);
            int hit = (indices & (1u << idx)) != 0;
            if (hit) font_expand_bounds(&optical, x, y);
            unsigned primary = s->row < 2 ? 1u : (unsigned)s->fill;
            native[y * s->w + x] = idx == primary ? 255 : hit ? (s->row < 2 ? 160 : 180) : 0;
        }
    }

    FontBounds run;
    uint8_t *mask = font && text && text[0] ? font_rasterize(font, scale, text, &run) : NULL;
    int cw = s->w * FONT_SS, ch = s->h * FONT_SS;
    if (mask) {
        ++*vector_count;
        int stride = run.x1 - run.x0;
        FontBounds ink = {stride, run.y1 - run.y0, 0, 0};
        for (int y = 0; y < run.y1 - run.y0; ++y)
            for (int x = 0; x < stride; ++x)
                if (mask[y * stride + x]) font_expand_bounds(&ink, x, y);

        memset(canvas, 0, (size_t)cw * ch);
        if (ink.x1 > ink.x0) {
            int left = ui ? 6 : 2, right = ui ? 6 : 8;
            int top = ui ? 4 : 0, bottom = ui ? 6 : 4;
            int bw = ink.x1 - ink.x0, bh = ink.y1 - ink.y0;
            int avail_w = font_clamp(cw - left - right, 8, cw);
            int avail_h = font_clamp(ch - top - (ui ? bottom : 8), 8, ch);
            int w = font_clamp(bw, 1, avail_w), h = font_clamp(bh, 1, avail_h);
            if (h < bh) w = font_clamp((int)nearbyint((double)bw * h / bh), 2, w);
            int has_optical = optical.x1 > optical.x0;
            int x = has_optical ? (int)nearbyint(((optical.x0 + optical.x1) * FONT_SS - w) * 0.5)
                                : left + (avail_w - w) / 2;
            int y = h < bh ? 0 : 11 * FONT_SS + run.y0 + ink.y0;
            if ((ui || !font_on_baseline(text[0])) && has_optical)
                y = (int)nearbyint(((optical.y0 + optical.y1) * FONT_SS - (ui ? h : bh)) * 0.5);
            else if (ui)
                y = top + (avail_h - h) / 2;
            x = font_clamp(x, left, cw - right - w);
            y = font_clamp(y, top, ch - bottom - h);
            /* Very narrow native cells crop the supersampled canvas at paste time. */
            uint8_t resized[FONT_UI_MAX * FONT_SS * FONT_UI_MAX * FONT_SS];
            if (!font_resize(mask + ink.y0 * stride + ink.x0, bw, bh, stride, resized, w, h)) {
                free(mask);
                return 0;
            }
            for (int yy = 0; yy < h && y + yy < ch; ++yy) {
                int copy = w < cw - x ? w : cw - x;
                if (copy > 0) memcpy(canvas + (y + yy) * cw + x, resized + yy * w, copy);
            }
        }
        free(mask);
    } else {
        if (!font_resize(native, s->w, s->h, s->w, canvas, cw, ch)) return 0;
        for (int i = 0; i < cw * ch; ++i)
            canvas[i] = (uint8_t)(font_clamp(canvas[i] - 70, 0, 115) * 255 / 115);
    }
    return font_resize(canvas, cw, ch, cw, fill, s->w * FONT_SCALE, s->h * FONT_SCALE);
}

static void font_pack_mask(uint8_t *atlas, const uint8_t *fill, int u, int v, int w, int h, int ui) {
    int rim = ui ? 2 : 1, shadow = ui ? 3 : 4;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t r = fill[y * w + x], g = r;
            for (int yy = font_clamp(y - rim, 0, h - 1); yy <= y + rim && yy < h; ++yy)
                for (int xx = font_clamp(x - rim, 0, w - 1); xx <= x + rim && xx < w; ++xx)
                    if (fill[yy * w + xx] > g) g = fill[yy * w + xx];
            for (int step = 1; step <= shadow && step <= x && step <= y; ++step)
                if (fill[(y - step) * w + x - step] > g) g = fill[(y - step) * w + x - step];
            uint8_t *pixel = atlas + ((v + y) * FONT_ATLAS_W + u + x) * 4;
            pixel[0] = r;
            pixel[1] = g;
            pixel[3] = g;
        }
    }
}

/* tools/ff9text.py CHARMAP with the overrides from generate_hd_font.py. */
static const uint16_t font_codepoints[FONT_GLYPHS] = {
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x002B, 0x002D, 0x003D, 0x002A, 0x0025, 0x0000,
    0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047, 0x0048,
    0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F, 0x0050,
    0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057, 0x0058,
    0x0059, 0x005A, 0x0028, 0x0021, 0x003F, 0x0022, 0x003A, 0x002E,
    0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067, 0x0068,
    0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F, 0x0070,
    0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077, 0x0078,
    0x0079, 0x007A, 0x0029, 0x002C, 0x002F, 0x00B7, 0x007E, 0x0026,
    0x00C0, 0x00C1, 0x00C2, 0x00C4, 0x00C8, 0x00C9, 0x00CA, 0x00CB,
    0x00CC, 0x00CD, 0x00CE, 0x00CF, 0x00D2, 0x00D3, 0x00D4, 0x00D6,
    0x00D9, 0x00DA, 0x00DB, 0x00DC, 0x00E0, 0x00E1, 0x00E2, 0x00E4,
    0x00E8, 0x00E9, 0x00EA, 0x00EB, 0x00EC, 0x00ED, 0x00EE, 0x00EF,
    0x00F2, 0x00F3, 0x00F4, 0x00F6, 0x00F9, 0x00FA, 0x00FB, 0x00FC,
    0x00C7, 0x00D1, 0x00E7, 0x00F1, 0x0152, 0x00DF, 0x2019, 0x201D,
    0x005F, 0x005D, 0x005B, 0x2234, 0x2235, 0x266A, 0x2192, 0x2208,
    0x00D7, 0x25C6, 0x00A7, 0x003C, 0x003E, 0x2190, 0x220B, 0x2191,
    0x25B3, 0x25A1, 0x221E, 0x2665, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x00AB, 0x00BB, 0x2193, 0x2015, 0x00B0, 0x2605, 0x2642,
    0x2640, 0x0000, 0x0000, 0x201E, 0x2018, 0x0023, 0x203B, 0x003B,
    0x00A1, 0x00BF
};

typedef struct {
    FontSprite sprite;
    char name[20];
    uint16_t text[4];
    unsigned indices;
    int cap;
} FontUiEntry;

static FontSprite font_ui_sprite(const uint8_t *table, int idx, int fill, int outline) {
    const uint8_t *s = table + idx * 8;
    return (FontSprite){s[0], s[1], s[4], s[5], 2, fill, outline};
}

static int font_ui_entries(const FontPs1 *ps1, const uint8_t *table, FontUiEntry *entries) {
    int count = 0;
    const char digits[] = "0123456789%/";
    for (int i = 0; i < 11; ++i) {
        int ch = i == 10 ? '/' : digits[i];
        FontUiEntry *e = &entries[count++];
        e->sprite = (FontSprite){ch == '/' ? 0xE8 : (ch * 8 - 0x1E8) & 255, 0x40, 8, 10, 2, 1, 4};
        e->text[0] = (uint16_t)ch;
        e->indices = 0xE;
        e->cap = 60;
        snprintf(e->name, sizeof(e->name), "digit_%c", ch);
    }
    static const struct {
        const char *name, *text;
        int idx, cap, fill, outline;
        unsigned indices;
    } tags[] = {
        {"tag_HP", "HP", 0xAF, 48, 1, 4, 0xE},
        {"tag_MP", "MP", 0xB0, 48, 1, 4, 0xE},
        {"tag_G", "G", 0xB2, 52, 1, 4, 0xE},
        {"tag_Lv", "Lv", 0xB4, 52, 1, 4, 0xE},
        {"icon_TIME", "", 0xB1, 0, 1, 4, 0xE},
        {"tag_HELP", "HELP", 0xB7, 44, 10, 5, 0xC00}
    };
    for (size_t i = 0; i < sizeof(tags) / sizeof(*tags); ++i) {
        FontUiEntry *e = &entries[count++];
        e->sprite = font_ui_sprite(table, tags[i].idx, tags[i].fill, tags[i].outline);
        snprintf(e->name, sizeof(e->name), "%s", tags[i].name);
        for (size_t j = 0; tags[i].text[j]; ++j) e->text[j] = (uint16_t)tags[i].text[j];
        e->indices = tags[i].indices;
        e->cap = tags[i].cap;
    }
    for (int i = 0; digits[i]; ++i) {
        FontUiEntry *e = &entries[count++];
        e->sprite = font_ui_sprite(table, 0x22 + i, 8, 6);
        e->text[0] = (uint16_t)digits[i];
        e->indices = 0x10E;
        e->cap = 40;
        snprintf(e->name, sizeof(e->name), "sdigit_%c", digits[i]);
    }
    const char labels[] = "0123456789&ABCDEFGHIJKLMNOPQRSTUVWXYZ._";
    for (int i = 0; labels[i]; ++i) {
        FontUiEntry *e = &entries[count++];
        int idx = labels[i] == '.' ? 0xC2 : labels[i] == '_' ? 0xDF : 0x2E + i;
        e->sprite = font_ui_sprite(table, idx, 1, 9);
        e->text[0] = (uint16_t)labels[i];
        e->indices = 0xE;
        e->cap = 40;
        snprintf(e->name, sizeof(e->name), "label_%c", labels[i]);
    }
    for (int row = 0; row < 2; ++row) {
        for (int code = 0; code < 96; ++code) {
            FontSprite s = {(code % 32) * 8, 0x80 + (code / 32) * 8, 8, 8,
                            row, row ? 4 : 1, row ? 12 : 3};
            unsigned non_empty = 0;
            for (int y = 0; y < 8 && !non_empty; ++y)
                for (int x = 0; x < 8; ++x)
                    non_empty |= font_ps1_index(ps1, &s, x, y, 1);
            if (!non_empty) continue;
            FontUiEntry *e = &entries[count++];
            e->sprite = s;
            if (!row && code >= 1 && code <= 0x3F && code != 0x20 && code != 0x3C && code != 0x3E)
                e->text[0] = (uint16_t)(0x20 + code);
            e->indices = 6;
            e->cap = 48;
            snprintf(e->name, sizeof(e->name), "small_%d_%02X_%02X", row, s.u, s.v);
        }
    }
    return count;
}

typedef struct {
    int first, second;
    float mix;
} ChromeInk;

static ChromeInk chrome_ramp(int first, int second, float mix) {
    return (ChromeInk){first, second, fminf(1.0f, fmaxf(0.0f, mix))};
}

static float chrome_corner_distance(float x, float y, float radius) {
    if (x >= radius || y >= radius) return fminf(x, y);
    float dx = radius - x, dy = radius - y;
    return radius - sqrtf(dx * dx + dy * dy);
}

static ChromeInk chrome_ink(const UiChromePatch *p, float x, float y) {
    const ChromeInk clear = {-1, -1, 0.0f};
    const int part = p->part;
    switch (p->shape) {
    case UI_CHROME_FILL:
    case UI_CHROME_BACKDROP: {
        /* A low-contrast, seamless wash in each theme's own CLUT. */
        const float tau = 6.28318531f;
        float wash = 0.5f + 0.24f * cosf(tau * (x + y) / 32.0f) +
                            0.16f * cosf(tau * (2.0f * x - y) / 32.0f);
        return p->shape == UI_CHROME_FILL ? chrome_ramp(2, 15, wash) : chrome_ramp(1, 13, wash);
    }
    case UI_CHROME_BEVEL:
    case UI_CHROME_BALLOON: {
        float sx = part % 3 == 0 ? x : part % 3 == 2 ? 8.0f - x : 8.0f;
        float sy = part / 3 == 0 ? y : part / 3 == 2 ? 8.0f - y : 8.0f;
        if (p->shape == UI_CHROME_BALLOON) {
            float d = chrome_corner_distance(sx, sy, 3.25f);
            if (d < 0.12f || d >= 2.25f) return clear;
            if (d < 0.55f) return chrome_ramp(5, 2, d);
            return chrome_ramp(3, 1, (d - 0.65f) / 1.6f);
        }
        float d = chrome_corner_distance(sx, sy, 5.0f);
        if (d < 0.12f || d >= 4.22f) return clear;
        if (d < 0.6f) return chrome_ramp(9, 7, d);
        if (d < 2.5f) {
            float shade = part / 3 == 2 || part == 5 ? 0.65f : 0.0f;
            return chrome_ramp(1, 7, shade + (d - 0.6f) * 0.32f);
        }
        return chrome_ramp(9, 12, (d - 2.5f) / 1.6f);
    }
    case UI_CHROME_RULE: {
        float cap = part == 0 ? x : part == 2 ? p->w - x : p->w;
        float end = fmaxf(1.75f - cap, 0.0f);
        if (y < end * 0.7f || y > p->h - 0.62f - end * 0.7f) return clear;
        if (y < 0.72f) return chrome_ramp(2, 3, y);
        if (y < p->h - 1.3f) return chrome_ramp(4, 7, (y - 0.72f) / 2.0f);
        return chrome_ramp(9, 12, 0.5f);
    }
    case UI_CHROME_ARROW: {
        float dy = (part ? p->h - y : y) - 1.25f;
        float dx = fabsf(x - 4.0f);
        if (dy < 0.0f || dy > 8.5f || dx > 0.79f * dy || dx + 0.67f * dy > 5.65f)
            return clear;
        if (dx > 0.79f * dy - 0.6f || dx + 0.67f * dy > 5.1f || dy > 7.85f)
            return chrome_ramp(8, 10, dy / 8.5f);
        return chrome_ramp(1, 6, dy / 8.5f);
    }
    case UI_CHROME_TAIL: {
        const uint8_t *q = ff9_ui_chrome_tail_shapes[part];
        float t = y / q[5];
        float left = q[0] + (q[4] - q[0]) * t;
        float right = q[2] + (q[6] - q[2]) * t;
        float d = fmaxf(left - x, x - right);
        if (d < -0.48f || d > 1.32f) return clear;
        if (d > 0.78f) return chrome_ramp(2, 5, (d - 0.78f) / 0.54f);
        return chrome_ramp(3, 1, (0.78f - d) / 1.26f);
    }
    case UI_CHROME_GAUGE:
    case UI_CHROME_SLIDER: {
        int slider = p->shape == UI_CHROME_SLIDER;
        float sx = !slider ? fminf(x, p->w - x)
                 : part == 0 ? x : part == 2 ? p->w - x : p->w;
        float d = chrome_corner_distance(sx, fminf(y, p->h - y), 1.55f);
        float cap_width = slider ? 1.65f : part ? 2.65f : 1.65f;
        float top = slider ? 1.6f : part ? 1.0f : 1.65f;
        float bottom = slider ? 1.7f : 1.65f;
        if (d < 0.06f || (sx >= cap_width && y >= top && y <= p->h - bottom))
            return clear;
        if (d < 0.48f) return chrome_ramp(7, 4, d / 0.48f);
        return y < 0.5f * p->h ? chrome_ramp(8, 2, d) : chrome_ramp(3, 6, d);
    }
    default:
        return clear;
    }
}

static void chrome_supersample(const UiChromePatch *p, int x, int y, uint8_t out[4]) {
    enum { SAMPLES = 4 };
    float weights[16] = {0};
    int covered = 0;
    for (int sy = 0; sy < SAMPLES; sy++) {
        for (int sx = 0; sx < SAMPLES; sx++) {
            float u = (x + (sx + 0.5f) / SAMPLES) / UI_CHROME_SCALE;
            float v = (y + (sy + 0.5f) / SAMPLES) / UI_CHROME_SCALE;
            ChromeInk ink = chrome_ink(p, u, v);
            if (ink.first < 0) continue;
            weights[ink.first] += 1.0f - ink.mix;
            weights[ink.second] += ink.mix;
            covered++;
        }
    }
    if (!covered) return;

    int first = 0, second = 1;
    if (weights[second] > weights[first]) {
        first = 1;
        second = 0;
    }
    for (int i = 2; i < 16; i++) {
        if (weights[i] > weights[first]) {
            second = first;
            first = i;
        } else if (weights[i] > weights[second]) {
            second = i;
        }
    }
    out[0] = (uint8_t)first;
    out[1] = (uint8_t)(weights[second] > 0.0f ? second : first);
    out[2] = (uint8_t)(255.0f * weights[second] / (weights[first] + weights[second]) + 0.5f);
    out[3] = (uint8_t)((covered * 255 + SAMPLES * SAMPLES / 2) / (SAMPLES * SAMPLES));
}

static int chrome_selected(const ImportContext *ctx) {
    return ctx->import_ui && !ctx->list_only && !ctx->moguri_overlay_only &&
           asset_matches(ctx, FF9_UI_CHROME_ATLAS, FF9_UI_CHROME_RECTS);
}

static int import_ui_chrome(ImportContext *ctx) {
    if (!chrome_selected(ctx) || import_is_cancelled(ctx)) return 1;

    enum { SIZE = UI_CHROME_ATLAS_SIZE, PAD = UI_CHROME_PAD };
    uint8_t *atlas = calloc(SIZE * SIZE, 4);
    if (!atlas) return 0;

    char rects[sizeof(FF9_UI_CHROME_TSV) + UI_CHROME_PATCH_COUNT * 40] = FF9_UI_CHROME_TSV "\n";
    size_t length = strlen(rects);
    int x = PAD, y = PAD, row_h = 0, ok = 1;
    for (int i = 0; i < UI_CHROME_PATCH_COUNT; i++) {
        const UiChromePatch *p = &ff9_ui_chrome_patches[i];
        int w = p->w * UI_CHROME_SCALE, h = p->h * UI_CHROME_SCALE;
        if (x + w + PAD > SIZE) {
            x = PAD;
            y += row_h + 2 * PAD;
            row_h = 0;
        }
        int n = snprintf(rects + length, sizeof(rects) - length, "%u\t%u\t%u\t%u\t%d\t%d\t%d\t%d\n",
                         p->u, p->v, p->w, p->h, x, y, w, h);
        if (y + h + PAD > SIZE || n < 0 || (size_t)n >= sizeof(rects) - length) {
            ok = 0;
            break;
        }
        length += (size_t)n;
        for (int py = 0; py < h; py++)
            for (int px = 0; px < w; px++)
                chrome_supersample(p, px, py, atlas + 4 * ((y + py) * SIZE + x + px));
        x += w + 2 * PAD;
        if (h > row_h) row_h = h;
    }
    if (ok && !import_is_cancelled(ctx)) {
        char png[1024], tsv[1024];
        snprintf(png, sizeof(png), "%s/%s", ctx->out_mod_dir, FF9_UI_CHROME_ATLAS);
        snprintf(tsv, sizeof(tsv), "%s/%s", ctx->out_mod_dir, FF9_UI_CHROME_RECTS);
        ok = write_png_rgba8(png, SIZE, SIZE, atlas) && write_binary_file(tsv, rects, length);
        if (ok)
            import_logf(ctx, 0, "Generated 4x UI chrome atlas (%d patches).", UI_CHROME_PATCH_COUNT);
    }
    free(atlas);
    return ok;
}

static int font_write_atlas(const ImportContext *ctx, int ui, const uint8_t *atlas, const char *metrics) {
    const char *stem = ui ? "ui_digits" : "font";
    char png[1024], tsv[1024];
    snprintf(png, sizeof(png), "%s/ui/font/%s_atlas.png", ctx->out_mod_dir, stem);
    snprintf(tsv, sizeof(tsv), "%s/ui/font/%s_metrics.tsv", ctx->out_mod_dir, stem);
    return write_png_rgba8(png, FONT_ATLAS_W, FONT_ATLAS_H, atlas) &&
           write_binary_file(tsv, metrics, strlen(metrics));
}

static int font_build_text_atlas(ImportContext *ctx, const FontPs1 *ps1,
                                 const stbtt_fontinfo *font, uint8_t *atlas) {
    char metrics[16384] =
        "# ff9_font_metrics v1 atlas_w=1024 atlas_h=512 scale=4 glyph_h=13\n"
        "code\tps1_u\tps1_v\tps1_clut_row\tatlas_u\tatlas_v\tatlas_w\tatlas_h\tps1_w\tps1_dx\tps1_advance\n";
    size_t used = strlen(metrics);
    float scale = font ? font_cap_scale(font, 56, 0) : 0;
    int vector_count = 0;
    for (int i = 0; i < FONT_GLYPHS; ++i) {
        uint32_t g = rd_u32_le(ps1->glyphs + i * 4);
        FontSprite s = {g & 255, (g >> 8) & 255, (g >> 16) & 15, FONT_HEIGHT, (g >> 22) & 1, 1, 3};
        int u = (i % 20) * 50 + 5, v = (i / 20) * 56 + 2;
        int w = s.w * FONT_SCALE, h = s.h * FONT_SCALE;
        if (s.w) {
            uint16_t text[] = {font_codepoints[i], 0, 0, 0};
            uint8_t fill[10 * FONT_HEIGHT * FONT_SCALE * FONT_SCALE];
            if (s.w > 10 || s.u + s.w > ps1->sheet_words * 4 || s.v + s.h > ps1->sheet_height ||
                !font_render_sprite(ps1, &s, font, scale, text, 6, 0, fill, &vector_count))
                return 0;
            font_pack_mask(atlas, fill, u, v, w, h, 0);
        }
        int n = snprintf(metrics + used, sizeof(metrics) - used,
                         "0x%02X\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%u\t%u\n",
                         i, s.u, s.v, s.row, u, v, w, h, s.w, (g >> 20) & 3, g >> 28);
        if (n < 0 || (size_t)n >= sizeof(metrics) - used) return 0;
        used += (size_t)n;
    }
    if (!font_write_atlas(ctx, 0, atlas, metrics)) return 0;
    import_logf(ctx, 0, "Exported font atlas (%d glyphs, %d Steam-rasterized).", FONT_GLYPHS, vector_count);
    return 1;
}

static int font_build_ui_atlas(ImportContext *ctx, const FontPs1 *ps1, const uint8_t *sprites,
                               const stbtt_fontinfo *font, uint8_t *atlas) {
    FontUiEntry entries[11 + 6 + 12 + 39 + 192] = {0};
    int count = font_ui_entries(ps1, sprites, entries);
    char metrics[32768] =
        "# ff9_ui_digits_metrics v1 atlas_w=1024 atlas_h=512 scale=4\n"
        "name\tps1_u\tps1_v\tps1_w\tps1_h\tclut_row\tfill_idx\toutline_idx\tatlas_u\tatlas_v\tatlas_w\tatlas_h\n";
    size_t used = strlen(metrics);
    float scales[61] = {0};
    int u = 4, v = 4, shelf_h = 0, vector_count = 0;
    for (int i = 0; i < count; ++i) {
        const FontUiEntry *e = &entries[i];
        const FontSprite *s = &e->sprite;
        if (s->w < 1 || s->h < 1 || s->w > FONT_UI_MAX || s->h > FONT_UI_MAX ||
            s->u + s->w > 256 || s->v + s->h > 256)
            return 0;
        for (int j = 0; j < i; ++j) {
            const FontSprite *other = &entries[j].sprite;
            if (other->u == s->u && other->v == s->v && other->row == s->row) return 0;
        }
        int w = s->w * FONT_SCALE, h = s->h * FONT_SCALE;
        if (u + w + 4 > FONT_ATLAS_W) {
            u = 4;
            v += shelf_h + 4;
            shelf_h = 0;
        }
        if (v + h + 4 > FONT_ATLAS_H) return 0;
        if (font && e->cap && !scales[e->cap]) scales[e->cap] = font_cap_scale(font, e->cap, 1);
        uint8_t fill[FONT_UI_MAX * FONT_UI_MAX * FONT_SCALE * FONT_SCALE];
        if (!font_render_sprite(ps1, s, font, scales[e->cap], e->text, e->indices, 1, fill, &vector_count))
            return 0;
        font_pack_mask(atlas, fill, u, v, w, h, 1);
        int n = snprintf(metrics + used, sizeof(metrics) - used,
                         "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
                         e->name, s->u, s->v, s->w, s->h, s->row, s->fill, s->outline, u, v, w, h);
        if (n < 0 || (size_t)n >= sizeof(metrics) - used) return 0;
        used += (size_t)n;
        u += w + 4;
        if (h > shelf_h) shelf_h = h;
    }
    if (!font_write_atlas(ctx, 1, atlas, metrics)) return 0;
    import_logf(ctx, 0, "Exported UI digits atlas (%d sprites, %d Steam-rasterized).", count, vector_count);
    return 1;
}

static int import_hd_fonts(ImportContext *ctx, const wchar_t *resources) {
    int text = asset_matches(ctx, "ui/font/font_atlas.png", "font_metrics.tsv");
    int ui = asset_matches(ctx, "ui/font/ui_digits_atlas.png", "ui_digits_metrics.tsv");
    if (!ctx->import_ui || ctx->list_only || ctx->moguri_overlay_only || (!text && !ui))
        return 1;
    uint8_t *db = NULL, sprites[FONT_UI_TABLE_SIZE];
    size_t size;
    if (!font_load_ps1(ctx, &db, &size, sprites)) {
        import_logf(ctx, 0, "Skipping HD font atlases. NTSC-U disc 1 data was not found.");
        return 1;
    }
    FontPs1 ps1 = {0};
    ps1.vram = calloc(1024 * 512, 2);
    size_t atlas_size = (size_t)FONT_ATLAS_W * FONT_ATLAS_H * 4;
    uint8_t *atlas = calloc(atlas_size, 1);
    uint8_t *sfnt = NULL;
    stbtt_fontinfo info;
    const stbtt_fontinfo *font = NULL;
    int ok = ps1.vram && atlas && font_parse_db(db, size, &ps1);
    if (ok) {
        if (resources && resources[0]) sfnt = ff9_importer_extract_hd_font(resources, &size);
        if (sfnt && stbtt_InitFont(&info, sfnt, 0)) font = &info;
        if (!font) import_logf(ctx, 0, "Steam font unavailable. Using PS1 bitmap masks.");
        if (text) ok = font_build_text_atlas(ctx, &ps1, font, atlas);
        if (ok && ui && !import_is_cancelled(ctx)) {
            memset(atlas, 0, atlas_size);
            ok = font_build_ui_atlas(ctx, &ps1, sprites, font, atlas);
        }
    }
    free(sfnt);
    free(atlas);
    free(ps1.vram);
    free(db);
    if (!ok) import_logf(ctx, 1, "Could not generate HD font atlases.");
    return ok;
}

static int read_ui_string(Reader *r, char *out, size_t capacity) {
    if (r->pos + 4 > r->size)
        return 0;
    uint32_t length = r_u32(r);
    if (length >= capacity || length > r->size - r->pos)
        return 0;
    memcpy(out, r->base + r->pos, length);
    out[length] = 0;
    r->pos = align4(r->pos + length);
    return r->pos <= r->size;
}

static int export_ui_sprite(ImportContext *ctx, const ParsedTexture2D *atlas,
                            const uint8_t *rgba, const char *folder, const char *name,
                            const unsigned rect[4], const unsigned pad[4]) {
    char rel[96], path[640];
    snprintf(rel, sizeof(rel), "ui/%s/%s.png", folder, name);
    if (!asset_matches(ctx, rel, name) && !asset_matches(ctx, atlas->name, ""))
        return 1;
    if (ctx->list_only) {
        printf("  [UI] %s (%u,%u %ux%u; padding %u,%u,%u,%u)\n",
               rel, rect[0], rect[1], rect[2], rect[3], pad[0], pad[1], pad[2], pad[3]);
        return 1;
    }
    const unsigned x = rect[0], y = rect[1], w = rect[2], h = rect[3];
    if (!w || !h || x >= (unsigned)atlas->width || y >= (unsigned)atlas->height ||
        w > (unsigned)atlas->width - x || h > (unsigned)atlas->height - y ||
        pad[0] > 512 || pad[1] > 512 || pad[2] > 512 || pad[3] > 512)
        return 0;
    unsigned width = w + pad[0] + pad[1], height = h + pad[2] + pad[3];
    size_t stride = (size_t)width * 4;
    uint8_t *sprite = calloc(height, stride);
    if (!sprite)
        return 0;
    for (unsigned row = 0; row < h; row++)
        memcpy(sprite + (row + pad[2]) * stride + pad[0] * 4,
               rgba + ((size_t)(y + row) * atlas->width + x) * 4, w * 4);
    snprintf(path, sizeof(path), "%s/%s", ctx->out_mod_dir, rel);
    int ok = dilate_layer_rgb(sprite, stride, width, height) &&
             write_png_rgba8(path, width, height, sprite);
    free(sprite);
    if (ok)
        ctx->stat_tex_ok++;
    else
        import_logf(ctx, 1, "Could not export %s", rel);
    return ok;
}

/* Unity 5.2 standalone assets have stripped type trees. Resolve the local
 * material PPtr in the UIAtlas MonoBehaviour, then read its mSprites vector.
 * UISpriteData stores top-left coordinates, borders, then left/right/top/bottom
 * padding. */
static void export_ui_atlases(ImportContext *ctx, const uint8_t *sf, size_t size, uint32_t data,
                              const UnityObj *objects, unsigned count, int big_endian,
                              const UnityTypeDesc *tex_type) {
    static const char *atlas_names[] = {"Face Atlas", "Icon Atlas"};
    for (unsigned a = 0; a < sizeof(atlas_names) / sizeof(*atlas_names); a++) {
        if (a == 0 && ctx->ui_loose_face)
            continue;
        ParsedTexture2D atlas;
        const UnityObj *material = NULL;
        int have_texture = 0;
        for (unsigned i = 0; i < count; i++) {
            const UnityObj *obj = &objects[i];
            if (obj->class_id != 21 && obj->class_id != 28)
                continue;
            const uint8_t *bytes = object_bytes(sf, size, data, obj);
            Reader r = {bytes, obj->byte_size, 0, big_endian};
            char name[256];
            if (!bytes || !read_ui_string(&r, name, sizeof(name)) || strcmp(name, atlas_names[a]))
                continue;
            if (obj->class_id == 21)
                material = obj;
            else
                have_texture = parse_texture2d_obj(bytes, obj->byte_size, big_endian, tex_type, &atlas);
        }
        if (!material || !have_texture)
            continue;
        for (unsigned i = 0; i < count && !import_is_cancelled(ctx); i++) {
            const UnityObj *obj = &objects[i];
            if (obj->class_id != 114 || obj->byte_size < 48)
                continue;
            const uint8_t *bytes = object_bytes(sf, size, data, obj);
            Reader r = {bytes, obj->byte_size, 28, big_endian};
            char name[256];
            if (!bytes || !read_ui_string(&r, name, sizeof(name)) || r.pos + 16 > r.size)
                continue;
            unsigned file = r_u32(&r);
            int64_t path = (int64_t)r_u64(&r);
            unsigned sprites = r_u32(&r);
            if (file || path != material->path_id || !sprites || sprites > (r.size - r.pos) / 52)
                continue;
            uint8_t *rgba = ctx->list_only ? NULL : decode_unity_texture2d(atlas.width, atlas.height,
                                    atlas.texture_format, atlas.image_data, atlas.image_data_len);
            int ok = ctx->list_only || rgba != NULL;
            unsigned exported = 0;
            for (unsigned j = 0; ok && j < sprites && !import_is_cancelled(ctx); j++) {
                if (!read_ui_string(&r, name, sizeof(name)) || r.pos + 48 > r.size) {
                    ok = 0;
                    break;
                }
                unsigned rect[4], pad[4];
                for (unsigned k = 0; k < 4; k++) rect[k] = r_u32(&r);
                r.pos += 16;
                for (unsigned k = 0; k < 4; k++) pad[k] = r_u32(&r);
                int category = a == 0 ? FF9_UI_PORTRAIT : FF9_UI_ICON;
                int limit = a == 0 ? FF9_UI_FACE_COUNT : FF9_UI_ICON_LIMIT;
                for (int id = 0; id < limit; id++) {
                    char allowed[24];
                    if (!ff9_ui_sprite_name(category, id, allowed) || strcmp(name, allowed))
                        continue;
                    ok = export_ui_sprite(ctx, &atlas, rgba, a == 0 ? "portraits" : "icons", name, rect, pad);
                    exported++;
                    break;
                }
            }
            free(rgba);
            if (exported && ok)
                ctx->ui_atlases_found++;
            if (!ok) {
                ctx->ui_failed = 1;
                import_logf(ctx, 1, "Could not read UI sprites from %s", atlas.name);
            }
            break;
        }
    }
}

enum {
    QM_SPRITE_PLAYER_BG = FF9_UI_QM_COUNT,
    QM_SPRITE_ENEMY_BG  = FF9_UI_QM_COUNT + 1,
    QM_SPRITE_TOTAL     = FF9_UI_QM_COUNT + 2
};

static int read_ui_float_round(Reader *r, unsigned *out) {
    if (r->pos + 4 > r->size)
        return 0;
    uint32_t bits = r_u32(r);
    float v;
    memcpy(&v, &bits, sizeof(v));
    if (!(v >= 0.0f && v < 16384.0f))
        return 0;
    *out = (unsigned)(v + 0.5f);
    return 1;
}

static int quadmist_sprite_name(int id, char name[24]) {
    if (id == QM_SPRITE_PLAYER_BG) {
        snprintf(name, 24, "card_player_bg");
        return 1;
    }
    if (id == QM_SPRITE_ENEMY_BG) {
        snprintf(name, 24, "card_opponent_bg");
        return 1;
    }
    return ff9_ui_sprite_name(FF9_UI_QUADMIST, id, name);
}

static void collect_quadmist_sprites(ImportContext *ctx, const uint8_t *sf, size_t size, uint32_t data,
                                     const UnityObj *objects, unsigned count, int big_endian) {
    for (unsigned i = 0; i < count && !import_is_cancelled(ctx); i++) {
        const UnityObj *obj = &objects[i];
        if (obj->class_id != 213 || obj->byte_size < 68)
            continue;
        const uint8_t *bytes = object_bytes(sf, size, data, obj);
        if (!bytes)
            continue;
        Reader r = {bytes, obj->byte_size, 0, big_endian};
        char name[256];
        if (!read_ui_string(&r, name, sizeof(name)))
            continue;
        size_t nlen = strlen(name);
        if (nlen > 4 && !_stricmp(name + nlen - 4, ".png"))
            name[nlen - 4] = '\0';

        int id = -1;
        for (int s = 0; s < QM_SPRITE_TOTAL; s++) {
            char target[24];
            if (quadmist_sprite_name(s, target) && !strcmp(name, target)) {
                id = s;
                break;
            }
        }
        if (id < 0)
            continue;

        unsigned rect[4];
        if (!read_ui_float_round(&r, &rect[0]) || !read_ui_float_round(&r, &rect[1]) ||
            !read_ui_float_round(&r, &rect[2]) || !read_ui_float_round(&r, &rect[3]))
            continue;
        /* Unity 5.2 Sprite: m_Offset (8) + m_Border (16) + m_PixelsToUnits (4) + m_Extrude (4) = 32 bytes */
        if (r.pos + 32 + 12 > r.size)
            continue;
        r.pos += 32;
        int32_t file_id = r_i32(&r);
        int64_t tex_path_id = (int64_t)r_u64(&r);
        if (!file_id || !rect[2] || !rect[3])
            continue;
        if (!ctx->qm_sprites[id].found) {
            memcpy(ctx->qm_sprites[id].rect, rect, sizeof(rect));
            ctx->qm_sprites[id].tex_path_id = tex_path_id;
            ctx->qm_sprites[id].found = 1;
        }
    }
}

static int export_quadmist_frame_composite(ImportContext *ctx, const ParsedTexture2D *atlas,
                                           const uint8_t *rgba, const char *name,
                                           const unsigned frame_rect[4], const unsigned bg_rect[4]) {
    char rel[96], path[640];
    snprintf(rel, sizeof(rel), "ui/quadmist/%s.png", name);
    if (!asset_matches(ctx, rel, name) && !asset_matches(ctx, atlas->name, ""))
        return 1;
    if (ctx->list_only) {
        printf("  [UI] %s (%u,%u %ux%u over %u,%u %ux%u)\n",
               rel, frame_rect[0], frame_rect[1], frame_rect[2], frame_rect[3],
               bg_rect[0], bg_rect[1], bg_rect[2], bg_rect[3]);
        return 1;
    }
    const unsigned w = frame_rect[2], h = frame_rect[3];
    if (!w || !h || w != bg_rect[2] || h != bg_rect[3] ||
        frame_rect[0] >= (unsigned)atlas->width || frame_rect[1] >= (unsigned)atlas->height ||
        w > (unsigned)atlas->width - frame_rect[0] || h > (unsigned)atlas->height - frame_rect[1] ||
        bg_rect[0] >= (unsigned)atlas->width || bg_rect[1] >= (unsigned)atlas->height ||
        w > (unsigned)atlas->width - bg_rect[0] || h > (unsigned)atlas->height - bg_rect[1])
        return 0;
    size_t stride = (size_t)w * 4;
    uint8_t *out = calloc(h, stride);
    if (!out)
        return 0;
    for (unsigned row = 0; row < h; row++) {
        const uint8_t *bg = rgba + ((size_t)(bg_rect[1] + row) * atlas->width + bg_rect[0]) * 4;
        const uint8_t *fg = rgba + ((size_t)(frame_rect[1] + row) * atlas->width + frame_rect[0]) * 4;
        uint8_t *dst = out + row * stride;
        for (unsigned col = 0; col < w; col++) {
            float sa = fg[col * 4 + 3] / 255.0f;
            float da = bg[col * 4 + 3] / 255.0f;
            float oa = sa + da * (1.0f - sa);
            if (oa <= 0.0f) {
                dst[col * 4 + 0] = dst[col * 4 + 1] = dst[col * 4 + 2] = dst[col * 4 + 3] = 0;
            } else {
                for (int c = 0; c < 3; c++) {
                    float v = (fg[col * 4 + c] * sa + bg[col * 4 + c] * da * (1.0f - sa)) / oa;
                    if (v < 0.0f) v = 0.0f;
                    if (v > 255.0f) v = 255.0f;
                    dst[col * 4 + c] = (uint8_t)(v + 0.5f);
                }
                dst[col * 4 + 3] = (uint8_t)(oa * 255.0f + 0.5f);
            }
        }
    }
    snprintf(path, sizeof(path), "%s/%s", ctx->out_mod_dir, rel);
    int ok = dilate_layer_rgb(out, stride, w, h) && write_png_rgba8(path, w, h, out);
    free(out);
    if (ok)
        ctx->stat_tex_ok++;
    else
        import_logf(ctx, 1, "Could not export %s", rel);
    return ok;
}

static void export_quadmist_sprites(ImportContext *ctx, const uint8_t *sf, size_t size, uint32_t data,
                                    const UnityObj *objects, unsigned count, int big_endian,
                                    const UnityTypeDesc *tex_type) {
    static const char *const sheet_names[] = {"quadmist_image0", "quadmist_image1"};
    for (unsigned s = 0; s < sizeof(sheet_names) / sizeof(*sheet_names); s++) {
        ParsedTexture2D atlas;
        const UnityObj *tex_obj = NULL;
        for (unsigned i = 0; i < count; i++) {
            const UnityObj *obj = &objects[i];
            if (obj->class_id != 28)
                continue;
            const uint8_t *bytes = object_bytes(sf, size, data, obj);
            Reader r = {bytes, obj->byte_size, 0, big_endian};
            char name[256];
            if (!bytes || !read_ui_string(&r, name, sizeof(name)) || strcmp(name, sheet_names[s]))
                continue;
            if (parse_texture2d_obj(bytes, obj->byte_size, big_endian, tex_type, &atlas)) {
                tex_obj = obj;
                break;
            }
        }
        if (!tex_obj)
            continue;
        uint8_t *rgba = ctx->list_only ? NULL : decode_unity_texture2d(atlas.width, atlas.height,
                                atlas.texture_format, atlas.image_data, atlas.image_data_len);
        int ok = ctx->list_only || rgba != NULL;
        unsigned exported = 0;
        for (int id = 0; ok && id < FF9_UI_QM_COUNT && !import_is_cancelled(ctx); id++) {
            if (!ctx->qm_sprites[id].found || ctx->qm_sprites[id].tex_path_id != tex_obj->path_id)
                continue;
            const unsigned *r = ctx->qm_sprites[id].rect;
            if (r[1] + r[3] > (unsigned)atlas.height) {
                ok = 0;
                break;
            }
            unsigned top_rect[4] = {r[0], (unsigned)atlas.height - (r[1] + r[3]), r[2], r[3]};
            char name[24];
            if (!ff9_ui_sprite_name(FF9_UI_QUADMIST, id, name))
                continue;
            if (id == FF9_UI_QM_FRAME_PLAYER || id == FF9_UI_QM_FRAME_ENEMY) {
                int bg_id = id == FF9_UI_QM_FRAME_PLAYER ? QM_SPRITE_PLAYER_BG : QM_SPRITE_ENEMY_BG;
                if (!ctx->qm_sprites[bg_id].found || ctx->qm_sprites[bg_id].tex_path_id != tex_obj->path_id) {
                    ok = 0;
                    break;
                }
                const unsigned *br = ctx->qm_sprites[bg_id].rect;
                if (br[1] + br[3] > (unsigned)atlas.height) {
                    ok = 0;
                    break;
                }
                unsigned bg_top[4] = {br[0], (unsigned)atlas.height - (br[1] + br[3]), br[2], br[3]};
                ok = export_quadmist_frame_composite(ctx, &atlas, rgba, name, top_rect, bg_top);
            } else {
                unsigned pad[4] = {0, 0, 0, 0};
                if (id >= FF9_UI_QM_CARD_FIRST && id < FF9_UI_QM_CARD_FIRST + FF9_UI_QM_CARD_COUNT) {
                    if (top_rect[2] > 204 || top_rect[3] > 248) {
                        ok = 0;
                        break;
                    }
                    unsigned dw = 204 - top_rect[2];
                    unsigned dh = 248 - top_rect[3];
                    pad[0] = dw / 2;
                    pad[1] = dw - pad[0];
                    pad[2] = dh / 2;
                    pad[3] = dh - pad[2];
                }
                ok = export_ui_sprite(ctx, &atlas, rgba, "quadmist", name, top_rect, pad);
            }
            if (ok)
                exported++;
        }
        free(rgba);
        if (exported && ok)
            ctx->ui_atlases_found++;
        if (!ok) {
            ctx->ui_failed = 1;
            import_logf(ctx, 1, "Could not export QuadMist sprites from %s", atlas.name);
        }
    }
}

static const uint8_t *text_payload(const uint8_t *data, size_t len, int big_endian, uint32_t *size) {
    if (!data || len < 4) return NULL;
    uint32_t name_len = big_endian ? rd_u32_be(data) : rd_u32_le(data);
    if (name_len > 1024 || name_len > len - 4) return NULL;
    size_t offset = align4(4u + name_len);
    if (offset + 4 > len) return NULL;
    *size = big_endian ? rd_u32_be(data + offset) : rd_u32_le(data + offset);
    offset += 4;
    return *size <= len - offset ? data + offset : NULL;
}

/* Return the directory prefix of a field atlas, and copy its FBG name. */
static size_t field_atlas_name(const char *path, char field[64]) {
    const char *folder = path;
    if (!_strnicmp(folder, "assets/", 7)) folder += 7;
    if (!_strnicmp(folder, "resources/", 10)) folder += 10;
    if (_strnicmp(folder, "fieldmaps/", 10)) return 0;
    folder += 10;
    const char *slash = strchr(folder, '/');
    if (!slash || slash - folder >= 64 || _strnicmp(folder, "fbg_", 4) || _stricmp(slash + 1, "atlas.png"))
        return 0;
    memcpy(field, folder, (size_t)(slash - folder));
    field[slash - folder] = '\0';
    return (size_t)(slash + 1 - path);
}

static const UnityObj *find_field_layout(const UnityObj *objs, uint32_t count, const char *atlas,
                                        size_t directory_len, const char *field) {
    char name[80], raw_name[80];
    snprintf(name, sizeof(name), "%s.bgs", field);
    snprintf(raw_name, sizeof(raw_name), "%s.bgs.bytes", field);
    for (uint32_t i = 0; i < count; i++) {
        const UnityObj *o = objs + i;
        if (o->class_id != 49 || _strnicmp(o->container_path, atlas, directory_len)) continue;
        const char *base = o->container_path + directory_len;
        if (!_stricmp(base, name) || !_stricmp(base, raw_name))
            return o;
    }
    return NULL;
}

static void process_serialized_file(ImportContext *ctx, const uint8_t *sf, size_t sf_size,
                                    const char *bundle_label, int loose) {
    if (sf_size < 0x30) return;
    Reader r = { sf, sf_size, 0, 1 }; /* SerializedFile 20-byte header is always Big-Endian */
    uint32_t metadata_size = r_u32(&r);
    uint32_t file_size     = r_u32(&r);
    uint32_t sf_version    = r_u32(&r);
    uint32_t data_offset   = r_u32(&r);
    uint8_t  endian_flag   = r_u8(&r);
    r.pos += 3; /* reserved */
    (void)metadata_size; (void)file_size;

    r.big_endian = (endian_flag != 0);

    char unity_ver[64] = {0};
    if (sf_version >= 7) r_cstr(&r, unity_ver, sizeof(unity_ver));
    int32_t platform = (sf_version >= 8) ? r_i32(&r) : 0;
    uint8_t has_tt   = (sf_version >= 13) ? r_u8(&r) : 1;
    (void)platform;

    uint32_t type_count = r_u32(&r);
    if (type_count > 10000) return;
    UnityTypeDesc *types = (UnityTypeDesc *)calloc(type_count ? type_count : 1, sizeof(UnityTypeDesc));
    if (!types) return;

    for (uint32_t i = 0; i < type_count; i++) {
        int32_t cid = r_i32(&r);
        if (sf_version >= 16) r.pos += 1;
        if (sf_version >= 17) r.pos += 2;
        if (sf_version >= 13) {
            /* Verified on p0data7.bin: negative class_id (MonoBehaviour script instances) has 32 bytes of hashes */
            if ((sf_version < 16 && cid < 0) || (sf_version >= 16 && cid == 114)) r.pos += 16;
            r.pos += 16;
        }
        types[i].class_id = cid;

        if (has_tt) {
            uint32_t num_nodes = r_u32(&r);
            uint32_t str_bytes = r_u32(&r);
            if (num_nodes > 50000 || r.pos + (size_t)num_nodes * 24u + str_bytes > r.size) {
                import_logf(ctx, 1, "  [!] TypeTree bounds error in %s at type %u", bundle_label, i);
                goto cleanup;
            }
            types[i].node_count = num_nodes;
            types[i].nodes = (TTNode *)calloc(num_nodes ? num_nodes : 1, sizeof(TTNode));
            for (uint32_t n = 0; n < num_nodes; n++) {
                types[i].nodes[n].version      = r_u16(&r);
                types[i].nodes[n].level        = r_u8(&r);
                types[i].nodes[n].is_array     = r_u8(&r);
                types[i].nodes[n].type_str_off = r_u32(&r);
                types[i].nodes[n].name_str_off = r_u32(&r);
                types[i].nodes[n].byte_size    = r_i32(&r);
                types[i].nodes[n].index        = r_i32(&r);
                types[i].nodes[n].meta_flag    = r_i32(&r);
                if (sf_version >= 19) r.pos += 8;
            }
            types[i].str_len = str_bytes;
            types[i].str_buf = (char *)malloc(str_bytes + 1u);
            if (str_bytes > 0) memcpy(types[i].str_buf, sf + r.pos, str_bytes);
            types[i].str_buf[str_bytes] = '\0';
            r.pos += str_bytes;
        }
    }

    if (sf_version >= 7 && sf_version < 14) r.pos += 4;

    uint32_t obj_count = r_u32(&r);
    snprintf(ctx->current_bundle, sizeof(ctx->current_bundle), "%s", bundle_label);
    ctx->object_index = 0;
    ctx->object_count = obj_count;
    import_logf(ctx, 0, "[%s] Unity %s (SF v%u) -> %u types, %u objects",
                bundle_label, unity_ver, sf_version, type_count, obj_count);
    if (obj_count > 1000000) goto cleanup;

    UnityObj *objs = (UnityObj *)calloc(obj_count ? obj_count : 1, sizeof(UnityObj));
    if (!objs) goto cleanup;

    for (uint32_t i = 0; i < obj_count; i++) {
        if (sf_version >= 14) r.pos = align4(r.pos);
        objs[i].path_id    = (sf_version >= 14) ? (int64_t)r_u64(&r) : (int64_t)r_i32(&r);
        objs[i].byte_start = r_u32(&r);
        objs[i].byte_size  = r_u32(&r);
        objs[i].type_id    = r_i32(&r);
        objs[i].class_id   = objs[i].type_id;

        if (sf_version < 16) {
            objs[i].class_id = (int16_t)r_u16(&r);
            if (sf_version >= 11) r.pos += 2;
            if (sf_version >= 15) r.pos += 1;
        } else if (objs[i].type_id >= 0 && (uint32_t)objs[i].type_id < type_count) {
            objs[i].class_id = types[objs[i].type_id].class_id;
        }
    }

    /* Pass 1: Resolve canonical AssetBundle paths (ClassID 142) */
    for (uint32_t i = 0; i < obj_count; i++) {
        if (objs[i].class_id == 142) {
            const uint8_t *obj = object_bytes(sf, sf_size, data_offset, &objs[i]);
            if (obj)
                parse_asset_bundle_container(obj, objs[i].byte_size, r.big_endian, objs, obj_count);
        }
    }

    /* Find Texture2D TypeTree descriptor */
    const UnityTypeDesc *tex2d_td = NULL;
    for (uint32_t t = 0; t < type_count; t++) {
        if (types[t].class_id == 28) { tex2d_td = &types[t]; break; }
    }
    if (loose && ctx->import_ui && !ctx->moguri_overlay_only) {
        collect_quadmist_sprites(ctx, sf, sf_size, data_offset, objs, obj_count, r.big_endian);
        export_ui_atlases(ctx, sf, sf_size, data_offset, objs, obj_count, r.big_endian, tex2d_td);
        export_quadmist_sprites(ctx, sf, sf_size, data_offset, objs, obj_count, r.big_endian, tex2d_td);
    }

    /* Pass 2: Extract or list assets */
    for (uint32_t i = 0; i < obj_count; i++) {
        if (import_is_cancelled(ctx)) break;
        ctx->object_index = i + 1;
        UnityObj *o = &objs[i];
        if (o->class_id != 28 && o->class_id != 49) continue;

        const uint8_t *obuf = object_bytes(sf, sf_size, data_offset, o);
        if (!obuf) continue;

        /* Peek m_Name first for filtering */
        if (o->byte_size < 4) continue;
        uint32_t nlen = r.big_endian ? rd_u32_be(obuf) : rd_u32_le(obuf);
        if (nlen > 1024 || 4u + nlen > o->byte_size) continue;
        char m_name[256] = {0};
        memcpy(m_name, obuf + 4, nlen < 255 ? nlen : 255);
        char loose_rel[64] = {0};
        const char world_prefix[] = "assets/resources/worldmap/";
        int world_texture = o->class_id == 28 &&
                            !_strnicmp(o->container_path, world_prefix, sizeof(world_prefix) - 1);
        if (!ctx->list_only && world_texture &&
            !active_world_texture(o->container_path + sizeof(world_prefix) - 1))
            continue;
        if (loose && o->class_id == 28) {
            for (unsigned slot = 0; slot < sizeof(steam_zidane_textures) / sizeof(*steam_zidane_textures); slot++)
                if (!_stricmp(m_name, steam_zidane_textures[slot]))
                    snprintf(loose_rel, sizeof(loose_rel), "models/2/5414/db_%u.png", slot);
            for (size_t j = 0; j < sizeof(world_atlases) / sizeof(*world_atlases); j++) {
                if (!_stricmp(m_name, world_atlases[j].name)) {
                    snprintf(loose_rel, sizeof(loose_rel), "%s", world_atlases[j].path);
                    world_texture = 1;
                    break;
                }
            }
        }
        if (loose && !ctx->list_only && !loose_rel[0]) continue;

        char field[64];
        size_t directory_len = !ctx->list_only && o->class_id == 28
            ? field_atlas_name(o->container_path, field) : 0;
        const UnityObj *layout = directory_len
            ? find_field_layout(objs, obj_count, o->container_path, directory_len, field) : NULL;
        if (!asset_matches(ctx, o->container_path, m_name) &&
            (!loose_rel[0] || !asset_matches(ctx, loose_rel, "")) &&
            (!layout || !asset_matches(ctx, layout->container_path, "")))
            continue;

        if (ctx->list_only) {
            printf("  [Class %d | ID %lld] name='%s' path='%s' (%u bytes)\n",
                   o->class_id, (long long)o->path_id, m_name, o->container_path, o->byte_size);
            continue;
        }

        if (o->class_id == 28) {
            const int want_field = directory_len && ctx->import_backgrounds;
            char stem[1024];
            const int battle_bg = !loose && battle_bg_texture_stem(ctx, o->container_path, stem, sizeof(stem));
            const char *asset = o->container_path;
            if (!_strnicmp(asset, "assets/resources/", 17)) asset += 17;
            const int world = world_texture || !_strnicmp(asset, "models/5/", 9);
            const int model = loose || !_strnicmp(asset, "models/", 7) ||
                                       !_strnicmp(asset, "battlemap/battlemodel/6/", 24);
            const int want_tex = directory_len ? ctx->keep_atlas :
                battle_bg ? ctx->import_battlebg : world ? ctx->import_worldmap :
                model ? ctx->import_models : ctx->import_textures;
            if (!want_field && !want_tex) continue;

            int field_ok = 0;
            ParsedTexture2D tex;
            if (parse_texture2d_obj(obuf, o->byte_size, r.big_endian, tex2d_td, &tex)) {
                uint8_t *rgba = decode_unity_texture2d((uint32_t)tex.width, (uint32_t)tex.height,
                                                       tex.texture_format, tex.image_data, tex.image_data_len);
                if (rgba) {
                    if (want_field && layout) {
                        uint32_t size;
                        const uint8_t *bgs = text_payload(object_bytes(sf, sf_size, data_offset, layout),
                                                           layout->byte_size, r.big_endian, &size);
                        if (bgs)
                            field_ok = slice_field(ctx, field, bgs, size, rgba, tex.width, tex.height);
                    }
                    if (want_tex) {
                        char png_path[1024];
                        if ((world || battle_bg) && (battle_bg || tex.texture_format != UTEX_RGB24))
                            dilate_layer_rgb(rgba, (size_t)tex.width * 4, tex.width, tex.height);
                        if (loose) {
                            snprintf(png_path, sizeof(png_path), "%s/%s", ctx->out_mod_dir, loose_rel);
                        } else {
                            if (!battle_bg) {
                                build_export_stem(ctx, o, "textures", tex.name, stem, sizeof(stem));
                                model_texture_stem(ctx, o->container_path, stem, sizeof(stem));
                            }
                            snprintf(png_path, sizeof(png_path), "%s.png", stem);
                        }
                        if (write_png_rgba8(png_path, (uint32_t)tex.width, (uint32_t)tex.height, rgba)) {
                            ctx->stat_tex_ok++;
                            snprintf(ctx->current_item, sizeof(ctx->current_item), "%s.png", tex.name);
                            if ((ctx->stat_tex_ok % 32u) == 0u) import_notify(ctx, NULL);
                        }
                    }
                    free(rgba);
                }
            }
            if (want_field && !field_ok) {
                import_logf(ctx, 1, "[%s] Could not slice %s (check layout, atlas scale and camera selection %d)",
                            bundle_label, field, ctx->camera);
                ctx->stat_fields_failed++;
            }
        } else if (o->class_id == 49) {
            uint32_t slen;
            const uint8_t *sbytes = text_payload(obuf, o->byte_size, r.big_endian, &slen);
            if (!sbytes) continue;

            char stem[1024];
            build_export_stem(ctx, o, "raw_data", m_name, stem, sizeof(stem));

            /* Case A: Square Enix AKB2 Audio -> clean .ogg + .loop.json */
            if (slen >= 0x40 && memcmp(sbytes, "AKB2", 4) == 0) {
                if (!ctx->import_audio) continue;
                /* Route audio under mods/<mod_id>/audio/... */
                char audio_stem[1024];
                if (strstr(stem, "/sounds/") == NULL) {
                    snprintf(audio_stem, sizeof(audio_stem), "%s/audio/%s", ctx->out_mod_dir, m_name);
                } else {
                    snprintf(audio_stem, sizeof(audio_stem), "%s", stem);
                }
                if (extract_akb2_ogg(sbytes, slen, audio_stem)) {
                    ctx->stat_ogg_ok++;
                    snprintf(ctx->current_item, sizeof(ctx->current_item), "%s.ogg", m_name);
                    if ((ctx->stat_ogg_ok % 8u) == 0u) import_notify(ctx, NULL);
                }
                continue;
            }

            /* Case B: Field Background .bgs layout or raw .bytes */
            int is_bgs = has_suffix(o->container_path, ".bgs") ||
                         has_suffix(o->container_path, ".bgs.bytes") || has_suffix(m_name, ".bgs");
            const int is_model_tab = !_strnicmp(o->container_path, "assets/resources/models/geotexanim/", 35) &&
                                     has_suffix(o->container_path, ".tab.bytes");
            if (is_bgs ? ctx->raw_field : (ctx->dump_raw_bytes || (is_model_tab && ctx->import_models))) {
                char out_path[1024];
                snprintf(out_path, sizeof(out_path), "%s.%s", stem, is_bgs ? "bgs" : "bytes");
                if (write_binary_file(out_path, sbytes, slen)) {
                    if (is_bgs) ctx->stat_bgs_ok++;
                    else ctx->stat_bytes_ok++;
                }
            }
        }
    }

    free(objs);
cleanup:
    for (uint32_t i = 0; i < type_count; i++) {
        free(types[i].nodes);
        free(types[i].str_buf);
    }
    free(types);
}

/* =========================================================================
 * 7. UnityRaw v3 Bundle Container Reader (Exact Alignment Verified!)
 * ========================================================================= */

static int process_unity_file(ImportContext *ctx, const wchar_t *wpath) {
    HANDLE hf = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"[!] Could not open: %ls\n", wpath);
        return 0;
    }
    LARGE_INTEGER li;
    if (!GetFileSizeEx(hf, &li) || li.QuadPart < 0x30 || (uint64_t)li.QuadPart > SIZE_MAX) {
        CloseHandle(hf);
        return 0;
    }
    size_t fsize = (size_t)li.QuadPart;
    HANDLE hmap = CreateFileMappingW(hf, NULL, PAGE_READONLY, 0, 0, NULL);
    const uint8_t *buf = hmap ? (const uint8_t *)MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!buf) {
        if (hmap) CloseHandle(hmap);
        CloseHandle(hf);
        return 0;
    }

    char label[128] = {0};
    const wchar_t *base_w = wcsrchr(wpath, L'\\');
    const wchar_t *base_w2 = wcsrchr(wpath, L'/');
    if (base_w2 && (!base_w || base_w2 > base_w)) base_w = base_w2;
    WideCharToMultiByte(CP_UTF8, 0, base_w ? base_w + 1 : wpath, -1, label, sizeof(label), NULL, NULL);

    if (rd_u32_be(buf + 8) == 15 && rd_u32_be(buf + 4) == fsize && buf[16] <= 1 &&
        (rd_u32_be(buf + 16) & 0x00ffffffu) == 0 && rd_u32_be(buf) < rd_u32_be(buf + 12) &&
        rd_u32_be(buf + 12) < fsize) {
        process_serialized_file(ctx, buf, fsize, label, 1);
        UnmapViewOfFile(buf); CloseHandle(hmap); CloseHandle(hf);
        return 1;
    }

    Reader r = { buf, fsize, 0, 1 };
    char sig[32] = {0}, player_ver[32] = {0}, engine_ver[32] = {0};
    r_cstr(&r, sig, sizeof(sig));
    uint32_t fmt_ver = r_u32(&r);
    r_cstr(&r, player_ver, sizeof(player_ver));
    r_cstr(&r, engine_ver, sizeof(engine_ver));

    if (strcmp(sig, "UnityRaw") != 0 || fmt_ver > 3) {
        import_logf(ctx, 0, "[%s] Skipping non-UnityRaw v3 file (sig='%s', ver=%u)", label, sig, fmt_ver);
        UnmapViewOfFile(buf); CloseHandle(hmap); CloseHandle(hf);
        return 0;
    }

    (void)r_u32(&r); /* file_size / min_streamed_bytes */
    uint32_t header_size = r_u32(&r); /* Verified: 0x3C in p0data7 & p0data11 */

    if (header_size >= fsize) {
        UnmapViewOfFile(buf); CloseHandle(hmap); CloseHandle(hf);
        return 0;
    }

    r.pos = header_size;
    uint32_t node_count = r_u32(&r);
    for (uint32_t i = 0; i < node_count; i++) {
        char node_name[256] = {0};
        r_cstr(&r, node_name, sizeof(node_name));
        uint32_t node_offset = r_u32(&r); /* Verified: 0x34 relative to header_size (0x3C + 0x34 = 0x70) */
        uint32_t node_size   = r_u32(&r);
        size_t abs_off = (size_t)header_size + (size_t)node_offset;
        if (node_offset <= fsize - header_size && node_size <= fsize - abs_off) {
            process_serialized_file(ctx, buf + abs_off, node_size, label, 0);
        }
    }

    UnmapViewOfFile(buf);
    CloseHandle(hmap);
    CloseHandle(hf);
    return 1;
}

static void wide_to_utf8_buf(const wchar_t *w, char *out, size_t cap);
static void utf8_to_wide_buf(const char *s, wchar_t *out, size_t cap);

typedef struct {
    char path[260];
    uint64_t mtime;
    uint64_t size;
} ManifestEntry;

typedef struct {
    ManifestEntry *items;
    size_t count;
    size_t cap;
    int oom;
} ManifestList;

enum ManifestWalkMode {
    MWALK_SHALLOW,
    MWALK_RECURSIVE,
    MWALK_AUDIO,
    MWALK_PNG_TREE,
    MWALK_UI
};

static int manifest_match_asset(enum ManifestWalkMode mode, const char *path) {
    if (mode == MWALK_AUDIO) {
        size_t n = strlen(path);
        return (n >= 4 && !_stricmp(path + n - 4, ".ogg")) ||
               (n >= 10 && !_stricmp(path + n - 10, ".loop.json"));
    }
    if (mode == MWALK_PNG_TREE || mode == MWALK_UI) {
        const char *ext = strrchr(path, '.');
        return ext && (!_stricmp(ext, ".png") ||
                       (mode == MWALK_UI && (!_stricmp(ext, ".rect") || !_stricmp(ext, ".tsv"))));
    }
    return 1;
}

static void manifest_list_push(ManifestList *list, const char *rel, const WIN32_FIND_DATAW *fd) {
    if (list->oom || strlen(rel) >= sizeof(list->items[0].path))
        return;
    if (list->count == list->cap) {
        size_t next = list->cap ? list->cap * 2 : 256;
        ManifestEntry *grown = (ManifestEntry *)realloc(list->items, next * sizeof(*grown));
        if (!grown) {
            list->oom = 1;
            return;
        }
        list->items = grown;
        list->cap = next;
    }
    ManifestEntry *e = &list->items[list->count++];
    strcpy(e->path, rel);
    e->mtime = ((uint64_t)fd->ftLastWriteTime.dwHighDateTime << 32) | fd->ftLastWriteTime.dwLowDateTime;
    e->size  = ((uint64_t)fd->nFileSizeHigh << 32) | fd->nFileSizeLow;
}

static void manifest_walk_dir(ManifestList *list, const wchar_t *root_w, const char *rel,
                              const wchar_t *pattern_w, enum ManifestWalkMode mode) {
    if (list->oom) return;
    wchar_t rel_w[512], spec_w[1024];
    utf8_to_wide_buf(rel, rel_w, 512);
    for (wchar_t *p = rel_w; *p; p++)
        if (*p == L'/') *p = L'\\';
    if (swprintf(spec_w, 1024, L"%ls\\%ls\\%ls", root_w, rel_w, pattern_w) < 0)
        return;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(spec_w, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        char name_u8[260], child[260];
        wide_to_utf8_buf(fd.cFileName, name_u8, sizeof(name_u8));
        int n = snprintf(child, sizeof(child), "%s/%s", rel, name_u8);
        if (n < 0 || (size_t)n >= sizeof(child))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (mode != MWALK_SHALLOW && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                manifest_walk_dir(list, root_w, child, L"*", mode);
        } else if (manifest_match_asset(mode, child)) {
            manifest_list_push(list, child, &fd);
        }
    } while (!list->oom && FindNextFileW(h, &fd));
    FindClose(h);
}

static int manifest_cmp(const void *a, const void *b) {
    const ManifestEntry *l = (const ManifestEntry *)a;
    const ManifestEntry *r = (const ManifestEntry *)b;
    int c = _stricmp(l->path, r->path);
    return c ? c : strcmp(l->path, r->path);
}

int ff9_importer_refresh_manifest(const char *mod_dir_utf8) {
    if (!mod_dir_utf8 || !mod_dir_utf8[0])
        return 0;
    wchar_t root_w[1024];
    utf8_to_wide_buf(mod_dir_utf8, root_w, 1024);
    size_t rlen = wcslen(root_w);
    while (rlen > 3 && (root_w[rlen - 1] == L'\\' || root_w[rlen - 1] == L'/'))
        root_w[--rlen] = L'\0';
    for (size_t i = 0; i < rlen; i++)
        if (root_w[i] == L'/') root_w[i] = L'\\';

    DWORD attr = GetFileAttributesW(root_w);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return 0;

    ManifestList list;
    memset(&list, 0, sizeof(list));
    manifest_walk_dir(&list, root_w, "models", L"*.glb", MWALK_SHALLOW);
    manifest_walk_dir(&list, root_w, "models", L"*.json", MWALK_SHALLOW);
    manifest_walk_dir(&list, root_w, "models", L"*", MWALK_PNG_TREE);
    manifest_walk_dir(&list, root_w, "battlemap/battlemodel/6", L"*", MWALK_PNG_TREE);
    manifest_walk_dir(&list, root_w, "battlebg", L"*", MWALK_PNG_TREE);
    manifest_walk_dir(&list, root_w, "worldmap", L"*", MWALK_PNG_TREE);
    manifest_walk_dir(&list, root_w, "ui", L"*", MWALK_UI);
    manifest_walk_dir(&list, root_w, "textures", L"*.png", MWALK_SHALLOW);
    manifest_walk_dir(&list, root_w, "backgrounds", L"*", MWALK_RECURSIVE);
    manifest_walk_dir(&list, root_w, "audio", L"*", MWALK_AUDIO);
    manifest_walk_dir(&list, root_w, "sounds", L"*", MWALK_AUDIO);
    for (int disc = 1; disc <= 4; disc++) {
        char rel[16];
        snprintf(rel, sizeof(rel), "disc%d", disc);
        manifest_walk_dir(&list, root_w, rel, L"patch.bin", MWALK_SHALLOW);
    }

    if (list.oom) {
        free(list.items);
        return 0;
    }
    if (list.count > 1)
        qsort(list.items, list.count, sizeof(*list.items), manifest_cmp);

    wchar_t tmp_w[1024], dst_w[1024];
    if (swprintf(tmp_w, 1024, L"%ls\\.ff9_manifest.tmp", root_w) < 0 ||
        swprintf(dst_w, 1024, L"%ls\\.ff9_manifest", root_w) < 0) {
        free(list.items);
        return 0;
    }
    FILE *f = _wfopen(tmp_w, L"wb");
    if (!f) {
        free(list.items);
        return 0;
    }
    fputs("# ff9_manifest v1\n", f);
    for (size_t i = 0; i < list.count; i++) {
        if (i > 0 && _stricmp(list.items[i].path, list.items[i - 1].path) == 0)
            continue;
        const ManifestEntry *e = &list.items[i];
        fprintf(f, "%08x%08x\t%08x%08x\t%s\n",
                (unsigned)(e->mtime >> 32), (unsigned)(e->mtime & 0xFFFFFFFFu),
                (unsigned)(e->size >> 32), (unsigned)(e->size & 0xFFFFFFFFu),
                e->path);
    }
    int ok = !ferror(f);
    if (fclose(f) != 0) ok = 0;
    free(list.items);
    if (ok && MoveFileExW(tmp_w, dst_w, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return 1;
    DeleteFileW(tmp_w);
    return 0;
}

/* Emit ff9-win32 compatible mod.json and refresh .ff9_manifest */
static void write_mod_manifest(const ImportContext *ctx) {
    if (ctx->list_only) return;
    char manifest_path[1024], json[1024];
    snprintf(manifest_path, sizeof(manifest_path), "%s/mod.json", ctx->out_mod_dir);
    int len = snprintf(json, sizeof(json),
        "{\n"
        "  \"id\": \"%s\",\n"
        "  \"name\": \"%s\",\n"
        "  \"version\": \"1.0.0\",\n"
        "  \"author\": \"Local Asset Importer\",\n"
        "  \"description\": \"Imported locally from user-owned %s installation.\",\n"
        "  \"enabled\": true,\n"
        "  \"priority\": %d\n"
        "}\n",
        ctx->mod_id,
        ctx->is_moguri ? "Moguri Mod HD Assets" : "Steam/GOG FF9 HD Assets",
        ctx->is_moguri ? "Moguri Mod" : "Steam/GOG Final Fantasy IX",
        ctx->is_moguri ? 20 : 10);
    write_binary_file(manifest_path, json, (size_t)len);
    ff9_importer_refresh_manifest(ctx->out_mod_dir);
}

/* =========================================================================
 * 8. Embeddable Library API (Steam / GOG / Moguri Detection & Async Runner)
 * ========================================================================= */

static uint32_t count_p0data_in_dir_w(const wchar_t *wdir) {
    wchar_t pattern[1024];
    swprintf(pattern, 1024, L"%ls\\p0data*.bin", wdir);
    WIN32_FIND_DATAW fd;
    HANDLE hfind = FindFirstFileW(pattern, &fd);
    if (hfind == INVALID_HANDLE_VALUE) return 0;
    uint32_t count = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) count++;
    } while (FindNextFileW(hfind, &fd));
    FindClose(hfind);
    return count;
}

static int dir_exists_w(const wchar_t *wpath) {
    DWORD a = GetFileAttributesW(wpath);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static int file_exists_w(const wchar_t *wpath) {
    DWORD a = GetFileAttributesW(wpath);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void wide_to_utf8_buf(const wchar_t *w, char *out, size_t cap) {
    if (!w || !w[0]) { if (cap) out[0] = '\0'; return; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
}

static void utf8_to_wide_buf(const char *s, wchar_t *out, size_t cap) {
    if (!s || !s[0]) { if (cap) out[0] = L'\0'; return; }
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cap))
        MultiByteToWideChar(CP_ACP, 0, s, -1, out, (int)cap);
}

static void trim_trailing_slashes_w(wchar_t *p) {
    size_t n = wcslen(p);
    while (n > 3 && (p[n - 1] == L'\\' || p[n - 1] == L'/')) {
        p[--n] = L'\0';
    }
    for (size_t i = 0; i < n; i++) {
        if (p[i] == L'/') p[i] = L'\\';
    }
}

/* Inspect Memoria.ini inside game_root for TileSize = 64 or Moguri mod folder entries */
static int check_memoria_ini_moguri(const wchar_t *game_root, wchar_t moguri_sa_out[512], uint32_t *moguri_cnt_out) {
    moguri_sa_out[0] = L'\0';
    *moguri_cnt_out = 0;

    static const wchar_t *mod_subdirs[] = {
        L"MoguriMain\\StreamingAssets",
        L"MoguriFiles\\StreamingAssets",
        L"Moguri\\StreamingAssets",
        NULL
    };
    for (int i = 0; mod_subdirs[i]; i++) {
        wchar_t cand[512];
        swprintf(cand, 512, L"%ls\\%ls", game_root, mod_subdirs[i]);
        uint32_t cnt = count_p0data_in_dir_w(cand);
        if (cnt > 0) {
            wcscpy(moguri_sa_out, cand);
            *moguri_cnt_out = cnt;
            return 1;
        }
    }

    /* Also check Memoria.ini for TileSize = 64 (in-place Moguri install directly inside StreamingAssets) */
    wchar_t ini_path[512];
    swprintf(ini_path, 512, L"%ls\\Memoria.ini", game_root);
    if (!file_exists_w(ini_path)) return 0;

    HANDLE hf = CreateFileW(ini_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    char buf[16384];
    DWORD rd = 0;
    BOOL ok = ReadFile(hf, buf, sizeof(buf) - 1, &rd, NULL);
    CloseHandle(hf);
    if (!ok || rd == 0) return 0;
    buf[rd] = '\0';

    int has_moguri = 0;
    if (strstr(buf, "Moguri") || strstr(buf, "moguri")) has_moguri = 1;
    const char *ts = strstr(buf, "TileSize");
    if (ts) {
        const char *eq = strchr(ts, '=');
        if (eq && atoi(eq + 1) >= 64) has_moguri = 1;
    }
    if (has_moguri) {
        swprintf(moguri_sa_out, 512, L"%ls\\StreamingAssets", game_root);
        *moguri_cnt_out = count_p0data_in_dir_w(moguri_sa_out);
        return *moguri_cnt_out > 0;
    }
    return 0;
}

/* Probe whether p0data11.bin in a StreamingAssets folder has a 4x Moguri atlas (width % 68 == 0) */
static int probe_p0data11_is_4x(const wchar_t *sa_dir) {
    wchar_t p11[512];
    swprintf(p11, 512, L"%ls\\p0data11.bin", sa_dir);
    if (!file_exists_w(p11)) return 0;
    HANDLE hf = CreateFileW(p11, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER li;
    GetFileSizeEx(hf, &li);
    /* Vanilla Steam p0data11.bin is ~250 MB; Moguri 4x p0data11.bin is typically > 600 MB */
    int large_4x = (li.QuadPart > 450LL * 1024LL * 1024LL);
    CloseHandle(hf);
    return large_4x;
}

static int try_resolve_ff9_root_w(const wchar_t *game_root_in, FF9DetectedInstall *out) {
    wchar_t root[512];
    swprintf(root, 512, L"%ls", game_root_in);
    trim_trailing_slashes_w(root);

    wchar_t sa[512];
    swprintf(sa, 512, L"%ls\\StreamingAssets", root);
    uint32_t cnt = count_p0data_in_dir_w(sa);
    if (cnt == 0) return 0;

    memset(out, 0, sizeof(*out));
    out->valid = 1;
    wide_to_utf8_buf(root, out->game_dir, sizeof(out->game_dir));
    wide_to_utf8_buf(sa, out->streaming_dir, sizeof(out->streaming_dir));
    out->steam_bundle_count = cnt;

    wchar_t mog_sa[512] = {0};
    uint32_t mog_cnt = 0;
    if (check_memoria_ini_moguri(root, mog_sa, &mog_cnt) && mog_cnt > 0) {
        out->has_moguri = 1;
        wide_to_utf8_buf(mog_sa, out->moguri_streaming_dir, sizeof(out->moguri_streaming_dir));
        out->moguri_bundle_count = mog_cnt;
    } else if (probe_p0data11_is_4x(sa)) {
        out->has_moguri = 1;
        wide_to_utf8_buf(sa, out->moguri_streaming_dir, sizeof(out->moguri_streaming_dir));
        out->moguri_bundle_count = cnt;
    }
    return 1;
}

/* Parse Steam's steamapps/libraryfolders.vdf to check secondary drive Steam libraries */
static int probe_steam_vdf_libraries(const wchar_t *steam_root, FF9DetectedInstall *out) {
    wchar_t vdf_path[512];
    swprintf(vdf_path, 512, L"%ls\\steamapps\\libraryfolders.vdf", steam_root);
    HANDLE hf = CreateFileW(vdf_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    char buf[32768];
    DWORD rd = 0;
    BOOL ok = ReadFile(hf, buf, sizeof(buf) - 1, &rd, NULL);
    CloseHandle(hf);
    if (!ok || rd == 0) return 0;
    buf[rd] = '\0';

    const char *p = buf;
    while ((p = strstr(p, "\"path\"")) != NULL) {
        p += 6;
        const char *q1 = strchr(p, '"');
        if (!q1) break;
        q1++;
        const char *q2 = strchr(q1, '"');
        if (!q2) break;
        char raw_lib[512] = {0};
        size_t j = 0;
        for (const char *c = q1; c < q2 && j + 1 < sizeof(raw_lib); c++) {
            if (*c == '\\' && (c + 1) < q2 && *(c + 1) == '\\') c++;
            raw_lib[j++] = *c;
        }
        raw_lib[j] = '\0';
        wchar_t wlib[512], cand[512];
        utf8_to_wide_buf(raw_lib, wlib, 512);
        swprintf(cand, 512, L"%ls\\steamapps\\common\\FINAL FANTASY IX", wlib);
        if (try_resolve_ff9_root_w(cand, out)) return 1;
        p = q2 + 1;
    }
    return 0;
}

int ff9_importer_detect_install(const char *selected_utf8_dir, FF9DetectedInstall *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!selected_utf8_dir || !selected_utf8_dir[0]) return 0;

    wchar_t sel[512];
    utf8_to_wide_buf(selected_utf8_dir, sel, 512);
    trim_trailing_slashes_w(sel);
    if (!dir_exists_w(sel)) return 0;

    /* Case 1: User picked StreamingAssets directly (or MoguriFiles\StreamingAssets) */
    uint32_t direct_cnt = count_p0data_in_dir_w(sel);
    if (direct_cnt > 0) {
        wchar_t parent[512];
        wcscpy(parent, sel);
        wchar_t *slash = wcsrchr(parent, L'\\');
        if (slash) {
            *slash = L'\0';
            if (_wcsicmp(slash + 1, L"StreamingAssets") == 0) {
                /* Check if parent is FINAL FANTASY IX or MoguriMain/MoguriFiles */
                wchar_t *pslash = wcsrchr(parent, L'\\');
                if (pslash && (_wcsicmp(pslash + 1, L"MoguriMain") == 0 ||
                               _wcsicmp(pslash + 1, L"MoguriFiles") == 0 ||
                               _wcsicmp(pslash + 1, L"Moguri") == 0)) {
                    *pslash = L'\0';
                    if (try_resolve_ff9_root_w(parent, out)) return 1;
                }
                if (try_resolve_ff9_root_w(parent, out)) return 1;
            }
        }
        out->valid = 1;
        wide_to_utf8_buf(sel, out->game_dir, sizeof(out->game_dir));
        wide_to_utf8_buf(sel, out->streaming_dir, sizeof(out->streaming_dir));
        out->steam_bundle_count = direct_cnt;
        if (probe_p0data11_is_4x(sel)) {
            out->has_moguri = 1;
            wide_to_utf8_buf(sel, out->moguri_streaming_dir, sizeof(out->moguri_streaming_dir));
            out->moguri_bundle_count = direct_cnt;
        }
        return 1;
    }

    /* Case 2: User picked FINAL FANTASY IX game folder */
    if (try_resolve_ff9_root_w(sel, out)) return 1;

    /* Case 3: User picked main Steam folder (e.g. C:\Program Files (x86)\Steam) */
    wchar_t cand[512];
    swprintf(cand, 512, L"%ls\\steamapps\\common\\FINAL FANTASY IX", sel);
    if (try_resolve_ff9_root_w(cand, out)) return 1;
    if (probe_steam_vdf_libraries(sel, out)) return 1;

    /* Case 4: User picked steamapps or steamapps\common */
    swprintf(cand, 512, L"%ls\\common\\FINAL FANTASY IX", sel);
    if (try_resolve_ff9_root_w(cand, out)) return 1;
    swprintf(cand, 512, L"%ls\\FINAL FANTASY IX", sel);
    if (try_resolve_ff9_root_w(cand, out)) return 1;

    return 0;
}

typedef LONG (WINAPI *PFN_RegOpenKeyExW)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegQueryValueExW)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);

int ff9_importer_autodetect_steam(FF9DetectedInstall *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));

    /* Resolve advapi32 dynamically so standalone ff9_asset_importer.exe keeps
     * importing strictly KERNEL32.dll and msvcrt.dll with zero extra link libs. */
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    if (adv) {
        PFN_RegOpenKeyExW pOpen = NULL;
        PFN_RegQueryValueExW pQuery = NULL;
        PFN_RegCloseKey pClose = NULL;
        FARPROC f1 = GetProcAddress(adv, "RegOpenKeyExW");
        FARPROC f2 = GetProcAddress(adv, "RegQueryValueExW");
        FARPROC f3 = GetProcAddress(adv, "RegCloseKey");
        memcpy(&pOpen, &f1, sizeof(f1));
        memcpy(&pQuery, &f2, sizeof(f2));
        memcpy(&pClose, &f3, sizeof(f3));

        static const struct { HKEY root; const wchar_t *subkey; const wchar_t *val; } reg_keys[] = {
            { HKEY_CURRENT_USER,  L"Software\\Valve\\Steam",              L"SteamPath"   },
            { HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath" },
            { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam",              L"InstallPath" }
        };

        if (pOpen && pQuery && pClose) {
            for (size_t i = 0; i < sizeof(reg_keys) / sizeof(reg_keys[0]); i++) {
                HKEY hk = NULL;
                if (pOpen(reg_keys[i].root, reg_keys[i].subkey, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
                    wchar_t wpath[512] = {0};
                    DWORD cb = sizeof(wpath) - sizeof(wchar_t);
                    DWORD type = 0;
                    LONG rc = pQuery(hk, reg_keys[i].val, NULL, &type, (LPBYTE)wpath, &cb);
                    pClose(hk);
                    if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && wpath[0]) {
                        char utf8_steam[512];
                        wide_to_utf8_buf(wpath, utf8_steam, sizeof(utf8_steam));
                        if (ff9_importer_detect_install(utf8_steam, out)) {
                            FreeLibrary(adv);
                            return 1;
                        }
                    }
                }
            }
        }
        FreeLibrary(adv);
    }

    /* Common default fallback paths on C: / D: */
    static const char *fallbacks[] = {
        "C:\\Program Files (x86)\\Steam",
        "C:\\Program Files\\Steam",
        "D:\\SteamLibrary",
        "D:\\Steam",
        "C:\\GOG Games\\FINAL FANTASY IX",
        NULL
    };
    for (int i = 0; fallbacks[i]; i++) {
        if (ff9_importer_detect_install(fallbacks[i], out))
            return 1;
    }
    return 0;
}

/* Decide if a p0dataNN.bin file can be skipped fast based on selected categories */
static int should_scan_bundle_name(const ImportContext *ctx, const wchar_t *fname) {
    if (ctx->list_only || ctx->dump_raw_bytes) return 1;
    /* Parse number after "p0data" */
    if (_wcsnicmp(fname, L"p0data", 6) != 0) return 1;
    wchar_t *end = NULL;
    unsigned long num = wcstoul(fname + 6, &end, 10);
    if (end == fname + 6 || _wcsicmp(end, L".bin")) return 1;
    if (num == 5) return 0;
    if (ctx->raw_field) return 1;

    /* In FF9 Unity port:
     *   p0data11..19 = FieldMaps (.bgs + field background atlases)
     *   p0data6, p0data61..69 = AKB2 music & sound effects
     *   p0data7 = event/battle scripts (.bytes)
     *   p0data2..5 = Battle, WorldMap, Models, UI textures */
    if (num >= 11 && num <= 19) return ctx->import_backgrounds || ctx->keep_atlas;
    if (num == 6 || (num >= 60 && num <= 69)) return ctx->import_audio ? 1 : 0;
    if (num == 7) return 0; /* raw event scripts only needed with --all-bytes */
    return ctx->import_models || ctx->import_battlebg || ctx->import_worldmap;
}

static const wchar_t *const moguri_folders[] = {L"MoguriMain", L"MoguriFiles", L"Moguri"};

static int is_moguri_folder(const wchar_t *name) {
    for (size_t i = 0; i < sizeof(moguri_folders) / sizeof(*moguri_folders); i++)
        if (!_wcsicmp(name, moguri_folders[i])) return 1;
    return 0;
}

static int is_moguri_streaming_dir(wchar_t *path) {
    wchar_t *leaf = wcsrchr(path, L'\\');
    if (!leaf || _wcsicmp(leaf + 1, L"StreamingAssets"))
        return 0;
    *leaf = L'\0';
    const wchar_t *parent = wcsrchr(path, L'\\');
    int result = parent && is_moguri_folder(parent + 1);
    *leaf = L'\\';
    return result;
}

/* Loose Memoria PNGs already use the exporter's row order. */
static int copy_loose_png(ImportContext *ctx, const wchar_t *source, const char *asset,
                          const char *name, const char *rel) {
    if (!asset_matches(ctx, asset, name) && !asset_matches(ctx, rel, ""))
        return 1;
    if (ctx->list_only) {
        printf("  [Loose PNG] name='%s' path='%s'\n", name, rel);
        return 1;
    }
    char dest[1024];
    int length = snprintf(dest, sizeof(dest), "%s/%s", ctx->out_mod_dir, rel);
    wchar_t dest_w[1024];
    if (length > 0 && (size_t)length < sizeof(dest) &&
        MultiByteToWideChar(CP_UTF8, 0, dest, -1, dest_w, 1024)) {
        ensure_parent_dirs(dest);
        if (CopyFileW(source, dest_w, FALSE)) {
            ctx->stat_tex_ok++;
            snprintf(ctx->current_item, sizeof(ctx->current_item), "%.127s", name);
            if ((ctx->stat_tex_ok % 32u) == 0u) import_notify(ctx, NULL);
            return 1;
        }
    }
    import_logf(ctx, 1, "Could not copy %ls to %s", source, dest);
    return 0;
}

static int import_moguri_face_sheet(ImportContext *ctx, const wchar_t *game_dir) {
    /* Moguri has no face .tpsheet. Its 1024x512 PNG uses the verified
     * Steam rects with zero Unity padding, including the four one-pixel borders. */
    static const unsigned short xy[FF9_UI_FACE_COUNT][2] = {
        {268,322}, {804,322}, {268,130}, {134,130}, {670,322}, {0,130}, {0,322},
        {536,322}, {134,322}, {402,322}, {536,130}, {670,130}, {402,130}
    };
    wchar_t source[2048] = {0};
    for (size_t i = 0; i < sizeof(moguri_folders) / sizeof(*moguri_folders); i++) {
        swprintf(source, 2048, L"%ls\\%ls\\FF9_Data\\EmbeddedAsset\\ui\\atlas\\face atlas.png",
                 game_dir, moguri_folders[i]);
        if (file_exists_w(source))
            break;
        source[0] = 0;
    }
    if (!source[0])
        return 1;
    HANDLE file = CreateFileW(source, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    uint8_t header[24];
    DWORD read = 0;
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, header, sizeof(header), &read, NULL);
        CloseHandle(file);
    }
    if (read != sizeof(header) || memcmp(header, "\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR", 16) ||
        rd_u32_be(header + 16) != 1024 || rd_u32_be(header + 20) != 512) {
        import_logf(ctx, 1, "Unexpected Moguri Face Atlas PNG header.");
        return 0;
    }
    unsigned mask = 0;
    for (int id = 0; id < FF9_UI_FACE_COUNT; id++) {
        char name[24], rel[96];
        ff9_ui_sprite_name(FF9_UI_PORTRAIT, id, name);
        snprintf(rel, sizeof(rel), "ui/portraits/%s.rect", name);
        if (asset_matches(ctx, rel, name) || asset_matches(ctx, "ui/portraits/face_atlas.png", "Face Atlas"))
            mask |= 1u << id;
    }
    ctx->ui_loose_face = 1;
    ctx->ui_atlases_found++;
    if (!mask)
        return 1;
    /* Copy once even when a filter selects just one rectangle. */
    const char *rel = "ui/portraits/face_atlas.png";
    char dest[640];
    snprintf(dest, sizeof(dest), "%s/%s", ctx->out_mod_dir, rel);
    if (ctx->list_only) {
        printf("  [UI sheet] %s\n", rel);
    } else {
        wchar_t dest_w[1024];
        ensure_parent_dirs(dest);
        if (!MultiByteToWideChar(CP_UTF8, 0, dest, -1, dest_w, 1024) || !CopyFileW(source, dest_w, FALSE))
            return 0;
        ctx->stat_tex_ok++;
    }
    for (int id = 0; id < FF9_UI_FACE_COUNT && !import_is_cancelled(ctx); id++) {
        if (!(mask & (1u << id)))
            continue;
        char name[24], rect[64];
        ff9_ui_sprite_name(FF9_UI_PORTRAIT, id, name);
        snprintf(dest, sizeof(dest), "%s/ui/portraits/%s.rect", ctx->out_mod_dir, name);
        int length = snprintf(rect, sizeof(rect), "%u %u 132 190 0 0 0 0\n",
                              (unsigned)xy[id][0], (unsigned)xy[id][1]);
        if (ctx->list_only)
            printf("    %s %s", name, rect);
        else if (!write_binary_file(dest, rect, (size_t)length))
            return 0;
    }
    return 1;
}

static int copy_world_pngs(ImportContext *ctx, const wchar_t *root, const wchar_t *folder,
                            const wchar_t *pattern, const char *output_folder, const char *output_path) {
    wchar_t source[2048];
    swprintf(source, 2048, L"%ls\\%ls\\%ls", root, folder, pattern);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(source, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return 1;
        import_logf(ctx, 1, "Could not enumerate %ls (error %lu)", source, (unsigned long)error);
        return 0;
    }

    int ok = 1;
    do {
        if (import_is_cancelled(ctx)) break;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char name[1040], rel[1100];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof(name), NULL, NULL) ||
            !has_suffix(name, ".png"))
            continue;
        if (output_path)
            snprintf(rel, sizeof(rel), "%s", output_path);
        else
            snprintf(rel, sizeof(rel), "worldmap/%s/%s", output_folder, name);
        swprintf(source, 2048, L"%ls\\%ls\\%ls", root, folder, fd.cFileName);
        ok &= copy_loose_png(ctx, source, rel, name, rel);
    } while (FindNextFileW(find, &fd));
    if (!ctx->cancelled && GetLastError() != ERROR_NO_MORE_FILES) {
        import_logf(ctx, 1, "Could not finish scanning %ls\\%ls", root, folder);
        ok = 0;
    }
    FindClose(find);
    return ok;
}

static int import_loose_worldmap(ImportContext *ctx, const wchar_t *root) {
    int ok = 1;
    for (size_t i = 0; i < sizeof(world_atlases) / sizeof(*world_atlases); i++) {
        char png[64];
        wchar_t name[64];
        snprintf(png, sizeof(png), "%s.png", world_atlases[i].name);
        utf8_to_wide_buf(png, name, 64);
        ok &= copy_world_pngs(ctx, root, L"textures", name, NULL, world_atlases[i].path);
    }
    ok &= copy_world_pngs(ctx, root, L"textures", L"10_*.png", "textures", NULL);
    ok &= copy_world_pngs(ctx, root, L"textures", L"11_*.png", "textures", NULL);
    ok &= copy_world_pngs(ctx, root, L"materials", L"*.png", "materials", NULL);
    wchar_t sky[2048];
    swprintf(sky, 2048, L"%ls\\materials\\kworldpackeffectsky.png", root);
    if (!file_exists_w(sky))
        ok &= copy_world_pngs(ctx, root, L"effectmodels\\ex", L"kworldpackeffectsky.png",
                              NULL, "worldmap/materials/kworldpackeffectsky.png");
    return ok;
}

static const wchar_t arena_folder[] = L"battlemap\\battlemodel\\battlemap_all";

static int copy_loose_model_textures(ImportContext *ctx, const wchar_t *root,
                                     const wchar_t *folder, int depth, int arena) {
    wchar_t source[2048];
    swprintf(source, 2048, L"%ls\\%ls\\*", root, folder);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(source, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return 1;
        import_logf(ctx, 1, "Could not enumerate %ls (error %lu)", source, (unsigned long)error);
        return 0;
    }

    int ok = 1;
    do {
        if (import_is_cancelled(ctx)) break;
        const wchar_t *name = fd.cFileName;
        wchar_t child[1024];
        if (name[0] == L'.' || swprintf(child, 1024, L"%ls\\%ls", folder, name) < 0)
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth)
                ok &= copy_loose_model_textures(ctx, root, child, depth - 1, arena);
            continue;
        }
        char utf8[1024], asset[1024], dest[1024];
        if (!WideCharToMultiByte(CP_UTF8, 0, child, -1, utf8, sizeof(utf8), NULL, NULL))
            continue;
        sanitize_rel_path(utf8, asset, sizeof(asset));
        _strlwr(asset);
        if (!(arena ? battle_bg_texture_stem(ctx, asset, dest, sizeof(dest))
                    : model_texture_stem(ctx, asset, dest, sizeof(dest))))
            continue;

        /* Prefer the nested Unity resource path over its flattened alias. */
        if (arena && !_wcsnicmp(name, L"bbg_b", 5) && wcslen(name) > 8 && name[8] == L'-') {
            wchar_t nested[MAX_PATH];
            wcscpy(nested, name);
            nested[8] = L'\\';
            swprintf(source, 2048, L"%ls\\%ls\\%ls", root, folder, nested);
            if (file_exists_w(source))
                continue;
        }
        swprintf(source, 2048, L"%ls\\%ls", root, child);
        char rel[sizeof(dest) + sizeof(".png")];
        snprintf(rel, sizeof(rel), "%s.png", dest + strlen(ctx->out_mod_dir) + 1);
        ok &= copy_loose_png(ctx, source, asset, strrchr(asset, '/') + 1, rel);
    } while (FindNextFileW(find, &fd));
    if (!ctx->cancelled && GetLastError() != ERROR_NO_MORE_FILES) {
        import_logf(ctx, 1, "Could not finish scanning %ls\\%ls", root, folder);
        ok = 0;
    }
    FindClose(find);
    return ok;
}

static int find_loose_resources(const ImportContext *ctx, const wchar_t *streaming, wchar_t root[2048]) {
    swprintf(root, 2048, L"%ls\\Assets\\Resources", streaming);
    wchar_t path[2048];
    const wchar_t *folders[] = {L"worldmap", L"Models", arena_folder};
    const int selected[] = {ctx->import_worldmap, ctx->import_models, ctx->import_battlebg};
    for (size_t i = 0; i < sizeof(folders) / sizeof(*folders); i++) {
        if (!selected[i] && !ctx->list_only)
            continue;
        swprintf(path, 2048, L"%ls\\%ls", root, folders[i]);
        if (dir_exists_w(path))
            return 1;
    }
    root[0] = L'\0';
    return 0;
}

static int scan_import_source(ImportContext *ctx, const wchar_t *input) {
    wchar_t path[1024];
    DWORD len = GetFullPathNameW(input, 1024, path, NULL);
    if (!len || len >= 1024) return 0;
    trim_trailing_slashes_w(path);
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        import_logf(ctx, 1, "Source path not found: %ls", path);
        return 0;
    }
    if (!import_ui_chrome(ctx)) {
        import_logf(ctx, 1, "Could not export the UI chrome atlas.");
        ctx->ui_failed = 1;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        wchar_t *name = wcsrchr(path, L'\\');
        if (ctx->moguri_overlay_only) {
            if (!name) return 0;
            *name = L'\0';
            int valid = is_moguri_streaming_dir(path);
            *name = L'\\';
            if (!valid) {
                import_logf(ctx, 1, "Overlay mode requires an archive in a dedicated Moguri StreamingAssets folder.");
                return 0;
            }
        }
        ctx->bundle_count = ctx->bundle_index = 1;
        const wchar_t *file = name ? name + 1 : path;
        if (should_scan_bundle_name(ctx, file) && !process_unity_file(ctx, path)) return 0;
        if (!import_is_cancelled(ctx) && !_wcsicmp(file, L"resources.assets") && !import_hd_fonts(ctx, path))
            ctx->ui_failed = 1;
        return 1;
    }

    wchar_t streaming[1024], game_dir[1024], probe[2048];
    wcscpy(streaming, path);
    wcscpy(game_dir, path);
    swprintf(probe, 2048, L"%ls\\StreamingAssets", path);
    int moguri_overlay = 0;
    if (wcslen(probe) < 1024 && dir_exists_w(probe)) {
        wcscpy(streaming, probe);
    } else {
        wchar_t *name = wcsrchr(game_dir, L'\\');
        if (name && !_wcsicmp(name + 1, L"StreamingAssets"))
            *name = L'\0';
    }
    wchar_t *name = wcsrchr(game_dir, L'\\');
    if (name && is_moguri_folder(name + 1)) {
        *name = L'\0';
        moguri_overlay = 1;
    }
    if (ctx->is_moguri && ctx->import_ui && !import_moguri_face_sheet(ctx, game_dir)) {
        import_logf(ctx, 1, "Could not export the Moguri Face Atlas.");
        return 0;
    }
    wchar_t loose_resources[2048] = {0};
    const int want_loose = ctx->is_moguri &&
        (ctx->import_worldmap || ctx->import_models || ctx->import_battlebg || ctx->list_only);
    if (want_loose)
        find_loose_resources(ctx, streaming, loose_resources);
    if ((ctx->moguri_overlay_only && !is_moguri_streaming_dir(streaming)) ||
        (want_loose && !loose_resources[0] && !moguri_overlay)) {
        int found_streaming = 0;
        for (size_t i = 0; i < sizeof(moguri_folders) / sizeof(*moguri_folders); i++) {
            swprintf(probe, 2048, L"%ls\\%ls\\StreamingAssets", game_dir, moguri_folders[i]);
            if (wcslen(probe) >= 1024 || !dir_exists_w(probe)) continue;
            if (ctx->moguri_overlay_only && !found_streaming)
                wcscpy(streaming, probe);
            found_streaming = 1;
            if (!want_loose)
                break;
            if (find_loose_resources(ctx, probe, loose_resources)) {
                if (ctx->moguri_overlay_only)
                    wcscpy(streaming, probe);
                break;
            }
        }
    }
    if (ctx->moguri_overlay_only && !loose_resources[0] && !ctx->ui_loose_face && !is_moguri_streaming_dir(streaming)) {
        import_logf(ctx, 1, "Overlay mode requires a dedicated Moguri StreamingAssets folder.");
        return 0;
    }

    wchar_t ui_assets[2048] = {0};
    if (ctx->import_ui && !ctx->moguri_overlay_only) {
        static const wchar_t *locations[] = {L"x64\\FF9_Data", L"x86\\FF9_Data", L"FF9_Data"};
        for (size_t i = 0; i < sizeof(locations) / sizeof(*locations); i++) {
            swprintf(probe, 2048, L"%ls\\%ls\\sharedassets2.assets", game_dir, locations[i]);
            if (file_exists_w(probe)) {
                wcscpy(ui_assets, probe);
                break;
            }
        }
    }

    swprintf(probe, 2048, L"%ls\\p0data*.bin", streaming);
    WIN32_FIND_DATAW fd;
    HANDLE find = !ctx->moguri_overlay_only || is_moguri_streaming_dir(streaming)
        ? FindFirstFileW(probe, &fd) : INVALID_HANDLE_VALUE;
    wchar_t (*files)[260] = (wchar_t (*)[260])calloc(128, sizeof(*files));
    if (!files) {
        if (find != INVALID_HANDLE_VALUE) FindClose(find);
        return 0;
    }
    uint32_t count = 0;
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && count < 128 &&
                should_scan_bundle_name(ctx, fd.cFileName))
                wcscpy(files[count++], fd.cFileName);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    wchar_t resources[2048] = {0}, base_battle[2048] = {0}, world_bundle[2048] = {0};
    if (!ctx->moguri_overlay_only &&
        (ctx->import_models || ctx->import_battlebg || ctx->import_worldmap || ctx->import_ui || ctx->list_only)) {
        int scan_resources = ctx->import_ui || ((ctx->import_models || ctx->list_only) &&
            (asset_matches(ctx, "models/2/5414/db_0.png", steam_zidane_textures[0]) ||
             asset_matches(ctx, "models/2/5414/db_1.png", steam_zidane_textures[1])));
        if (ctx->import_worldmap || ctx->list_only)
            for (size_t i = 0; i < sizeof(world_atlases) / sizeof(*world_atlases); i++)
                scan_resources |= asset_matches(ctx, world_atlases[i].path, world_atlases[i].name);
        if (scan_resources) {
            static const wchar_t *locations[] = {L"x64\\FF9_Data", L"x86\\FF9_Data", L"FF9_Data"};
            for (size_t i = 0; i < sizeof(locations) / sizeof(*locations); i++) {
                swprintf(probe, 2048, L"%ls\\%ls\\resources.assets", game_dir, locations[i]);
                if (file_exists_w(probe)) {
                    wcscpy(resources, probe);
                    break;
                }
            }
        }
        if (moguri_overlay) {
            swprintf(probe, 2048, L"%ls\\p0data2.bin", streaming);
            if ((ctx->import_models || ctx->import_battlebg || ctx->list_only) && !file_exists_w(probe)) {
                swprintf(probe, 2048, L"%ls\\StreamingAssets\\p0data2.bin", game_dir);
                if (file_exists_w(probe))
                    wcscpy(base_battle, probe);
            }
            swprintf(probe, 2048, L"%ls\\p0data3.bin", streaming);
            if ((ctx->import_worldmap || ctx->list_only) && !file_exists_w(probe)) {
                swprintf(probe, 2048, L"%ls\\StreamingAssets\\p0data3.bin", game_dir);
                if (file_exists_w(probe))
                    wcscpy(world_bundle, probe);
            }
        } else if (ctx->is_moguri && (ctx->import_worldmap || ctx->list_only)) {
            for (size_t i = 0; i < sizeof(moguri_folders) / sizeof(*moguri_folders); i++) {
                swprintf(probe, 2048, L"%ls\\%ls\\StreamingAssets\\p0data3.bin", game_dir, moguri_folders[i]);
                if (file_exists_w(probe)) {
                    wcscpy(world_bundle, probe);
                    break;
                }
            }
        }
    }
    if (find == INVALID_HANDLE_VALUE && !base_battle[0] && !world_bundle[0] && !resources[0] &&
        !loose_resources[0] && !ui_assets[0] && !ctx->ui_loose_face) {
        import_logf(ctx, 1, "No p0data*.bin archives found in %ls", streaming);
        free(files);
        return 0;
    }
    if (world_bundle[0]) {
        for (uint32_t i = 0; i < count; i++) {
            if (!_wcsicmp(files[i], L"p0data3.bin")) {
                wcscpy(files[i], files[--count]);
                break;
            }
        }
    }
    ctx->bundle_count = count + (base_battle[0] != 0) + (world_bundle[0] != 0) +
                        (resources[0] != 0) + (loose_resources[0] != 0) + (ui_assets[0] != 0);
    for (uint32_t i = 0; i < count && !import_is_cancelled(ctx); i++) {
        ctx->bundle_index++;
        swprintf(probe, 2048, L"%ls\\%ls", streaming, files[i]);
        process_unity_file(ctx, probe);
    }
    free(files);
    if (base_battle[0] && !import_is_cancelled(ctx)) {
        ctx->bundle_index++;
        process_unity_file(ctx, base_battle);
    }
    if (world_bundle[0] && !import_is_cancelled(ctx)) {
        ctx->bundle_index++;
        process_unity_file(ctx, world_bundle);
    }
    if (resources[0] && !import_is_cancelled(ctx)) {
        ctx->bundle_index++;
        process_unity_file(ctx, resources);
    }
    if (ui_assets[0] && !import_is_cancelled(ctx)) {
        ctx->bundle_index++;
        if (!process_unity_file(ctx, ui_assets))
            return 0;
    }
    if (!import_is_cancelled(ctx) && !import_hd_fonts(ctx, resources))
        ctx->ui_failed = 1;
    if (ctx->import_ui && !ctx->moguri_overlay_only && !ctx->ui_atlases_found)
        import_logf(ctx, 1, "No supported UIAtlas records found.");
    if (loose_resources[0] && !import_is_cancelled(ctx)) {
        ctx->bundle_index++;
        ctx->object_index = ctx->object_count = 0;
        snprintf(ctx->current_bundle, sizeof(ctx->current_bundle), "Loose Moguri textures");
        import_notify(ctx, NULL);
        int ok = 1;
        if (ctx->import_models || ctx->list_only)
            ok &= copy_loose_model_textures(ctx, loose_resources, L"Models", 2, 0);
        if (ctx->import_battlebg || ctx->list_only)
            ok &= copy_loose_model_textures(ctx, loose_resources, arena_folder, 1, 1);
        if (ctx->import_worldmap || ctx->list_only) {
            swprintf(probe, 2048, L"%ls\\worldmap", loose_resources);
            ok &= import_loose_worldmap(ctx, probe);
        }
        return ok;
    }
    return 1;
}

static int dir_has_any_file_w(const wchar_t *wdir, int max_depth) {
    if (max_depth < 0) return 0;
    wchar_t spec[1024];
    if (swprintf(spec, 1024, L"%ls\\*", wdir) < 0) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(spec, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (max_depth > 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                wchar_t sub[1024];
                if (swprintf(sub, 1024, L"%ls\\%ls", wdir, fd.cFileName) >= 0 &&
                    dir_has_any_file_w(sub, max_depth - 1)) {
                    found = 1;
                    break;
                }
            }
        } else {
            found = 1;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

static int mod_subdir_nonempty(const char *mod_dir, const char *subdir) {
    char path[1024];
    wchar_t wpath[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", mod_dir, subdir);
    if (n < 0 || (size_t)n >= sizeof(path)) return 0;
    utf8_to_wide_buf(path, wpath, 1024);
    trim_trailing_slashes_w(wpath);
    return dir_has_any_file_w(wpath, 4);
}

static int resolve_steam_base_root(const wchar_t *input_w, wchar_t out_game_dir[1024]) {
    wchar_t path[1024], probe[1024];
    DWORD len = GetFullPathNameW(input_w, 1024, path, NULL);
    if (len > 0 && len < 1024) {
        trim_trailing_slashes_w(path);
        DWORD attr = GetFileAttributesW(path);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            wchar_t *sep = wcsrchr(path, L'\\');
            if (sep) *sep = L'\0';
        }
        wchar_t *name = wcsrchr(path, L'\\');
        if (name && !_wcsicmp(name + 1, L"StreamingAssets"))
            *name = L'\0';
        name = wcsrchr(path, L'\\');
        if (name && is_moguri_folder(name + 1))
            *name = L'\0';
        swprintf(probe, 1024, L"%ls\\StreamingAssets", path);
        if (dir_exists_w(probe) && count_p0data_in_dir_w(probe) > 0) {
            wcscpy(out_game_dir, path);
            return 1;
        }
    }
    FF9DetectedInstall det;
    if (ff9_importer_autodetect_steam(&det) && det.game_dir[0]) {
        utf8_to_wide_buf(det.game_dir, out_game_dir, 1024);
        trim_trailing_slashes_w(out_game_dir);
        return 1;
    }
    return 0;
}

static int base_font_assets_missing(const ImportContext *ctx, const char *steam_dir) {
    static const char *files[] = {
        "font_atlas.png", "font_metrics.tsv", "ui_digits_atlas.png", "ui_digits_metrics.tsv"
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); i += 2) {
        char rel[128], path[1024];
        wchar_t wide[1024];
        snprintf(rel, sizeof(rel), "ui/font/%s", files[i]);
        if (!asset_matches(ctx, rel, files[i + 1])) continue;
        for (size_t j = i; j < i + 2; ++j) {
            snprintf(path, sizeof(path), "%s/ui/font/%s", steam_dir, files[j]);
            utf8_to_wide_buf(path, wide, 1024);
            if (file_exists_w(wide)) continue;
            uint8_t *db = NULL, sprites[FONT_UI_TABLE_SIZE];
            size_t size;
            int found = font_load_ps1(ctx, &db, &size, sprites);
            free(db);
            return found;
        }
    }
    return 0;
}

static int maybe_backfill_steam_base(ImportContext *ctx, const wchar_t *input_w) {
    if (!ctx->is_moguri || !ctx->moguri_overlay_only || ctx->no_steam_backfill || ctx->list_only)
        return 1;

    char steam_dir[512];
    snprintf(steam_dir, sizeof(steam_dir), "%s", ctx->out_mod_dir);
    size_t slen = strlen(steam_dir);
    while (slen > 1 && (steam_dir[slen - 1] == '/' || steam_dir[slen - 1] == '\\'))
        steam_dir[--slen] = '\0';
    char *sep_f = strrchr(steam_dir, '/');
    char *sep_b = strrchr(steam_dir, '\\');
    char *sep = sep_f > sep_b ? sep_f : sep_b;
    if (sep) {
        sep[1] = '\0';
        snprintf(sep + 1, sizeof(steam_dir) - (size_t)(sep + 1 - steam_dir), "steam_imported");
    } else {
        snprintf(steam_dir, sizeof(steam_dir), "mods/steam_imported");
    }
    if (_stricmp(steam_dir, ctx->out_mod_dir) == 0)
        return 1;

    int need_bgs      = ctx->import_backgrounds && !mod_subdir_nonempty(steam_dir, "backgrounds");
    int need_audio    = ctx->import_audio && !mod_subdir_nonempty(steam_dir, "sounds") &&
                        !mod_subdir_nonempty(steam_dir, "audio");
    int need_models   = ctx->import_models && !mod_subdir_nonempty(steam_dir, "models");
    int need_battlebg = ctx->import_battlebg && !mod_subdir_nonempty(steam_dir, "battlebg");
    int need_worldmap = ctx->import_worldmap && !mod_subdir_nonempty(steam_dir, "worldmap");
    int need_chrome = 0;
    if (ctx->import_ui && asset_matches(ctx, FF9_UI_CHROME_ATLAS, FF9_UI_CHROME_RECTS)) {
        const char *files[] = {FF9_UI_CHROME_ATLAS, FF9_UI_CHROME_RECTS};
        for (size_t i = 0; i < sizeof(files) / sizeof(*files); i++) {
            char path[1024];
            wchar_t wide[1024];
            snprintf(path, sizeof(path), "%s/%s", steam_dir, files[i]);
            utf8_to_wide_buf(path, wide, 1024);
            if (!file_exists_w(wide)) need_chrome = 1;
        }
    }
    int need_ui       = ctx->import_ui &&
                        (!mod_subdir_nonempty(steam_dir, "ui") || base_font_assets_missing(ctx, steam_dir));
    if (need_chrome && !need_ui) {
        ImportContext chrome = *ctx;
        chrome.moguri_overlay_only = 0;
        snprintf(chrome.out_mod_dir, sizeof(chrome.out_mod_dir), "%s", steam_dir);
        if (!import_ui_chrome(&chrome) ||
            (!import_is_cancelled(&chrome) && !ff9_importer_refresh_manifest(steam_dir)))
            import_logf(ctx, 1, "Warning: could not backfill base Steam UI chrome.");
        if (import_is_cancelled(&chrome)) {
            ctx->cancelled = 1;
            return 0;
        }
    }
    if (!need_bgs && !need_audio && !need_models && !need_battlebg && !need_worldmap && !need_ui)
        return 1;

    wchar_t steam_root_w[1024];
    if (!resolve_steam_base_root(input_w, steam_root_w)) {
        import_logf(ctx, 0, "Base Steam installation not found; skipping automatic steam_imported backfill.");
        return 1;
    }

    char cats[128] = {0};
    const struct { int flag; const char *label; } items[] = {
        {need_bgs, "backgrounds"}, {need_audio, "audio"}, {need_models, "models"},
        {need_battlebg, "battlebg"}, {need_worldmap, "worldmap"}, {need_ui, "ui"}
    };
    for (size_t i = 0; i < sizeof(items) / sizeof(*items); i++) {
        if (!items[i].flag) continue;
        if (cats[0]) strncat(cats, ", ", sizeof(cats) - strlen(cats) - 1);
        strncat(cats, items[i].label, sizeof(cats) - strlen(cats) - 1);
    }
    import_logf(ctx, 0, "Backfilling missing base Steam HD assets (%s)...", cats);

    ImportContext base;
    memset(&base, 0, sizeof(base));
    snprintf(base.out_mod_dir, sizeof(base.out_mod_dir), "%s", steam_dir);
    snprintf(base.mod_id, sizeof(base.mod_id), "steam_imported");
    snprintf(base.filter_substr, sizeof(base.filter_substr), "%s", ctx->filter_substr);
    base.ps1_data_dir       = ctx->ps1_data_dir;
    base.is_moguri          = 0;
    base.moguri_overlay_only = 0;
    base.no_steam_backfill  = 1;
    base.import_backgrounds = need_bgs;
    base.import_audio       = need_audio;
    base.import_textures    = 0;
    base.import_models      = need_models;
    base.import_battlebg    = need_battlebg;
    base.import_worldmap    = need_worldmap;
    base.import_ui          = need_ui;
    base.loose_layers       = ctx->loose_layers;
    base.camera             = ctx->camera;
    base.cancel_requested   = ctx->cancel_requested;
    base.progress_cb        = ctx->progress_cb;
    base.progress_user      = ctx->progress_user;
    base.quiet_stdout       = ctx->quiet_stdout;

    int ok = scan_import_source(&base, steam_root_w);
    if (import_is_cancelled(&base)) {
        ctx->cancelled = 1;
        return 0;
    }
    if (ok) write_mod_manifest(&base);
    if (ok && !base.ui_failed) {
        import_logf(ctx, 0, "Backfilled base Steam HD assets (%s) -> %s", cats, base.out_mod_dir);
    } else {
        import_logf(ctx, 1, "Warning: base Steam HD backfill (%s) finished with errors.", cats);
    }
    return 1;
}

int ff9_importer_run(const FF9ImportOptions *opts, FF9ImportProgressFn cb, void *user,
                     FF9ImportProgress *out_final) {
    if (!opts || !opts->streaming_assets_dir || !opts->streaming_assets_dir[0])
        return 0;

    ImportContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ps1_data_dir       = opts->ps1_data_dir;
    ctx.is_moguri          = opts->is_moguri ? 1 : 0;
    ctx.import_backgrounds = opts->import_backgrounds ? 1 : 0;
    ctx.import_audio       = opts->import_audio ? 1 : 0;
    ctx.import_textures    = opts->import_textures ? 1 : 0;
    ctx.import_models      = opts->import_models;
    ctx.import_battlebg    = opts->import_battlebg;
    ctx.import_worldmap    = opts->import_worldmap;
    ctx.import_ui          = opts->import_ui;
    ctx.moguri_overlay_only = ctx.is_moguri && opts->moguri_overlay_only;
    ctx.no_steam_backfill  = opts->no_steam_backfill ? 1 : 0;
    select_texture_categories(&ctx);
    ctx.loose_layers       = opts->loose_layers ? 1 : 0;
    ctx.camera             = (opts->camera >= 0) ? opts->camera : -1;
    ctx.cancel_requested   = opts->cancel_requested;
    ctx.progress_cb        = cb;
    ctx.progress_user      = user;
    ctx.quiet_stdout       = 1;

    snprintf(ctx.mod_id, sizeof(ctx.mod_id), "%s",
             (opts->mod_id && opts->mod_id[0]) ? opts->mod_id
             : (ctx.is_moguri ? "moguri_imported" : "steam_imported"));
    if (opts->out_mod_dir && opts->out_mod_dir[0])
        snprintf(ctx.out_mod_dir, sizeof(ctx.out_mod_dir), "%s", opts->out_mod_dir);
    else
        snprintf(ctx.out_mod_dir, sizeof(ctx.out_mod_dir), "mods/%s", ctx.mod_id);
    if (opts->filter_substr && opts->filter_substr[0])
        snprintf(ctx.filter_substr, sizeof(ctx.filter_substr), "%s", opts->filter_substr);

    wchar_t input_w[512];
    utf8_to_wide_buf(opts->streaming_assets_dir, input_w, 512);
    trim_trailing_slashes_w(input_w);

    if (!maybe_backfill_steam_base(&ctx, input_w)) {
        if (import_is_cancelled(&ctx))
            import_logf(&ctx, 1, "Import cancelled by user.");
        if (out_final) import_fill_progress(&ctx, out_final);
        return 0;
    }

    if (!scan_import_source(&ctx, input_w)) {
        if (out_final) import_fill_progress(&ctx, out_final);
        return 0;
    }

    if (import_is_cancelled(&ctx)) {
        import_logf(&ctx, 1, "Import cancelled by user.");
    } else {
        write_mod_manifest(&ctx);
        import_logf(&ctx, 0, "Completed! Sliced %u field camera(s), unwrapped %u OGG track(s), decoded %u texture(s) -> %s",
                    ctx.stat_fields_ok, ctx.stat_ogg_ok, ctx.stat_tex_ok, ctx.out_mod_dir);
    }

    if (out_final) import_fill_progress(&ctx, out_final);
    return !ctx.cancelled && !ctx.ui_failed && ctx.stat_fields_failed == 0;
}

/* =========================================================================
 * 9. Standalone CLI Entry Point (Excluded when linked into ff9_launcher.exe)
 * ========================================================================= */
#ifndef FF9_IMPORTER_LIBRARY

static void print_usage(void) {
    printf("FF9 Win32 Native Asset Importer (Steam / GOG / Moguri Mod)\n\n"
           "Usage:\n"
           "  ff9_asset_importer.exe <p0data.bin, resources.assets, StreamingAssets_dir, or game_dir> [options]\n\n"
           "Options:\n"
           "  --out <dir>       Output mod folder (default: mods\\steam_imported or mods\\moguri_imported)\n"
           "  --moguri          Tag manifest as Moguri Mod (priority 20, TileSize=64 metadata)\n"
           "  --moguri-only     Select Moguri overlay mode (auto-backfills missing steam_imported categories)\n"
           "  --no-steam-backfill  Disable automatic steam_imported backfill in --moguri-only mode\n"
           "  --refresh-manifest <dir>  Regenerate .ff9_manifest for an existing mod folder and exit\n"
           "  --check-hd-font <resources.assets>  Extract and initialize the Steam HD font in memory\n"
           "  --textures        Enable all texture categories (default without category flags)\n"
           "  --models          Include model and weapon textures\n"
           "  --battlebg        Include battle arena textures\n"
           "  --worldmap        Include world terrain, effects and actor textures\n"
           "  --ui              Export UI textures and font atlases when PS1 disc 1 data is available\n"
           "                    Category flags limit textures to the selected categories\n"
           "  --help            Show this help\n"
           "  --filter <text>   Only extract/list assets matching substring (e.g. fbg_n02 or music)\n"
           "  --list            List contents & container paths without writing files\n"
           "  --camera <id>     Export only this camera (default: all)\n"
           "  --raw             Also save raw field .bgs layouts\n"
           "  --loose-layers    Save separate layer PNGs instead of packed camera atlases\n"
           "  --keep-atlas      Also save the original field atlas as PNG\n"
           "  --all-bytes       Also extract non-.bgs raw .bytes TextAssets (e.g. p0data7 scripts)\n");
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) { print_usage(); return 1; }
    if (!wcscmp(argv[1], L"--help")) { print_usage(); return 0; }
    if (!wcscmp(argv[1], L"--check-hd-font")) {
        if (argc != 3) { print_usage(); return 1; }
        size_t size;
        uint8_t *font = ff9_importer_extract_hd_font(argv[2], &size);
        if (!font) {
            fwprintf(stderr, L"Failed to extract or initialize TBUDGoStd-Bold from %ls\n", argv[2]);
            return 1;
        }
        printf("stbtt_InitFont succeeded for TBUDGoStd-Bold (%s, %zu bytes)\n",
               memcmp(font, "OTTO", 4) == 0 ? "OpenType/CFF" : "TrueType outlines", size);
        free(font);
        return 0;
    }
    if (!wcscmp(argv[1], L"--refresh-manifest") && argc >= 3) {
        char dir_u8[512];
        wide_to_utf8_buf(argv[2], dir_u8, sizeof(dir_u8));
        if (!ff9_importer_refresh_manifest(dir_u8)) {
            fprintf(stderr, "Failed to refresh .ff9_manifest in %s\n", dir_u8);
            return 1;
        }
        printf("Refreshed %s/.ff9_manifest\n", dir_u8);
        return 0;
    }

    ImportContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.camera = -1;
    ctx.import_backgrounds = 1;
    ctx.import_audio = 1;
    ctx.import_textures = 1;

    const wchar_t *input_w = argv[1];
    for (int i = 2; i < argc; i++) {
        if (wcscmp(argv[i], L"--moguri") == 0) ctx.is_moguri = 1;
        else if (!wcscmp(argv[i], L"--moguri-only")) ctx.is_moguri = ctx.moguri_overlay_only = 1;
        else if (!wcscmp(argv[i], L"--no-steam-backfill")) ctx.no_steam_backfill = 1;
        else if (!wcscmp(argv[i], L"--textures")) ctx.import_textures = 1;
        else if (!wcscmp(argv[i], L"--models")) ctx.import_models = 1;
        else if (!wcscmp(argv[i], L"--battlebg")) ctx.import_battlebg = 1;
        else if (!wcscmp(argv[i], L"--worldmap")) ctx.import_worldmap = 1;
        else if (!wcscmp(argv[i], L"--ui")) ctx.import_ui = 1;
        else if (!wcscmp(argv[i], L"--help")) { print_usage(); return 0; }
        else if (wcscmp(argv[i], L"--list") == 0) ctx.list_only = 1;
        else if (wcscmp(argv[i], L"--all-bytes") == 0) ctx.dump_raw_bytes = 1;
        else if (wcscmp(argv[i], L"--raw") == 0) ctx.raw_field = 1;
        else if (wcscmp(argv[i], L"--loose-layers") == 0) ctx.loose_layers = 1;
        else if (wcscmp(argv[i], L"--keep-atlas") == 0) ctx.keep_atlas = 1;
        else if (wcscmp(argv[i], L"--camera") == 0 && i + 1 < argc) {
            const wchar_t *camera = argv[++i];
            wchar_t *end;
            unsigned long value = wcstoul(camera, &end, 10);
            if (end == camera || *end || value > 255) {
                fprintf(stderr, "Invalid camera ID (expected 0..255)\n");
                return 1;
            }
            ctx.camera = (int)value;
        }
        else if (wcscmp(argv[i], L"--out") == 0 && i + 1 < argc) {
            WideCharToMultiByte(CP_UTF8, 0, argv[++i], -1, ctx.out_mod_dir, sizeof(ctx.out_mod_dir), NULL, NULL);
        } else if (wcscmp(argv[i], L"--filter") == 0 && i + 1 < argc) {
            WideCharToMultiByte(CP_UTF8, 0, argv[++i], -1, ctx.filter_substr, sizeof(ctx.filter_substr), NULL, NULL);
        }
    }

    if (ctx.import_ui) {
        ctx.import_backgrounds = ctx.raw_field || ctx.keep_atlas || ctx.loose_layers;
        ctx.import_audio = 0;
    }
    select_texture_categories(&ctx);
    snprintf(ctx.mod_id, sizeof(ctx.mod_id), "%s", ctx.is_moguri ? "moguri_imported" : "steam_imported");
    if (ctx.out_mod_dir[0] == '\0') {
        snprintf(ctx.out_mod_dir, sizeof(ctx.out_mod_dir), "mods/%s", ctx.mod_id);
    }

    if (!maybe_backfill_steam_base(&ctx, input_w)) return 1;
    if (!scan_import_source(&ctx, input_w)) return 1;

    write_mod_manifest(&ctx);

    if (!ctx.list_only) {
        printf("\nDone! Exported %u field camera backgrounds | %u PNG textures | %u AKB2->OGG tracks | "
               "%u .bgs maps | %u raw .bytes\nOutput mod folder: %s\n",
               ctx.stat_fields_ok, ctx.stat_tex_ok, ctx.stat_ogg_ok, ctx.stat_bgs_ok,
               ctx.stat_bytes_ok, ctx.out_mod_dir);
    }
    return ctx.ui_failed || ctx.stat_fields_failed != 0;
}

#endif /* !FF9_IMPORTER_LIBRARY */
