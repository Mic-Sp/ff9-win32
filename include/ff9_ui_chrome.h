#ifndef FF9_UI_CHROME_H
#define FF9_UI_CHROME_H

#include <stdint.h>

#define FF9_UI_CHROME_ATLAS "ui/chrome/ui_chrome_atlas.png"
#define FF9_UI_CHROME_RECTS "ui/chrome/ui_chrome_rects.tsv"
#define FF9_UI_CHROME_TSV "ps1_u\tps1_v\tps1_w\tps1_h\tatlas_x\tatlas_y\tatlas_w\tatlas_h"

enum { UI_CHROME_SCALE = 4, UI_CHROME_ATLAS_SIZE = 512, UI_CHROME_PAD = 4 };
enum { UI_CHROME_REPEAT_X = 1, UI_CHROME_REPEAT_Y = 2 };
enum {
    UI_CHROME_FILL, UI_CHROME_BACKDROP, UI_CHROME_BEVEL, UI_CHROME_BALLOON,
    UI_CHROME_RULE, UI_CHROME_ARROW, UI_CHROME_TAIL, UI_CHROME_GAUGE, UI_CHROME_SLIDER
};

typedef struct {
    uint8_t u, v, w, h, repeat, shape, part;
    uint16_t cluts[3];
} UiChromePatch;

/* NTSC-U 4-bit tpage 0x001F, with ABR in bits 5–6. Balloon and help
 * share source coordinates and use different CLUTs. */
#define UI_CHROME_BORDER(u, shape, ...) \
    {u,      64, 8, 8, 0,                  shape, 0, {__VA_ARGS__}}, \
    {u + 16, 64, 8, 8, 0,                  shape, 2, {__VA_ARGS__}}, \
    {u,      80, 8, 8, 0,                  shape, 6, {__VA_ARGS__}}, \
    {u + 16, 80, 8, 8, 0,                  shape, 8, {__VA_ARGS__}}, \
    {u + 8,  64, 8, 8, UI_CHROME_REPEAT_X, shape, 1, {__VA_ARGS__}}, \
    {u + 8,  80, 8, 8, UI_CHROME_REPEAT_X, shape, 7, {__VA_ARGS__}}, \
    {u,      72, 8, 8, UI_CHROME_REPEAT_Y, shape, 3, {__VA_ARGS__}}, \
    {u + 16, 72, 8, 8, UI_CHROME_REPEAT_Y, shape, 5, {__VA_ARGS__}}

static const UiChromePatch ff9_ui_chrome_patches[] = {
    {  0, 64, 32, 32, 3, UI_CHROME_FILL,     0, {0x3D64, 0x3CA4}},
    { 32, 64, 32, 32, 3, UI_CHROME_BACKDROP, 0, {0x3DA4}},
    UI_CHROME_BORDER(104, UI_CHROME_BEVEL, 0x3D24, 0x3C64),
    UI_CHROME_BORDER(128, UI_CHROME_BALLOON, 0x3CE4, 0x3C24, 0x3EA4),
    {104, 88,  8,  5, 0,                  UI_CHROME_RULE,   0, {0x3D24, 0x3C64}},
    {112, 88,  8,  5, UI_CHROME_REPEAT_X, UI_CHROME_RULE,   1, {0x3D24, 0x3C64}},
    {120, 88,  8,  5, 0,                  UI_CHROME_RULE,   2, {0x3D24, 0x3C64}},
    {128, 92,  8,  4, 0,                  UI_CHROME_RULE,   0, {0x3C64}},
    {136, 92,  8,  4, UI_CHROME_REPEAT_X, UI_CHROME_RULE,   1, {0x3C64}},
    {144, 92,  8,  4, 0,                  UI_CHROME_RULE,   2, {0x3C64}},
    {248, 73,  8, 11, 0,                  UI_CHROME_ARROW,  0, {0x3DE4}},
    {240, 73,  8, 11, 0,                  UI_CHROME_ARROW,  1, {0x3DE4}},
    {152, 83, 16, 13, 0,                  UI_CHROME_TAIL,   0, {0x3CE4, 0x3C24, 0x3EA4}},
    {168, 83, 16, 13, 0,                  UI_CHROME_TAIL,   1, {0x3CE4, 0x3C24, 0x3EA4}},
    {184, 83, 16, 13, 0,                  UI_CHROME_TAIL,   2, {0x3CE4, 0x3C24, 0x3EA4}},
    {200, 83, 16, 13, 0,                  UI_CHROME_TAIL,   3, {0x3CE4, 0x3C24, 0x3EA4}},
    {200,  0, 40,  6, 0,                  UI_CHROME_GAUGE,  0, {0x3924}},
    {208,  8, 39,  6, 0,                  UI_CHROME_GAUGE,  1, {0x3924}},
    {136, 16,  4,  8, 0,                  UI_CHROME_SLIDER, 0, {0x3924}},
    {144, 16,  8,  8, UI_CHROME_REPEAT_X, UI_CHROME_SLIDER, 1, {0x3924}},
    {140, 16,  4,  8, 0,                  UI_CHROME_SLIDER, 2, {0x3924}}
};
#undef UI_CHROME_BORDER

enum { UI_CHROME_PATCH_COUNT = sizeof(ff9_ui_chrome_patches) / sizeof(ff9_ui_chrome_patches[0]) };

/* Vertex offsets in the speech-tail fill packets. The two outer slopes
 * also anchor the procedural tail strokes to the native fill geometry. */
static const uint8_t ff9_ui_chrome_tail_shapes[][8] = {
    { 0, 0,  1, 0,  6, 13, 13, 13},
    {13, 0, 14, 0,  0, 13,  9, 13},
    { 6, 0, 13, 0,  0, 12,  1, 12},
    { 1, 0,  9, 0, 13, 12, 14, 12}
};

#endif
