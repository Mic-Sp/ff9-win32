/* Standalone draw-time PS1 texture/CLUT 64-bit content hasher and cache.
 * Zero heap allocations, decoupled from softgpu.c and gpu.c. */
#include "tex_hash.h"
#include "vram_dirty.h"
#include <string.h>

enum {
    VRAM_W = 1024,
    VRAM_H = 512,
    TEX_CACHE_SLOTS = 2048,
    TEX_CACHE_MASK = TEX_CACHE_SLOTS - 1,
    TEX_MAX_PROBE = 32
};

typedef struct {
    TexKey   key;
    uint64_t content_hash;
    uint32_t tex_gen;
    uint32_t clut_gen;
    uint8_t  used;
} TexCacheSlot;

static TexCacheSlot cache_slots[TEX_CACHE_SLOTS];
static uint32_t stat_hits;
static uint32_t stat_misses;
static uint32_t stat_entries;

static inline uint32_t key_slot_hash(const TexKey *k) {
    uint32_t h = (uint32_t)k->depth;
    h = (h * 0x9e3779b1u) ^ (uint32_t)k->tx;
    h = (h * 0x9e3779b1u) ^ (uint32_t)k->ty;
    h = (h * 0x9e3779b1u) ^ (uint32_t)k->clut_x;
    h = (h * 0x9e3779b1u) ^ (uint32_t)k->clut_y;
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    return h & TEX_CACHE_MASK;
}

static inline int key_equal(const TexKey *a, const TexKey *b) {
    return a->depth == b->depth &&
           a->tx == b->tx &&
           a->ty == b->ty &&
           a->clut_x == b->clut_x &&
           a->clut_y == b->clut_y;
}

static inline uint64_t fnv1a_row(uint64_t h, const uint16_t *row, int x, int w) {
    static const uint64_t FNV_PRIME = 0x100000001b3ULL;
    const int first = (x + w <= VRAM_W) ? w : (VRAM_W - x);
    const uint16_t *p = row + x;
    for (int i = 0; i < first; i++) {
        h ^= (uint64_t)p[i];
        h *= FNV_PRIME;
    }
    if (first < w) {
        const int rem = w - first;
        for (int i = 0; i < rem; i++) {
            h ^= (uint64_t)row[i];
            h *= FNV_PRIME;
        }
    }
    return h;
}

static uint64_t compute_content_hash(const TexKey *k, const uint16_t *vram, int tex_w, int clut_w) {
    static const uint64_t FNV_PRIME = 0x100000001b3ULL;
    uint64_t h = 0xcbf29ce484222325ULL;
    h ^= (uint64_t)k->depth;
    h *= FNV_PRIME;

    for (int y = 0; y < 256; y++) {
        const int vy = ((int)k->ty + y) & (VRAM_H - 1);
        h = fnv1a_row(h, vram + vy * VRAM_W, (int)k->tx, tex_w);
    }
    if (k->depth != 2) {
        const int cy = (int)k->clut_y & (VRAM_H - 1);
        h = fnv1a_row(h, vram + cy * VRAM_W, (int)k->clut_x, clut_w);
    }
    return h;
}

uint64_t tex_hash_lookup(const TexKey *key, const uint16_t *vram) {
    if (!key || !vram) return 0;

    TexKey norm;
    norm.depth = (key->depth >= 2) ? 2 : key->depth;
    norm.tx = (uint16_t)(key->tx & (VRAM_W - 1));
    norm.ty = (uint16_t)(key->ty & (VRAM_H - 1));
    if (norm.depth == 2) {
        norm.clut_x = 0;
        norm.clut_y = 0;
    } else {
        norm.clut_x = (uint16_t)(key->clut_x & (VRAM_W - 1));
        norm.clut_y = (uint16_t)(key->clut_y & (VRAM_H - 1));
    }

    const int tex_w = (norm.depth == 0) ? 64 : (norm.depth == 1) ? 128 : 256;
    const int clut_w = (norm.depth == 0) ? 16 : 256;

    const uint32_t home = key_slot_hash(&norm);
    TexCacheSlot *target = NULL;
    for (uint32_t step = 0; step < TEX_MAX_PROBE; step++) {
        TexCacheSlot *s = &cache_slots[(home + step) & TEX_CACHE_MASK];
        if (!s->used) {
            target = s;
            break;
        }
        if (key_equal(&s->key, &norm)) {
            const int tex_dirty = vram_dirty_rect_changed(norm.tx, norm.ty, tex_w, 256, s->tex_gen);
            const int clut_dirty = (norm.depth == 2) ? 0
                                 : vram_dirty_rect_changed(norm.clut_x, norm.clut_y, clut_w, 1, s->clut_gen);
            if (!tex_dirty && !clut_dirty) {
                stat_hits++;
                return s->content_hash;
            }
            target = s;
            break;
        }
    }

    if (!target) {
        target = &cache_slots[home];
    }

    const uint32_t new_tex_gen = vram_dirty_rect_gen(norm.tx, norm.ty, tex_w, 256);
    const uint32_t new_clut_gen = (norm.depth == 2) ? 0u
                                : vram_dirty_rect_gen(norm.clut_x, norm.clut_y, clut_w, 1);
    const uint64_t hash = compute_content_hash(&norm, vram, tex_w, clut_w);

    if (!target->used) {
        target->used = 1;
        stat_entries++;
    }
    target->key = norm;
    target->content_hash = hash;
    target->tex_gen = new_tex_gen;
    target->clut_gen = new_clut_gen;
    stat_misses++;
    return hash;
}

void tex_hash_reset(void) {
    memset(cache_slots, 0, sizeof(cache_slots));
    stat_hits = 0;
    stat_misses = 0;
    stat_entries = 0;
}

void tex_hash_stats(uint32_t *out_hits, uint32_t *out_misses, uint32_t *out_entries) {
    if (out_hits) *out_hits = stat_hits;
    if (out_misses) *out_misses = stat_misses;
    if (out_entries) *out_entries = stat_entries;
}
