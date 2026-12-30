/* Standalone draw-time PS1 texture/CLUT cache key and 64-bit content hasher.
 * Uses port/win32/vram_dirty.h to avoid re-hashing unchanged VRAM regions. */
#ifndef WIN32_TEX_HASH_H
#define WIN32_TEX_HASH_H

#include <stdint.h>

typedef struct {
    uint8_t  depth;   /* 0 = 4bpp, 1 = 8bpp, 2 = 15bpp */
    uint16_t tx;      /* texture page X origin in VRAM halfwords (0..1023) */
    uint16_t ty;      /* texture page Y origin in VRAM halfwords (0..511) */
    uint16_t clut_x;  /* CLUT X in VRAM halfwords (ignored when depth == 2) */
    uint16_t clut_y;  /* CLUT Y in VRAM halfwords (ignored when depth == 2) */
} TexKey;

uint64_t tex_hash_lookup(const TexKey *key, const uint16_t *vram);
void tex_hash_reset(void);
void tex_hash_stats(uint32_t *out_hits, uint32_t *out_misses, uint32_t *out_entries);

#endif
