/* Standalone Win32 VRAM dirty-cell generation tracker.
 * Zero heap allocations, no logging, strong override of port/psx/gpu.c's weak
 * psx_vram_touch(). */
#include "vram_dirty.h"
#include <string.h>

enum {
    VRAM_W = 1024,
    VRAM_H = 512,
    CELL_SHIFT = 5, /* 32x32 halfword cells */
    CELL_COLS = VRAM_W >> CELL_SHIFT, /* 32 */
    CELL_ROWS = VRAM_H >> CELL_SHIFT, /* 16 */
    CLUT_X_SHIFT = 4, /* 16x1 halfword cells matching PS1 CLUT alignment */
    CLUT_COLS = VRAM_W >> CLUT_X_SHIFT /* 64 */
};

typedef struct {
    int c0;
    int c1;
} CellSpan;

static uint32_t cells[CELL_ROWS][CELL_COLS];
static uint32_t clut_cells[VRAM_H][CLUT_COLS];
static uint32_t global_gen = 1;

static int split_axis_spans(int start, int len, int limit, int shift, CellSpan out[2]) {
    if (len > limit) len = limit;
    int s = start & (limit - 1);
    int first = limit - s;
    if (first > len) first = len;
    out[0].c0 = s >> shift;
    out[0].c1 = (s + first - 1) >> shift;
    if (first < len) {
        int rem = len - first;
        out[1].c0 = 0;
        out[1].c1 = (rem - 1) >> shift;
        return 2;
    }
    return 1;
}

void psx_vram_touch(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;

    if (++global_gen == 0) {
        memset(cells, 0, sizeof(cells));
        memset(clut_cells, 0, sizeof(clut_cells));
        global_gen = 1;
    }
    const uint32_t gen = global_gen;

    CellSpan xs[2], ys[2];
    const int nx = split_axis_spans(x, w, VRAM_W, CELL_SHIFT, xs);
    const int ny = split_axis_spans(y, h, VRAM_H, CELL_SHIFT, ys);
    for (int iy = 0; iy < ny; iy++) {
        for (int cy = ys[iy].c0; cy <= ys[iy].c1; cy++) {
            for (int ix = 0; ix < nx; ix++) {
                for (int cx = xs[ix].c0; cx <= xs[ix].c1; cx++) {
                    cells[cy][cx] = gen;
                }
            }
        }
    }

    CellSpan cxs[2], cys[2];
    const int cnx = split_axis_spans(x, w, VRAM_W, CLUT_X_SHIFT, cxs);
    const int cny = split_axis_spans(y, h, VRAM_H, 0, cys);
    for (int iy = 0; iy < cny; iy++) {
        for (int cy = cys[iy].c0; cy <= cys[iy].c1; cy++) {
            for (int ix = 0; ix < cnx; ix++) {
                for (int cx = cxs[ix].c0; cx <= cxs[ix].c1; cx++) {
                    clut_cells[cy][cx] = gen;
                }
            }
        }
    }
}

uint32_t vram_dirty_gen(void) {
    return global_gen;
}

uint32_t vram_dirty_rect_gen(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return 0;

    if (h == 1) {
        CellSpan cxs[2];
        const int cnx = split_axis_spans(x, w, VRAM_W, CLUT_X_SHIFT, cxs);
        const int cy = y & (VRAM_H - 1);
        uint32_t max_gen = 0;
        for (int ix = 0; ix < cnx; ix++) {
            for (int cx = cxs[ix].c0; cx <= cxs[ix].c1; cx++) {
                const uint32_t g = clut_cells[cy][cx];
                if (g > max_gen) max_gen = g;
            }
        }
        return max_gen;
    }

    CellSpan xs[2], ys[2];
    const int nx = split_axis_spans(x, w, VRAM_W, CELL_SHIFT, xs);
    const int ny = split_axis_spans(y, h, VRAM_H, CELL_SHIFT, ys);
    uint32_t max_gen = 0;
    for (int iy = 0; iy < ny; iy++) {
        for (int cy = ys[iy].c0; cy <= ys[iy].c1; cy++) {
            for (int ix = 0; ix < nx; ix++) {
                for (int cx = xs[ix].c0; cx <= xs[ix].c1; cx++) {
                    const uint32_t g = cells[cy][cx];
                    if (g > max_gen) max_gen = g;
                }
            }
        }
    }
    return max_gen;
}

int vram_dirty_rect_changed(int x, int y, int w, int h, uint32_t last_gen) {
    const uint32_t g = vram_dirty_rect_gen(x, y, w, h);
    if (g == 0) return 0;
    if (last_gen == 0) return 1;
    return (int32_t)(g - last_gen) > 0;
}

void vram_dirty_reset(void) {
    memset(cells, 0, sizeof(cells));
    memset(clut_cells, 0, sizeof(clut_cells));
    global_gen = 1;
}
