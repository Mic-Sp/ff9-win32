/* Standalone Win32 VRAM dirty-cell generation tracker.
 * Partitions 1024x512 PS1 VRAM into 32x32 halfword cells (32x16 = 512 cells)
 * for texture/display rects, plus 16x1 halfword cells (64x512) for exact
 * single-scanline CLUT dirty checks, overriding the weak psx_vram_touch() hook
 * in port/psx/gpu.c. */
#ifndef WIN32_VRAM_DIRTY_H
#define WIN32_VRAM_DIRTY_H

#include <stdint.h>

void psx_vram_touch(int x, int y, int w, int h);
uint32_t vram_dirty_gen(void);
uint32_t vram_dirty_rect_gen(int x, int y, int w, int h);
int vram_dirty_rect_changed(int x, int y, int w, int h, uint32_t last_gen);
void vram_dirty_reset(void);

#endif
