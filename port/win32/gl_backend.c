/* OpenGL 3.3 Core Gp0Backend (Milestone 3).
 * Loads GL entry points dynamically via SDL_GL_GetProcAddress (no -lopengl32).
 * Batches untextured, textured, and sprite16 primitives into a static VBO
 * targeting an offscreen FBO (1024*scale x 512*scale, RGBA8 color + D24S8
 * stencil for PS1 mask bits), backed by tex_hash_lookup(), vram_dirty.h, and
 * optional ./mods/textures/<hash>.png overrides loaded via gdiplus.dll. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/glcorearb.h>
#include <SDL2/SDL.h>
#include <direct.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_backend.h"
#include "gl_model.h"
#include "gl_scene.h"
#include "gl_world_interp.h"
#include "gl_field_interp.h"
#include "mod_json.h"
#include "mod_registry.h"
#include "mod_watch.h"
#include "mod_worker.h"
#include "model_texture.h"
#define FF9_UI_ASSET_NAMES
#include "ui_sprite.h"
#include "tex_hash.h"
#include "vram_dirty.h"
#include "psx_wide.h"
#include "psx_display.h"
#include "psx_runtime.h"
#include "ff9_ui_chrome.h"

extern unsigned short *psx_vram;
extern int psx_ot_side;
extern const unsigned int *psx_gpu_packet;

static const float OT_DEPTH_SCALE = 4112.0f;

enum {
    VRAM_W = 1024,
    VRAM_H = 512,
    BATCH_MAX_VERTS = 8192,
    VBO_RING_VERTS = 262144, /* 262144 * 24 B = 6 MiB streaming ring VBO */
    TEX_GL_SLOTS = 512,
    TEX_GL_MASK = TEX_GL_SLOTS - 1,
    TEX_GL_MAX_PROBE = 16,
    PAGE_ARRAY_LAYERS = 256, /* hard cap: GlVtx.a packs layer into uint8_t (v_layer = int(a_color.a * 255.0 + 0.5)) */
    DUMP_DEDUP_SLOTS = 4096,
    DUMP_DEDUP_MASK = DUMP_DEDUP_SLOTS - 1,
    DUMP_DEDUP_MAX_PROBE = 32,
    BG_OV_MAX_LAYERS = 1024,
    BG_OV_MAX_ATLASES = 16,
    BG_CACHE_MAX_BYTES = 256 * 1024 * 1024,
    BG_DUMP_MAX_LAYERS = 1024,
    BG_DUMP_BATCH_SIZE = 32,
    BG_OVERSCAN_PX = 8,
    WIDE16_MARGIN_X = 53,
    WIDE16_FIELD_MARGIN_X = 120
};

typedef struct {
    float x, y, z;
    float u, v;
    uint8_t r, g, b, a;
} GlVtx;

typedef struct {
    GLenum mode;
    int textured;
    int raw;
    int semi;
    int abr;
    int is_override;
    int use_array;
    int check_mask;
    int set_mask;
    int write_depth;
    int is_field_bg;
    int apply_bg_lights;
    int ax0, ay0, ax1, ay1;
    int fb_x, fb_y, fb_w, fb_h;
    int game_mode;
    int twin_mx, twin_my, twin_ox, twin_oy;
    GLuint tex, arena_stp_tex;
    int arena_stp_layer;
    int world_mask;
    float world_mask_uv[4];
    float font_fill[4];
    float font_outline[4];
    int chrome_x, chrome_y;
    float chrome_clut[16];
} BatchState;

typedef struct {
    int valid;
    int dx, dy;
    uint32_t capture_tick;
} ModelPassSlot;

typedef struct {
    uint32_t ot_slot;
    int semi;
    int abr;
    int origin_x, origin_y;
    int min_wx, min_wy, max_wx, max_wy;
    int width;
    int height;
    uint32_t tiles;
    uint32_t *rgba; /* width * height, RGBA8 (a: 0/255/192) */
} BgDumpLayer;

typedef struct {
    GLuint tex;
    int width, height;
    float strength;
    float offset_x, offset_y;
    /* Reserved hooks for future dynamic point-light extraction. */
    float light_color[3];
    float light_radius;
    int light_flicker;
} BgEmissiveMeta;

typedef struct {
    int overlay;
    int x, y, ot;
    int tiles, overlay_tiles;
    int dynamic;
} BgOverlaySource;

typedef struct {
    int index;
    uint32_t ot_slot;
    int semi;
    int abr;
    int has_origin;
    int origin_x, origin_y;
    int base_w, base_h;
    int width;
    int height;
    GLuint tex;
    float u0, v0, u1, v1;
    int owns_tex;
    BgEmissiveMeta emissive;
    BgOverlaySource source;
} BgOverrideLayer;

typedef struct {
    int semi;
    int abr;
    uint8_t r, g, b;
    int is_wipe;
    uint8_t r2, g2, b2;
    float mtop_x, mtop_y;
    float mbot_x, mbot_y;
    float ux, uy;
    float vx, vy;
} BgFadeQuad;

typedef struct {
    const BgOverrideLayer *layer;
    uint32_t ot_slot;
} BgFrameLayer;

typedef struct {
    GlBgOverlayFrame scene;
    uint8_t replaced[GL_BG_MAX_OVERLAYS];
    int layer_count;
    BgFrameLayer layers[BG_OV_MAX_LAYERS];
} BgOverlayPass;

typedef struct {
    int valid;
    int dx, dy;
    int field_id;
    int saw_bg;
    int has_ofs;
    int ofx, ofy;
    int ofs_x, ofs_y;
    int fade_count;
    int bg_hidden;
    BgFadeQuad fades[4];
    BgOverlayPass overlays;
    int subframe;
} BgPassSlot;

typedef struct {
    uint64_t hash;
    GLuint tex;
    int tex_w, tex_h;
    uint32_t last_used;
    uint8_t used;
    uint8_t is_override;
    uint8_t native_only;
    int16_t array_layer;
} GlTexSlot;

typedef struct TileBatch {
    int count;
    int raw;
    int semi;
    int abr;
    int is_ov;
    int use_array;
    GLuint tex;
} TileBatch;

/* Dynamic Win32 GDI+ flat C API for optional PNG overrides (zero -lgdiplus). */
typedef struct {
    UINT32 GdiplusVersion;
    void *DebugEventCallback;
    BOOL SuppressBackgroundThread;
    BOOL SuppressExternalCodecs;
} GpStartupInput;

typedef struct {
    INT X, Y, Width, Height;
} GpRect;

typedef struct {
    UINT Width;
    UINT Height;
    INT Stride;
    INT PixelFormat;
    void *Scan0;
    UINT_PTR Reserved;
} GpBitmapData;

typedef int (WINAPI *PFN_GdiplusStartup)(ULONG_PTR *, const GpStartupInput *, void *);
typedef void (WINAPI *PFN_GdiplusShutdown)(ULONG_PTR);
typedef int (WINAPI *PFN_GdipCreateBitmapFromFile)(const WCHAR *, void **);
typedef int (WINAPI *PFN_GdipCreateBitmapFromScan0)(INT, INT, INT, INT, BYTE *, void **);
typedef int (WINAPI *PFN_GdipSaveImageToFile)(void *, const WCHAR *, const CLSID *, const void *);
typedef int (WINAPI *PFN_GdipGetImageWidth)(void *, UINT *);
typedef int (WINAPI *PFN_GdipGetImageHeight)(void *, UINT *);
typedef int (WINAPI *PFN_GdipBitmapLockBits)(void *, const GpRect *, UINT, int, GpBitmapData *);
typedef int (WINAPI *PFN_GdipBitmapUnlockBits)(void *, GpBitmapData *);
typedef int (WINAPI *PFN_GdipDisposeImage)(void *);

static const CLSID PNG_ENCODER_CLSID = {
    0x557CF406u, 0x1A04u, 0x11D3u,
    { 0x9Au, 0x73u, 0x00u, 0x00u, 0xF8u, 0x1Eu, 0xF3u, 0x2Eu }
};

static HMODULE gdiplus_dll;
static ULONG_PTR gdiplus_token;
static int gdiplus_state; /* 0 = untried, 1 = ready, -1 = unavailable */
static PFN_GdiplusShutdown p_GdiplusShutdown;
static PFN_GdipCreateBitmapFromFile p_GdipCreateBitmapFromFile;
static PFN_GdipCreateBitmapFromScan0 p_GdipCreateBitmapFromScan0;
static PFN_GdipSaveImageToFile p_GdipSaveImageToFile;
static PFN_GdipGetImageWidth p_GdipGetImageWidth;
static PFN_GdipGetImageHeight p_GdipGetImageHeight;
static PFN_GdipBitmapLockBits p_GdipBitmapLockBits;
static PFN_GdipBitmapUnlockBits p_GdipBitmapUnlockBits;
static PFN_GdipDisposeImage p_GdipDisposeImage;
static int tex_override_dir_exists;
static int dump_textures_on;
static uint64_t dump_dedup[DUMP_DEDUP_SLOTS];
static uint8_t dump_dedup_used[DUMP_DEDUP_SLOTS];
static uint32_t dump_bgra_buf[256 * 256];

/* Dynamically loaded OpenGL 3.3 Core entry points. */
static PFNGLGENFRAMEBUFFERSPROC p_glGenFramebuffers;
static PFNGLDELETEFRAMEBUFFERSPROC p_glDeleteFramebuffers;
static PFNGLBINDFRAMEBUFFERPROC p_glBindFramebuffer;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC p_glCheckFramebufferStatus;
static PFNGLFRAMEBUFFERTEXTURE2DPROC p_glFramebufferTexture2D;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC p_glFramebufferRenderbuffer;
static PFNGLBLITFRAMEBUFFERPROC p_glBlitFramebuffer;
static PFNGLGENRENDERBUFFERSPROC p_glGenRenderbuffers;
static PFNGLDELETERENDERBUFFERSPROC p_glDeleteRenderbuffers;
static PFNGLBINDRENDERBUFFERPROC p_glBindRenderbuffer;
static PFNGLRENDERBUFFERSTORAGEPROC p_glRenderbufferStorage;
static PFNGLGENTEXTURESPROC p_glGenTextures;
static PFNGLDELETETEXTURESPROC p_glDeleteTextures;
static PFNGLACTIVETEXTUREPROC p_glActiveTexture;
static PFNGLBINDTEXTUREPROC p_glBindTexture;
static PFNGLTEXIMAGE2DPROC p_glTexImage2D;
static PFNGLTEXSUBIMAGE2DPROC p_glTexSubImage2D;
static PFNGLGENERATEMIPMAPPROC p_glGenerateMipmap;
static PFNGLTEXIMAGE3DPROC p_glTexImage3D;
static PFNGLTEXSUBIMAGE3DPROC p_glTexSubImage3D;
static PFNGLTEXPARAMETERIPROC p_glTexParameteri;
static PFNGLPIXELSTOREIPROC p_glPixelStorei;
static PFNGLGETINTEGERVPROC p_glGetIntegerv;

static PFNGLGENVERTEXARRAYSPROC p_glGenVertexArrays;
static PFNGLDELETEVERTEXARRAYSPROC p_glDeleteVertexArrays;
static PFNGLBINDVERTEXARRAYPROC p_glBindVertexArray;
static PFNGLGENBUFFERSPROC p_glGenBuffers;
static PFNGLDELETEBUFFERSPROC p_glDeleteBuffers;
static PFNGLBINDBUFFERPROC p_glBindBuffer;
static PFNGLBUFFERDATAPROC p_glBufferData;
static PFNGLBUFFERSUBDATAPROC p_glBufferSubData;
static PFNGLENABLEVERTEXATTRIBARRAYPROC p_glEnableVertexAttribArray;
static PFNGLVERTEXATTRIBPOINTERPROC p_glVertexAttribPointer;

static PFNGLCREATESHADERPROC p_glCreateShader;
static PFNGLSHADERSOURCEPROC p_glShaderSource;
static PFNGLCOMPILESHADERPROC p_glCompileShader;
static PFNGLGETSHADERIVPROC p_glGetShaderiv;
static PFNGLGETSHADERINFOLOGPROC p_glGetShaderInfoLog;
static PFNGLDELETESHADERPROC p_glDeleteShader;
static PFNGLCREATEPROGRAMPROC p_glCreateProgram;
static PFNGLATTACHSHADERPROC p_glAttachShader;
static PFNGLLINKPROGRAMPROC p_glLinkProgram;
static PFNGLGETPROGRAMIVPROC p_glGetProgramiv;
static PFNGLGETPROGRAMINFOLOGPROC p_glGetProgramInfoLog;
static PFNGLDELETEPROGRAMPROC p_glDeleteProgram;
static PFNGLUSEPROGRAMPROC p_glUseProgram;
static PFNGLGETUNIFORMLOCATIONPROC p_glGetUniformLocation;
static PFNGLUNIFORM1IPROC p_glUniform1i;
static PFNGLUNIFORM1FPROC p_glUniform1f;
static PFNGLUNIFORM1FVPROC p_glUniform1fv;
static PFNGLUNIFORM2IPROC p_glUniform2i;
static PFNGLUNIFORM2FPROC p_glUniform2f;
static PFNGLUNIFORM2FVPROC p_glUniform2fv;
static PFNGLUNIFORM3FVPROC p_glUniform3fv;
static PFNGLUNIFORM4FVPROC p_glUniform4fv;

static PFNGLVIEWPORTPROC p_glViewport;
static PFNGLSCISSORPROC p_glScissor;
static PFNGLENABLEPROC p_glEnable;
static PFNGLDISABLEPROC p_glDisable;
static PFNGLCLEARCOLORPROC p_glClearColor;
static PFNGLCLEARDEPTHPROC p_glClearDepth;
static PFNGLCLEARSTENCILPROC p_glClearStencil;
static PFNGLCLEARPROC p_glClear;
static PFNGLDEPTHFUNCPROC p_glDepthFunc;
static PFNGLDEPTHMASKPROC p_glDepthMask;
static PFNGLDRAWARRAYSPROC p_glDrawArrays;
static PFNGLBLENDEQUATIONPROC p_glBlendEquation;
static PFNGLBLENDFUNCPROC p_glBlendFunc;
static PFNGLBLENDFUNCSEPARATEPROC p_glBlendFuncSeparate;
static PFNGLBLENDCOLORPROC p_glBlendColor;
static PFNGLSTENCILFUNCPROC p_glStencilFunc;
static PFNGLSTENCILOPPROC p_glStencilOp;
static PFNGLSTENCILMASKPROC p_glStencilMask;

static int initialized;
static int backend_active;
static int fbo_scale = 1;
enum { MODEL_TIM_BUCKETS = 1024, MODEL_TAGS = 32768, BATTLE_BG_MODEL_BASE = 65536,
       WORLD_TEXTURE_BASE = BATTLE_BG_MODEL_BASE + 1000, WORLD_ACTOR_BASE = WORLD_TEXTURE_BASE + 256,
       WORLD_TERRAIN_LOD = -1, ARENA_TEXTURE_OVERRIDE = 8, WORLD_TEXTURE_OVERRIDE = 9,
       UI_SPRITE_OVERRIDE = 10, HD_FONT_OVERRIDE = 11, UI_CHROME_OVERRIDE = 12 };

enum { UI_PACKET_BUCKETS = 2048, UI_PACKET_WAYS = 4 };
typedef struct {
    const unsigned int *command;
    unsigned int words[9];
    unsigned short id, col, span_x, row, span;
    unsigned char category, length;
} UiSpritePacket;

static UiSpritePacket ui_packets[UI_PACKET_BUCKETS][UI_PACKET_WAYS];
static int ui_sprite_paths;
static int hd_ui_enabled = 1;

static UiSpritePacket *ui_packet_bucket(const void *packet) {
    uintptr_t word = (uintptr_t)packet >> 2;
    return ui_packets[((uint32_t)word * 2654435761u) >> 21];
}

/* Relinking can overwrite an old primitive. A merged tpage packet still
 * contains the original command at the original address after the NOP tag. */
static const unsigned int *ui_packet_command(const unsigned int *packet, unsigned *length) {
    *length = packet[0] >> 24;
    const unsigned int *command = packet + 1;
    if (*length && command[0] >> 24 == 0xe1) {
        command++;
        --*length;
        if (*length && !command[0]) {
            command++;
            --*length;
        }
    }
    return command;
}

void port_ui_forget_sprite(const void *packet) {
    unsigned length;
    const unsigned int *command = ui_packet_command(packet, &length);
    UiSpritePacket *bucket = ui_packet_bucket(command);
    for (int i = 0; i < UI_PACKET_WAYS; i++) {
        if (bucket[i].command == command) {
            bucket[i].command = NULL;
            return;
        }
    }
}

void port_ui_tag_sprite_rect(const void *packet, int category, int id, int col, int span_x, int row, int span_y) {
    int valid = 0;
    if (id >= 0) {
        if (category == FF9_UI_PORTRAIT) valid = id < FF9_UI_FACE_COUNT;
        else if (category == FF9_UI_ICON) valid = id < FF9_UI_ICON_LIMIT;
        else if (category == FF9_UI_QUADMIST) valid = id < FF9_UI_QM_COUNT;
    }
    if (!valid)
        return;
    unsigned length;
    const unsigned int *command = ui_packet_command(packet, &length);
    if (!((length - 3u <= 1u && (command[0] >> 24 & 0xe4u) == 0x64u) ||
          (length == 9 && (command[0] >> 24 & 0xfcu) == 0x2cu)))
        return;
    UiSpritePacket *bucket = ui_packet_bucket(command);
    UiSpritePacket *tag = bucket;
    for (int i = 0; i < UI_PACKET_WAYS; i++) {
        if (!bucket[i].command || bucket[i].command == command) {
            tag = &bucket[i];
            break;
        }
    }
    *tag = (UiSpritePacket){.command = command, .category = category, .id = id,
                           .length = length, .col = col, .span_x = span_x,
                           .row = row, .span = span_y};
    memcpy(tag->words, command, length * sizeof(*command));
}

void port_ui_tag_sprite(const void *packet, int category, int id, int row, int span) {
    port_ui_tag_sprite_rect(packet, category, id, 0, 0, row, span);
}

static const UiSpritePacket *ui_sprite_packet(void) {
    const unsigned int *command = psx_gpu_ui_command;
    if ((!ui_sprite_paths && !tex_override_dir_exists) || !command)
        return NULL;
    UiSpritePacket *bucket = ui_packet_bucket(command);
    for (int i = 0; i < UI_PACKET_WAYS; i++) {
        const UiSpritePacket *tag = &bucket[i];
        /* The pen may enable semi-transparency after emitting the sprite. */
        if (tag->command == command && !((tag->words[0] ^ command[0]) & ~0x02000000u) &&
            !memcmp(tag->words + 1, command + 1, (tag->length - 1) * sizeof(*command)))
            return tag;
    }
    return NULL;
}

void gl_backend_set_hd_ui_enabled(int on) { hd_ui_enabled = !!on; }
int gl_backend_hd_ui_enabled(void) { return hd_ui_enabled; }
typedef struct {
    int key;
    uint16_t clut;
    uint8_t depth, inferred;
    int x, y, width, height;
    unsigned short samples[1024];
} ModelTim;
typedef struct {
    const void *packet, *animations;
    unsigned epoch;
    int model;
    uint8_t slot;
    uint32_t world_uv[3];
} ModelTexTag;
typedef struct {
    const void *ot;
    unsigned epoch;
    ModelTexTag tags[MODEL_TAGS];
} ModelTexOT;

static ModelTim model_tims[MODEL_TIM_BUCKETS][4];
static ModelTexOT model_tex_ots[2];
static unsigned model_tex_epoch;
static int model_texture_paths;
static int battle_bg_texture_paths;
static int world_texture_paths;
static int world_model_paths;
static int overrides_enabled = 1;

static ModelTim *model_tim_lookup(int model, int slot, uint16_t clut, int insert) {
    const int key = ((model << 8) | slot) + 1;
    const unsigned index = (unsigned)(key * 31u + clut) & (MODEL_TIM_BUCKETS - 1);
    ModelTim *bucket = model_tims[index];
    for (int i = 0; i < 4; i++)
        if ((bucket[i].key == key && bucket[i].clut == clut) || (insert && !bucket[i].key))
            return &bucket[i];
    return insert ? &bucket[(clut ^ slot) & 3] : NULL;
}

static const ModelTim *model_tim_find(int model, int slot, uint16_t clut) {
    return model_tim_lookup(model, slot, clut, 0);
}

void port_model_texture_image(int model_id, int slot, const void *data) {
    const uint8_t *tim = data;
    if (!tim || (unsigned)model_id >= 65535 || (unsigned)slot > 255 ||
        *(const uint32_t *)tim != 16)
        return;
    const unsigned flags = *(const uint32_t *)(tim + 4);
    const unsigned depth = flags & 3;
    if (!(flags & 8) || depth > 1)
        return;
    const uint8_t *img = tim + 8 + *(const uint32_t *)(tim + 8);
    const uint16_t *palette = (const uint16_t *)(tim + 20);
    const uint8_t *pixels = img + 12;
    const int words = *(const int16_t *)(img + 8);
    const int w = words * (4 >> depth), h = *(const int16_t *)(img + 10);
    if (w <= 0 || h <= 0 || w > 256 || h > 256)
        return;
    uint16_t clut = (uint16_t)((*(const uint16_t *)(tim + 14) << 6) |
                               (*(const uint16_t *)(tim + 12) >> 4));
    ModelTim *entry = model_tim_lookup(model_id, slot, clut, 1);
    entry->key = ((model_id << 8) | slot) + 1;
    entry->clut = clut;
    entry->depth = (uint8_t)depth;
    entry->inferred = 0;
    entry->x = *(const int16_t *)(img + 4);
    entry->y = *(const int16_t *)(img + 6);
    entry->width = w;
    entry->height = h;
    int i = 0;
    for (int y = 2; y < h; y += 8)
        for (int x = 2; x < w; x += 8) {
            unsigned color = depth == 1 ? pixels[y * words * 2 + x]
                                        : (pixels[y * words * 2 + x / 2] >> ((x & 1) * 4)) & 15u;
            entry->samples[i++] = palette[color];
        }
}

void port_field_texture_layout(int model_id, int slot, unsigned tpage, unsigned clut,
                               int u, int v, int strip) {
    const unsigned depth = (tpage >> 7) & 3;
    ModelTim *existing = model_tim_lookup(model_id, slot, (uint16_t)clut, 0);
    if (!psx_vram || depth > 1 || (existing && !existing->inferred))
        return;
    const int factor = 4 >> depth;
    const int x = (int)(tpage & 15) * 64 + u / factor;
    const int y = (int)((tpage >> 4) & 1) * 256 + v;
    const int height = strip ? 32 : 128;
    const int cx = (clut & 63) * 16, cy = clut >> 6;
    if (x < 0 || y < 0 || x + 128 / factor > VRAM_W || y + height > VRAM_H ||
        cy >= VRAM_H || cx + (depth ? 256 : 16) > VRAM_W)
        return;
    ModelTim *entry = model_tim_lookup(model_id, slot, (uint16_t)clut, 1);
    entry->key = ((model_id << 8) | slot) + 1;
    entry->clut = (uint16_t)clut;
    entry->depth = (uint8_t)depth;
    entry->inferred = 1;
    entry->x = x;
    entry->y = y;
    entry->width = 128;
    entry->height = height;
    const uint16_t *palette = psx_vram + cy * VRAM_W + cx;
    int i = 0;
    for (int row = 2; row < height; row += 8)
        for (int col = 2; col < 128; col += 8) {
            unsigned word = psx_vram[(y + row) * VRAM_W + x + col / factor];
            unsigned index = (word >> ((col % factor) * (16 / factor))) & (depth ? 255 : 15);
            entry->samples[i++] = palette[index];
        }
}

void port_model_texture_ot_clear(const void *ot) {
    ModelTexOT *entry = &model_tex_ots[0];
    if (model_tex_ots[1].ot == ot || (entry->ot != ot && model_tex_ots[1].epoch < entry->epoch))
        entry = &model_tex_ots[1];
    entry->ot = ot;
    entry->epoch = ++model_tex_epoch;
}

static ModelTexOT *model_texture_ot(void) {
    for (int i = 0; i < 2; i++)
        if (model_tex_ots[i].ot == psx_main_ot && model_tex_ots[i].epoch)
            return &model_tex_ots[i];
    return NULL;
}

static unsigned model_tag_index(const void *packet) {
    uintptr_t word = (uintptr_t)packet >> 2;
    return (unsigned)((word * 2654435761u) >> 17);
}

static ModelTexTag *tag_model_texture(const void *packet, int model_id, int slot, const void *animations) {
    if (!backend_active || !overrides_enabled || (unsigned)slot > 255)
        return NULL;
    ModelTexOT *ot = model_texture_ot();
    if (!ot)
        return NULL;
    unsigned index = model_tag_index(packet);
    for (unsigned i = 0; i < 8; i++) {
        ModelTexTag *tag = &ot->tags[(index + i) & (MODEL_TAGS - 1)];
        if (tag->epoch != ot->epoch || tag->packet == packet) {
            *tag = (ModelTexTag){.packet = packet, .animations = animations, .epoch = ot->epoch,
                                 .model = model_id, .slot = (uint8_t)slot};
            return tag;
        }
    }
    return NULL;
}

void port_model_texture_packet(const void *packet, int model_id, int slot, const void *animations) {
    if (model_texture_paths && (unsigned)model_id < 65535)
        tag_model_texture(packet, model_id, slot, animations);
}

void port_battle_bg_texture_packet(const void *packet, int bbg_id, int slot, const void *animations) {
    if (battle_bg_texture_paths && (unsigned)bbg_id <= 999)
        tag_model_texture(packet, BATTLE_BG_MODEL_BASE + bbg_id, slot, animations);
}

void port_world_terrain_lod_packet(const void *packet, const unsigned int uv[3]) {
    if (!world_texture_paths)
        return;
    ModelTexTag *tag = tag_model_texture(packet, WORLD_TERRAIN_LOD, 0, NULL);
    if (tag)
        memcpy(tag->world_uv, uv, sizeof(tag->world_uv));
}

int port_world_model_textures_enabled(void) {
    return backend_active && overrides_enabled && world_model_paths;
}

void port_world_model_texture_packet(const void *packet, int model_id, int slot) {
    if ((model_id >= 307 && model_id <= 321) || model_id == 41 || model_id == 452)
        tag_model_texture(packet, WORLD_ACTOR_BASE + model_id, slot, NULL);
}

static const ModelTexTag *model_texture_tag(void) {
    ModelTexOT *ot = model_texture_ot();
    if (!ot) return NULL;
    unsigned index = model_tag_index(psx_gpu_packet);
    for (unsigned i = 0; i < 8; i++) {
        const ModelTexTag *tag = &ot->tags[(index + i) & (MODEL_TAGS - 1)];
        if (tag->epoch != ot->epoch) break;
        if (tag->packet == psx_gpu_packet) return tag;
    }
    return NULL;
}

static int model_tex_ram(const void *p, size_t bytes) {
    uintptr_t address = (uintptr_t)p;
    return address >= 0x10000000 && address < 0x10200000 && bytes <= 0x10200000 - address;
}

static int model_tex_animated(const uint8_t *set, int x0, int y0, int x1, int y1) {
    if (!model_tex_ram(set, 4))
        return 0;
    unsigned count = *(const uint16_t *)set;
    if (count > 256 || !model_tex_ram(set + 4, count * 20))
        return 1;
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *anim = set + 4 + i * 20;
        unsigned n = anim[12];
        const uint8_t *rects = *(const uint8_t *const *)(anim + 16);
        if (!n || !model_tex_ram(rects, n * 12))
            continue;
        for (unsigned j = 0; j < n; j++) {
            const int16_t *rect = (const int16_t *)(rects + j * 12);
            if (x0 < rect[0] + rect[2] && y0 < rect[1] + rect[3] && x1 >= rect[0] && y1 >= rect[1])
                return 1;
        }
    }
    return 0;
}

static int shader_mode;
static int widescreen_on;
static const Gp0Backend *fallback_ops;

static GLuint fbo;
static GLuint fbo_color_tex;
static GLuint fbo_depth_stencil_rbo;
static GLuint model_bg_fbo;
static GLuint model_bg_color_rbo;
static GLuint model_bg_depth_rbo;
static int model_bg_w, model_bg_h;
static int model_bg_valid;
static int model_bg_dx, model_bg_dy, model_bg_dw, model_bg_dh;
static uint32_t model_bg_tick;
static GLuint wide16_fbo;
static GLuint wide16_color_tex;
static GLuint wide16_depth_rbo;
static int wide16_w, wide16_h;

typedef struct {
    GLuint fbo;
    GLuint color_tex;
    GLuint depth_tex;
    int tex_w, tex_h;
    int used;
    int fx, fy, fw, fh;
    int margin_x;
    int mode;
    uint32_t drawn_gen;
} WidePlane;
static WidePlane wide_planes[2];
static uint32_t wide_plane_clock;
static GLuint wide_wing_prog;
static GLint loc_wing_size = -1;
static GLint loc_wing_color = -1;
static GLint loc_wing_depth = -1;
static int scene_last_field_id = -2;
static int scene_last_cam_id = -2;
static int scene_field_holdoff;

typedef struct {
    int valid;
    int field_id;
    int cam_id;
    int min_wx;
    int max_wx;
} Wide16RoomBounds;
static Wide16RoomBounds wide16_bounds_cache;

typedef struct {
    int valid;
    int field_id;
    int cam_id;
    uint32_t last_capture_tick;
    int prev_ofx, prev_ofy;
    int curr_ofx, curr_ofy;
} BgCamHistory;
static BgCamHistory bg_cam_hist;

static GLuint sync_tex;
static int sync_tex_w, sync_tex_h;

static GLuint fb_sample_fbo, fb_sample_tex;
static int fb_sample_w, fb_sample_h;
static GLuint fb_sample_wide_fbo, fb_sample_wide_tex;
static int fb_sample_wide_w, fb_sample_wide_h;
static int fb_sample_valid, fb_sample_sx, fb_sample_sy, fb_sample_sw, fb_sample_sh;
static int fb_sample_wide_valid;
static uint32_t fbo_draw_gen = 1;
static uint32_t last_sync_draw_gen;
static uint32_t last_sync_vram_gen;
static ModelPassSlot model_pass_done[2];
static BgPassSlot bg_pass_done[2];

/* Field background layer dumper & PNG override state. */
static int bg_override_dir_exists;
static int bg_dump_auto;
static int bg_last_auto_dump_field = -2;
static int bg_dump_state; /* 0 = idle, 1 = armed, 2 = capturing */
static int bg_dump_field = -1;
static int bg_dump_w, bg_dump_h;
static int bg_dump_ax0, bg_dump_ay0;
static int bg_dump_ofx, bg_dump_ofy;
static int bg_dump_layer_count;
static uint32_t bg_dump_overflow_tiles;
static BgDumpLayer bg_dump_layers[BG_DUMP_MAX_LAYERS];
static uint32_t bg_dump_tile_buf[256 * 256];
static uint32_t *bg_save_bgra_buf;
static size_t bg_save_bgra_cap;

static int bg_ov_field = -2;
static int bg_ov_camera_id = -1;
static int bg_ov_has_dump_ofs;
static int bg_ov_dump_ofx, bg_ov_dump_ofy;
static int bg_ov_layer_count;
static int bg_emissive_on = 1;
static int fast_forward_on;
static int interp_subframe_on;
static float interp_subframe_ofs_x;
static float interp_subframe_ofs_y;
static int ot_skip_soft_fallback;
/* Borrows the pinned field/camera cache entry. */
static const BgOverrideLayer *bg_ov_layers;
static const uint8_t *bg_ov_keys;
static const uint16_t *bg_ov_overlay_tiles;
static BgPassSlot *ot_bg_pass;
static GlBgOverlayFrame bg_subframe_source;
/* Async mod-asset cache (end of file). */
static const uint32_t *tex_ov_get(uint64_t hash, int *out_w, int *out_h);
static void async_start(void);
static void async_stop(void);

static int ot_bg_active;
static int ot_flush_bound;
static GLuint ot_bound_fbo;
static GLint ot_scissor_x, ot_scissor_y, ot_scissor_w = -1, ot_scissor_h;

static void ot_flush_state_reset(void) {
    if (!ot_flush_bound)
        return;
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glStencilMask(0xFF);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    ot_flush_bound = 0;
    ot_bound_fbo = 0;
    ot_scissor_w = -1;
}
static int ot_bg_next_idx;
static int ot_bg_ax0, ot_bg_ay0, ot_bg_aw, ot_bg_ah;
static int ot_bg_ofs_x, ot_bg_ofs_y;
static int ot_bg_has_ofs;
static int ot_bg_ofx, ot_bg_ofy;
static int ot_bg_field_id = -1;
static int ot_bg_saw_bg;
static int ot_bg_fade_count;
static int ot_bg_hidden;
static int fade_prim_logged;
static BgFadeQuad ot_bg_fades[4];

static GLuint prog;
static GLuint vao;
static GLuint vbo;
static GLint vbo_vert_offset;

static GLint loc_tex = -1;
static GLint loc_page_array = -1;
static GLint loc_textured = -1;
static GLint loc_raw = -1;
static GLint loc_stp_pass = -1;
static GLint loc_arena_stp_tex = -1;
static GLint loc_arena_stp_layer = -1;
static GLint loc_world_mask = -1, loc_world_mask_scale = -1, loc_world_mask_offset = -1;
static GLint loc_is_override = -1;
static GLint loc_font_fill = -1;
static GLint loc_font_outline = -1;
static GLint loc_chrome_offset = -1, loc_chrome_clut = -1, loc_chrome_abr = -1;
static GLint loc_twin_mask = -1;
static GLint loc_twin_off = -1;
static GLint loc_pos_offset = -1;
static GLint loc_emissive_strength = -1;
static GLint loc_bg_light_count = -1;
static GLint loc_bg_light_pos = -1;
static GLint loc_bg_light_color = -1;
static GLint loc_bg_light_radius = -1;

static int ot_bg_light_count;
static float ot_bg_light_pos[GL_MODEL_MAX_BG_LIGHTS * 2];
static float ot_bg_light_color[GL_MODEL_MAX_BG_LIGHTS * 3];
static float ot_bg_light_radius[GL_MODEL_MAX_BG_LIGHTS];

static GlTexSlot tex_cache[TEX_GL_SLOTS];
static uint32_t tex_lru_clock;
static uint32_t tex_decode_buf[256 * 256];
static GLuint page_array_tex;
static int page_array_cap;
static int page_array_used;
static int16_t page_array_owner[PAGE_ARRAY_LAYERS];
static TileBatch *active_tile_batch;
static void tile_batch_flush(TileBatch *tb);

static GlVtx batch_verts[BATCH_MAX_VERTS];
static int batch_count;
static BatchState batch_state;

static uint32_t stat_polys;
static uint32_t stat_lines;
static uint32_t stat_rects;
static uint32_t stat_fills;
static uint32_t stat_flushes;
static uint32_t stat_fallback;
static uint32_t stat_tex_draws;
static uint32_t stat_tex_hits;
static uint32_t stat_tex_misses;
static uint32_t stat_sprite16;
static uint32_t stat_overrides;
static uint32_t stat_dumped;
static uint32_t stat_bg_sprite_tiles;
static uint32_t stat_bg_sprite_flushes;
static uint32_t stat_wing_tiles;
static uint32_t stat_wing_flushes;

static int load_sym(const char *name, void *dst) {
    void *sym = SDL_GL_GetProcAddress(name);
    if (!sym) {
        port_log("gl_backend: missing OpenGL entry point %s\n", name);
        return 0;
    }
    memcpy(dst, &sym, sizeof(sym));
    return 1;
}

static int load_procs(void) {
#define LOAD(fn) do { if (!load_sym(#fn, &p_##fn)) return 0; } while (0)
    LOAD(glGenFramebuffers);
    LOAD(glDeleteFramebuffers);
    LOAD(glBindFramebuffer);
    LOAD(glCheckFramebufferStatus);
    LOAD(glFramebufferTexture2D);
    LOAD(glFramebufferRenderbuffer);
    LOAD(glBlitFramebuffer);
    LOAD(glGenRenderbuffers);
    LOAD(glDeleteRenderbuffers);
    LOAD(glBindRenderbuffer);
    LOAD(glRenderbufferStorage);
    LOAD(glGenTextures);
    LOAD(glDeleteTextures);
    LOAD(glActiveTexture);
    LOAD(glBindTexture);
    LOAD(glTexImage2D);
    LOAD(glTexSubImage2D);
    LOAD(glTexParameteri);
    LOAD(glPixelStorei);
    load_sym("glGenerateMipmap", &p_glGenerateMipmap);
    /* Optional 3D/array texture entry points for unified page atlas batching. */
    load_sym("glTexImage3D", &p_glTexImage3D);
    load_sym("glTexSubImage3D", &p_glTexSubImage3D);
    load_sym("glGetIntegerv", &p_glGetIntegerv);

    LOAD(glGenVertexArrays);
    LOAD(glDeleteVertexArrays);
    LOAD(glBindVertexArray);
    LOAD(glGenBuffers);
    LOAD(glDeleteBuffers);
    LOAD(glBindBuffer);
    LOAD(glBufferData);
    LOAD(glBufferSubData);
    LOAD(glEnableVertexAttribArray);
    LOAD(glVertexAttribPointer);

    LOAD(glCreateShader);
    LOAD(glShaderSource);
    LOAD(glCompileShader);
    LOAD(glGetShaderiv);
    LOAD(glGetShaderInfoLog);
    LOAD(glDeleteShader);
    LOAD(glCreateProgram);
    LOAD(glAttachShader);
    LOAD(glLinkProgram);
    LOAD(glGetProgramiv);
    LOAD(glGetProgramInfoLog);
    LOAD(glDeleteProgram);
    LOAD(glUseProgram);
    LOAD(glGetUniformLocation);
    LOAD(glUniform1i);
    LOAD(glUniform1f);
    LOAD(glUniform1fv);
    LOAD(glUniform2i);
    LOAD(glUniform2f);
    LOAD(glUniform2fv);
    LOAD(glUniform3fv);
    LOAD(glUniform4fv);

    LOAD(glViewport);
    LOAD(glScissor);
    LOAD(glEnable);
    LOAD(glDisable);
    LOAD(glClearColor);
    LOAD(glClearDepth);
    LOAD(glClearStencil);
    LOAD(glClear);
    LOAD(glDepthFunc);
    LOAD(glDepthMask);
    LOAD(glDrawArrays);
    LOAD(glBlendEquation);
    LOAD(glBlendFunc);
    LOAD(glBlendFuncSeparate);
    LOAD(glBlendColor);
    LOAD(glStencilFunc);
    LOAD(glStencilOp);
    LOAD(glStencilMask);
#undef LOAD
    return 1;
}

static int load_gdip_sym(const char *name, void *dst) {
    FARPROC sym = GetProcAddress(gdiplus_dll, name);
    if (!sym) return 0;
    memcpy(dst, &sym, sizeof(sym));
    return 1;
}

static int ensure_gdiplus(void) {
    if (gdiplus_state != 0)
        return gdiplus_state > 0;
    gdiplus_dll = LoadLibraryA("gdiplus.dll");
    if (!gdiplus_dll) {
        gdiplus_state = -1;
        return 0;
    }
    PFN_GdiplusStartup p_GdiplusStartup = NULL;
    if (!load_gdip_sym("GdiplusStartup", &p_GdiplusStartup) ||
        !load_gdip_sym("GdiplusShutdown", &p_GdiplusShutdown) ||
        !load_gdip_sym("GdipCreateBitmapFromFile", &p_GdipCreateBitmapFromFile) ||
        !load_gdip_sym("GdipCreateBitmapFromScan0", &p_GdipCreateBitmapFromScan0) ||
        !load_gdip_sym("GdipSaveImageToFile", &p_GdipSaveImageToFile) ||
        !load_gdip_sym("GdipGetImageWidth", &p_GdipGetImageWidth) ||
        !load_gdip_sym("GdipGetImageHeight", &p_GdipGetImageHeight) ||
        !load_gdip_sym("GdipBitmapLockBits", &p_GdipBitmapLockBits) ||
        !load_gdip_sym("GdipBitmapUnlockBits", &p_GdipBitmapUnlockBits) ||
        !load_gdip_sym("GdipDisposeImage", &p_GdipDisposeImage)) {
        FreeLibrary(gdiplus_dll);
        gdiplus_dll = NULL;
        gdiplus_state = -1;
        return 0;
    }
    GpStartupInput in;
    memset(&in, 0, sizeof(in));
    in.GdiplusVersion = 1;
    if (p_GdiplusStartup(&gdiplus_token, &in, NULL) != 0) {
        FreeLibrary(gdiplus_dll);
        gdiplus_dll = NULL;
        gdiplus_state = -1;
        return 0;
    }
    gdiplus_state = 1;
    return 1;
}

static void shutdown_gdiplus(void) {
    if (gdiplus_state > 0 && p_GdiplusShutdown) {
        p_GdiplusShutdown(gdiplus_token);
    }
    if (gdiplus_dll) {
        FreeLibrary(gdiplus_dll);
        gdiplus_dll = NULL;
    }
    gdiplus_token = 0;
    gdiplus_state = 0;
}

/* Mod worker thread: decode the resolved texture via GDI+. The caller owns the RGBA8 buffer. */
static uint32_t *decode_texture_override(const char *path, int *out_w, int *out_h) {
    if (!ensure_gdiplus())
        return NULL;

    WCHAR wpath[260];
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, 260))
        return NULL;

    void *bmp = NULL;
    if (p_GdipCreateBitmapFromFile(wpath, &bmp) != 0 || !bmp)
        return NULL;

    UINT w = 0, h = 0;
    if (p_GdipGetImageWidth(bmp, &w) != 0 || p_GdipGetImageHeight(bmp, &h) != 0 ||
        w == 0 || h == 0 || w > 4096 || h > 4096) {
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    GpRect rect = { 0, 0, (INT)w, (INT)h };
    GpBitmapData bd;
    memset(&bd, 0, sizeof(bd));
    /* ImageLockModeRead = 1, PixelFormat32bppARGB = 0x26200A */
    if (p_GdipBitmapLockBits(bmp, &rect, 1u, 0x26200A, &bd) != 0 || !bd.Scan0) {
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    uint32_t *rgba = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) {
        p_GdipBitmapUnlockBits(bmp, &bd);
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    for (UINT y = 0; y < h; y++) {
        const uint8_t *srow = (const uint8_t *)bd.Scan0 + (ptrdiff_t)y * (ptrdiff_t)bd.Stride;
        uint32_t *drow = rgba + (size_t)y * (size_t)w;
        for (UINT x = 0; x < w; x++) {
            const uint32_t b = srow[x * 4u + 0u];
            const uint32_t g = srow[x * 4u + 1u];
            const uint32_t r = srow[x * 4u + 2u];
            const uint32_t pa = srow[x * 4u + 3u];
            /* Match PS1 STP encoding: 0 transparent, 128 opaque, 255 semi-transparent STP. */
            const uint32_t a = (pa == 0u) ? 0u : ((pa == 255u) ? 128u : 255u);
            drow[x] = r | (g << 8) | (b << 16) | (a << 24);
        }
    }

    p_GdipBitmapUnlockBits(bmp, &bd);
    p_GdipDisposeImage(bmp);
    *out_w = (int)w;
    *out_h = (int)h;
    return rgba;
}

static int dump_dedup_contains(uint64_t hash) {
    const uint32_t home = (uint32_t)(hash ^ (hash >> 32)) & DUMP_DEDUP_MASK;
    for (uint32_t step = 0; step < DUMP_DEDUP_MAX_PROBE; step++) {
        const uint32_t idx = (home + step) & DUMP_DEDUP_MASK;
        if (!dump_dedup_used[idx]) return 0;
        if (dump_dedup[idx] == hash) return 1;
    }
    return 0;
}

static void dump_dedup_insert(uint64_t hash) {
    const uint32_t home = (uint32_t)(hash ^ (hash >> 32)) & DUMP_DEDUP_MASK;
    for (uint32_t step = 0; step < DUMP_DEDUP_MAX_PROBE; step++) {
        const uint32_t idx = (home + step) & DUMP_DEDUP_MASK;
        if (!dump_dedup_used[idx] || dump_dedup[idx] == hash) {
            dump_dedup[idx] = hash;
            dump_dedup_used[idx] = 1;
            return;
        }
    }
    dump_dedup[home] = hash;
    dump_dedup_used[home] = 1;
}

static void dump_texture_png(uint64_t hash, const uint32_t *rgba256) {
    if (dump_dedup_contains(hash))
        return;

    char path[260];
    const unsigned hi = (unsigned)(hash >> 32);
    const unsigned lo = (unsigned)(hash & 0xFFFFFFFFu);
    int n = snprintf(path, sizeof(path), "./mods/textures/dump/%08x%08x.png", hi, lo);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return;

    DWORD attr = GetFileAttributesA(path);
    if (attr != INVALID_FILE_ATTRIBUTES) {
        dump_dedup_insert(hash);
        return;
    }

    if (!ensure_gdiplus())
        return;

    WCHAR wpath[260];
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, 260))
        return;

    /* Convert internal RGBA8 (a: 0 transparent, 128 opaque, 255 STP)
     * to GDI+ PixelFormat32bppARGB (BGRA8 bytes, a: 0, 255, 192). */
    for (int i = 0; i < 256 * 256; i++) {
        const uint32_t px = rgba256[i];
        const uint32_t r = px & 0xFFu;
        const uint32_t g = (px >> 8) & 0xFFu;
        const uint32_t b = (px >> 16) & 0xFFu;
        const uint32_t ia = (px >> 24) & 0xFFu;
        const uint32_t pa = (ia == 0u) ? 0u : ((ia == 128u) ? 255u : 192u);
        dump_bgra_buf[i] = b | (g << 8) | (r << 16) | (pa << 24);
    }

    void *bmp = NULL;
    if (p_GdipCreateBitmapFromScan0(256, 256, 256 * 4, 0x26200A,
                                    (BYTE *)dump_bgra_buf, &bmp) != 0 || !bmp)
        return;

    const int status = p_GdipSaveImageToFile(bmp, wpath, &PNG_ENCODER_CLSID, NULL);
    p_GdipDisposeImage(bmp);
    if (status == 0) {
        dump_dedup_insert(hash);
        stat_dumped++;
    }
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = p_glCreateShader(type);
    if (!sh) return 0;
    p_glShaderSource(sh, 1, &src, NULL);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetShaderInfoLog(sh, (GLsizei)sizeof(log), NULL, log);
        port_log("gl_backend: shader compile failed: %s\n", log);
        p_glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint create_program(void) {
    static const char *vs_src =
        "#version 330 core\n"
        "layout(location = 0) in vec3 a_pos;\n"
        "layout(location = 1) in vec2 a_uv;\n"
        "layout(location = 2) in vec4 a_color;\n"
        "uniform vec2 u_pos_offset;\n"
        "out vec2 v_uv;\n"
        "out vec4 v_color;\n"
        "out vec2 v_vram_pos;\n"
        "flat out int v_layer;\n"
        "void main() {\n"
        "    gl_Position = vec4((a_pos.x + u_pos_offset.x) / 512.0 - 1.0, (a_pos.y + u_pos_offset.y) / 256.0 - 1.0, a_pos.z, 1.0);\n"
        "    v_uv = a_uv;\n"
        "    v_color = a_color;\n"
        "    v_vram_pos = a_pos.xy;\n"
        "    v_layer = int(a_color.a * 255.0 + 0.5);\n"
        "}\n";
    static const char *fs_src =
        "#version 330 core\n"
        "uniform sampler2D u_tex;\n"
        "uniform sampler2DArray u_page_array;\n"
        "uniform int u_textured;\n"
        "uniform int u_raw;\n"
        "uniform int u_stp_pass;\n"
        "uniform sampler2D u_arena_stp_tex;\n"
        "uniform int u_arena_stp_layer;\n"
        "uniform int u_world_mask;\n"
        "uniform vec2 u_world_mask_scale;\n"
        "uniform vec2 u_world_mask_offset;\n"
        "uniform int u_is_override;\n"
        "uniform vec4 u_font_fill;\n"
        "uniform vec4 u_font_outline;\n"
        "uniform ivec2 u_chrome_offset;\n"
        "uniform float u_chrome_clut[16];\n"
        "uniform int u_chrome_abr;\n"
        "uniform float u_emissive_strength;\n"
        "uniform ivec2 u_twin_mask;\n"
        "uniform ivec2 u_twin_off;\n"
        "uniform int u_bg_light_count;\n"
        "uniform vec2 u_bg_light_pos[8];\n"
        "uniform vec3 u_bg_light_color[8];\n"
        "uniform float u_bg_light_radius[8];\n"
        "in vec2 v_uv;\n"
        "in vec4 v_color;\n"
        "in vec2 v_vram_pos;\n"
        "flat in int v_layer;\n"
        "out vec4 o_color;\n"
        "vec3 chrome_rgb(int word) {\n"
        "    ivec3 rgb5 = (ivec3(word) >> ivec3(0, 5, 10)) & 31;\n"
        "    return vec3((rgb5 << 3) | (rgb5 >> 2)) / 255.0;\n"
        "}\n"
        "vec4 chrome_sample(ivec2 tc) {\n"
        /* Keep the fractional UV when replacing the integer texture-window bits. */
        "    ivec2 px = u_chrome_offset + (tc & 255) * 4 + ivec2(fract(v_uv) * 4.0);\n"
        "    vec4 data = texelFetch(u_tex, px, 0);\n"
        "    if (data.a == 0.0) discard;\n"
        "    ivec2 idx = ivec2(data.rg * 255.0 + 0.5);\n"
        "    ivec2 words = ivec2(u_chrome_clut[idx.x], u_chrome_clut[idx.y]);\n"
        "    vec2 weight = vec2(1.0 - data.b, data.b) * data.a;\n"
        "    weight *= vec2(notEqual(words, ivec2(0)));\n"
        "    vec2 stp = vec2(words >> 15);\n"
        "    float total = weight.x + weight.y;\n"
        "    float semi = dot(weight, stp);\n"
        "    if (u_stp_pass == 1) weight *= 1.0 - stp;\n"
        "    if (u_stp_pass >= 2) weight *= stp;\n"
        "    float coverage = weight.x + weight.y;\n"
        "    if (coverage <= 0.0 && (u_stp_pass != 4 || total <= 0.0)) discard;\n"
        "    vec3 rgb = (weight.x * chrome_rgb(words.x) + weight.y * chrome_rgb(words.y)) / max(coverage, 0.000001);\n"
        /* ABR 0 attenuates the destination in the STP pass. Compensate
         * in the opaque pass so mixed pixels retain their proper weights. */
        "    if (u_stp_pass == 1 && u_chrome_abr == 0) coverage /= 1.0 - 0.5 * semi;\n"
        "    if (u_stp_pass >= 2 && u_chrome_abr == 0) coverage *= 0.5;\n"
        "    if (u_stp_pass >= 2 && u_chrome_abr == 3) coverage *= 0.25;\n"
        "    if (u_raw == 0) rgb = clamp(rgb * v_color.rgb * (255.0 / 128.0), 0.0, 1.0);\n"
        "    return vec4(rgb, coverage);\n"
        "}\n"
        "void main() {\n"
        "    vec3 col;\n"
        "    if (u_textured != 0) {\n"
        "        ivec2 tc = (ivec2(floor(v_uv)) & ~u_twin_mask) | (u_twin_off & u_twin_mask);\n"
        "        vec4 texel;\n"
        "        if (u_is_override == 12) {\n"
        "            o_color = chrome_sample(tc);\n"
        "            return;\n"
        "        }\n"
        "        if (u_is_override == 11) {\n"
        "            vec4 fm = texture(u_tex, v_uv);\n"
        "            float fill_a = fm.r;\n"
        "            float out_a = fm.g * u_font_outline.a;\n"
        "            float cov = max(fill_a, out_a);\n"
        "            if (cov <= 0.004) discard;\n"
        "            vec3 base_col = (u_font_outline.a > 0.5)\n"
        "                ? mix(u_font_outline.rgb, u_font_fill.rgb, clamp(fill_a / max(cov, 0.001), 0.0, 1.0))\n"
        "                : u_font_fill.rgb;\n"
        "            col = (u_raw != 0) ? base_col : clamp(base_col * v_color.rgb * (255.0 / 128.0), 0.0, 1.0);\n"
        "            o_color = vec4(col, cov * u_font_fill.a);\n"
        "            return;\n"
        "        }\n"
        "        if (u_is_override == 3) {\n"
        "            vec4 em = texture(u_tex, v_uv);\n"
        "            vec3 ec = em.rgb * em.a * u_emissive_strength;\n"
        "            if ((ec.r + ec.g + ec.b) <= 0.001) discard;\n"
        "            o_color = vec4(clamp(ec, 0.0, 1.0), 1.0);\n"
        "            return;\n"
        "        } else if (u_is_override == 4) {\n"
        "            texel = vec4(texture(u_tex, v_uv).rgb, 1.0);\n"
        "        } else if (u_is_override == 5) {\n"
        "            texel = texelFetch(u_page_array, ivec3(tc & 255, v_layer), 0);\n"
        "        } else if (u_is_override == 2 || (u_is_override >= 6 && u_is_override <= 10)) {\n"
        "            texel = texture(u_tex, v_uv);\n"
        "        } else if (u_is_override != 0) {\n"
        "            vec2 uv = (vec2(tc & 255) + fract(v_uv)) / 256.0;\n"
        "            texel = texture(u_tex, uv);\n"
        "        } else {\n"
        "            texel = texelFetch(u_tex, tc & 255, 0);\n"
        "        }\n"
        "        if (texel.a == 0.0) discard;\n"
        "        float stp = texel.a;\n"
        "        if ((u_is_override == 8 && u_stp_pass != 0) || (u_is_override >= 9 && u_world_mask != 0)) {\n"
        "            vec2 native_uv = u_is_override == 8 ? v_uv * 256.0 : v_uv * u_world_mask_scale + u_world_mask_offset;\n"
        "            ivec2 p = ivec2(floor(native_uv)) & 255;\n"
        "            stp = u_arena_stp_layer >= 0 ? texelFetch(u_page_array, ivec3(p, u_arena_stp_layer), 0).a\n"
        "                : texelFetch(u_arena_stp_tex, p, 0).a;\n"
        "            if (stp == 0.0) {\n"
        "                if (u_is_override != 10) discard;\n"
        "                stp = 1.0;\n"
        "            }\n"
        "        }\n"
        "        if (u_stp_pass == 1 && stp > 0.75) discard;\n"
        "        if (u_stp_pass == 2 && stp <= 0.75) discard;\n"
        "        if (u_stp_pass == 3 && texel.a < 0.5) discard;\n"
        "        if (u_is_override >= 7 && u_is_override <= 10 && texel.a < 0.5) discard;\n"
        "        if (u_is_override == 6 || u_is_override == 7 || u_is_override == 8) texel.rgb = clamp(texel.rgb / texel.a, 0.0, 1.0);\n"
        "        col = (u_raw != 0) ? texel.rgb : clamp(texel.rgb * v_color.rgb * (255.0 / 128.0), 0.0, 1.0);\n"
        "    } else {\n"
        "        col = v_color.rgb;\n"
        "    }\n"
        "    if (u_bg_light_count > 0 && (u_is_override == 0 || u_is_override == 5 || u_is_override == 7)) {\n"
        "        vec3 bounce = vec3(0.0);\n"
        "        int nlights = min(u_bg_light_count, 8);\n"
        "        for (int i = 0; i < nlights; i++) {\n"
        "            float rad = u_bg_light_radius[i];\n"
        "            if (rad <= 0.0) continue;\n"
        "            float dist = length(u_bg_light_pos[i] - v_vram_pos);\n"
        "            float atten = clamp(1.0 - dist / rad, 0.0, 1.0);\n"
        "            atten = atten * atten;\n"
        "            if (atten <= 0.0) continue;\n"
        "            bounce += u_bg_light_color[i] * atten;\n"
        "        }\n"
        "        col = clamp(col + bounce * (0.25 + 0.75 * col), 0.0, 1.0);\n"
        "    }\n"
        "    o_color = vec4(col, 1.0);\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    if (!vs) return 0;
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!fs) {
        p_glDeleteShader(vs);
        return 0;
    }
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, vs);
    p_glAttachShader(p, fs);
    p_glLinkProgram(p);
    p_glDeleteShader(vs);
    p_glDeleteShader(fs);

    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetProgramInfoLog(p, (GLsizei)sizeof(log), NULL, log);
        port_log("gl_backend: program link failed: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

static GLuint create_wide_wing_program(void) {
    static const char *vs_src =
        "#version 330 core\n"
        "layout(location = 0) in vec3 a_pos;\n"
        "layout(location = 1) in vec2 a_uv;\n"
        "uniform vec2 u_size;\n"
        "out vec2 v_uv;\n"
        "void main() {\n"
        "    gl_Position = vec4(a_pos.x / u_size.x * 2.0 - 1.0, a_pos.y / u_size.y * 2.0 - 1.0, 0.0, 1.0);\n"
        "    v_uv = a_uv;\n"
        "}\n";
    static const char *fs_src =
        "#version 330 core\n"
        "uniform sampler2D u_color_tex;\n"
        "uniform sampler2D u_depth_tex;\n"
        "in vec2 v_uv;\n"
        "out vec4 o_color;\n"
        "void main() {\n"
        "    vec4 c = texture(u_color_tex, v_uv);\n"
        "    if (c.a <= 0.001 && (c.r + c.g + c.b) <= 0.001) discard;\n"
        "    gl_FragDepth = texture(u_depth_tex, v_uv).r;\n"
        "    o_color = c;\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    if (!vs) return 0;
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!fs) {
        p_glDeleteShader(vs);
        return 0;
    }
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, vs);
    p_glAttachShader(p, fs);
    p_glLinkProgram(p);
    p_glDeleteShader(vs);
    p_glDeleteShader(fs);

    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetProgramInfoLog(p, (GLsizei)sizeof(log), NULL, log);
        port_log("gl_backend: wide_wing program link failed: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void destroy_model_bg_fbo(void) {
    if (model_bg_color_rbo && p_glDeleteRenderbuffers) {
        p_glDeleteRenderbuffers(1, &model_bg_color_rbo);
        model_bg_color_rbo = 0;
    }
    if (model_bg_depth_rbo && p_glDeleteRenderbuffers) {
        p_glDeleteRenderbuffers(1, &model_bg_depth_rbo);
        model_bg_depth_rbo = 0;
    }
    if (model_bg_fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, &model_bg_fbo);
        model_bg_fbo = 0;
    }
    model_bg_w = model_bg_h = 0;
    model_bg_valid = 0;
    bg_cam_hist.valid = 0;
}

static int ensure_model_bg_fbo(int w, int h) {
    if (w <= 0 || h <= 0)
        return 0;
    if (model_bg_fbo && model_bg_w == w && model_bg_h == h)
        return 1;
    destroy_model_bg_fbo();

    p_glGenFramebuffers(1, &model_bg_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, model_bg_fbo);

    p_glGenRenderbuffers(1, &model_bg_color_rbo);
    p_glBindRenderbuffer(GL_RENDERBUFFER, model_bg_color_rbo);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, model_bg_color_rbo);

    p_glGenRenderbuffers(1, &model_bg_depth_rbo);
    p_glBindRenderbuffer(GL_RENDERBUFFER, model_bg_depth_rbo);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, model_bg_depth_rbo);

    const GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl_backend: model_bg FBO incomplete (status 0x%x, %dx%d)\n", (unsigned)status, w, h);
        destroy_model_bg_fbo();
        return 0;
    }
    model_bg_w = w;
    model_bg_h = h;
    model_bg_valid = 0;
    return 1;
}

static void destroy_wide16_fbo(void) {
    if (wide16_color_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &wide16_color_tex);
        wide16_color_tex = 0;
    }
    if (wide16_depth_rbo && p_glDeleteRenderbuffers) {
        p_glDeleteRenderbuffers(1, &wide16_depth_rbo);
        wide16_depth_rbo = 0;
    }
    if (wide16_fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, &wide16_fbo);
        wide16_fbo = 0;
    }
    wide16_w = wide16_h = 0;
    wide16_bounds_cache.valid = 0;
    scene_last_field_id = -2;
    scene_last_cam_id = -2;
    scene_field_holdoff = 0;
}

static int ensure_wide16_fbo(int w, int h) {
    if (w <= 0 || h <= 0)
        return 0;
    if (wide16_fbo && wide16_w == w && wide16_h == h)
        return 1;
    destroy_wide16_fbo();

    p_glGenFramebuffers(1, &wide16_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, wide16_fbo);

    p_glGenTextures(1, &wide16_color_tex);
    p_glBindTexture(GL_TEXTURE_2D, wide16_color_tex);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, wide16_color_tex, 0);

    p_glGenRenderbuffers(1, &wide16_depth_rbo);
    p_glBindRenderbuffer(GL_RENDERBUFFER, wide16_depth_rbo);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, wide16_depth_rbo);

    const GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl_backend: wide16 FBO incomplete (status 0x%x, %dx%d)\n", (unsigned)status, w, h);
        destroy_wide16_fbo();
        return 0;
    }
    wide16_w = w;
    wide16_h = h;
    return 1;
}

static void invalidate_fb_sample(void) {
    fb_sample_valid = 0;
    fb_sample_wide_valid = 0;
}

static void destroy_fb_sample_fbos(void) {
    if (fb_sample_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &fb_sample_tex);
        fb_sample_tex = 0;
    }
    if (fb_sample_fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, &fb_sample_fbo);
        fb_sample_fbo = 0;
    }
    fb_sample_w = fb_sample_h = 0;
    if (fb_sample_wide_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &fb_sample_wide_tex);
        fb_sample_wide_tex = 0;
    }
    if (fb_sample_wide_fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, &fb_sample_wide_fbo);
        fb_sample_wide_fbo = 0;
    }
    fb_sample_wide_w = fb_sample_wide_h = 0;
    invalidate_fb_sample();
}

static int ensure_sample_fbo(GLuint *out_fbo, GLuint *out_tex, int *io_w, int *io_h, int w, int h) {
    if (w <= 0 || h <= 0)
        return 0;
    if (*out_fbo && *out_tex && *io_w == w && *io_h == h)
        return 1;
    if (*out_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, out_tex);
        *out_tex = 0;
    }
    if (*out_fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, out_fbo);
        *out_fbo = 0;
    }
    *io_w = *io_h = 0;

    ot_flush_state_reset();
    p_glGenFramebuffers(1, out_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, *out_fbo);
    p_glGenTextures(1, out_tex);
    p_glBindTexture(GL_TEXTURE_2D, *out_tex);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *out_tex, 0);

    const GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl_backend: fb_sample FBO incomplete (status 0x%x, %dx%d)\n", (unsigned)status, w, h);
        destroy_fb_sample_fbos();
        return 0;
    }
    *io_w = w;
    *io_h = h;
    return 1;
}

static void destroy_wide_planes(void) {
    destroy_fb_sample_fbos();
    for (int i = 0; i < 2; i++) {
        WidePlane *wp = &wide_planes[i];
        if (wp->color_tex && p_glDeleteTextures) {
            p_glDeleteTextures(1, &wp->color_tex);
            wp->color_tex = 0;
        }
        if (wp->depth_tex && p_glDeleteTextures) {
            p_glDeleteTextures(1, &wp->depth_tex);
            wp->depth_tex = 0;
        }
        if (wp->fbo && p_glDeleteFramebuffers) {
            p_glDeleteFramebuffers(1, &wp->fbo);
            wp->fbo = 0;
        }
        wp->tex_w = wp->tex_h = 0;
        wp->used = 0;
    }
}

static int ensure_wide_plane_fbo(WidePlane *wp, int w, int h) {
    if (!wp || w <= 0 || h <= 0)
        return 0;
    if (wp->fbo && wp->tex_w == w && wp->tex_h == h)
        return 1;
    if (wp->color_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &wp->color_tex);
        wp->color_tex = 0;
    }
    if (wp->depth_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &wp->depth_tex);
        wp->depth_tex = 0;
    }
    if (wp->fbo && p_glDeleteFramebuffers) {
        p_glDeleteFramebuffers(1, &wp->fbo);
        wp->fbo = 0;
    }
    wp->tex_w = wp->tex_h = 0;

    ot_flush_state_reset();
    p_glGenFramebuffers(1, &wp->fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, wp->fbo);

    p_glGenTextures(1, &wp->color_tex);
    p_glBindTexture(GL_TEXTURE_2D, wp->color_tex);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, wp->color_tex, 0);

    p_glGenTextures(1, &wp->depth_tex);
    p_glBindTexture(GL_TEXTURE_2D, wp->depth_tex);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, w, h, 0,
                   GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, wp->depth_tex, 0);

    const GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl_backend: wide_plane FBO incomplete (status 0x%x, %dx%d)\n", (unsigned)status, w, h);
        destroy_wide_planes();
        return 0;
    }
    wp->tex_w = w;
    wp->tex_h = h;
    return 1;
}

static inline int wide_native_mode(void) {
    if (!initialized || !backend_active || !widescreen_on)
        return 0;
    const int mode = gl_scene_current_mode();
    return (mode == 1 || mode == 2 || mode == 3) ? mode : 0;
}

static WidePlane *wide_plane_get(int fx, int fy, int fw, int fh, int mode) {
    if (fw != 320 || fh < 200 || fh > 240 || (mode != 1 && mode != 2 && mode != 3))
        return NULL;
    const int pmx = (mode == 1) ? WIDE16_FIELD_MARGIN_X : WIDE16_MARGIN_X;
    const int want_w = (fw + 2 * pmx) * fbo_scale;
    const int want_h = fh * fbo_scale;
    for (int i = 0; i < 2; i++) {
        WidePlane *wp = &wide_planes[i];
        if (wp->used && wp->fx == fx && wp->fy == fy && wp->fw == fw && wp->fh == fh &&
            wp->margin_x == pmx && wp->mode == mode && wp->fbo &&
            wp->tex_w == want_w && wp->tex_h == want_h) {
            wp->drawn_gen = ++wide_plane_clock;
            return wp;
        }
    }
    int slot = 0;
    if (!wide_planes[0].used) slot = 0;
    else if (!wide_planes[1].used) slot = 1;
    else slot = (wide_planes[0].drawn_gen <= wide_planes[1].drawn_gen) ? 0 : 1;

    WidePlane *wp = &wide_planes[slot];
    if (!ensure_wide_plane_fbo(wp, want_w, want_h))
        return NULL;
    wp->fx = fx;
    wp->fy = fy;
    wp->fw = fw;
    wp->fh = fh;
    wp->margin_x = pmx;
    wp->mode = mode;
    wp->used = 1;
    wp->drawn_gen = ++wide_plane_clock;

    ot_flush_state_reset();
    p_glBindFramebuffer(GL_FRAMEBUFFER, wp->fbo);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glDepthMask(GL_TRUE);
    p_glStencilMask(0xFF);
    p_glClearColor(0.0f, 0.0f, 0.0f, (mode == 1) ? 0.0f : 1.0f);
    p_glClearDepth(1.0);
    p_glClearStencil(0);
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return wp;
}

static const WidePlane *wide_plane_find(int dx, int dy, int dw, int dh, int mode) {
    for (int i = 0; i < 2; i++) {
        const WidePlane *wp = &wide_planes[i];
        if (wp->used && wp->fbo && wp->fx == dx && wp->fy == dy &&
            wp->fw == dw && wp->fh == dh && wp->mode == mode)
            return wp;
    }
    return NULL;
}

static int wide_plane_scissor(const WidePlane *wp, int ax0, int ay0, int ax1, int ay1,
                              int *wx0, int *wy0, int *wx1, int *wy1) {
    if (!wp) return 0;
    if (ax0 < wp->fx || ay0 < wp->fy || ax1 >= wp->fx + wp->fw || ay1 >= wp->fy + wp->fh)
        return 0;
    const int wide_w = wp->fw + 2 * wp->margin_x;
    *wx0 = (ax0 == wp->fx) ? 0 : (ax0 - wp->fx + wp->margin_x);
    *wx1 = (ax1 == wp->fx + wp->fw - 1) ? (wide_w - 1) : (ax1 - wp->fx + wp->margin_x);
    *wy0 = ay0 - wp->fy;
    *wy1 = ay1 - wp->fy;
    return (*wx1 >= *wx0 && *wy1 >= *wy0);
}

static int resolve_wide_fb_for_area(int ax0, int ay0, int ax1, int ay1, int wmode,
                                    int *fx, int *fy, int *fw, int *fh) {
    psx_gpu_draw_area(fx, fy, fw, fh);
    if (*fw == 320 && *fh >= 200 && *fh <= 240 &&
        ax0 >= *fx && ay0 >= *fy && ax1 < *fx + *fw && ay1 < *fy + *fh) {
        return 1;
    }
    for (int i = 0; i < 2; i++) {
        const WidePlane *wp = &wide_planes[i];
        if (wp->used && wp->mode == wmode &&
            ax0 >= wp->fx && ay0 >= wp->fy &&
            ax1 < wp->fx + wp->fw && ay1 < wp->fy + wp->fh) {
            *fx = wp->fx; *fy = wp->fy; *fw = wp->fw; *fh = wp->fh;
            return 1;
        }
    }
    const int aw = ax1 - ax0 + 1;
    const int ah = ay1 - ay0 + 1;
    if (aw == 320 && ah >= 200 && ah <= 240 && (ax0 == 0 || ax0 == 320) && ay0 == 0) {
        *fx = ax0; *fy = ay0; *fw = aw; *fh = ah;
        return 1;
    }
    *fx = *fy = *fw = *fh = 0;
    return 0;
}

static void destroy_fbo(void) {
    destroy_model_bg_fbo();
    destroy_wide16_fbo();
    destroy_wide_planes();
    destroy_fb_sample_fbos();
    if (fbo_color_tex) {
        p_glDeleteTextures(1, &fbo_color_tex);
        fbo_color_tex = 0;
    }
    if (fbo_depth_stencil_rbo) {
        p_glDeleteRenderbuffers(1, &fbo_depth_stencil_rbo);
        fbo_depth_stencil_rbo = 0;
    }
    if (fbo) {
        p_glDeleteFramebuffers(1, &fbo);
        fbo = 0;
    }
}

static void init_page_array(void) {
    for (int i = 0; i < PAGE_ARRAY_LAYERS; i++)
        page_array_owner[i] = -1;
    page_array_cap = 0;
    page_array_used = 0;
    if (!p_glTexImage3D || !p_glTexSubImage3D || !p_glGetIntegerv)
        return;

    GLint max_layers = 0;
    p_glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &max_layers);
    if (max_layers <= 0)
        return;
    page_array_cap = (max_layers >= PAGE_ARRAY_LAYERS) ? PAGE_ARRAY_LAYERS : max_layers;

    p_glActiveTexture(GL_TEXTURE1);
    p_glGenTextures(1, &page_array_tex);
    p_glBindTexture(GL_TEXTURE_2D_ARRAY, page_array_tex);
    p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 256, 256, page_array_cap,
                   0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    p_glActiveTexture(GL_TEXTURE0);
}

static void destroy_tex_cache(void) {
    if (p_glDeleteTextures) {
        for (int i = 0; i < TEX_GL_SLOTS; i++) {
            if (tex_cache[i].tex) {
                p_glDeleteTextures(1, &tex_cache[i].tex);
            }
        }
        if (page_array_tex) {
            p_glDeleteTextures(1, &page_array_tex);
        }
    }
    page_array_tex = 0;
    page_array_cap = 0;
    page_array_used = 0;
    for (int i = 0; i < PAGE_ARRAY_LAYERS; i++)
        page_array_owner[i] = -1;
    memset(tex_cache, 0, sizeof(tex_cache));
    for (int i = 0; i < TEX_GL_SLOTS; i++)
        tex_cache[i].array_layer = -1;
    tex_lru_clock = 0;
}

static int create_fbo(int scale) {
    destroy_fbo();
    const int fw = VRAM_W * scale;
    const int fh = VRAM_H * scale;

    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);

    p_glGenTextures(1, &fbo_color_tex);
    p_glBindTexture(GL_TEXTURE_2D, fbo_color_tex);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fw, fh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_color_tex, 0);

    p_glGenRenderbuffers(1, &fbo_depth_stencil_rbo);
    p_glBindRenderbuffer(GL_RENDERBUFFER, fbo_depth_stencil_rbo);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, fw, fh);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_depth_stencil_rbo);

    GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl_backend: FBO incomplete (status 0x%x, %dx%d)\n", (unsigned)status, fw, fh);
        p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        destroy_fbo();
        return 0;
    }

    memset(model_pass_done, 0, sizeof(model_pass_done));
    memset(bg_pass_done, 0, sizeof(bg_pass_done));
    p_glViewport(0, 0, fw, fh);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glClearDepth(1.0);
    p_glStencilMask(0xFF);
    p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    p_glClearStencil(0);
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

static inline uint32_t decode_vram_pixel(uint16_t raw) {
    const uint32_t r5 = raw & 31u;
    const uint32_t g5 = (raw >> 5) & 31u;
    const uint32_t b5 = (raw >> 10) & 31u;
    const uint32_t r = (r5 << 3) | (r5 >> 2);
    const uint32_t g = (g5 << 3) | (g5 >> 2);
    const uint32_t b = (b5 << 3) | (b5 >> 2);
    const uint32_t a = (raw == 0u) ? 0u : ((raw & 0x8000u) ? 255u : 128u);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static void decode_vram_page(const TexKey *key, const uint16_t *vram, uint32_t *dst) {
    if (key->depth == 0) {
        uint32_t pal[16];
        const uint16_t *crow = vram + (size_t)(key->clut_y & (VRAM_H - 1)) * VRAM_W;
        for (int i = 0; i < 16; i++) {
            pal[i] = decode_vram_pixel(crow[(key->clut_x + i) & (VRAM_W - 1)]);
        }
        for (int y = 0; y < 256; y++) {
            const uint16_t *srow = vram + (size_t)((key->ty + y) & (VRAM_H - 1)) * VRAM_W;
            uint32_t *drow = dst + (size_t)y * 256u;
            for (int x = 0; x < 64; x++) {
                const uint16_t w = srow[(key->tx + x) & (VRAM_W - 1)];
                drow[x * 4 + 0] = pal[w & 0xFu];
                drow[x * 4 + 1] = pal[(w >> 4) & 0xFu];
                drow[x * 4 + 2] = pal[(w >> 8) & 0xFu];
                drow[x * 4 + 3] = pal[(w >> 12) & 0xFu];
            }
        }
    } else if (key->depth == 1) {
        uint32_t pal[256];
        const uint16_t *crow = vram + (size_t)(key->clut_y & (VRAM_H - 1)) * VRAM_W;
        for (int i = 0; i < 256; i++) {
            pal[i] = decode_vram_pixel(crow[(key->clut_x + i) & (VRAM_W - 1)]);
        }
        for (int y = 0; y < 256; y++) {
            const uint16_t *srow = vram + (size_t)((key->ty + y) & (VRAM_H - 1)) * VRAM_W;
            uint32_t *drow = dst + (size_t)y * 256u;
            for (int x = 0; x < 128; x++) {
                const uint16_t w = srow[(key->tx + x) & (VRAM_W - 1)];
                drow[x * 2 + 0] = pal[w & 0xFFu];
                drow[x * 2 + 1] = pal[(w >> 8) & 0xFFu];
            }
        }
    } else {
        for (int y = 0; y < 256; y++) {
            const uint16_t *srow = vram + (size_t)((key->ty + y) & (VRAM_H - 1)) * VRAM_W;
            uint32_t *drow = dst + (size_t)y * 256u;
            for (int x = 0; x < 256; x++) {
                drow[x] = decode_vram_pixel(srow[(key->tx + x) & (VRAM_W - 1)]);
            }
        }
    }
}

static GLuint get_gl_texture_mode(const Gp0Mode *m, int *out_is_override, int *out_array_layer, int native_only) {
    *out_is_override = 0;
    if (out_array_layer) *out_array_layer = -1;

    TexKey key;
    key.depth = (uint8_t)((m->depth >= 2) ? 2 : m->depth);
    key.tx = (uint16_t)(m->tx & (VRAM_W - 1));
    key.ty = (uint16_t)(m->ty & (VRAM_H - 1));
    if (key.depth == 2) {
        key.clut_x = 0;
        key.clut_y = 0;
    } else {
        key.clut_x = (uint16_t)(m->clut_x & (VRAM_W - 1));
        key.clut_y = (uint16_t)(m->clut_y & (VRAM_H - 1));
    }

    const uint64_t h = tex_hash_lookup(&key, (const uint16_t *)psx_vram);
    native_only = native_only && overrides_enabled && tex_override_dir_exists;
    const uint32_t home = (uint32_t)(h ^ (h >> 32)) & TEX_GL_MASK;
    GlTexSlot *target = NULL;
    GlTexSlot *lru = &tex_cache[home];

    for (uint32_t step = 0; step < TEX_GL_MAX_PROBE; step++) {
        GlTexSlot *s = &tex_cache[(home + step) & TEX_GL_MASK];
        if (s->used && s->hash == h && s->native_only == native_only && (s->tex || s->array_layer >= 0)) {
            s->last_used = ++tex_lru_clock;
            stat_tex_hits++;
            *out_is_override = (int)s->is_override;
            if (s->array_layer >= 0) {
                if (out_array_layer) *out_array_layer = (int)s->array_layer;
                return page_array_tex;
            }
            return s->tex;
        }
        if (!s->used && !target) {
            target = s;
        }
        if (s->last_used < lru->last_used) {
            lru = s;
        }
    }

    if (!target) {
        target = lru;
    }
    const int slot_idx = (int)(target - tex_cache);

    if (target->used) {
        if (active_tile_batch && active_tile_batch->count > 0)
            tile_batch_flush(active_tile_batch);
        else if (batch_count > 0)
            gl_backend_flush();
    }

    int ov_w = 0, ov_h = 0;
    /* CPU-cached decode, or NULL (vanilla page) while the worker is still decoding it. */
    const uint32_t *ov_rgba = native_only ? NULL : tex_ov_get(h, &ov_w, &ov_h);
    const int is_ov = (ov_rgba != NULL);
    if (!is_ov && page_array_tex && page_array_cap > 0 && out_array_layer != NULL) {
        decode_vram_page(&key, (const uint16_t *)psx_vram, tex_decode_buf);
        if (dump_textures_on) {
            dump_texture_png(h, tex_decode_buf);
        }

        int layer = -1;
        if (target->array_layer >= 0) {
            layer = (int)target->array_layer;
        } else {
            for (int l = 0; l < page_array_cap; l++) {
                if (page_array_owner[l] < 0) {
                    layer = l;
                    if (page_array_used < page_array_cap)
                        page_array_used++;
                    break;
                }
            }
            if (layer < 0) {
                int best_layer = 0;
                uint32_t best_lru = UINT32_MAX;
                for (int l = 0; l < page_array_cap; l++) {
                    const int owner = (int)page_array_owner[l];
                    if (owner < 0 || owner >= TEX_GL_SLOTS) {
                        best_layer = l;
                        break;
                    }
                    if (tex_cache[owner].last_used < best_lru) {
                        best_lru = tex_cache[owner].last_used;
                        best_layer = l;
                    }
                }
                if (active_tile_batch && active_tile_batch->count > 0)
                    tile_batch_flush(active_tile_batch);
                else if (batch_count > 0)
                    gl_backend_flush();
                const int old = (int)page_array_owner[best_layer];
                if (old >= 0 && old < TEX_GL_SLOTS) {
                    tex_cache[old].array_layer = -1;
                    if (!tex_cache[old].tex)
                        tex_cache[old].used = 0;
                }
                layer = best_layer;
            }
        }

        if (target->tex) {
            p_glDeleteTextures(1, &target->tex);
            target->tex = 0;
        }

        p_glActiveTexture(GL_TEXTURE1);
        p_glBindTexture(GL_TEXTURE_2D_ARRAY, page_array_tex);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer, 256, 256, 1,
                          GL_RGBA, GL_UNSIGNED_BYTE, tex_decode_buf);
        p_glActiveTexture(GL_TEXTURE0);

        target->hash = h;
        target->tex_w = 256;
        target->tex_h = 256;
        target->is_override = 0;
        target->native_only = native_only;
        target->array_layer = (int16_t)layer;
        target->used = 1;
        target->last_used = ++tex_lru_clock;
        page_array_owner[layer] = (int16_t)slot_idx;
        stat_tex_misses++;
        *out_is_override = 0;
        *out_array_layer = layer;
        return page_array_tex;
    }

    if (target->array_layer >= 0) {
        const int old_layer = (int)target->array_layer;
        if (old_layer < page_array_cap && page_array_owner[old_layer] == (int16_t)slot_idx) {
            page_array_owner[old_layer] = -1;
            if (page_array_used > 0) page_array_used--;
        }
        target->array_layer = -1;
    }

    const int up_w = is_ov ? ov_w : 256;
    const int up_h = is_ov ? ov_h : 256;
    const void *up_pixels = is_ov ? (const void *)ov_rgba : (const void *)tex_decode_buf;
    if (!is_ov) {
        decode_vram_page(&key, (const uint16_t *)psx_vram, tex_decode_buf);
        if (dump_textures_on) {
            dump_texture_png(h, tex_decode_buf);
        }
    }

    p_glActiveTexture(GL_TEXTURE0);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    const GLint filter = is_ov ? GL_LINEAR : GL_NEAREST;
    if (!target->tex) {
        p_glGenTextures(1, &target->tex);
        p_glBindTexture(GL_TEXTURE_2D, target->tex);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, up_w, up_h, 0,
                       GL_RGBA, GL_UNSIGNED_BYTE, up_pixels);
    } else {
        p_glBindTexture(GL_TEXTURE_2D, target->tex);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        if (target->tex_w == up_w && target->tex_h == up_h) {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, up_w, up_h,
                              GL_RGBA, GL_UNSIGNED_BYTE, up_pixels);
        } else {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, up_w, up_h, 0,
                           GL_RGBA, GL_UNSIGNED_BYTE, up_pixels);
        }
    }

    target->hash = h;
    target->tex_w = up_w;
    target->tex_h = up_h;
    target->is_override = (uint8_t)is_ov;
    target->native_only = native_only;
    target->array_layer = -1;
    target->used = 1;
    target->last_used = ++tex_lru_clock;
    stat_tex_misses++;
    if (is_ov) stat_overrides++;
    *out_is_override = is_ov;
    return target->tex;
}

static GLuint get_gl_texture(const Gp0Mode *m, int *out_is_override, int *out_array_layer) {
    return get_gl_texture_mode(m, out_is_override, out_array_layer, 0);
}

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static void invalidate_model_pass_rect(int x0, int y0, int x1, int y1) {
    for (int i = 0; i < 2; i++) {
        if (model_pass_done[i].valid &&
            model_pass_done[i].dx >= x0 && model_pass_done[i].dx <= x1 &&
            model_pass_done[i].dy >= y0 && model_pass_done[i].dy <= y1) {
            model_pass_done[i].valid = 0;
        }
        if (bg_pass_done[i].valid &&
            bg_pass_done[i].dx >= x0 && bg_pass_done[i].dx <= x1 &&
            bg_pass_done[i].dy >= y0 && bg_pass_done[i].dy <= y1) {
            bg_pass_done[i].valid = 0;
        }
    }
    if (model_bg_valid &&
        model_bg_dx >= x0 && model_bg_dx <= x1 &&
        model_bg_dy >= y0 && model_bg_dy <= y1) {
        model_bg_valid = 0;
    }
}

/* ---- Field background layer dumper & HD PNG override loader ------------ */

static void bg_dump_clear_layers(void) {
    for (int i = 0; i < bg_dump_layer_count; i++) {
        free(bg_dump_layers[i].rgba);
        bg_dump_layers[i].rgba = NULL;
    }
    bg_dump_layer_count = 0;
    bg_dump_overflow_tiles = 0;
    bg_dump_w = 0;
    bg_dump_h = 0;
}

static void bg_ov_clear_layers(void) {
    bg_ov_layers = NULL;
    bg_ov_keys = NULL;
    bg_ov_overlay_tiles = NULL;
    bg_ov_layer_count = 0;
    bg_ov_field = -1;
    bg_ov_camera_id = -1;
    bg_ov_has_dump_ofs = 0;
    bg_ov_dump_ofx = 0;
    bg_ov_dump_ofy = 0;
    memset(bg_pass_done, 0, sizeof(bg_pass_done));
}

static int bg_cmp_dump_layer(const void *a, const void *b) {
    const BgDumpLayer *la = (const BgDumpLayer *)a;
    const BgDumpLayer *lb = (const BgDumpLayer *)b;
    if (la->ot_slot != lb->ot_slot)
        return (lb->ot_slot > la->ot_slot) ? 1 : -1; /* back-to-front */
    if (la->semi != lb->semi)
        return la->semi - lb->semi;
    return la->abr - lb->abr;
}

static int bg_cmp_ov_layer(const void *a, const void *b) {
    const BgOverrideLayer *la = (const BgOverrideLayer *)a;
    const BgOverrideLayer *lb = (const BgOverrideLayer *)b;
    if (la->ot_slot != lb->ot_slot)
        return (lb->ot_slot > la->ot_slot) ? 1 : -1; /* back-to-front */
    if ((la->tex != 0) != (lb->tex != 0))
        return (la->tex != 0) ? -1 : 1; /* base-textured before emissive-only */
    if (la->semi != lb->semi)
        return la->semi - lb->semi;
    if (la->abr != lb->abr)
        return la->abr - lb->abr;
    return (la->index > lb->index) - (la->index < lb->index);
}

static int bg_override_has_layer(uint32_t ot_slot, int semi, int abr) {
    if (bg_ov_overlay_tiles || bg_ov_layer_count <= 0 || bg_ov_field < 0 ||
        gl_scene_current_field_id() != bg_ov_field)
        return 0;
    if (bg_ov_camera_id >= 0 && gl_scene_current_bg_camera_id() != bg_ov_camera_id)
        return 0;
    return ot_slot < 4096 && (bg_ov_keys[ot_slot] & (1u << (semi * 4 + abr)));
}

/* Mod worker thread: disk read + GDI+ decode + BGRA->RGBA swizzle. Returns heap RGBA8 (caller frees) or NULL. */
static uint8_t *decode_bg_png(const char *path, int skip_w, int skip_h, int premultiply,
                              int *out_w, int *out_h, int *out_skipped) {
    if (out_skipped) *out_skipped = 0;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    if (!ensure_gdiplus())
        return 0;

    WCHAR wpath[260];
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, 260))
        return 0;

    void *bmp = NULL;
    if (p_GdipCreateBitmapFromFile(wpath, &bmp) != 0 || !bmp)
        return 0;

    UINT w = 0, h = 0;
    if (p_GdipGetImageWidth(bmp, &w) != 0 || p_GdipGetImageHeight(bmp, &h) != 0 ||
        w == 0 || h == 0 || w > 4096 || h > 4096) {
        p_GdipDisposeImage(bmp);
        return 0;
    }

    /* Skip untouched dumps whose dimensions still match the vanilla layer. */
    if (skip_w > 0 && skip_h > 0 && (int)w == skip_w && (int)h == skip_h) {
        p_GdipDisposeImage(bmp);
        if (out_skipped) *out_skipped = 1;
        return 0;
    }

    GpRect rect = { 0, 0, (INT)w, (INT)h };
    GpBitmapData bd;
    memset(&bd, 0, sizeof(bd));
    if (p_GdipBitmapLockBits(bmp, &rect, 1u, 0x26200A, &bd) != 0 || !bd.Scan0) {
        p_GdipDisposeImage(bmp);
        return 0;
    }

    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) {
        p_GdipBitmapUnlockBits(bmp, &bd);
        p_GdipDisposeImage(bmp);
        return 0;
    }

    for (UINT y = 0; y < h; y++) {
        const uint8_t *srow = (const uint8_t *)bd.Scan0 + (ptrdiff_t)y * (ptrdiff_t)bd.Stride;
        uint8_t *drow = rgba + (size_t)y * (size_t)w * 4u;
        for (UINT x = 0; x < w; x++) {
            const uint8_t *src = srow + x * 4u;
            uint8_t *dst = drow + x * 4u;
            const unsigned a = src[3];
            if (premultiply && a != 255) {
                /* Filter coverage and color together; the shader recovers straight RGB. */
                dst[0] = (uint8_t)((src[2] * a + 127) / 255);
                dst[1] = (uint8_t)((src[1] * a + 127) / 255);
                dst[2] = (uint8_t)((src[0] * a + 127) / 255);
            } else {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
            }
            dst[3] = (uint8_t)a;
        }
    }

    p_GdipBitmapUnlockBits(bmp, &bd);
    p_GdipDisposeImage(bmp);
    if (out_w) *out_w = (int)w;
    if (out_h) *out_h = (int)h;
    return rgba;
}

/* Main thread: the only GL work left for a decoded background layer. */
enum { BG_MIP_LEVELS = 2, BG_MIP_ATLAS_PAD = 1 << BG_MIP_LEVELS };

static size_t bg_mip_bytes(int w, int h) {
    size_t bytes = 0;
    for (int level = 0; level < BG_MIP_LEVELS && (w > 1 || h > 1); level++) {
        if (w > 1) w /= 2;
        if (h > 1) h /= 2;
        bytes += (size_t)w * h * 4;
    }
    return bytes;
}

static GLuint upload_bg_rgba(const uint8_t *rgba, int w, int h, int mipmapped) {
    if (!rgba || w <= 0 || h <= 0)
        return 0;
    GLuint tex = 0;
    p_glGenTextures(1, &tex);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const int mipmaps = mipmapped && p_glGenerateMipmap;
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (mipmaps) {
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, BG_MIP_LEVELS);
        p_glGenerateMipmap(GL_TEXTURE_2D);
    }
    p_glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

typedef struct {
    GLuint texture;
    ModJob *pending;
    int checked;
} UiSpriteTexture;

typedef struct {
    ModJob base;
    UiSpriteTexture *entry;
    char image[MOD_REGISTRY_PATH_SIZE], rect[MOD_REGISTRY_PATH_SIZE];
    uint8_t *pixels;
    int width, height;
} UiSpriteJob;

static UiSpriteTexture ui_portraits[FF9_UI_FACE_COUNT], ui_icons[FF9_UI_ICON_LIMIT],
                       ui_quadmist[FF9_UI_QM_COUNT];

static void ui_sprite_job_run(ModJob *base) {
    UiSpriteJob *job = (UiSpriteJob *)base;
    int w, h;
    uint8_t *image = decode_bg_png(job->image, 0, 0, 0, &w, &h, NULL);
    if (!image)
        return;
    if (!job->rect[0]) {
        if (w <= 2048 && h <= 2048) {
            job->pixels = image;
            job->width = w;
            job->height = h;
            return;
        }
        free(image);
        return;
    }

    FILE *f = fopen(job->rect, "r");
    unsigned x, y, sw, sh, left, right, top, bottom;
    char extra;
    int fields = f ? fscanf(f, "%u %u %u %u %u %u %u %u %c",
                           &x, &y, &sw, &sh, &left, &right, &top, &bottom, &extra) : 0;
    if (f)
        fclose(f);
    if (fields == 8 && x < (unsigned)w && y < (unsigned)h && sw && sh &&
        sw <= (unsigned)w - x && sh <= (unsigned)h - y &&
        sw <= 512 && sh <= 512 && left <= 512 && right <= 512 && top <= 512 && bottom <= 512 &&
        left + sw + right <= 512 && top + sh + bottom <= 512) {
        job->width = left + sw + right;
        job->height = top + sh + bottom;
        size_t stride = (size_t)job->width * 4;
        job->pixels = calloc(job->height, stride);
        if (job->pixels) {
            for (unsigned row = 0; row < sh; row++)
                memcpy(job->pixels + (row + top) * stride + left * 4,
                       image + ((size_t)(y + row) * w + x) * 4, sw * 4);
        }
    }
    free(image);
}

static void ui_sprite_job_discard(ModJob *base) {
    UiSpriteJob *job = (UiSpriteJob *)base;
    if (job->entry->pending == base)
        job->entry->pending = NULL;
    free(job->pixels);
    free(job);
}

static void ui_sprite_job_complete(ModJob *base) {
    UiSpriteJob *job = (UiSpriteJob *)base;
    if (job->entry->pending == base) {
        gl_backend_flush();
        job->entry->texture = upload_bg_rgba(job->pixels, job->width, job->height, 0);
        if (!job->entry->texture)
            port_log("UI sprites: could not load %s\n", job->image);
    }
    ui_sprite_job_discard(base);
}

static GLuint ui_sprite_texture(const UiSpritePacket *tag) {
    if (!tag || !backend_active || !overrides_enabled || !hd_ui_enabled || !ui_sprite_paths)
        return 0;
    const char *folder;
    UiSpriteTexture *entry;
    if (tag->category == FF9_UI_PORTRAIT) {
        folder = "portraits";
        entry = &ui_portraits[tag->id];
    } else if (tag->category == FF9_UI_QUADMIST) {
        folder = "quadmist";
        entry = &ui_quadmist[tag->id];
    } else {
        folder = "icons";
        entry = &ui_icons[tag->id];
    }
    if (entry->checked)
        return entry->texture;
    char name[24];
    if (!ff9_ui_sprite_name(tag->category, tag->id, name))
        return 0;
    UiSpriteJob *job = calloc(1, sizeof(*job));
    if (!job)
        return 0;
    entry->checked = 1;
    if (!mod_registry_resolve_ui(folder, name, job->image, job->rect)) {
        free(job);
        return 0;
    }
    job->entry = entry;
    job->base.run = ui_sprite_job_run;
    job->base.complete = ui_sprite_job_complete;
    job->base.discard = ui_sprite_job_discard;
    entry->pending = &job->base;
    mod_worker_submit(&job->base, 1);
    return 0;
}

enum {
    HD_FONT_HASH_SIZE = 512,
    HD_FONT_HASH_MASK = HD_FONT_HASH_SIZE - 1,
    HD_UI_FONT_HASH_SIZE = 1024,
    HD_UI_FONT_HASH_MASK = HD_UI_FONT_HASH_SIZE - 1
};

typedef struct {
    uint32_t key;        /* ((clut_row & 1u) << 16) | ((ps1_v & 0xFFu) << 8) | (ps1_u & 0xFFu) */
    uint8_t valid;
    uint8_t ps1_w;
    float u0, v0, u1, v1;
} HdFontGlyph;

typedef struct {
    uint32_t key;        /* ((clut_row & 3u) << 16) | ((ps1_v & 0xFFu) << 8) | (ps1_u & 0xFFu) */
    uint8_t valid;
    uint8_t ps1_w, ps1_h;
    uint8_t fill_idx, outline_idx;
    float u0, v0, u1, v1;
} HdUiFontGlyph;

typedef struct {
    GLuint texture;
    HdFontGlyph *glyphs;
    GLuint ui_texture;
    HdUiFontGlyph *ui_glyphs;
    ModJob *pending;
    int checked;
} HdFontState;

typedef struct {
    ModJob base;
    char atlas_path[MOD_REGISTRY_PATH_SIZE];
    char metrics_path[MOD_REGISTRY_PATH_SIZE];
    uint8_t *pixels;
    int width, height;
    HdFontGlyph *glyphs;
    int glyph_count;
    char ui_atlas_path[MOD_REGISTRY_PATH_SIZE];
    char ui_metrics_path[MOD_REGISTRY_PATH_SIZE];
    uint8_t *ui_pixels;
    int ui_width, ui_height;
    HdUiFontGlyph *ui_glyphs;
    int ui_glyph_count;
} HdFontJob;

static HdFontState hd_font;

static void hd_font_load_ui_digits(HdFontJob *job) {
    if (!job->ui_atlas_path[0] || !job->ui_metrics_path[0])
        return;

    int w = 0, h = 0;
    uint8_t *image = decode_bg_png(job->ui_atlas_path, 0, 0, 0, &w, &h, NULL);
    if (!image || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        free(image);
        return;
    }

    FILE *f = fopen(job->ui_metrics_path, "r");
    if (!f) {
        free(image);
        return;
    }

    HdUiFontGlyph *tbl = calloc(HD_UI_FONT_HASH_SIZE, sizeof(*tbl));
    if (!tbl) {
        fclose(f);
        free(image);
        return;
    }

    char line[256];
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\r' || line[0] == '\n' ||
            strncmp(line, "name", 4) == 0)
            continue;
        unsigned ps1_u, ps1_v, ps1_w, ps1_h, clut_row, fill_idx, outline_idx;
        unsigned atlas_u, atlas_v, atlas_w, atlas_h;
        if (sscanf(line, "%*s %u %u %u %u %u %u %u %u %u %u %u",
                   &ps1_u, &ps1_v, &ps1_w, &ps1_h,
                   &clut_row, &fill_idx, &outline_idx,
                   &atlas_u, &atlas_v, &atlas_w, &atlas_h) != 11)
            continue;
        if (atlas_w == 0 || atlas_h == 0 || ps1_w == 0 || ps1_h == 0)
            continue;
        if (ps1_u >= 256 || ps1_v >= 256 || ps1_w > 64 || ps1_h > 32 ||
            clut_row > 2 || fill_idx >= 16 || outline_idx >= 16 ||
            atlas_u >= (unsigned)w || atlas_v >= (unsigned)h ||
            atlas_w > (unsigned)w - atlas_u || atlas_h > (unsigned)h - atlas_v)
            continue;

        const uint32_t key = (clut_row << 16) | (ps1_v << 8) | ps1_u;
        uint32_t slot = ((key * 2654435761u) >> 22) & HD_UI_FONT_HASH_MASK;
        for (uint32_t probe = 0; probe < HD_UI_FONT_HASH_SIZE; probe++) {
            HdUiFontGlyph *g = &tbl[slot];
            if (!g->valid || g->key == key) {
                if (!g->valid)
                    count++;
                g->key = key;
                g->valid = 1;
                g->ps1_w = (uint8_t)ps1_w;
                g->ps1_h = (uint8_t)ps1_h;
                g->fill_idx = (uint8_t)fill_idx;
                g->outline_idx = (uint8_t)outline_idx;
                g->u0 = (float)atlas_u / (float)w;
                g->v0 = (float)atlas_v / (float)h;
                g->u1 = (float)(atlas_u + atlas_w) / (float)w;
                g->v1 = (float)(atlas_v + atlas_h) / (float)h;
                break;
            }
            slot = (slot + 1u) & HD_UI_FONT_HASH_MASK;
        }
    }
    fclose(f);

    if (count > 0) {
        job->ui_pixels = image;
        job->ui_width = w;
        job->ui_height = h;
        job->ui_glyphs = tbl;
        job->ui_glyph_count = count;
    } else {
        free(tbl);
        free(image);
    }
}

static void hd_font_job_run(ModJob *base) {
    HdFontJob *job = (HdFontJob *)base;
    if (job->atlas_path[0] && job->metrics_path[0]) {
        int w = 0, h = 0;
        uint8_t *image = decode_bg_png(job->atlas_path, 0, 0, 0, &w, &h, NULL);
        if (image && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            FILE *f = fopen(job->metrics_path, "r");
            HdFontGlyph *tbl = f ? calloc(HD_FONT_HASH_SIZE, sizeof(*tbl)) : NULL;
            if (f && tbl) {
                char line[256];
                int count = 0;
                while (fgets(line, sizeof(line), f)) {
                    if (line[0] == '#' || line[0] == '\r' || line[0] == '\n' ||
                        strncmp(line, "code", 4) == 0)
                        continue;
                    unsigned ps1_u, ps1_v, ps1_clut_row, atlas_u, atlas_v, atlas_w, atlas_h, ps1_w;
                    if (sscanf(line, "%*s %u %u %u %u %u %u %u %u",
                               &ps1_u, &ps1_v, &ps1_clut_row,
                               &atlas_u, &atlas_v, &atlas_w, &atlas_h, &ps1_w) != 8)
                        continue;
                    /* Skip zero-width dummy/space entries so they never collide with real glyphs. */
                    if (atlas_w == 0 || atlas_h == 0 || ps1_w == 0)
                        continue;
                    if (ps1_u >= 256 || ps1_v >= 256 || ps1_clut_row > 1 || ps1_w > 16 ||
                        atlas_u >= (unsigned)w || atlas_v >= (unsigned)h ||
                        atlas_w > (unsigned)w - atlas_u || atlas_h > (unsigned)h - atlas_v)
                        continue;

                    const uint32_t key = (ps1_clut_row << 16) | (ps1_v << 8) | ps1_u;
                    uint32_t slot = ((key * 2654435761u) >> 23) & HD_FONT_HASH_MASK;
                    for (uint32_t probe = 0; probe < HD_FONT_HASH_SIZE; probe++) {
                        HdFontGlyph *g = &tbl[slot];
                        if (!g->valid || g->key == key) {
                            if (!g->valid)
                                count++;
                            g->key = key;
                            g->valid = 1;
                            g->ps1_w = (uint8_t)ps1_w;
                            g->u0 = (float)atlas_u / (float)w;
                            g->v0 = (float)atlas_v / (float)h;
                            g->u1 = (float)(atlas_u + atlas_w) / (float)w;
                            g->v1 = (float)(atlas_v + atlas_h) / (float)h;
                            break;
                        }
                        slot = (slot + 1u) & HD_FONT_HASH_MASK;
                    }
                }
                fclose(f);
                f = NULL;

                if (count > 0) {
                    job->pixels = image;
                    job->width = w;
                    job->height = h;
                    job->glyphs = tbl;
                    job->glyph_count = count;
                    image = NULL;
                    tbl = NULL;
                }
            }
            if (f) fclose(f);
            free(tbl);
        }
        free(image);
    }

    hd_font_load_ui_digits(job);
}

static void hd_font_job_discard(ModJob *base) {
    HdFontJob *job = (HdFontJob *)base;
    if (hd_font.pending == base)
        hd_font.pending = NULL;
    free(job->pixels);
    free(job->glyphs);
    free(job->ui_pixels);
    free(job->ui_glyphs);
    free(job);
}

static void hd_font_job_complete(ModJob *base) {
    HdFontJob *job = (HdFontJob *)base;
    if (hd_font.pending == base &&
        ((job->pixels && job->glyphs) || (job->ui_pixels && job->ui_glyphs))) {
        gl_backend_flush();
        if (job->pixels && job->glyphs) {
            GLuint tex = upload_bg_rgba(job->pixels, job->width, job->height, 0);
            if (tex) {
                hd_font.texture = tex;
                hd_font.glyphs = job->glyphs;
                job->glyphs = NULL;
                port_log("HD font: loaded %dx%d atlas (%d glyphs)\n",
                         job->width, job->height, job->glyph_count);
            } else {
                port_log("HD font: could not upload %s\n", job->atlas_path);
            }
        }
        if (job->ui_pixels && job->ui_glyphs) {
            GLuint tex = upload_bg_rgba(job->ui_pixels, job->ui_width, job->ui_height, 0);
            if (tex) {
                hd_font.ui_texture = tex;
                hd_font.ui_glyphs = job->ui_glyphs;
                job->ui_glyphs = NULL;
                port_log("HD UI font: loaded %dx%d atlas (%d glyphs)\n",
                         job->ui_width, job->ui_height, job->ui_glyph_count);
            } else {
                port_log("HD UI font: could not upload %s\n", job->ui_atlas_path);
            }
        }
    }
    hd_font_job_discard(base);
}

static int hd_font_ensure_loaded(void) {
    if (!backend_active || !overrides_enabled || !hd_ui_enabled || !ui_sprite_paths)
        return 0;
    if (!hd_font.checked) {
        hd_font.checked = 1;
        HdFontJob *job = calloc(1, sizeof(*job));
        if (!job)
            return 0;
        const int have_font =
            mod_registry_resolve("ui/font/font_atlas.png", job->atlas_path, sizeof(job->atlas_path)) &&
            mod_registry_resolve("ui/font/font_metrics.tsv", job->metrics_path, sizeof(job->metrics_path));
        if (!have_font) {
            job->atlas_path[0] = '\0';
            job->metrics_path[0] = '\0';
        }
        const int have_ui =
            mod_registry_resolve("ui/font/ui_digits_atlas.png", job->ui_atlas_path, sizeof(job->ui_atlas_path)) &&
            mod_registry_resolve("ui/font/ui_digits_metrics.tsv", job->ui_metrics_path, sizeof(job->ui_metrics_path));
        if (!have_ui) {
            job->ui_atlas_path[0] = '\0';
            job->ui_metrics_path[0] = '\0';
        }
        if (!have_font && !have_ui) {
            free(job);
            return 0;
        }
        job->base.run = hd_font_job_run;
        job->base.complete = hd_font_job_complete;
        job->base.discard = hd_font_job_discard;
        hd_font.pending = &job->base;
        mod_worker_submit(&job->base, 1);
        return 0;
    }
    return 1;
}

static const HdFontGlyph *hd_font_lookup(int u, int v, int clut_row, int ps1_w) {
    if (!hd_font_ensure_loaded() || !hd_font.texture || !hd_font.glyphs)
        return NULL;

    const uint32_t key = ((uint32_t)(clut_row & 1) << 16) |
                         ((uint32_t)(v & 0xFF) << 8) |
                         (uint32_t)(u & 0xFF);
    uint32_t slot = ((key * 2654435761u) >> 23) & HD_FONT_HASH_MASK;
    for (uint32_t probe = 0; probe < HD_FONT_HASH_SIZE; probe++) {
        const HdFontGlyph *g = &hd_font.glyphs[slot];
        if (!g->valid)
            return NULL;
        if (g->key == key)
            return (int)g->ps1_w == ps1_w ? g : NULL;
        slot = (slot + 1u) & HD_FONT_HASH_MASK;
    }
    return NULL;
}

static const HdUiFontGlyph *hd_ui_font_lookup(int u, int v, int clut_row, int ps1_w, int ps1_h) {
    if (!hd_font_ensure_loaded() || !hd_font.ui_texture || !hd_font.ui_glyphs)
        return NULL;

    const uint32_t key = ((uint32_t)(clut_row & 3) << 16) |
                         ((uint32_t)(v & 0xFF) << 8) |
                         (uint32_t)(u & 0xFF);
    uint32_t slot = ((key * 2654435761u) >> 22) & HD_UI_FONT_HASH_MASK;
    for (uint32_t probe = 0; probe < HD_UI_FONT_HASH_SIZE; probe++) {
        const HdUiFontGlyph *g = &hd_font.ui_glyphs[slot];
        if (!g->valid)
            return NULL;
        if (g->key == key)
            return ((int)g->ps1_w == ps1_w && (int)g->ps1_h == ps1_h) ? g : NULL;
        slot = (slot + 1u) & HD_UI_FONT_HASH_MASK;
    }
    return NULL;
}

typedef struct {
    int x, y;
} UiChromeOrigin;

static struct {
    GLuint texture;
    ModJob *pending;
    int checked;
    UiChromeOrigin origin[UI_CHROME_PATCH_COUNT];
} ui_chrome;

typedef struct {
    ModJob base;
    char atlas_path[MOD_REGISTRY_PATH_SIZE];
    char rects_path[MOD_REGISTRY_PATH_SIZE];
    uint8_t *pixels;
    UiChromeOrigin origin[UI_CHROME_PATCH_COUNT];
} UiChromeJob;

static int ui_chrome_read_rects(UiChromeJob *job) {
    FILE *f = fopen(job->rects_path, "r");
    if (!f) return 0;
    char line[160];
    int ok = fgets(line, sizeof(line), f) != NULL;
    if (ok) {
        line[strcspn(line, "\r\n")] = '\0';
        ok = !strcmp(line, FF9_UI_CHROME_TSV);
    }
    int count = 0;
    while (ok && fgets(line, sizeof(line), f)) {
        unsigned u, v, w, h, x, y, aw, ah;
        char extra;
        if (sscanf(line, "%u %u %u %u %u %u %u %u %c", &u, &v, &w, &h, &x, &y, &aw, &ah, &extra) != 8) {
            ok = 0;
            break;
        }
        int i;
        for (i = 0; i < UI_CHROME_PATCH_COUNT; i++) {
            const UiChromePatch *p = &ff9_ui_chrome_patches[i];
            if (u == p->u && v == p->v && w == p->w && h == p->h)
                break;
        }
        if (i == UI_CHROME_PATCH_COUNT || job->origin[i].x ||
            aw != w * UI_CHROME_SCALE || ah != h * UI_CHROME_SCALE ||
            x < UI_CHROME_PAD || y < UI_CHROME_PAD ||
            x > UI_CHROME_ATLAS_SIZE - UI_CHROME_PAD - aw ||
            y > UI_CHROME_ATLAS_SIZE - UI_CHROME_PAD - ah) {
            ok = 0;
            break;
        }
        job->origin[i] = (UiChromeOrigin){(int)x, (int)y};
        count++;
    }
    ok = ok && !ferror(f) && count == UI_CHROME_PATCH_COUNT;
    fclose(f);
    return ok;
}

static void ui_chrome_job_run(ModJob *base) {
    UiChromeJob *job = (UiChromeJob *)base;
    if (!ui_chrome_read_rects(job)) return;
    int w, h;
    uint8_t *pixels = decode_bg_png(job->atlas_path, 0, 0, 0, &w, &h, NULL);
    if (!pixels) return;
    if (w == UI_CHROME_ATLAS_SIZE && h == UI_CHROME_ATLAS_SIZE) {
        for (size_t i = 0; i < (size_t)w * h * 4; i += 4) {
            if (pixels[i + 3] && (pixels[i] > 15 || pixels[i + 1] > 15)) {
                free(pixels);
                return;
            }
        }
        job->pixels = pixels;
    } else {
        free(pixels);
    }
}

static void ui_chrome_job_discard(ModJob *base) {
    UiChromeJob *job = (UiChromeJob *)base;
    if (ui_chrome.pending == base)
        ui_chrome.pending = NULL;
    free(job->pixels);
    free(job);
}

static void ui_chrome_job_complete(ModJob *base) {
    UiChromeJob *job = (UiChromeJob *)base;
    if (ui_chrome.pending == base && job->pixels) {
        gl_backend_flush();
        ui_chrome.texture = upload_bg_rgba(job->pixels, UI_CHROME_ATLAS_SIZE, UI_CHROME_ATLAS_SIZE, 0);
        if (ui_chrome.texture)
            memcpy(ui_chrome.origin, job->origin, sizeof(ui_chrome.origin));
    }
    ui_chrome_job_discard(base);
}

static GLuint ui_chrome_texture(void) {
    if (!backend_active || !overrides_enabled || !hd_ui_enabled || !ui_sprite_paths)
        return 0;
    if (ui_chrome.checked)
        return ui_chrome.texture;
    ui_chrome.checked = 1;

    UiChromeJob *job = calloc(1, sizeof(*job));
    if (!job) return 0;
    if (!mod_registry_resolve(FF9_UI_CHROME_ATLAS, job->atlas_path, sizeof(job->atlas_path)) ||
        !mod_registry_resolve(FF9_UI_CHROME_RECTS, job->rects_path, sizeof(job->rects_path))) {
        free(job);
        return 0;
    }
    /* Atlas and coordinates must come from the same mod. */
    size_t dir_len = (size_t)(strrchr(job->atlas_path, '/') - job->atlas_path);
    if ((size_t)(strrchr(job->rects_path, '/') - job->rects_path) != dir_len ||
        _strnicmp(job->atlas_path, job->rects_path, dir_len)) {
        free(job);
        return 0;
    }

    job->base.run = ui_chrome_job_run;
    job->base.complete = ui_chrome_job_complete;
    job->base.discard = ui_chrome_job_discard;
    ui_chrome.pending = &job->base;
    mod_worker_submit(&job->base, 1);
    return 0;
}

void gl_backend_reload_ui_sprites(void) {
    gl_backend_flush();
    for (int i = 0; i < FF9_UI_FACE_COUNT + FF9_UI_ICON_LIMIT + FF9_UI_QM_COUNT; i++) {
        UiSpriteTexture *entry = i < FF9_UI_FACE_COUNT
            ? &ui_portraits[i]
            : i < FF9_UI_FACE_COUNT + FF9_UI_ICON_LIMIT
                ? &ui_icons[i - FF9_UI_FACE_COUNT]
                : &ui_quadmist[i - FF9_UI_FACE_COUNT - FF9_UI_ICON_LIMIT];
        if (entry->texture)
            p_glDeleteTextures(1, &entry->texture);
        memset(entry, 0, sizeof(*entry));
    }
    if (hd_font.texture)
        p_glDeleteTextures(1, &hd_font.texture);
    free(hd_font.glyphs);
    if (hd_font.ui_texture)
        p_glDeleteTextures(1, &hd_font.ui_texture);
    free(hd_font.ui_glyphs);
    memset(&hd_font, 0, sizeof(hd_font));
    if (ui_chrome.texture)
        p_glDeleteTextures(1, &ui_chrome.texture);
    memset(&ui_chrome, 0, sizeof(ui_chrome));
}

enum { MODEL_TEX_SLOTS = 160, MODEL_TEX_BUDGET = 256 * 1024 * 1024 };
typedef struct {
    uint16_t clut;
    uint8_t depth;
    uint16_t x, y, width, height, atlas_x, atlas_y;
    uint8_t scale_x, datasets;
} WorldAtlasTile;

#include "world_texture_layout.h"

typedef struct {
    uint32_t key, age;
    ModJob *pending;
    GLuint texture;
    int width, height;
    int pixel_width, pixel_height;
    size_t bytes;
} ModelTexture;
typedef struct {
    ModJob job;
    ModelTexture *entry;
    char path[MOD_REGISTRY_PATH_SIZE];
    uint8_t *rgba;
    int width, height;
    ModelTim tim;
    int arena, world, world_width_step, normalized_height;
    int expected_width, expected_height;
} ModelTextureJob;

/* Battle body IDs that share Steam's texture pages. Slots are in TIM order. */
static const struct {
    uint16_t model, source;
    uint8_t slot[2];
} battle_body_aliases[] = {
    {281, 185, {1, 0}}, {283, 185, {1, 0}}, {284, 443, {0, 1}},
    {285, 668, {0, 1}}, {286, 5489, {0, 1}}, {287, 185, {2, 0}},
    {288, 185, {2, 0}}, {289, 273, {0, 1}}, {290, 192, {0, 1}},
    {291, 443, {0, 1}}, {444, 509, {0, 1}}, {580, 581, {0, 1}},
    {582, 583, {2, 1}}, {601, 583, {2, 1}}, {602, 583, {0, 1}},
    {644, 645, {0, 1}}, {655, 658, {0, 1}}, {5414, 668, {0, 1}},
};

static ModelTexture model_textures[MODEL_TEX_SLOTS];
static uint32_t model_texture_age;
static size_t model_texture_bytes;

static void discard_model_texture(ModelTexture *entry) {
    if (entry->texture) {
        gl_backend_flush();
        p_glDeleteTextures(1, &entry->texture);
        model_texture_bytes -= entry->bytes;
    }
    memset(entry, 0, sizeof(*entry));
}

static ModelTexture *oldest_model_texture(const ModelTexture *keep) {
    ModelTexture *oldest = NULL;
    for (int i = 0; i < MODEL_TEX_SLOTS; i++) {
        ModelTexture *entry = &model_textures[i];
        if (entry != keep && !entry->pending && (!oldest || entry->age < oldest->age))
            oldest = entry;
    }
    return oldest;
}

static void model_texture_clear(void) {
    for (int i = 0; i < MODEL_TEX_SLOTS; i++)
        discard_model_texture(&model_textures[i]);
}

static void model_texture_job_run(ModJob *base) {
    ModelTextureJob *job = (ModelTextureJob *)base;
    job->rgba = decode_bg_png(job->path, 0, 0, !job->world, &job->width, &job->height, NULL);
}

static void model_texture_job_discard(ModJob *base) {
    ModelTextureJob *job = (ModelTextureJob *)base;
    free(job->rgba);
    free(job);
}

static int model_texture_layout_matches(const ModelTextureJob *job, int scale) {
    int count = 0, error = 0;
    for (int y = 2; y < job->tim.height; y += 8) {
        int row = job->normalized_height ? (2 * y + 1) * job->height / (2 * job->tim.height)
                                         : y * scale + scale / 2;
        for (int x = 2; x < job->tim.width; x += 8) {
            const uint8_t *p = job->rgba + ((size_t)row * job->width +
                                           x * scale + scale / 2) * 4;
            const unsigned short v = job->tim.samples[count++];
            if (!v) {
                error += p[3] > 192 ? 70 : 0;
                continue;
            }
            if (p[3] < 64) {
                error += 100;
                continue;
            }
            for (int c = 0; c < 3; c++)
                error += abs(p[c] * 255 / p[3] - ((v >> (c * 5)) & 31) * 255 / 31) / 3;
        }
    }
    return count && error <= count * 42;
}

static void model_texture_job_complete(ModJob *base) {
    ModelTextureJob *job = (ModelTextureJob *)base;
    ModelTexture *entry = job->entry;
    if (entry->pending == base) {
        entry->pending = NULL;
        const int scale = job->width / job->expected_width;
        const int layout_ok = job->rgba && (job->world
            ? job->world_width_step
              ? job->width >= job->world_width_step && job->width % job->world_width_step == 0 &&
                job->height >= job->expected_height && job->height % job->expected_height == 0
              : scale > 0 && job->width == scale * job->expected_width &&
                job->height == scale * job->expected_height
            : job->arena
            ? scale > 0 && job->width == scale * 256 && job->height == job->width
            : scale > 0 && scale * job->tim.width == job->width &&
              (job->normalized_height || job->height >= job->tim.height * scale) &&
              model_texture_layout_matches(job, scale));
        if (layout_ok) {
            const size_t bytes = (size_t)job->width * job->height * 4;
            while (model_texture_bytes + bytes > MODEL_TEX_BUDGET) {
                ModelTexture *victim = NULL;
                for (int i = 0; i < MODEL_TEX_SLOTS; i++)
                    if (model_textures[i].texture && (!victim || model_textures[i].age < victim->age))
                        victim = &model_textures[i];
                if (!victim) break;
                discard_model_texture(victim);
            }
            if (model_texture_bytes + bytes <= MODEL_TEX_BUDGET) {
                entry->texture = upload_bg_rgba(job->rgba, job->width, job->height, 0);
                if (entry->texture) {
                    entry->width = job->expected_width;
                    entry->height = job->world ? job->expected_height :
                        job->normalized_height ? job->tim.height : job->height / scale;
                    entry->pixel_width = job->width;
                    entry->pixel_height = job->height;
                    entry->bytes = bytes;
                    model_texture_bytes += bytes;
                    port_log("%s: loaded %s (%dx%d, UV %dx%d)\n",
                             job->world ? "gl_world_texture" :
                             job->arena ? "gl_battle_bg_texture" : "gl_model_texture",
                             job->path, job->width, job->height, entry->width, entry->height);
                }
            }
        } else if (job->rgba) {
            port_log("gl_model_texture: native UV layout differs for %s\n", job->path);
        }
    }
    model_texture_job_discard(base);
}

static int resolve_model_texture(int model, int slot, char path[MOD_REGISTRY_PATH_SIZE],
                                 int *normalized_height) {
    static const int categories[] = {2, 4, 3, 5, 1, 6};
    char rel[96];
    if (model >= WORLD_ACTOR_BASE) {
        model -= WORLD_ACTOR_BASE;
        snprintf(rel, sizeof(rel), "models/5/%d/%d_%d.png", model, model, slot);
        return mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE);
    }
    if (model >= WORLD_TEXTURE_BASE) {
        const WorldTextureFile *file = &world_texture_files[model - WORLD_TEXTURE_BASE];
        if (file->frames > 1)
            snprintf(rel, sizeof(rel), "worldmap/%s_%d.png", file->stem, slot);
        else
            snprintf(rel, sizeof(rel), "worldmap/%s.png", file->stem);
        if (mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE))
            return 1;
        return model == WORLD_TEXTURE_BASE + WORLD_SKY &&
               mod_registry_resolve("worldmap/effectmodels/ex/kworldpackeffectsky.png",
                                    path, MOD_REGISTRY_PATH_SIZE);
    }
    if (model >= BATTLE_BG_MODEL_BASE) {
        snprintf(rel, sizeof(rel), "battlebg/%d/%d.png", model - BATTLE_BG_MODEL_BASE, slot);
        return mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE);
    }
    for (int i = 0; i < (int)(sizeof(categories) / sizeof(*categories)); i++) {
        snprintf(rel, sizeof(rel), "models/%d/%d/%d_%d.png", categories[i], model, model, slot);
        if (mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE))
            return 1;
    }
    if (slot < 2) {
        for (size_t i = 0; i < sizeof(battle_body_aliases) / sizeof(*battle_body_aliases); i++) {
            if (battle_body_aliases[i].model != model)
                continue;
            int source = battle_body_aliases[i].source;
            snprintf(rel, sizeof(rel), "models/2/%d/%d_%d.png",
                     source, source, battle_body_aliases[i].slot[slot]);
            if (mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE))
                return 1;
            break;
        }
        if (model == 5414 || model == 285) {
            snprintf(rel, sizeof(rel), "models/2/5414/db_%d.png", slot);
            if (mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE)) {
                *normalized_height = 1;
                return 1;
            }
        }
    }
    if (!slot) {
        snprintf(rel, sizeof(rel), "battlemap/battlemodel/6/%d/%d.png", model, model);
        return mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE);
    }
    return 0;
}

static ModelTexture *model_texture_get(const ModelTexTag *tag, const ModelTim *tim) {
    const uint32_t key = ((uint32_t)tag->model << 8 | tag->slot) + 1;
    for (int i = 0; i < MODEL_TEX_SLOTS; i++) {
        ModelTexture *entry = &model_textures[i];
        if (entry->key == key) {
            entry->age = ++model_texture_age;
            return entry->texture ? entry : NULL;
        }
    }
    ModelTexture *entry = oldest_model_texture(NULL);
    if (!entry) return NULL;
    discard_model_texture(entry);
    entry->key = key;
    entry->age = ++model_texture_age;
    char path[MOD_REGISTRY_PATH_SIZE];
    int normalized_height = 0;
    if (!resolve_model_texture(tag->model, tag->slot, path, &normalized_height))
        return NULL;

    ModelTextureJob *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->job.run = model_texture_job_run;
    job->job.complete = model_texture_job_complete;
    job->job.discard = model_texture_job_discard;
    job->entry = entry;
    job->world = tag->model >= WORLD_TEXTURE_BASE;
    job->arena = !job->world && tim == NULL;
    job->normalized_height = normalized_height;
    if (tag->model >= WORLD_ACTOR_BASE) {
        job->expected_width = job->expected_height = 64;
    } else if (job->world) {
        const int index = tag->model - WORLD_TEXTURE_BASE;
        const WorldTextureFile *file = &world_texture_files[index];
        job->expected_width = file->width;
        job->expected_height = file->height;
        /* The reference atlas includes the horizontal doubling of 8-bit tiles. */
        job->world_width_step = index == WORLD_TERRAIN_ATLAS ? file->width / 2 : file->width;
    } else if (tim) {
        job->tim = *tim;
        job->expected_width = tim->width;
    } else {
        job->expected_width = 256;
    }
    strcpy(job->path, path);
    entry->pending = &job->job;
    mod_worker_submit(&job->job, 1);
    return NULL;
}

static GLuint bind_battle_bg_texture(const ModelTexTag *tag, const Gp0Mode *mode,
                                    const Gp0Vtx *v, int n, float *u, float *t) {
    int x0 = 255, y0 = 255, x1 = 0, y1 = 0;
    const int factor = 4 >> mode->depth;
    if (!factor)
        return 0;
    for (int i = 0; i < n; i++) {
        if (v[i].u < x0) x0 = v[i].u;
        if (v[i].u > x1) x1 = v[i].u;
        if (v[i].v < y0) y0 = v[i].v;
        if (v[i].v > y1) y1 = v[i].v;
        u[i] = (v[i].u + 0.5f) / 256.0f;
        t[i] = (v[i].v + 0.5f) / 256.0f;
    }
    /* MoveImage can replace an atlas region or its CLUT at any frame. */
    if (model_tex_animated(tag->animations, mode->tx + x0 / factor, mode->ty + y0,
                           mode->tx + x1 / factor, mode->ty + y1) ||
        (factor > 1 && model_tex_animated(tag->animations, mode->clut_x, mode->clut_y,
                                        mode->clut_x + (mode->depth ? 255 : 15), mode->clut_y)))
        return 0;
    ModelTexture *entry = model_texture_get(tag, NULL);
    return entry ? entry->texture : 0;
}

static GLuint bind_model_texture(const Gp0Mode *mode, const Gp0Vtx *v, int n,
                                 float *u, float *t, int *override) {
    if (!backend_active || !overrides_enabled || (!model_texture_paths && !battle_bg_texture_paths) ||
        gp0_state.twin_mask_x || gp0_state.twin_mask_y)
        return 0;
    const ModelTexTag *tag = model_texture_tag();
    if (!tag || tag->model < 0 || tag->model >= WORLD_TEXTURE_BASE)
        return 0;
    if (tag->model >= BATTLE_BG_MODEL_BASE) {
        GLuint tex = bind_battle_bg_texture(tag, mode, v, n, u, t);
        if (tex) *override = ARENA_TEXTURE_OVERRIDE;
        return tex;
    }
    if (!ot_bg_active || mode->semi)
        return 0;
    int factor = 4 >> mode->depth;
    uint16_t clut = (uint16_t)((mode->clut_y << 6) | (mode->clut_x >> 4));
    const ModelTim *tim = model_tim_find(tag->model, tag->slot, clut);
    if (!tim || mode->depth != tim->depth)
        return 0;

    int min_x = INT_MAX, min_y = INT_MAX, max_x = INT_MIN, max_y = INT_MIN;
    for (int i = 0; i < n; i++) {
        int x = (mode->tx - tim->x) * factor + v[i].u;
        int y = mode->ty - tim->y + v[i].v;
        if (x < 0 || y < 0 || x > tim->width || y > tim->height)
            return 0;
        if (x < min_x) min_x = x;
        if (x > max_x) max_x = x;
        if (y < min_y) min_y = y;
        if (y > max_y) max_y = y;
        u[i] = fminf(x + 0.5f, tim->width - 0.5f);
        t[i] = fminf(y + 0.5f, tim->height - 0.5f);
    }
    if (model_tex_animated(tag->animations, tim->x + min_x / factor, tim->y + min_y,
                           tim->x + max_x / factor, tim->y + max_y))
        return 0;
    ModelTexture *entry = model_texture_get(tag, tim);
    if (!entry || entry->width != tim->width || entry->height < tim->height)
        return 0;
    for (int i = 0; i < n; i++) {
        u[i] /= entry->width;
        t[i] /= entry->height;
    }
    *override = 7;
    return entry->texture;
}

typedef struct {
    int x0, y0, x1, y1;
} WorldUvBounds;

static int world_uv_inside(WorldUvBounds bounds, int x, int y, int w, int h) {
    return bounds.x0 >= x && bounds.y0 >= y && bounds.x0 < x + w && bounds.y0 < y + h &&
           bounds.x1 <= x + w && bounds.y1 <= y + h;
}

static const WorldAtlasTile *world_atlas_tile(unsigned clut, int depth, int factor,
                                             WorldUvBounds bounds) {
    size_t lo = 0, hi = sizeof(world_atlas_tiles) / sizeof(*world_atlas_tiles);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (world_atlas_tiles[mid].clut < clut)
            lo = mid + 1;
        else
            hi = mid;
    }
    const int dataset = port_world_texture_dataset();
    for (; lo < sizeof(world_atlas_tiles) / sizeof(*world_atlas_tiles); lo++) {
        const WorldAtlasTile *tile = &world_atlas_tiles[lo];
        if (tile->clut != clut)
            break;
        if (tile->depth == depth && (tile->datasets & dataset) &&
            world_uv_inside(bounds, tile->x * factor, tile->y, tile->width, tile->height))
            return tile;
    }
    return NULL;
}

static int world_beach_frame(int file, int x, int y) {
    const uint16_t *src = psx_vram + y * VRAM_W + x;
    const unsigned a = src[12 * VRAM_W + 3], b = src[21 * VRAM_W + 6];
    const uint16_t (*words)[2] = world_beach_words[file == WORLD_BEACH_B];
    for (int frame = 0; frame < 4; frame++) {
        if (words[frame][0] == a && words[frame][1] == b)
            return frame;
    }
    return -1;
}

static GLuint bind_world_texture(const Gp0Mode *mode, const Gp0Vtx *v, int n,
                                 float *u, float *t, int *mask, float mask_uv[4]) {
    if (!backend_active || !overrides_enabled || (!world_texture_paths && !world_model_paths) ||
        gl_scene_current_mode() != 3 || psx_ot_side || psx_ot_slot >= psx_main_ot_n ||
        mode->depth > 1 || gp0_state.twin_mask_x || gp0_state.twin_mask_y)
        return 0;

    const ModelTexTag *tag = model_texture_tag();
    int x[4], y[4];
    if (tag && tag->model >= WORLD_ACTOR_BASE) {
        const int ox = v[0].u & ~63, oy = v[0].v & ~63;
        for (int i = 0; i < n; i++) {
            x[i] = v[i].u - ox;
            y[i] = v[i].v - oy;
            if ((unsigned)x[i] >= 64 || (unsigned)y[i] >= 64)
                return 0;
            u[i] = (x[i] + 0.5f) / 64.0f;
            t[i] = (y[i] + 0.5f) / 64.0f;
        }
        ModelTexture *entry = model_texture_get(tag, NULL);
        if (entry && mode->semi) {
            *mask = 1;
            mask_uv[0] = mask_uv[1] = 64.0f;
            mask_uv[2] = (float)ox;
            mask_uv[3] = (float)oy;
        }
        return entry ? entry->texture : 0;
    }
    if (!world_texture_paths)
        return 0;

    /* A regular distant face carries its original UVs alongside its PS1
     * halved packet. Alternate streamed VRAM pages keep their packet UVs. */
    const int lod = tag && tag->model == WORLD_TERRAIN_LOD && n == 3;
    const unsigned page = lod ? tag->world_uv[1] >> 16 : 0;
    const int depth = lod ? (int)((page >> 7) & 3) : mode->depth;
    if (depth > 1)
        return 0;
    const int factor = 4 >> depth;
    const int tx = (lod ? (int)(page & 15) * 64 : mode->tx) * factor;
    const int ty = lod ? (int)(page & 16) * 16 : mode->ty;
    const unsigned clut = lod ? tag->world_uv[0] >> 16 : (unsigned)(mode->clut_y * 64 + mode->clut_x / 16);
    WorldUvBounds bounds = {INT_MAX, INT_MAX, 0, 0};
    for (int i = 0; i < n; i++) {
        x[i] = tx + (lod ? (int)(tag->world_uv[i] & 255) : v[i].u);
        y[i] = ty + (lod ? (int)((tag->world_uv[i] >> 8) & 255) : v[i].v);
        if (x[i] < bounds.x0) bounds.x0 = x[i];
        if (x[i] > bounds.x1) bounds.x1 = x[i];
        if (y[i] < bounds.y0) bounds.y0 = y[i];
        if (y[i] > bounds.y1) bounds.y1 = y[i];
    }

    for (size_t i = 0; i < sizeof(world_materials) / sizeof(*world_materials); i++) {
        const int ox = world_materials[i].x * factor, oy = world_materials[i].y;
        const int width = world_materials[i].width, height = world_materials[i].height;
        if (world_materials[i].clut != clut || world_materials[i].depth != depth ||
            !world_uv_inside(bounds, ox, oy, width, height))
            continue;
        const int file = world_materials[i].file, anim = world_materials[i].animation;
        int frame = 0;
        if (anim == WORLD_BEACH)
            frame = world_beach_frame(file, world_materials[i].x, oy);
        else if (anim >= 0)
            frame = port_world_texture_palette_frame(anim);
        if ((unsigned)frame >= world_texture_files[file].frames)
            return 0;
        const ModelTexTag key = {.model = WORLD_TEXTURE_BASE + file, .slot = (uint8_t)frame};
        ModelTexture *entry = model_texture_get(&key, NULL);
        if (!entry)
            return 0;
        for (int k = 0; k < n; k++) {
            u[k] = fminf(x[k] - ox + 0.5f, width - 0.5f) / width;
            t[k] = 1.0f - fminf(y[k] - oy + 0.5f, height - 0.5f) / height;
        }
        if (!lod && (mode->semi || anim == WORLD_STATIC)) {
            *mask = 1;
            mask_uv[0] = (float)width;
            mask_uv[1] = (float)-height;
            mask_uv[2] = (float)(ox - tx);
            mask_uv[3] = (float)(oy - ty + height);
        }
        return entry->texture;
    }

    const WorldAtlasTile *tile = mode->semi ? NULL : world_atlas_tile(clut, depth, factor, bounds);
    if (!tile)
        return 0;
    const ModelTexTag key = {.model = WORLD_TEXTURE_BASE + WORLD_TERRAIN_ATLAS};
    ModelTexture *entry = model_texture_get(&key, NULL);
    if (!entry)
        return 0;
    const float inset_x = 0.5f * entry->width / entry->pixel_width;
    const float inset_y = 0.5f * entry->height / entry->pixel_height;
    for (int i = 0; i < n; i++) {
        /* Tile positions use the reference atlas. Clamp each edge by
         * half a texel of the loaded image. */
        const float local_x = tile->scale_x * (x[i] - tile->x * factor + 0.5f);
        const float local_y = y[i] - tile->y + 0.5f;
        u[i] = (tile->atlas_x + fminf(fmaxf(local_x, inset_x),
                                     tile->scale_x * tile->width - inset_x)) / entry->width;
        t[i] = 1.0f - (tile->atlas_y + fminf(fmaxf(local_y, inset_y),
                                            tile->height - inset_y)) / entry->height;
    }
    return entry->texture;
}

void gl_backend_reload_model_texture(const char *path) {
    int category = 0, model, slot = -1;
    if (!_strnicmp(path, "worldmap/", 9)) {
        for (int i = 0; i < MODEL_TEX_SLOTS; i++) {
            uint32_t key = model_textures[i].key;
            if (key && ((key - 1) >> 8) >= WORLD_TEXTURE_BASE && ((key - 1) >> 8) < WORLD_ACTOR_BASE)
                discard_model_texture(&model_textures[i]);
        }
        return;
    }
    if (!_strnicmp(path, "battlebg/", 9)) {
        int used = 0;
        if (sscanf(path + 9, "%d/%d%n", &model, &slot, &used) != 2 ||
            (unsigned)model > 999 || (unsigned)slot > 255 || _stricmp(path + 9 + used, ".png"))
            return;
        model += BATTLE_BG_MODEL_BASE;
    } else if (sscanf(path, "models/%d/%d/", &category, &model) != 2 &&
               sscanf(path, "battlemap/battlemodel/%d/%d/", &category, &model) != 2) {
        return;
    }
    for (int i = 0; i < MODEL_TEX_SLOTS; i++) {
        if (!model_textures[i].key)
            continue;
        uint32_t key = model_textures[i].key - 1;
        int cached = (int)(key >> 8);
        int invalidate = (cached == model && (slot < 0 || (key & 255) == (unsigned)slot)) ||
                         (cached == 285 && model == 5414) ||
                         (slot < 0 && category == 5 && cached == WORLD_ACTOR_BASE + model);
        for (size_t j = 0; !invalidate && j < sizeof(battle_body_aliases) / sizeof(*battle_body_aliases); j++)
            invalidate = battle_body_aliases[j].model == cached && battle_body_aliases[j].source == model;
        if (invalidate)
            discard_model_texture(&model_textures[i]);
    }
}

static int save_rgba_png(const char *path, int w, int h, const uint32_t *rgba) {
    if (!ensure_gdiplus() || w <= 0 || h <= 0 || !rgba)
        return 0;

    const size_t n = (size_t)w * (size_t)h;
    if (n > bg_save_bgra_cap) {
        uint32_t *nb = (uint32_t *)realloc(bg_save_bgra_buf, n * sizeof(uint32_t));
        if (!nb)
            return 0;
        bg_save_bgra_buf = nb;
        bg_save_bgra_cap = n;
    }

    for (size_t i = 0; i < n; i++) {
        const uint32_t px = rgba[i];
        const uint32_t r = px & 0xFFu;
        const uint32_t g = (px >> 8) & 0xFFu;
        const uint32_t b = (px >> 16) & 0xFFu;
        const uint32_t a = (px >> 24) & 0xFFu;
        bg_save_bgra_buf[i] = b | (g << 8) | (r << 16) | (a << 24);
    }

    return gl_backend_write_bgra_png(path, w, h, bg_save_bgra_buf);
}

int gl_backend_write_bgra_png(const char *path, int w, int h, uint32_t *bgra) {
    if (!ensure_gdiplus())
        return 0;

    WCHAR wpath[260];
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, 260))
        return 0;

    void *bmp = NULL;
    if (p_GdipCreateBitmapFromScan0(w, h, w * 4, 0x26200A,
                                    (BYTE *)bgra, &bmp) != 0 || !bmp)
        return 0;

    const int status = p_GdipSaveImageToFile(bmp, wpath, &PNG_ENCODER_CLSID, NULL);
    p_GdipDisposeImage(bmp);
    return status == 0;
}

typedef struct {
    int id, w, h;
    int mipmapped;
    uint8_t *rgba;
} BgCpuAtlas;

/* The worker owns this decode result until the main thread consumes it. */
typedef struct {
    int index;
    uint32_t ot_slot;
    int semi, abr;
    int has_origin, origin_x, origin_y;
    int base_w, base_h;
    uint8_t *rgba;    /* NULL for packed or emissive-only layers */
    int w, h;
    int atlas_slot;
    int rect_x, rect_y, rect_w, rect_h;
    uint8_t *em_rgba; /* NULL: no emissive map */
    int ew, eh;
    float em_strength, em_offset_x, em_offset_y;
    float light_color[3];
    float light_radius;
    int light_flicker;
    BgOverlaySource source;
} BgCpuLayer;

typedef struct {
    char manifest[MOD_REGISTRY_PATH_SIZE];
    int has_dump_ofs, dump_ofx, dump_ofy;
    int skipped_untouched;
    int has_overlay_mask;
    int atlas_count;
    BgCpuAtlas atlases[BG_OV_MAX_ATLASES];
    int layer_count;
    size_t bytes;
    BgCpuLayer layers[BG_OV_MAX_LAYERS];
} BgCpuField;

static void bg_cpu_field_free(BgCpuField *f) {
    if (!f) return;
    for (int i = 0; i < f->atlas_count; i++)
        free(f->atlases[i].rgba);
    for (int i = 0; i < f->layer_count; i++) {
        free(f->layers[i].rgba);
        free(f->layers[i].em_rgba);
    }
    free(f);
}

typedef struct {
    char manifest[MOD_REGISTRY_PATH_SIZE];
    int has_dump_ofs, dump_ofx, dump_ofy;
    int layer_count;
    size_t bytes;
    int texture_count;
    int atlas_count;
    GLuint atlas_tex[BG_OV_MAX_ATLASES];
    /* Legacy manifests replace a whole OT/blend key. Stage D requires
     * a complete set of uploaded layers for each replaced overlay. */
    int has_overlay_mask;
    uint8_t keys[4096];
    uint16_t overlay_tiles[GL_BG_MAX_OVERLAYS];
    BgOverrideLayer layers[];
} BgGpuField;

static const BgGpuField *bg_cache_get(int field_id, int camera_id, int urgent);

static int bg_json_int(const JVal *v, int max, int *out) {
    if (!v || v->type != J_NUM || !(v->u.num >= 0 && v->u.num <= max))
        return 0;
    int value = (int)v->u.num;
    if (value != v->u.num)
        return 0;
    *out = value;
    return 1;
}

static int bg_read_overlay_source(const JVal *obj, BgOverlaySource *source) {
    const JVal *dynamic = j_get(obj, "dynamic");
    source->dynamic = j_bool(dynamic, 0);
    return bg_json_int(j_get(obj, "overlay"), GL_BG_MAX_OVERLAYS - 1, &source->overlay) &&
           bg_json_int(j_get(obj, "rel_x"), 0x3ff, &source->x) &&
           bg_json_int(j_get(obj, "rel_y"), 0x3ff, &source->y) &&
           bg_json_int(j_get(obj, "rel_ot"), 0xfff, &source->ot) &&
           bg_json_int(j_get(obj, "tiles"), UINT16_MAX, &source->tiles) && source->tiles &&
           bg_json_int(j_get(obj, "overlay_tiles"), UINT16_MAX, &source->overlay_tiles) &&
           source->overlay_tiles >= source->tiles;
}

static int bg_atlas_slot(const BgCpuField *f, int id) {
    for (int i = 0; i < f->atlas_count; i++)
        if (f->atlases[i].id == id) return i;
    return -1;
}

static int bg_decode_atlases(BgCpuField *out, const JVal *atlases, const char *dir) {
    if (atlases->u.arr.count > BG_OV_MAX_ATLASES)
        return 0;
    for (size_t i = 0; i < atlases->u.arr.count; i++) {
        const JVal *atlas = j_at(atlases, i);
        const char *file = j_str(j_get(atlas, "file"));
        int id, w, h, padding;
        if (!file || !*file || !bg_json_int(j_get(atlas, "id"), INT_MAX, &id) ||
            !bg_json_int(j_get(atlas, "width"), 4096, &w) ||
            !bg_json_int(j_get(atlas, "height"), 4096, &h) || !w || !h ||
            bg_atlas_slot(out, id) >= 0)
            return 0;
        const size_t bytes = (size_t)w * h * 4;
        if (bytes > BG_CACHE_MAX_BYTES - out->bytes)
            return 0;
        char rel[MOD_REGISTRY_PATH_SIZE], path[MOD_REGISTRY_PATH_SIZE];
        int n = snprintf(rel, sizeof(rel), "%s/%s", dir, file);
        if (n < 0 || (size_t)n >= sizeof(rel) || !mod_registry_resolve(rel, path, sizeof(path)))
            return 0;
        BgCpuAtlas *a = &out->atlases[out->atlas_count++];
        a->id = id;
        a->mipmapped = bg_json_int(j_get(atlas, "padding"), 4096, &padding) &&
                       padding >= BG_MIP_ATLAS_PAD;
        a->rgba = decode_bg_png(path, 0, 0, 1, &a->w, &a->h, NULL);
        if (!a->rgba || a->w != w || a->h != h)
            return 0;
        out->bytes += bytes;
    }
    return 1;
}

static int bg_read_atlas_rect(const BgCpuField *f, const char *obj, const char *end,
                              int *slot, int rect[4]) {
    JParser parser = {obj, end + 1, 0};
    JVal *layer = j_parse_value(&parser);
    int id;
    int ok = bg_json_int(j_get(layer, "atlas"), INT_MAX, &id);
    const JVal *r = j_get(layer, "rect");
    *slot = ok ? bg_atlas_slot(f, id) : -1;
    ok = *slot >= 0 && r && r->type == J_ARR && r->u.arr.count == 4;
    for (int i = 0; ok && i < 4; i++)
        ok = bg_json_int(j_at(r, i), 4096, &rect[i]);
    if (ok) {
        const BgCpuAtlas *a = &f->atlases[*slot];
        ok = rect[2] > 0 && rect[3] > 0 && rect[0] + rect[2] <= a->w && rect[1] + rect[3] <= a->h;
        if (a->mipmapped) {
            const int pad = BG_MIP_ATLAS_PAD;
            ok = ok && rect[0] >= pad && rect[1] >= pad &&
                 rect[0] % pad == 0 && rect[1] % pad == 0 &&
                 rect[0] + rect[2] + pad <= a->w && rect[1] + rect[3] + pad <= a->h;
        }
    }
    jval_free(layer);
    return ok;
}

/* Resolve each camera's manifest and layer paths through the same mod registry.
 * A legacy root manifest can still target one camera or omit camera_id. */
static int bg_parse_field_cpu(int field_id, int camera_id, BgCpuField *out, int hot) {
    char dir[64], rel[MOD_REGISTRY_PATH_SIZE], jpath[MOD_REGISTRY_PATH_SIZE];
    int scoped = 0;
    if (camera_id > 0) {
        gl_scene_bg_override_dir(dir, field_id, camera_id);
        snprintf(rel, sizeof(rel), "%s/bg.json", dir);
        scoped = mod_registry_resolve(rel, jpath, sizeof(jpath));
    }
    if (!scoped) {
        gl_scene_bg_override_dir(dir, field_id, 0);
        snprintf(rel, sizeof(rel), "%s/bg.json", dir);
        if (!mod_registry_resolve(rel, jpath, sizeof(jpath)))
            return 1;
    }
    FILE *fp = fopen(jpath, "rb");
    if (!fp)
        return 0;

    fseek(fp, 0, SEEK_END);
    const long fsz = ftell(fp);
    if (fsz <= 0 || fsz > 2 * 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    char *buf = (char *)malloc((size_t)fsz + 1u);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    const size_t rd = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);
    buf[rd] = '\0';
    const char *layers_key = strstr(buf, "\"layers\"");
    const char *atlases_key = strstr(buf, "\"atlases\"");
    const char *header_end = layers_key;
    if (atlases_key && (!header_end || atlases_key < header_end))
        header_end = atlases_key;
    const char *kcam = strstr(buf, "\"camera_id\"");
    const char *kdox = strstr(buf, "\"dump_ofx\"");
    const char *kdoy = strstr(buf, "\"dump_ofy\"");
    int manifest_camera = -1;
    if (kcam && (!header_end || kcam < header_end)) {
        const char *col = strchr(kcam + 11, ':');
        if (col) sscanf(col + 1, "%d", &manifest_camera);
    }
    if (manifest_camera >= 0 && manifest_camera != camera_id) {
        free(buf);
        return !scoped;
    }
    strcpy(out->manifest, jpath);
    if (kdox && (!header_end || kdox < header_end)) {
        const char *col = strchr(kdox + 10, ':');
        if (col && sscanf(col + 1, "%d", &out->dump_ofx) == 1)
            out->has_dump_ofs = 1;
    }
    if (kdoy && (!header_end || kdoy < header_end)) {
        const char *col = strchr(kdoy + 10, ':');
        if (col && sscanf(col + 1, "%d", &out->dump_ofy) == 1)
            out->has_dump_ofs = 1;
    }

    if (hot || atlases_key || strstr(buf, "\"has_overlay_mask\"")) {
        JParser parser = {buf, buf + rd, 0};
        if (rd >= 3 && !memcmp(buf, "\xef\xbb\xbf", 3))
            parser.p += 3;
        JVal *json = j_parse_value(&parser);
        j_skip_ws(&parser);
        const JVal *layers = j_get(json, "layers");
        const JVal *atlases = j_get(json, "atlases");
        const JVal *mask = j_get(json, "has_overlay_mask");
        out->has_overlay_mask = j_bool(mask, 0);
        int valid = rd == (size_t)fsz && json && json->type == J_OBJ &&
                    parser.p == parser.end && (!layers || layers->type == J_ARR) &&
                    (!atlases || atlases->type == J_ARR);
        if (valid && out->has_overlay_mask)
            valid = layers && layers->u.arr.count <= BG_OV_MAX_LAYERS;
        if (valid && atlases) {
            valid = layers && layers->u.arr.count <= BG_OV_MAX_LAYERS &&
                    bg_decode_atlases(out, atlases, dir);
        }
        jval_free(json);
        if (!valid) {
            free(buf);
            return 0;
        }
    }

    const char *p = layers_key;
    if (p) {
        p = strchr(p, '[');
    }
    while (p && out->layer_count < BG_OV_MAX_LAYERS) {
        const char *obj = strchr(p, '{');
        if (!obj) break;
        const char *end = strchr(obj, '}');
        if (!end) break;

        char fname[128] = { 0 };
        int layer_index = out->layer_count;
        unsigned int ot_slot = 0;
        int semi = 0, abr = 0;
        int origin_x = 0, origin_y = 0;
        int has_ox = 0, has_oy = 0;
        int base_w = 320, base_h = 224;
        int explicit_override = 0;
        int has_file = 0, has_ot = 0;

        const char *ki = strstr(obj, "\"index\"");
        if (ki && ki < end) {
            const char *col = strchr(ki + 7, ':');
            if (col && col < end) sscanf(col + 1, "%d", &layer_index);
        }
        const char *kf = strstr(obj, "\"file\"");
        if (kf && kf < end) {
            const char *q1 = strchr(kf + 6, '"');
            const char *q2 = (q1 && q1 < end) ? strchr(q1 + 1, '"') : NULL;
            if (q1 && q2 && q2 < end && (size_t)(q2 - (q1 + 1)) < sizeof(fname)) {
                memcpy(fname, q1 + 1, (size_t)(q2 - (q1 + 1)));
                fname[q2 - (q1 + 1)] = '\0';
                has_file = 1;
            }
        }
        const char *ko = strstr(obj, "\"ot_slot\"");
        if (ko && ko < end) {
            const char *col = strchr(ko + 9, ':');
            if (col && col < end && sscanf(col + 1, "%u", &ot_slot) == 1)
                has_ot = 1;
        }
        const char *ks = strstr(obj, "\"semi\"");
        if (ks && ks < end) {
            const char *col = strchr(ks + 6, ':');
            if (col && col < end) sscanf(col + 1, "%d", &semi);
        }
        const char *ka = strstr(obj, "\"abr\"");
        if (ka && ka < end) {
            const char *col = strchr(ka + 5, ':');
            if (col && col < end) sscanf(col + 1, "%d", &abr);
        }
        const char *kox = strstr(obj, "\"origin_x\"");
        if (kox && kox < end) {
            const char *col = strchr(kox + 10, ':');
            if (col && col < end && sscanf(col + 1, "%d", &origin_x) == 1)
                has_ox = 1;
        }
        const char *koy = strstr(obj, "\"origin_y\"");
        if (koy && koy < end) {
            const char *col = strchr(koy + 10, ':');
            if (col && col < end && sscanf(col + 1, "%d", &origin_y) == 1)
                has_oy = 1;
        }
        const char *kw = strstr(obj, "\"width\"");
        if (kw && kw < end) {
            const char *col = strchr(kw + 7, ':');
            if (col && col < end) sscanf(col + 1, "%d", &base_w);
        }
        const char *kh = strstr(obj, "\"height\"");
        if (kh && kh < end) {
            const char *col = strchr(kh + 8, ':');
            if (col && col < end) sscanf(col + 1, "%d", &base_h);
        }
        const char *kov = strstr(obj, "\"override\"");
        if (kov && kov < end) {
            const char *col = strchr(kov + 10, ':');
            if (col && col < end) {
                while (col + 1 < end && (*col == ':' || *col == ' ' || *col == '\t')) col++;
                if (col < end && strncmp(col, "true", 4) == 0)
                    explicit_override = 1;
            }
        }

        char emissive_fname[128] = { 0 };
        float em_strength = 1.0f;
        float em_offset_x = 0.0f, em_offset_y = 0.0f;
        float light_color[3] = { 1.0f, 1.0f, 1.0f };
        float light_radius = 0.0f;
        int light_flicker = 0;

        const char *kem = strstr(obj, "\"emissive\"");
        if (kem && kem < end) {
            const char *q1 = strchr(kem + 10, '"');
            const char *q2 = (q1 && q1 < end) ? strchr(q1 + 1, '"') : NULL;
            if (q1 && q2 && q2 < end && (size_t)(q2 - (q1 + 1)) < sizeof(emissive_fname)) {
                memcpy(emissive_fname, q1 + 1, (size_t)(q2 - (q1 + 1)));
                emissive_fname[q2 - (q1 + 1)] = '\0';
            }
        }
        const char *kes = strstr(obj, "\"emissive_strength\"");
        if (kes && kes < end) {
            const char *col = strchr(kes + 19, ':');
            if (col && col < end) {
                float val = 1.0f;
                if (sscanf(col + 1, "%f", &val) == 1) {
                    if (val < 0.0f) val = 0.0f;
                    if (val > 8.0f) val = 8.0f;
                    em_strength = val;
                }
            }
        }
        const char *keo = strstr(obj, "\"emissive_offset\"");
        if (keo && keo < end) {
            const char *lb = strchr(keo + 17, '[');
            if (lb && lb < end) {
                float ox = 0.0f, oy = 0.0f;
                if (sscanf(lb + 1, "%f , %f", &ox, &oy) == 2) {
                    em_offset_x = ox;
                    em_offset_y = oy;
                }
            }
        }
        const char *klc = strstr(obj, "\"light_color\"");
        if (klc && klc < end) {
            const char *lb = strchr(klc + 13, '[');
            if (lb && lb < end) {
                float lr = 1.0f, lg = 1.0f, lbc = 1.0f;
                if (sscanf(lb + 1, "%f , %f , %f", &lr, &lg, &lbc) == 3) {
                    light_color[0] = lr;
                    light_color[1] = lg;
                    light_color[2] = lbc;
                }
            }
        }
        const char *klr = strstr(obj, "\"light_radius\"");
        if (klr && klr < end) {
            const char *col = strchr(klr + 14, ':');
            if (col && col < end) {
                float rad = 0.0f;
                if (sscanf(col + 1, "%f", &rad) == 1 && rad >= 0.0f)
                    light_radius = rad;
            }
        }
        const char *klf = strstr(obj, "\"light_flicker\"");
        if (klf && klf < end) {
            const char *col = strchr(klf + 15, ':');
            if (col && col < end) {
                while (col + 1 < end && (*col == ':' || *col == ' ' || *col == '\t')) col++;
                if (col < end) {
                    if (strncmp(col, "true", 4) == 0) {
                        light_flicker = 1;
                    } else {
                        int fv = 0;
                        if (sscanf(col, "%d", &fv) == 1 && fv != 0)
                            light_flicker = 1;
                    }
                }
            }
        }

        BgOverlaySource source = {.overlay = -1};
        if (out->has_overlay_mask) {
            JParser parser = {obj, end + 1, 0};
            JVal *layer = j_parse_value(&parser);
            int valid = bg_read_overlay_source(layer, &source) && has_ox && has_oy &&
                        base_w >= 16 && base_w <= 1040 && !(base_w % 16) &&
                        base_h >= 16 && base_h <= 1040 && !(base_h % 16);
            jval_free(layer);
            if (!valid) {
                free(buf);
                return 0;
            }
        }

        int atlas_slot = -1, rect[4] = {0};
        const char *katlas = strstr(obj, "\"atlas\"");
        if (katlas && katlas < end && (!has_ot || !bg_read_atlas_rect(out, obj, end, &atlas_slot, rect))) {
            free(buf);
            return 0;
        }
        if (has_ot && (atlas_slot >= 0 || (has_file && fname[0]))) {
            char path[MOD_REGISTRY_PATH_SIZE];
            int n = atlas_slot < 0 ? snprintf(rel, sizeof(rel), "%s/%s", dir, fname) : 0;
            if (atlas_slot >= 0 || (n > 0 && (size_t)n < sizeof(rel))) {
                int tw = rect[2], th = rect[3], skipped = 0;
                const int skip_w = explicit_override ? 0 : base_w;
                const int skip_h = explicit_override ? 0 : base_h;
                uint8_t *tex = NULL;
                if (atlas_slot < 0 && mod_registry_resolve(rel, path, sizeof(path))) {
                    tex = decode_bg_png(path, skip_w, skip_h, 1, &tw, &th, &skipped);
                    if (hot && !tex && !skipped) {
                        free(buf);
                        return 0;
                    }
                }

                if (emissive_fname[0] != '\0') {
                    n = snprintf(rel, sizeof(rel), "%s/%s", dir, emissive_fname);
                } else if (atlas_slot < 0) {
                    const char *slash1 = strrchr(fname, '/');
                    const char *slash2 = strrchr(fname, '\\');
                    const char *last_slash = (slash1 && slash2) ? ((slash1 > slash2) ? slash1 : slash2)
                                           : (slash1 ? slash1 : slash2);
                    const char *dot = strrchr(fname, '.');
                    if (dot && (!last_slash || dot > last_slash)) {
                        const int stem_len = (int)(dot - fname);
                        n = snprintf(rel, sizeof(rel), "%s/%.*s_emissive%s",
                                     dir, stem_len, fname, dot);
                    } else {
                        n = snprintf(rel, sizeof(rel), "%s/%s_emissive.png", dir, fname);
                    }
                }
                int ew = 0, eh = 0;
                uint8_t *em_tex = NULL;
                if (n > 0 && (size_t)n < sizeof(rel) && mod_registry_resolve(rel, path, sizeof(path))) {
                    em_tex = decode_bg_png(path, 0, 0, 0, &ew, &eh, NULL);
                    if (hot && !em_tex) {
                        free(tex);
                        free(buf);
                        return 0;
                    }
                }
                if (skipped && !em_tex) {
                    out->skipped_untouched++;
                    free(tex);
                } else if (atlas_slot >= 0 || tex || em_tex) {
                    const size_t bytes = (size_t)(tex ? tw * th * 4 : 0) + (size_t)(em_tex ? ew * eh * 4 : 0);
                    if (bytes > BG_CACHE_MAX_BYTES - out->bytes) {
                        port_log("gl_bg: field %d camera %d exceeds the background texture budget\n",
                                 field_id, camera_id);
                        free(tex);
                        free(em_tex);
                        free(buf);
                        return 0;
                    }
                    out->bytes += bytes;
                    BgCpuLayer *ol = &out->layers[out->layer_count++];
                    ol->index = layer_index;
                    ol->source = source;
                    ol->ot_slot = ot_slot;
                    ol->semi = semi ? 1 : 0;
                    ol->abr = abr & 3;
                    ol->has_origin = (has_ox && has_oy) ? 1 : 0;
                    ol->origin_x = origin_x;
                    ol->origin_y = origin_y;
                    ol->base_w = (base_w > 0) ? base_w : 320;
                    ol->base_h = (base_h > 0) ? base_h : 224;
                    ol->rgba = tex;
                    ol->atlas_slot = atlas_slot;
                    ol->rect_x = rect[0];
                    ol->rect_y = rect[1];
                    ol->rect_w = rect[2];
                    ol->rect_h = rect[3];
                    ol->w = tw;
                    ol->h = th;
                    ol->em_rgba = em_tex;
                    ol->ew = ew;
                    ol->eh = eh;
                    ol->em_strength = em_strength;
                    ol->em_offset_x = em_offset_x;
                    ol->em_offset_y = em_offset_y;
                    ol->light_color[0] = light_color[0];
                    ol->light_color[1] = light_color[1];
                    ol->light_color[2] = light_color[2];
                    ol->light_radius = light_radius;
                    ol->light_flicker = light_flicker;
                }
            }
        }
        p = end + 1;
    }

    free(buf);
    return 1;
}

/* Main thread only. Ownership of textures stays with the cache entry. */
static BgGpuField *bg_upload_field(const BgCpuField *f) {
    BgGpuField *pack = calloc(1, sizeof(*pack) + f->layer_count * sizeof(*pack->layers));
    if (!pack)
        return NULL;
    strcpy(pack->manifest, f->manifest);
    pack->has_dump_ofs = f->has_dump_ofs;
    pack->dump_ofx = f->dump_ofx;
    pack->dump_ofy = f->dump_ofy;
    pack->has_overlay_mask = f->has_overlay_mask;
    int covered[GL_BG_MAX_OVERLAYS] = {0};
    int expected[GL_BG_MAX_OVERLAYS] = {0};
    for (int i = 0; i < f->atlas_count; i++) {
        const BgCpuAtlas *a = &f->atlases[i];
        GLuint tex = upload_bg_rgba(a->rgba, a->w, a->h, a->mipmapped);
        if (!tex) {
            p_glDeleteTextures(pack->atlas_count, pack->atlas_tex);
            free(pack);
            return NULL;
        }
        pack->atlas_tex[pack->atlas_count++] = tex;
        pack->texture_count++;
        pack->bytes += (size_t)a->w * a->h * 4;
        if (a->mipmapped && p_glGenerateMipmap)
            pack->bytes += bg_mip_bytes(a->w, a->h);
    }
    for (int i = 0; i < f->layer_count; i++) {
        const BgCpuLayer *src = &f->layers[i];
        const GLuint tex = src->atlas_slot >= 0 ? pack->atlas_tex[src->atlas_slot]
                                               : upload_bg_rgba(src->rgba, src->w, src->h, 1);
        const GLuint em_tex = upload_bg_rgba(src->em_rgba, src->ew, src->eh, 0);
        if (!tex && !em_tex)
            continue;
        BgOverrideLayer *ol = &pack->layers[pack->layer_count++];
        ol->index = src->index;
        ol->source = src->source;
        ol->ot_slot = src->ot_slot;
        ol->semi = src->semi;
        ol->abr = src->abr;
        ol->has_origin = src->has_origin;
        ol->origin_x = src->origin_x;
        ol->origin_y = src->origin_y;
        ol->base_w = src->base_w;
        ol->base_h = src->base_h;
        ol->width = tex ? src->w : src->ew;
        ol->height = tex ? src->h : src->eh;
        ol->tex = tex;
        if (src->atlas_slot >= 0) {
            const BgCpuAtlas *a = &f->atlases[src->atlas_slot];
            ol->u0 = src->rect_x / (float)a->w;
            ol->v0 = src->rect_y / (float)a->h;
            ol->u1 = (src->rect_x + src->rect_w) / (float)a->w;
            ol->v1 = (src->rect_y + src->rect_h) / (float)a->h;
        } else {
            ol->owns_tex = tex != 0;
            ol->u1 = ol->v1 = 1.0f;
        }
        ol->emissive.tex = em_tex;
        ol->emissive.width = em_tex ? src->ew : 0;
        ol->emissive.height = em_tex ? src->eh : 0;
        ol->emissive.strength = src->em_strength;
        ol->emissive.offset_x = src->em_offset_x;
        ol->emissive.offset_y = src->em_offset_y;
        ol->emissive.light_color[0] = src->light_color[0];
        ol->emissive.light_color[1] = src->light_color[1];
        ol->emissive.light_color[2] = src->light_color[2];
        ol->emissive.light_radius = src->light_radius;
        ol->emissive.light_flicker = src->light_flicker;
        if (tex && pack->has_overlay_mask) {
            const BgOverlaySource *source = &ol->source;
            int i = source->overlay;
            if (!expected[i])
                expected[i] = source->overlay_tiles;
            else if (expected[i] != source->overlay_tiles)
                expected[i] = -1;
            covered[i] += source->tiles;
        } else if (tex && src->ot_slot < sizeof(pack->keys)) {
            pack->keys[src->ot_slot] |= (uint8_t)(1u << (src->semi * 4 + src->abr));
        }
        if (ol->owns_tex) {
            pack->bytes += (size_t)src->w * src->h * 4;
            if (p_glGenerateMipmap)
                pack->bytes += bg_mip_bytes(src->w, src->h);
        }
        if (em_tex)
            pack->bytes += (size_t)src->ew * src->eh * 4;
        pack->texture_count += ol->owns_tex + (em_tex != 0);
    }
    for (int i = 0; i < GL_BG_MAX_OVERLAYS; i++)
        if (expected[i] > 0 && covered[i] == expected[i])
            pack->overlay_tiles[i] = (uint16_t)expected[i];
    qsort(pack->layers, pack->layer_count, sizeof(*pack->layers), bg_cmp_ov_layer);
    return pack;
}

static void bg_activate_field(const BgGpuField *pack) {
    if (!pack)
        return;
    bg_ov_layers = pack->layers;
    bg_ov_keys = pack->keys;
    bg_ov_overlay_tiles = pack->has_overlay_mask ? pack->overlay_tiles : NULL;
    bg_ov_layer_count = pack->layer_count;
    bg_ov_has_dump_ofs = pack->has_dump_ofs;
    bg_ov_dump_ofx = pack->dump_ofx;
    bg_ov_dump_ofy = pack->dump_ofy;
}

static void bg_sync_field(void) {
    const int fid = gl_scene_current_field_id();
    const int camera_id = gl_scene_current_bg_camera_id();
    if (fid != bg_ov_field || camera_id != bg_ov_camera_id) {
        bg_ov_clear_layers();
        bg_ov_field = fid;
        bg_ov_camera_id = camera_id;
        bg_activate_field(bg_cache_get(fid, camera_id, 1));
    }
    if (bg_dump_auto && fid >= 0 && fid != bg_last_auto_dump_field && bg_dump_state == 0) {
        bg_last_auto_dump_field = fid;
        bg_dump_clear_layers();
        bg_dump_field = fid;
        bg_dump_state = 1;
    }
}

static void bg_dump_capture_tile(const Gp0Mode *m, const Gp0Vtx *v, uint32_t ot_slot) {
    if (bg_dump_state != 2)
        return;

    const int dx = v->x - bg_dump_ax0;
    const int dy = v->y - bg_dump_ay0;
    if (dx + 16 <= 0 || dy + 16 <= 0 || dx >= bg_dump_w || dy >= bg_dump_h)
        return;

    BgDumpLayer *layer = NULL;
    for (int i = 0; i < bg_dump_layer_count; i++) {
        if (bg_dump_layers[i].ot_slot == ot_slot &&
            bg_dump_layers[i].semi == m->semi &&
            bg_dump_layers[i].abr == m->abr) {
            layer = &bg_dump_layers[i];
            break;
        }
    }
    if (!layer) {
        if (bg_dump_layer_count >= BG_DUMP_MAX_LAYERS)
            return;
        layer = &bg_dump_layers[bg_dump_layer_count++];
        layer->ot_slot = ot_slot;
        layer->semi = m->semi ? 1 : 0;
        layer->abr = m->abr & 3;
        layer->origin_x = -bg_dump_ofx;
        layer->origin_y = -bg_dump_ofy;
        layer->width = bg_dump_w;
        layer->height = bg_dump_h;
        layer->tiles = 0;
        layer->rgba = (uint32_t *)calloc((size_t)bg_dump_w * (size_t)bg_dump_h, sizeof(uint32_t));
        if (!layer->rgba) {
            bg_dump_layer_count--;
            return;
        }
    }

    TexKey key;
    key.depth = (uint8_t)((m->depth >= 2) ? 2 : m->depth);
    key.tx = (uint16_t)(m->tx & (VRAM_W - 1));
    key.ty = (uint16_t)(m->ty & (VRAM_H - 1));
    key.clut_x = (key.depth == 2) ? 0 : (uint16_t)(m->clut_x & (VRAM_W - 1));
    key.clut_y = (key.depth == 2) ? 0 : (uint16_t)(m->clut_y & (VRAM_H - 1));
    decode_vram_page(&key, (const uint16_t *)psx_vram, bg_dump_tile_buf);

    const int mx = (int)gp0_state.twin_mask_x;
    const int my = (int)gp0_state.twin_mask_y;
    const int ox = (int)gp0_state.twin_off_x;
    const int oy = (int)gp0_state.twin_off_y;

    for (int py = 0; py < 16; py++) {
        const int sy = dy + py;
        if (sy < 0 || sy >= bg_dump_h)
            continue;
        const int tv = (((v->v + py) & ~my) | (oy & my)) & 255;
        uint32_t *drow = layer->rgba + (size_t)sy * (size_t)bg_dump_w;
        const uint32_t *srow = bg_dump_tile_buf + (size_t)tv * 256u;
        for (int px = 0; px < 16; px++) {
            const int sx = dx + px;
            if (sx < 0 || sx >= bg_dump_w)
                continue;
            const int tu = (((v->u + px) & ~mx) | (ox & mx)) & 255;
            const uint32_t sp = srow[tu];
            const uint32_t ia = (sp >> 24) & 0xFFu;
            if (ia == 0u)
                continue;
            uint32_t r = sp & 0xFFu;
            uint32_t g = (sp >> 8) & 0xFFu;
            uint32_t b = (sp >> 16) & 0xFFu;
            if (!m->raw) {
                r = (r * (uint32_t)clamp_u8(v->r)) / 128u;
                g = (g * (uint32_t)clamp_u8(v->g)) / 128u;
                b = (b * (uint32_t)clamp_u8(v->b)) / 128u;
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
            }
            const uint32_t pa = (ia == 128u) ? 255u : 192u;
            drow[sx] = r | (g << 8) | (b << 16) | (pa << 24);
        }
    }
    layer->tiles++;
}

static BgDumpLayer *bg_dump_find_or_add(uint32_t ot_slot, int semi, int abr) {
    for (int i = 0; i < bg_dump_layer_count; i++) {
        if (bg_dump_layers[i].ot_slot == ot_slot &&
            bg_dump_layers[i].semi == semi &&
            bg_dump_layers[i].abr == abr) {
            return &bg_dump_layers[i];
        }
    }
    if (bg_dump_layer_count >= BG_DUMP_MAX_LAYERS)
        return NULL;
    BgDumpLayer *l = &bg_dump_layers[bg_dump_layer_count++];
    memset(l, 0, sizeof(*l));
    l->ot_slot = ot_slot;
    l->semi = semi ? 1 : 0;
    l->abr = abr & 3;
    l->min_wx = 0x3FFFFFFF;
    l->min_wy = 0x3FFFFFFF;
    l->max_wx = -0x3FFFFFFF;
    l->max_wy = -0x3FFFFFFF;
    return l;
}

typedef struct {
    int has_key;
    TexKey last_key;
} BgDumpPaintCtx;

static void bg_dump_bounds_cb(const GlBgTile *tile, void *userdata) {
    (void)userdata;
    BgDumpLayer *l = bg_dump_find_or_add(tile->ot_slot, tile->semi, tile->abr);
    if (!l) {
        bg_dump_overflow_tiles++;
        return;
    }
    if (tile->wx < l->min_wx) l->min_wx = tile->wx;
    if (tile->wy < l->min_wy) l->min_wy = tile->wy;
    if (tile->wx + 16 > l->max_wx) l->max_wx = tile->wx + 16;
    if (tile->wy + 16 > l->max_wy) l->max_wy = tile->wy + 16;
    l->tiles++;
}

static void bg_dump_paint_cb(const GlBgTile *tile, void *userdata) {
    BgDumpPaintCtx *ctx = (BgDumpPaintCtx *)userdata;
    BgDumpLayer *l = NULL;
    for (int i = 0; i < bg_dump_layer_count; i++) {
        if (bg_dump_layers[i].ot_slot == tile->ot_slot &&
            bg_dump_layers[i].semi == tile->semi &&
            bg_dump_layers[i].abr == tile->abr) {
            l = &bg_dump_layers[i];
            break;
        }
    }
    if (!l || !l->rgba)
        return;

    const int dx = tile->wx - l->origin_x;
    const int dy = tile->wy - l->origin_y;
    if (dx + 16 <= 0 || dy + 16 <= 0 || dx >= l->width || dy >= l->height)
        return;

    TexKey key;
    key.depth = (uint8_t)((tile->depth >= 2) ? 2 : tile->depth);
    key.tx = (uint16_t)(tile->tx & (VRAM_W - 1));
    key.ty = (uint16_t)(tile->ty & (VRAM_H - 1));
    key.clut_x = (key.depth == 2) ? 0 : (uint16_t)(tile->clut_x & (VRAM_W - 1));
    key.clut_y = (key.depth == 2) ? 0 : (uint16_t)(tile->clut_y & (VRAM_H - 1));
    if (!ctx || !ctx->has_key || memcmp(&ctx->last_key, &key, sizeof(TexKey)) != 0) {
        decode_vram_page(&key, (const uint16_t *)psx_vram, bg_dump_tile_buf);
        if (ctx) {
            ctx->last_key = key;
            ctx->has_key = 1;
        }
    }

    for (int py = 0; py < 16; py++) {
        const int sy = dy + py;
        if (sy < 0 || sy >= l->height)
            continue;
        const int tv = (tile->v + py) & 255;
        uint32_t *drow = l->rgba + (size_t)sy * (size_t)l->width;
        const uint32_t *srow = bg_dump_tile_buf + (size_t)tv * 256u;
        for (int px = 0; px < 16; px++) {
            const int sx = dx + px;
            if (sx < 0 || sx >= l->width)
                continue;
            const int tu = (tile->u + px) & 255;
            const uint32_t sp = srow[tu];
            const uint32_t ia = (sp >> 24) & 0xFFu;
            if (ia == 0u)
                continue;
            uint32_t r = sp & 0xFFu;
            uint32_t g = (sp >> 8) & 0xFFu;
            uint32_t b = (sp >> 16) & 0xFFu;
            if (!tile->raw) {
                r = (r * (uint32_t)clamp_u8(tile->r)) / 128u;
                g = (g * (uint32_t)clamp_u8(tile->g)) / 128u;
                b = (b * (uint32_t)clamp_u8(tile->b)) / 128u;
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
            }
            const uint32_t pa = (ia == 128u) ? 255u : 192u;
            drow[sx] = r | (g << 8) | (b << 16) | (pa << 24);
        }
    }
}

static void bg_dump_flush(void) {
    if (bg_dump_state != 2)
        return;
    const int fid = bg_dump_field;
    if (fid < 0) {
        bg_dump_clear_layers();
        bg_dump_state = 0;
        return;
    }

    /* Try full-field unclipped world-space dump directly from BgFile first. */
    int cam_id = -1;
    int world_tiles = 0;
    int saved_count = bg_dump_layer_count;
    BgDumpLayer *saved_fallback = NULL;
    if (saved_count > 0) {
        saved_fallback = (BgDumpLayer *)malloc((size_t)saved_count * sizeof(BgDumpLayer));
        if (saved_fallback) {
            memcpy(saved_fallback, bg_dump_layers, (size_t)saved_count * sizeof(BgDumpLayer));
        } else {
            for (int i = 0; i < saved_count; i++) {
                free(bg_dump_layers[i].rgba);
                bg_dump_layers[i].rgba = NULL;
            }
            saved_count = 0;
        }
    }

    int live_ofx = bg_dump_ofx;
    int live_ofy = bg_dump_ofy;
    gl_scene_live_bg_offset(&live_ofx, &live_ofy);

    bg_dump_layer_count = 0;
    bg_dump_overflow_tiles = 0;
    cam_id = gl_scene_current_bg_camera_id();
    world_tiles = gl_scene_iter_field_bg_tiles(bg_dump_bounds_cb, NULL, live_ofx, live_ofy, NULL);

    char dir[260];
    int saved = 0;
    uint32_t dumped_tiles = 0;
    int use_world = (world_tiles > 0 && bg_dump_layer_count > 0);

    if (use_world) {
        /* Free screen-space fallback buffers since full-field dump succeeded. */
        if (saved_fallback) {
            for (int i = 0; i < saved_count; i++) {
                free(saved_fallback[i].rgba);
            }
            free(saved_fallback);
            saved_fallback = NULL;
        }

        for (int i = 0; i < bg_dump_layer_count; i++) {
            BgDumpLayer *l = &bg_dump_layers[i];
            int w = l->max_wx - l->min_wx;
            int h = l->max_wy - l->min_wy;
            if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
                l->width = 0;
                l->height = 0;
                continue;
            }
            l->origin_x = l->min_wx;
            l->origin_y = l->min_wy;
            l->width = w;
            l->height = h;
            l->rgba = NULL;
        }

        qsort(bg_dump_layers, (size_t)bg_dump_layer_count, sizeof(BgDumpLayer), bg_cmp_dump_layer);

        _mkdir("./mods");
        _mkdir("./mods/backgrounds");
        snprintf(dir, sizeof(dir), "./mods/backgrounds/%d", fid);
        _mkdir(dir);

        char jpath[260];
        snprintf(jpath, sizeof(jpath), "%s/bg.json", dir);
        FILE *jfp = fopen(jpath, "w");
        if (jfp) {
            fprintf(jfp,
                    "{\n  \"field_id\": %d,\n  \"camera_id\": %d,\n  \"dump_ofx\": %d,\n  \"dump_ofy\": %d,\n  \"layers\": [\n",
                    fid, cam_id, live_ofx, live_ofy);
        }

        for (int b0 = 0; b0 < bg_dump_layer_count; b0 += BG_DUMP_BATCH_SIZE) {
            int b1 = b0 + BG_DUMP_BATCH_SIZE;
            if (b1 > bg_dump_layer_count) b1 = bg_dump_layer_count;

            int alloc_ok = 0;
            for (int i = b0; i < b1; i++) {
                BgDumpLayer *l = &bg_dump_layers[i];
                if (l->width <= 0 || l->height <= 0)
                    continue;
                l->rgba = (uint32_t *)calloc((size_t)l->width * (size_t)l->height, sizeof(uint32_t));
                if (l->rgba) alloc_ok++;
            }
            if (alloc_ok > 0) {
                BgDumpPaintCtx pctx;
                memset(&pctx, 0, sizeof(pctx));
                gl_scene_iter_field_bg_tiles(bg_dump_paint_cb, &pctx, live_ofx, live_ofy, NULL);
            }
            for (int i = b0; i < b1; i++) {
                BgDumpLayer *l = &bg_dump_layers[i];
                char fname[64];
                char ppath[260];
                snprintf(fname, sizeof(fname), "layer_%d.png", i);
                snprintf(ppath, sizeof(ppath), "%s/%s", dir, fname);
                if (l->rgba && save_rgba_png(ppath, l->width, l->height, l->rgba))
                    saved++;
                dumped_tiles += l->tiles;
                if (jfp) {
                    fprintf(jfp,
                            "    { \"index\": %d, \"file\": \"%s\", \"ot_slot\": %u, \"semi\": %d, \"abr\": %d, \"origin_x\": %d, \"origin_y\": %d, \"width\": %d, \"height\": %d, \"tiles\": %u }%s\n",
                            i, fname, (unsigned)l->ot_slot, l->semi, l->abr,
                            l->origin_x, l->origin_y, l->width, l->height, (unsigned)l->tiles,
                            (i + 1 < bg_dump_layer_count) ? "," : "");
                }
                free(l->rgba);
                l->rgba = NULL;
            }
        }

        if (jfp) {
            fprintf(jfp, "  ]\n}\n");
            fclose(jfp);
        }
    } else {
        /* Restore screen-space captured layers as fallback with world origins. */
        bg_dump_layer_count = saved_count;
        if (saved_fallback) {
            memcpy(bg_dump_layers, saved_fallback, (size_t)saved_count * sizeof(BgDumpLayer));
            free(saved_fallback);
            saved_fallback = NULL;
        }

        if (bg_dump_layer_count <= 0) {
            bg_dump_clear_layers();
            bg_dump_state = 0;
            return;
        }

        qsort(bg_dump_layers, (size_t)bg_dump_layer_count, sizeof(BgDumpLayer), bg_cmp_dump_layer);

        _mkdir("./mods");
        _mkdir("./mods/backgrounds");
        snprintf(dir, sizeof(dir), "./mods/backgrounds/%d", fid);
        _mkdir(dir);

        char jpath[260];
        snprintf(jpath, sizeof(jpath), "%s/bg.json", dir);
        FILE *jfp = fopen(jpath, "w");
        if (jfp) {
            fprintf(jfp,
                    "{\n  \"field_id\": %d,\n  \"camera_id\": %d,\n  \"dump_ofx\": %d,\n  \"dump_ofy\": %d,\n  \"layers\": [\n",
                    fid, cam_id, bg_dump_ofx, bg_dump_ofy);
        }

        for (int i = 0; i < bg_dump_layer_count; i++) {
            const BgDumpLayer *l = &bg_dump_layers[i];
            char fname[64];
            char ppath[260];
            snprintf(fname, sizeof(fname), "layer_%d.png", i);
            snprintf(ppath, sizeof(ppath), "%s/%s", dir, fname);
            if (l->rgba && save_rgba_png(ppath, l->width, l->height, l->rgba))
                saved++;
            dumped_tiles += l->tiles;
            if (jfp) {
                fprintf(jfp,
                        "    { \"index\": %d, \"file\": \"%s\", \"ot_slot\": %u, \"semi\": %d, \"abr\": %d, \"origin_x\": %d, \"origin_y\": %d, \"width\": %d, \"height\": %d, \"tiles\": %u }%s\n",
                        i, fname, (unsigned)l->ot_slot, l->semi, l->abr,
                        l->origin_x, l->origin_y, l->width, l->height, (unsigned)l->tiles,
                        (i + 1 < bg_dump_layer_count) ? "," : "");
            }
        }

        if (jfp) {
            fprintf(jfp, "  ]\n}\n");
            fclose(jfp);
        }
    }

    const BgDumpLayer *l0 = &bg_dump_layers[0];
    port_log("gl_bg: dumped field %d cam %d (%d/%d %s layers, %u tiles; layer_0: ot=%u %dx%d origin=(%d,%d) tiles=%u) to %s\n",
             fid, cam_id, saved, bg_dump_layer_count,
             use_world ? "world-space" : "screen-space",
             (unsigned)dumped_tiles,
             (unsigned)l0->ot_slot, l0->width, l0->height,
             l0->origin_x, l0->origin_y, (unsigned)l0->tiles, dir);
    if (bg_dump_overflow_tiles > 0) {
        port_log("gl_bg: warning: dropped %u tile(s) (exceeded %d layer cap)\n",
                 (unsigned)bg_dump_overflow_tiles, BG_DUMP_MAX_LAYERS);
    }

    bg_dump_clear_layers();
    bg_dump_state = 0;
}

static inline float current_ot_depth(int *out_write_depth) {
    if (psx_ot_side) {
        *out_write_depth = 2;
        return -1.0f;
    }
    if (psx_main_ot_n > 0u && psx_ot_slot < psx_main_ot_n) {
        *out_write_depth = 1;
        float d = (float)psx_ot_slot / OT_DEPTH_SCALE;
        if (d < 0.0f) d = 0.0f;
        if (d > 1.0f) d = 1.0f;
        return 2.0f * d - 1.0f;
    }
    *out_write_depth = 0;
    return 0.0f;
}

static inline BatchState capture_state(GLenum mode, int textured, int raw, int semi,
                                       int abr, int is_override, int use_array, GLuint tex,
                                       int write_depth, int is_field_bg,
                                       int apply_bg_lights, GLuint arena_stp_tex, int arena_stp_layer,
                                       const float *world_mask_uv) {
    BatchState s;
    s.mode = mode;
    s.textured = textured ? 1 : 0;
    s.raw = (textured && raw) ? 1 : 0;
    s.semi = semi ? 1 : 0;
    s.abr = semi ? (abr & 3) : 0;
    s.is_override = (textured && is_override) ? (is_override >= 7 ? is_override : 1) : 0;
    s.use_array = (textured && use_array) ? 1 : 0;
    s.check_mask = gp0_state.check_mask ? 1 : 0;
    s.set_mask = gp0_state.set_mask ? 1 : 0;
    s.write_depth = write_depth;
    s.is_field_bg = is_field_bg ? 1 : 0;
    s.apply_bg_lights = apply_bg_lights ? 1 : 0;
    s.arena_stp_tex = arena_stp_tex;
    s.arena_stp_layer = arena_stp_layer;
    s.world_mask = world_mask_uv != NULL;
    if (world_mask_uv)
        memcpy(s.world_mask_uv, world_mask_uv, sizeof(s.world_mask_uv));
    else
        memset(s.world_mask_uv, 0, sizeof(s.world_mask_uv));
    memset(s.font_fill, 0, sizeof(s.font_fill));
    memset(s.font_outline, 0, sizeof(s.font_outline));
    s.chrome_x = s.chrome_y = 0;
    memset(s.chrome_clut, 0, sizeof(s.chrome_clut));
    s.ax0 = gp0_state.area_x0;
    s.ay0 = gp0_state.area_y0;
    s.ax1 = gp0_state.area_x1;
    s.ay1 = gp0_state.area_y1;
    s.game_mode = wide_native_mode();
    if (s.game_mode) {
        resolve_wide_fb_for_area(s.ax0, s.ay0, s.ax1, s.ay1, s.game_mode,
                                 &s.fb_x, &s.fb_y, &s.fb_w, &s.fb_h);
    } else {
        s.fb_x = s.fb_y = s.fb_w = s.fb_h = 0;
    }
    if (s.textured) {
        s.twin_mx = (int)gp0_state.twin_mask_x;
        s.twin_my = (int)gp0_state.twin_mask_y;
        s.twin_ox = (int)gp0_state.twin_off_x;
        s.twin_oy = (int)gp0_state.twin_off_y;
        s.tex = s.use_array ? 0 : tex;
    } else {
        s.twin_mx = s.twin_my = s.twin_ox = s.twin_oy = 0;
        s.tex = 0;
    }
    return s;
}

static inline int state_equal(const BatchState *a, const BatchState *b) {
    return a->mode == b->mode &&
           a->textured == b->textured &&
           a->raw == b->raw &&
           a->semi == b->semi &&
           a->abr == b->abr &&
           a->is_override == b->is_override &&
           a->use_array == b->use_array &&
           a->check_mask == b->check_mask &&
           a->set_mask == b->set_mask &&
           a->write_depth == b->write_depth &&
           a->is_field_bg == b->is_field_bg &&
           a->apply_bg_lights == b->apply_bg_lights &&
           a->ax0 == b->ax0 &&
           a->ay0 == b->ay0 &&
           a->ax1 == b->ax1 &&
           a->ay1 == b->ay1 &&
           a->fb_x == b->fb_x &&
           a->fb_y == b->fb_y &&
           a->fb_w == b->fb_w &&
           a->fb_h == b->fb_h &&
           a->game_mode == b->game_mode &&
           a->twin_mx == b->twin_mx &&
           a->twin_my == b->twin_my &&
           a->twin_ox == b->twin_ox &&
           a->twin_oy == b->twin_oy &&
           a->tex == b->tex &&
           a->arena_stp_tex == b->arena_stp_tex &&
           a->arena_stp_layer == b->arena_stp_layer &&
           a->world_mask == b->world_mask &&
           (!a->world_mask || !memcmp(a->world_mask_uv, b->world_mask_uv, sizeof(a->world_mask_uv))) &&
           (a->is_override != UI_CHROME_OVERRIDE ||
            (a->chrome_x == b->chrome_x && a->chrome_y == b->chrome_y &&
             !memcmp(a->chrome_clut, b->chrome_clut, sizeof(a->chrome_clut)))) &&
           (a->is_override != HD_FONT_OVERRIDE ||
            (!memcmp(a->font_fill, b->font_fill, sizeof(a->font_fill)) &&
             !memcmp(a->font_outline, b->font_outline, sizeof(a->font_outline))));
}

static void apply_blend_state_wp(int semi, int abr, int field_wing_alpha) {
    if (!semi) {
        p_glDisable(GL_BLEND);
        return;
    }
    p_glEnable(GL_BLEND);
    switch (abr) {
    case 0:
        p_glBlendEquation(GL_FUNC_ADD);
        p_glBlendColor(0.5f, 0.5f, 0.5f, 0.5f);
        p_glBlendFunc(GL_CONSTANT_ALPHA, GL_CONSTANT_ALPHA);
        break;
    case 1:
        p_glBlendEquation(GL_FUNC_ADD);
        if (field_wing_alpha)
            p_glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
        else
            p_glBlendFunc(GL_ONE, GL_ONE);
        break;
    case 2:
        p_glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        p_glBlendFunc(GL_ONE, GL_ONE);
        break;
    default:
        p_glBlendEquation(GL_FUNC_ADD);
        p_glBlendColor(0.25f, 0.25f, 0.25f, 1.0f);
        if (field_wing_alpha)
            p_glBlendFuncSeparate(GL_CONSTANT_COLOR, GL_ONE, GL_ZERO, GL_ONE);
        else
            p_glBlendFunc(GL_CONSTANT_COLOR, GL_ONE);
        break;
    }
}

static void apply_blend_state(int semi, int abr) {
    apply_blend_state_wp(semi, abr, 0);
}

static void apply_chrome_blend(int semi, int abr) {
    p_glEnable(GL_BLEND);
    p_glBlendEquation(semi && abr == 2 ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
    if (!semi) {
        p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        p_glBlendFuncSeparate(GL_SRC_ALPHA, abr == 0 ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE, GL_ZERO, GL_ONE);
    }
}

static void apply_stencil_state(int check_mask, int set_mask) {
    p_glEnable(GL_STENCIL_TEST);
    p_glStencilMask(0x01);
    if (!check_mask && !set_mask) {
        p_glStencilFunc(GL_ALWAYS, 0, 0x01);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    } else if (!check_mask && set_mask) {
        p_glStencilFunc(GL_ALWAYS, 1, 0x01);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    } else if (check_mask && !set_mask) {
        p_glStencilFunc(GL_EQUAL, 0, 0x01);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    } else {
        p_glStencilFunc(GL_EQUAL, 0, 0x01);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
    }
}

static int spread_wide_batch(int fx, int fy, int fw, int fh, int textured) {
    if (batch_state.mode != GL_TRIANGLES || batch_count < 6 || (batch_count % 6) != 0)
        return 0;
    const float fx0 = (float)fx;
    const float fx1 = (float)(fx + fw);
    const float fy0 = (float)fy;
    const float fy1 = (float)(fy + fh);
    const float wide_l = (float)(fx - WIDE16_MARGIN_X);
    const float wide_r = (float)(fx + fw + WIDE16_MARGIN_X);
    int changed = 0;

    for (int i = 0; i + 6 <= batch_count; i += 6) {
        GlVtx *q = &batch_verts[i];
        float min_x = q[0].x, max_x = q[0].x;
        float min_y = q[0].y, max_y = q[0].y;
        for (int k = 1; k < 6; k++) {
            if (q[k].x < min_x) min_x = q[k].x;
            if (q[k].x > max_x) max_x = q[k].x;
            if (q[k].y < min_y) min_y = q[k].y;
            if (q[k].y > max_y) max_y = q[k].y;
        }
        if (max_x <= min_x || max_y <= min_y)
            continue;
        int upright = 1;
        for (int k = 0; k < 6; k++) {
            if ((q[k].x != min_x && q[k].x != max_x) ||
                (q[k].y != min_y && q[k].y != max_y)) {
                upright = 0;
                break;
            }
        }
        if (!upright)
            continue;

        int to_l = 0, to_r = 0;
        if (!textured) {
            const float w = max_x - min_x;
            const float h = max_y - min_y;
            const int whole_x = (min_x <= fx0 + 0.5f && max_x >= fx1 - 1.5f);
            to_l = whole_x || (min_x <= fx0 + 0.5f && max_x > fx0 + 0.5f &&
                               (min_x < fx0 - 0.5f || (w >= 8.0f && h >= 8.0f)));
            to_r = whole_x || (max_x >= fx1 - 1.5f && min_x < fx1 - 1.5f &&
                               (max_x > fx1 + 0.5f || (w >= 8.0f && h >= 8.0f)));
        } else {
            /* Only spread full-screen textured upright overlays (e.g. summon veils). */
            if (min_x <= fx0 + 0.5f && max_x >= fx1 - 1.5f &&
                min_y <= fy0 + 0.5f && max_y >= fy1 - 1.5f) {
                to_l = 1;
                to_r = 1;
            }
        }

        if (to_l || to_r) {
            for (int k = 0; k < 6; k++) {
                if (to_l && q[k].x == min_x) {
                    q[k].x = wide_l;
                    changed = 1;
                } else if (to_r && q[k].x == max_x) {
                    q[k].x = wide_r;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

static GLint vbo_upload(const GlVtx *verts, int count) {
    const size_t cap_bytes = (size_t)VBO_RING_VERTS * sizeof(GlVtx);
    const size_t bytes = (size_t)count * sizeof(GlVtx);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
    if (vbo_vert_offset + count > VBO_RING_VERTS) {
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)cap_bytes, NULL, GL_STREAM_DRAW);
        vbo_vert_offset = 0;
    }
    const GLint first = vbo_vert_offset;
    p_glBufferSubData(GL_ARRAY_BUFFER,
                      (GLintptr)((size_t)first * sizeof(GlVtx)),
                      (GLsizeiptr)bytes, verts);
    vbo_vert_offset += count;
    return first;
}

static void emit_batch_draw_calls(int field_wing_mode, GLint first_vert) {
    const int chrome = batch_state.is_override == UI_CHROME_OVERRIDE;
    if (batch_state.is_override == HD_FONT_OVERRIDE) {
        p_glUniform1i(loc_stp_pass, 0);
        p_glEnable(GL_BLEND);
        if (!batch_state.semi || batch_state.abr == 0) {
            p_glBlendEquation(GL_FUNC_ADD);
            if (field_wing_mode)
                p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            else
                p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        } else if (batch_state.abr == 2) {
            p_glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
            if (field_wing_mode)
                p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);
            else
                p_glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        } else {
            p_glBlendEquation(GL_FUNC_ADD);
            if (field_wing_mode)
                p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);
            else
                p_glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        }
        apply_stencil_state(batch_state.check_mask, batch_state.set_mask);
        if (batch_state.write_depth == 2 ||
            (batch_state.write_depth == 1 && (!batch_state.semi || field_wing_mode))) {
            p_glEnable(GL_DEPTH_TEST);
            p_glDepthFunc(GL_ALWAYS);
            p_glDepthMask(GL_TRUE);
        } else {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
        }
        p_glDrawArrays(batch_state.mode, first_vert, batch_count);
        return;
    }
    if (batch_state.textured && batch_state.semi) {
        const int defer_stencil = chrome && batch_state.check_mask && batch_state.set_mask;
        /* Pass 1: opaque non-STP pixels (bit 15 = 0). */
        p_glUniform1i(loc_stp_pass, 1);
        if (chrome) apply_chrome_blend(0, 0);
        else apply_blend_state_wp(0, 0, field_wing_mode);
        apply_stencil_state(batch_state.check_mask, batch_state.set_mask);
        if (defer_stencil) p_glStencilMask(0);
        if (batch_state.write_depth != 0) {
            p_glEnable(GL_DEPTH_TEST);
            p_glDepthFunc(GL_ALWAYS);
            p_glDepthMask(GL_TRUE);
        } else {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
        }
        p_glDrawArrays(batch_state.mode, first_vert, batch_count);

        /* Pass 2: semi-transparent STP pixels (bit 15 = 1). */
        /* A mixed chrome sample can touch both passes. Defer the mask write
         * to pass 2 when setting it in pass 1 would block its own STP term. */
        p_glUniform1i(loc_stp_pass, defer_stencil ? 4 : 2);
        if (chrome) apply_chrome_blend(1, batch_state.abr);
        else apply_blend_state_wp(1, batch_state.abr, field_wing_mode);
        apply_stencil_state(batch_state.check_mask, 1);
        if (batch_state.write_depth == 2 || (field_wing_mode && batch_state.write_depth == 1)) {
            p_glEnable(GL_DEPTH_TEST);
            p_glDepthFunc(GL_ALWAYS);
            p_glDepthMask(GL_TRUE);
        } else {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
        }
        p_glDrawArrays(batch_state.mode, first_vert, batch_count);
    } else {
        p_glUniform1i(loc_stp_pass, 0);
        if (chrome) apply_chrome_blend(0, 0);
        else apply_blend_state_wp(batch_state.semi, batch_state.abr, field_wing_mode);
        apply_stencil_state(batch_state.check_mask, batch_state.set_mask);
        if (batch_state.write_depth == 2 ||
            (batch_state.write_depth == 1 && (!batch_state.semi || field_wing_mode))) {
            p_glEnable(GL_DEPTH_TEST);
            p_glDepthFunc(GL_ALWAYS);
            p_glDepthMask(GL_TRUE);
        } else {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
        }
        p_glDrawArrays(batch_state.mode, first_vert, batch_count);
    }
}

void gl_backend_flush(void) {
    if (!initialized || !fbo || batch_count <= 0) {
        batch_count = 0;
        if (!ot_bg_active)
            ot_flush_state_reset();
        return;
    }

    int ax0 = batch_state.ax0;
    int ay0 = batch_state.ay0;
    int ax1 = batch_state.ax1;
    int ay1 = batch_state.ay1;
    if (ax0 < 0) ax0 = 0;
    if (ay0 < 0) ay0 = 0;
    if (ax1 > VRAM_W - 1) ax1 = VRAM_W - 1;
    if (ay1 > VRAM_H - 1) ay1 = VRAM_H - 1;
    if (ax1 < ax0 || ay1 < ay0) {
        batch_count = 0;
        if (!ot_bg_active)
            ot_flush_state_reset();
        return;
    }

    const int want_wide = (widescreen_on && backend_active &&
                           (batch_state.game_mode == 1 || batch_state.game_mode == 2 || batch_state.game_mode == 3) &&
                           !(batch_state.game_mode == 1 && (batch_state.write_depth == 2 || batch_state.is_field_bg || batch_state.is_override == 4)) &&
                           batch_state.fb_w == 320 && batch_state.fb_h >= 200);
    WidePlane *wp = NULL;
    int wx0 = 0, wy0 = 0, wx1 = 0, wy1 = 0;
    int have_wp = 0;
    if (want_wide) {
        wp = wide_plane_get(batch_state.fb_x, batch_state.fb_y,
                            batch_state.fb_w, batch_state.fb_h,
                            batch_state.game_mode);
        if (wp && wide_plane_scissor(wp, ax0, ay0, ax1, ay1, &wx0, &wy0, &wx1, &wy1))
            have_wp = 1;
    }

    /* In World Map (mode 3) 16:9 Hor+, gl_backend_present_wide() blits
     * native_wp->fbo directly (and gl_copy/capture_fb_sample sync from wp->fbo),
     * so skip the redundant main-FBO draw on both native and interpolated frames. */
    const int skip_main_fbo = (have_wp &&
        (batch_state.game_mode == 3 ||
         (interp_subframe_on && batch_state.game_mode == 2)));

    const float sub_ox = (interp_subframe_on && batch_state.write_depth != 2) ? interp_subframe_ofs_x : 0.0f;
    const float sub_oy = (interp_subframe_on && batch_state.write_depth != 2) ? interp_subframe_ofs_y : 0.0f;
    if (!ot_flush_bound) {
        p_glUseProgram(prog);
        p_glBindVertexArray(vao);
        p_glEnable(GL_SCISSOR_TEST);
        ot_bound_fbo = 0;
        ot_scissor_w = -1;
    }
    p_glUniform1i(loc_textured, batch_state.textured);
    p_glUniform1i(loc_raw, batch_state.raw);
    p_glUniform1i(loc_is_override, batch_state.use_array ? 5 : batch_state.is_override);
    p_glUniform2i(loc_twin_mask, batch_state.twin_mx, batch_state.twin_my);
    p_glUniform2i(loc_twin_off, batch_state.twin_ox, batch_state.twin_oy);
    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, sub_ox, sub_oy);

    const int use_bg_lights = (batch_state.apply_bg_lights && ot_bg_light_count > 0)
                              ? ot_bg_light_count : 0;
    if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, use_bg_lights);
    if (use_bg_lights > 0) {
        if (loc_bg_light_pos >= 0) p_glUniform2fv(loc_bg_light_pos, use_bg_lights, ot_bg_light_pos);
        if (loc_bg_light_color >= 0) p_glUniform3fv(loc_bg_light_color, use_bg_lights, ot_bg_light_color);
        if (loc_bg_light_radius >= 0) p_glUniform1fv(loc_bg_light_radius, use_bg_lights, ot_bg_light_radius);
    }

    if (batch_state.textured) {
        if (batch_state.use_array) {
            p_glActiveTexture(GL_TEXTURE1);
            p_glBindTexture(GL_TEXTURE_2D_ARRAY, page_array_tex);
            p_glActiveTexture(GL_TEXTURE0);
        } else {
            p_glActiveTexture(GL_TEXTURE0);
            p_glBindTexture(GL_TEXTURE_2D, batch_state.tex);
        }
        if (batch_state.is_override == WORLD_TEXTURE_OVERRIDE || batch_state.is_override == UI_SPRITE_OVERRIDE) {
            p_glUniform1i(loc_world_mask, batch_state.world_mask);
            if (batch_state.world_mask) {
                p_glUniform2f(loc_world_mask_scale, batch_state.world_mask_uv[0], batch_state.world_mask_uv[1]);
                p_glUniform2f(loc_world_mask_offset, batch_state.world_mask_uv[2], batch_state.world_mask_uv[3]);
            }
        }
        if (batch_state.is_override == HD_FONT_OVERRIDE) {
            if (loc_font_fill >= 0) p_glUniform4fv(loc_font_fill, 1, batch_state.font_fill);
            if (loc_font_outline >= 0) p_glUniform4fv(loc_font_outline, 1, batch_state.font_outline);
        }
        if (batch_state.is_override == UI_CHROME_OVERRIDE) {
            p_glUniform2i(loc_chrome_offset, batch_state.chrome_x, batch_state.chrome_y);
            p_glUniform1fv(loc_chrome_clut, 16, batch_state.chrome_clut);
            p_glUniform1i(loc_chrome_abr, batch_state.abr);
        }
        if ((batch_state.is_override == ARENA_TEXTURE_OVERRIDE && batch_state.semi) || batch_state.world_mask) {
            p_glUniform1i(loc_arena_stp_layer, batch_state.arena_stp_layer);
            if (batch_state.arena_stp_layer >= 0) {
                p_glActiveTexture(GL_TEXTURE1);
                p_glBindTexture(GL_TEXTURE_2D_ARRAY, page_array_tex);
            } else {
                p_glActiveTexture(GL_TEXTURE2);
                p_glBindTexture(GL_TEXTURE_2D, batch_state.arena_stp_tex);
            }
            p_glActiveTexture(GL_TEXTURE0);
        }
    }

    GLint first_vert = 0;
    int uploaded = 0;

    if (!skip_main_fbo) {
        first_vert = vbo_upload(batch_verts, batch_count);
        uploaded = 1;
        if (ot_bound_fbo != fbo) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
            ot_bound_fbo = fbo;
        }
        const GLint sx = ax0 * fbo_scale;
        const GLint sy = ay0 * fbo_scale;
        const GLint sw = (ax1 - ax0 + 1) * fbo_scale;
        const GLint sh = (ay1 - ay0 + 1) * fbo_scale;
        if (sx != ot_scissor_x || sy != ot_scissor_y || sw != ot_scissor_w || sh != ot_scissor_h) {
            p_glScissor(sx, sy, sw, sh);
            ot_scissor_x = sx;
            ot_scissor_y = sy;
            ot_scissor_w = sw;
            ot_scissor_h = sh;
        }
        emit_batch_draw_calls(0, first_vert);
    }

    /* Mirror native 3D Field (mode 1), Battle (mode 2) & World Map (mode 3)
     * batches into the 426px 16:9 Hor+ wide plane so off-center PS1 geometry
     * renders unclipped across [-53 .. +373] while 2D HUD/menus stay unstretched
     * in the center. In Field mode, skip side-OT UI/fade batches and SPRT_16
     * field background tiles (which Step 2 renders across the wings in exact OT
     * order) so field_wp holds only non-BG scene geometry (characters, NPCs,
     * 3D props, effects) with real OT depth. */
    if (have_wp) {
        const int is_wm_swirl_mesh = (batch_state.game_mode == 3 &&
                                      batch_state.is_override == 4 &&
                                      fb_sample_wide_valid &&
                                      fb_sample_wide_tex != 0);
        const int is_wm_swirl_flash = (batch_state.game_mode == 3 &&
                                       !batch_state.textured &&
                                       batch_state.semi &&
                                       batch_state.abr == 2 &&
                                       gl_world_is_battle_swirl());
        if (is_wm_swirl_mesh || is_wm_swirl_flash) {
            const float cx = (float)wp->fx + 0.5f * (float)wp->fw;
            const float sx = (float)(wp->fw + 2 * wp->margin_x) / (float)wp->fw;
            for (int i = 0; i < batch_count; i++) {
                batch_verts[i].x = cx + (batch_verts[i].x - cx) * sx;
            }
            first_vert = vbo_upload(batch_verts, batch_count);
            uploaded = 1;
            if (is_wm_swirl_mesh) {
                p_glActiveTexture(GL_TEXTURE0);
                p_glBindTexture(GL_TEXTURE_2D, fb_sample_wide_tex);
            }
        } else if (batch_state.game_mode != 1 &&
                   spread_wide_batch(wp->fx, wp->fy, wp->fw, wp->fh, batch_state.textured)) {
            first_vert = vbo_upload(batch_verts, batch_count);
            uploaded = 1;
        } else if (!uploaded) {
            first_vert = vbo_upload(batch_verts, batch_count);
            uploaded = 1;
        }
        if (ot_bound_fbo != wp->fbo) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, wp->fbo);
            p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
            ot_bound_fbo = wp->fbo;
        }
        {
            const GLint sx = wx0 * fbo_scale;
            const GLint sy = wy0 * fbo_scale;
            const GLint sw = (wx1 - wx0 + 1) * fbo_scale;
            const GLint sh = (wy1 - wy0 + 1) * fbo_scale;
            if (sx != ot_scissor_x || sy != ot_scissor_y || sw != ot_scissor_w || sh != ot_scissor_h) {
                p_glScissor(sx, sy, sw, sh);
                ot_scissor_x = sx;
                ot_scissor_y = sy;
                ot_scissor_w = sw;
                ot_scissor_h = sh;
            }
        }
        if (loc_pos_offset >= 0) {
            p_glUniform2f(loc_pos_offset, (float)(wp->margin_x - wp->fx) + sub_ox,
                          (float)(-wp->fy) + sub_oy);
        }
        emit_batch_draw_calls(batch_state.game_mode == 1, first_vert);
    }

    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
    if (use_bg_lights > 0 && loc_bg_light_count >= 0)
        p_glUniform1i(loc_bg_light_count, 0);

    stat_flushes++;
    if (batch_state.is_field_bg && batch_state.textured)
        stat_bg_sprite_flushes++;
    batch_count = 0;

    if (ot_bg_active) {
        ot_flush_bound = 1;
    } else {
        /* Restore clean default state so gl_present.c is never affected. */
        p_glDisable(GL_DEPTH_TEST);
        p_glDepthMask(GL_TRUE);
        p_glDisable(GL_SCISSOR_TEST);
        p_glDisable(GL_STENCIL_TEST);
        p_glDisable(GL_BLEND);
        p_glStencilMask(0xFF);
        p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        ot_flush_bound = 0;
        ot_bound_fbo = 0;
        ot_scissor_w = -1;
    }
}

static void prepare_batch(GLenum mode, int textured, int raw, int semi, int abr,
                          int is_override, int use_array, GLuint tex, int write_depth, int is_field_bg,
                          int apply_bg_lights, int needed_verts, GLuint arena_stp_tex, int arena_stp_layer,
                          const float *world_mask_uv) {
    BatchState next = capture_state(mode, textured, raw, semi, abr, is_override, use_array, tex,
                                    write_depth, is_field_bg, apply_bg_lights, arena_stp_tex, arena_stp_layer, world_mask_uv);
    if (batch_count > 0 && (!state_equal(&batch_state, &next) || batch_count + needed_verts > BATCH_MAX_VERTS)) {
        gl_backend_flush();
    }
    if (batch_count == 0) {
        batch_state = next;
    }
}

static void prepare_batch_font(const Gp0Mode *m, int semi, GLuint tex, int wd,
                               const float fill[4], const float outline[4]) {
    BatchState next = capture_state(GL_TRIANGLES, 1, m->raw, semi, m->abr,
                                    HD_FONT_OVERRIDE, 0, tex, wd, 0, 0, 0, -1, NULL);
    memcpy(next.font_fill, fill, sizeof(next.font_fill));
    memcpy(next.font_outline, outline, sizeof(next.font_outline));
    if (batch_count > 0 && (!state_equal(&batch_state, &next) || batch_count + 6 > BATCH_MAX_VERTS)) {
        gl_backend_flush();
    }
    if (batch_count == 0) {
        batch_state = next;
    }
}

static inline void emit_vtx_a(float x, float y, float z, float u, float v,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    GlVtx *dst = &batch_verts[batch_count++];
    dst->x = x;
    dst->y = y;
    dst->z = z;
    dst->u = u;
    dst->v = v;
    dst->r = r;
    dst->g = g;
    dst->b = b;
    dst->a = a;
}

static inline void emit_vtx(float x, float y, float z, float u, float v, uint8_t r, uint8_t g, uint8_t b) {
    emit_vtx_a(x, y, z, u, v, r, g, b, 255);
}

static void tile_batch_flush(TileBatch *tb) {
    if (!tb || tb->count <= 0)
        return;

    p_glUniform1i(loc_raw, tb->raw ? 1 : 0);
    p_glUniform1i(loc_is_override, tb->use_array ? 5 : (tb->is_ov ? 1 : 0));
    if (tb->use_array) {
        p_glActiveTexture(GL_TEXTURE1);
        p_glBindTexture(GL_TEXTURE_2D_ARRAY, page_array_tex);
        p_glActiveTexture(GL_TEXTURE0);
    } else {
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, tb->tex);
    }
    const GLint first_vert = vbo_upload(batch_verts, tb->count);

    if (tb->semi) {
        p_glUniform1i(loc_stp_pass, 1);
        apply_blend_state(0, 0);
        p_glDepthMask(GL_TRUE);
        p_glDrawArrays(GL_TRIANGLES, first_vert, tb->count);

        p_glUniform1i(loc_stp_pass, 2);
        apply_blend_state(1, tb->abr);
        p_glDepthMask(GL_FALSE);
        p_glDrawArrays(GL_TRIANGLES, first_vert, tb->count);
    } else {
        p_glUniform1i(loc_stp_pass, 0);
        apply_blend_state(0, 0);
        p_glDepthMask(GL_TRUE);
        p_glDrawArrays(GL_TRIANGLES, first_vert, tb->count);
    }

    stat_wing_flushes++;
    tb->count = 0;
}

static void tile_batch_push(TileBatch *tb, const Gp0Mode *m,
                            float x0, float y0, float z,
                            float u0, float v0,
                            uint8_t r, uint8_t g, uint8_t b) {
    int is_ov = 0;
    int tex_layer = -1;
    GLuint tex = get_gl_texture(m, &is_ov, &tex_layer);
    if (!tex)
        return;

    const int use_array = (tex_layer >= 0);
    const GLuint batch_tex = use_array ? 0 : tex;
    const int raw = m->raw ? 1 : 0;
    const int semi = m->semi ? 1 : 0;
    const int abr = semi ? (m->abr & 3) : 0;
    const uint8_t va = use_array ? (uint8_t)tex_layer : 255u;

    if (tb->count > 0 &&
        (tb->raw != raw || tb->semi != semi || tb->abr != abr ||
         tb->is_ov != (is_ov ? 1 : 0) || tb->use_array != use_array ||
         tb->tex != batch_tex || tb->count + 6 > BATCH_MAX_VERTS)) {
        tile_batch_flush(tb);
    }
    if (tb->count == 0) {
        tb->raw = raw;
        tb->semi = semi;
        tb->abr = abr;
        tb->is_ov = is_ov ? 1 : 0;
        tb->use_array = use_array;
        tb->tex = batch_tex;
    }

    const float x1 = x0 + 16.0f;
    const float y1 = y0 + 16.0f;
    const float u1 = u0 + 16.0f;
    const float v1 = v0 + 16.0f;
    GlVtx *dst = &batch_verts[tb->count];
    dst[0] = (GlVtx){ x0, y0, z, u0, v0, r, g, b, va };
    dst[1] = (GlVtx){ x1, y0, z, u1, v0, r, g, b, va };
    dst[2] = (GlVtx){ x0, y1, z, u0, v1, r, g, b, va };
    dst[3] = (GlVtx){ x1, y0, z, u1, v0, r, g, b, va };
    dst[4] = (GlVtx){ x1, y1, z, u1, v1, r, g, b, va };
    dst[5] = (GlVtx){ x0, y1, z, u0, v1, r, g, b, va };
    tb->count += 6;
    stat_wing_tiles++;
}

static BgPassSlot *bg_find_pass(int dx, int dy) {
    for (int i = 0; i < 2; i++)
        if (bg_pass_done[i].valid && bg_pass_done[i].dx == dx && bg_pass_done[i].dy == dy)
            return &bg_pass_done[i];
    return NULL;
}

static BgPassSlot *bg_pass_for_draw(int dx, int dy) {
    BgPassSlot *slot = bg_find_pass(dx, dy);
    if (slot)
        return slot;
    for (int i = 0; i < 2; i++)
        if (!bg_pass_done[i].valid)
            return &bg_pass_done[i];
    return &bg_pass_done[dx != 0];
}

static int bg_cmp_frame_layer(const void *a, const void *b) {
    const BgFrameLayer *left = a, *right = b;
    if (left->ot_slot != right->ot_slot)
        return left->ot_slot < right->ot_slot ? 1 : -1;
    /* fldbg_draw adds overlays in index order and the OT walks LIFO. */
    if (left->layer->source.overlay != right->layer->source.overlay)
        return right->layer->source.overlay - left->layer->source.overlay;
    return bg_cmp_ov_layer(left->layer, right->layer);
}

static void bg_rebase_subframe_overlay(GlBgOverlayState *state, int index,
                                       const GlBgOverlayFrame *scene) {
    const GlBgOverlayFrame *base = &bg_subframe_source;
    if (!interp_subframe_on || base->count != scene->count ||
        base->data != scene->data || base->camera != scene->camera)
        return;
    const GlBgOverlayState *prev = &base->overlays[index];
    if ((state->flags | prev->flags) & GL_BG_SKEW_LOOP)
        return;

    /* Keep the displayed tick's visibility, tint and loop phase when the
     * interpolation pass rebuilds the OT with a midpoint camera. Its native
     * packets still belong to the idle draw buffer used by this OT walk. */
    const uintptr_t packets = state->packets;
    *state = *prev;
    state->packets = packets;
    const int dx = scene->screen_x - base->screen_x;
    const int dy = scene->screen_y - base->screen_y;
    state->x = (int16_t)(state->x + dx);
    state->y = (int16_t)(state->y + dy);
    if (!(state->flags & GL_BG_SCREEN)) {
        state->viewport_x = (int16_t)(state->viewport_x + dx);
        state->viewport_y = (int16_t)(state->viewport_y + dy);
    }
    if (state->flags & GL_BG_PARALLAX) {
        const int fx = state->frac_x - dx * state->scroll_x;
        const int fy = state->frac_y - dy * state->scroll_y;
        state->x = (int16_t)(state->x + (fx >> 8));
        state->y = (int16_t)(state->y + (fy >> 8));
        state->frac_x = fx & 0xff;
        state->frac_y = fy & 0xff;
    }
}

static void bg_prepare_overlay_pass(BgOverlayPass *pass, const uint32_t *ot) {
    pass->layer_count = 0;
    pass->scene.count = 0;
    pass->scene.packet_count = 0;
    memset(pass->replaced, 0, sizeof(pass->replaced));
    if (!bg_ov_overlay_tiles || bg_dump_state || ot_bg_hidden ||
        !gl_scene_snapshot_bg(ot, &pass->scene) || pass->scene.camera != bg_ov_camera_id)
        return;

    for (int i = 0; i < pass->scene.count; i++) {
        GlBgOverlayState *state = &pass->scene.overlays[i];
        if (!state->packets || state->tile_count != bg_ov_overlay_tiles[i] ||
            state->camera != pass->scene.camera || (state->flags & GL_BG_SKEW_LOOP))
            continue;
        bg_rebase_subframe_overlay(state, i, &pass->scene);
        if ((state->flags & GL_BG_LOOP) &&
            (state->viewport_w <= 0 || state->viewport_h <= 0 ||
             (state->scroll_x && !state->width) || (state->scroll_y && !state->height)))
            continue;
        pass->replaced[i] = 1;
    }

    for (int i = 0; i < bg_ov_layer_count; i++) {
        const BgOverrideLayer *layer = &bg_ov_layers[i];
        int overlay = layer->source.overlay;
        const GlBgOverlayState *state = &pass->scene.overlays[overlay];
        if (!layer->tex || !pass->replaced[overlay] || !(state->flags & GL_BG_VISIBLE))
            continue;
        int depth = (int16_t)(state->depth + layer->source.ot);
        if (depth >= 8 && depth <= 0xff8)
            pass->layers[pass->layer_count++] = (BgFrameLayer){layer, (uint32_t)depth};
    }
    qsort(pass->layers, pass->layer_count, sizeof(*pass->layers), bg_cmp_frame_layer);
}

static void bg_ov_mark_done(int dx, int dy, int field_id, int saw_bg,
                            int has_ofs, int ofx, int ofy, int ofs_x, int ofs_y,
                            int fade_count, const BgFadeQuad *fades,
                            int bg_hidden) {
    BgPassSlot *slot = ot_bg_pass;
    slot->valid = 1;
    slot->dx = dx;
    slot->dy = dy;
    slot->field_id = field_id;
    slot->saw_bg = saw_bg;
    slot->has_ofs = has_ofs;
    slot->ofx = ofx;
    slot->ofy = ofy;
    slot->ofs_x = ofs_x;
    slot->ofs_y = ofs_y;
    slot->bg_hidden = bg_hidden;
    slot->subframe = interp_subframe_on;
    if (fade_count < 0) fade_count = 0;
    if (fade_count > 4) fade_count = 4;
    slot->fade_count = fade_count;
    if (fade_count > 0 && fades) {
        memcpy(slot->fades, fades, (size_t)fade_count * sizeof(BgFadeQuad));
    }
}

static void draw_bg_override_quad(const BgOverrideLayer *ol, const GlVtx q[6], int raw) {
    if (!ol)
        return;

    const int draw_base = (ol->tex != 0);
    const int draw_em = (bg_emissive_on && ol->emissive.tex != 0 && ol->emissive.strength > 0.0f);
    if (!draw_base && !draw_em)
        return;

    p_glUniform1i(loc_raw, raw);

    if (draw_base) {
        const GLint first_vert = vbo_upload(q, 6);
        p_glUniform1i(loc_is_override, 6); /* Premultiplied field background. */
        p_glBindTexture(GL_TEXTURE_2D, ol->tex);
        if (ol->semi) {
            p_glUniform1i(loc_stp_pass, 0);
            apply_blend_state(1, ol->abr);
            p_glDepthMask(GL_FALSE);
        } else {
            p_glUniform1i(loc_stp_pass, 3);
            apply_blend_state(0, 0);
            p_glDepthMask(GL_TRUE);
        }
        p_glDrawArrays(GL_TRIANGLES, first_vert, 6);
    }

    if (draw_em) {
        GlVtx eq[6];
        memcpy(eq, q, sizeof(eq));
        static const float u[6] = {0, 1, 0, 1, 1, 0};
        static const float v[6] = {0, 0, 1, 0, 1, 1};
        for (int k = 0; k < 6; k++) {
            eq[k].x += ol->emissive.offset_x;
            eq[k].y += ol->emissive.offset_y;
            eq[k].u = u[k];
            eq[k].v = v[k];
        }
        const GLint em_first = vbo_upload(eq, 6);
        p_glUniform1i(loc_is_override, 3);
        p_glUniform1i(loc_stp_pass, 0);
        if (loc_emissive_strength >= 0)
            p_glUniform1f(loc_emissive_strength, ol->emissive.strength);
        p_glBindTexture(GL_TEXTURE_2D, ol->emissive.tex);
        apply_blend_state(1, 1); /* Unlit additive: GL_ONE, GL_ONE */
        p_glDepthMask(GL_FALSE);
        p_glDrawArrays(GL_TRIANGLES, em_first, 6);
    }
}

typedef struct {
    float origin_x, origin_y;  /* GPU coordinates of the PS1 screen origin */
    float left, top, right, bottom; /* target bounds in PS1 screen coordinates */
    int dw, dh;
    int has_ofs, ofx, ofy;
} BgLayerView;

typedef struct {
    float pos, start, end; /* screen position and source interval in PS1 pixels */
} BgAxisSpan;

static int bg_clip_span(BgAxisSpan *span, float lo, float hi) {
    if (span->pos < lo) {
        span->start += lo - span->pos;
        span->pos = lo;
    }
    if (span->pos + span->end - span->start > hi)
        span->end = span->start + hi - span->pos;
    return span->end > span->start;
}

static void bg_draw_layer_spans(const BgOverrideLayer *layer, uint32_t depth,
                                const GlBgOverlayState *state, const BgLayerView *view,
                                BgAxisSpan x, BgAxisSpan y) {
    const float du = (layer->u1 - layer->u0) / layer->base_w;
    const float dv = (layer->v1 - layer->v0) / layer->base_h;
    const float u0 = layer->u0 + du * x.start, u1 = layer->u0 + du * x.end;
    const float v0 = layer->v0 + dv * y.start, v1 = layer->v0 + dv * y.end;
    const float x0 = view->origin_x + x.pos, x1 = x0 + x.end - x.start;
    const float y0 = view->origin_y + y.pos, y1 = y0 + y.end - y.start;
    const float z = 2.0f * fminf((float)depth / OT_DEPTH_SCALE, 1.0f) - 1.0f;
    const uint8_t r = state ? state->r : 128;
    const uint8_t g = state ? state->g : 128;
    const uint8_t b = state ? state->b : 128;
    const GlVtx q[6] = {
        {x0, y0, z, u0, v0, r, g, b, 255}, {x1, y0, z, u1, v0, r, g, b, 255},
        {x0, y1, z, u0, v1, r, g, b, 255}, {x1, y0, z, u1, v0, r, g, b, 255},
        {x1, y1, z, u1, v1, r, g, b, 255}, {x0, y1, z, u0, v1, r, g, b, 255}
    };
    draw_bg_override_quad(layer, q, !state || state->raw);
}

typedef struct {
    int origin, offset, size, period;
    int anchored, horizontal;
} BgLoopAxis;

/* Match fldbg_drawOverlay, including signed remainder, the 16px boundary
 * branch and the original negative-Y correction using scrollX. */
static BgLoopAxis bg_loop_axis(const GlBgOverlayState *state, int horizontal) {
    const int scroll = horizontal ? state->scroll_x : state->scroll_y;
    const int frac = horizontal ? state->frac_x : state->frac_y;
    BgLoopAxis axis = {
        .origin = horizontal ? state->x : state->y,
        .offset = horizontal ? state->viewport_x : state->viewport_y,
        .size = horizontal ? state->viewport_w : state->viewport_h,
        .period = scroll ? (horizontal ? state->width : state->height) : 0,
        .anchored = (state->flags & GL_BG_SCREEN) != 0,
        .horizontal = horizontal
    };
    if (scroll < 0)
        axis.origin = (int16_t)(axis.origin + ((frac + 0x100 - state->scroll_x) >> 8));
    if (axis.period) {
        int edge = axis.size - axis.period;
        axis.origin = (int16_t)((axis.origin - edge) % axis.period + edge);
    }
    return axis;
}

static int bg_loop_anchor(const BgLoopAxis *axis, int local, int *screen) {
    int pos = (int16_t)(axis->origin + local);
    if (axis->period) {
        if (pos + 16 >= axis->period)
            pos = (int16_t)(pos - axis->period);
        else if (pos < -15)
            pos = (int16_t)(pos + axis->period);
    }
    if (axis->anchored || axis->period) {
        *screen = (int16_t)(pos + axis->offset);
        return pos + axis->offset >= -15 &&
               pos < axis->size + (axis->anchored && axis->horizontal);
    }
    *screen = pos;
    return pos >= -15 && pos < axis->offset + axis->size;
}

enum { BG_LOOP_SPANS = 160 };

static void bg_add_loop_span(BgAxisSpan spans[BG_LOOP_SPANS], int *count,
                             int position, int source, float lo, float hi) {
    BgAxisSpan span = {(float)position, (float)source, (float)(source + 16)};
    if (!bg_clip_span(&span, lo, hi))
        return;
    if (*count) {
        BgAxisSpan *prev = &spans[*count - 1];
        if (prev->end == span.start && prev->pos - prev->start == span.pos - span.start) {
            prev->end = span.end;
            return;
        }
    }
    if (*count < BG_LOOP_SPANS)
        spans[(*count)++] = span;
}

static int bg_loop_spans(const BgLoopAxis *axis, int rel, int length, int center,
                         float lo, float hi, BgAxisSpan spans[BG_LOOP_SPANS]) {
    int count = 0;
    /* Extend world loops and screen loops whose viewport covers the center.
     * A smaller screen viewport retains its authored tile culling. */
    const int full_axis = !axis->anchored || (axis->offset <= 0 && axis->offset + axis->size >= center);
    const int repeat = full_axis && axis->period >= 16 && rel + length <= axis->period;
    const float native_lo = (axis->anchored || repeat) ? fmaxf(lo, 0.0f) : lo;
    const float native_hi = (axis->anchored || repeat) ? fminf(hi, (float)center) : hi;
    for (int src = 0; src < length; src += 16) {
        int position;
        if (bg_loop_anchor(axis, rel + src, &position))
            bg_add_loop_span(spans, &count, position, src, native_lo, native_hi);
    }
    if (repeat) {
        const float limits[2][2] = {{lo, fminf(hi, 0.0f)}, {fmaxf(lo, (float)center), hi}};
        for (int side = 0; side < 2; side++) {
            const float start = limits[side][0], end = limits[side][1];
            if (end <= start)
                continue;
            const int origin = axis->origin + axis->offset + rel;
            int position = origin + (int)floorf((start - origin - length) / axis->period) * axis->period;
            for (; position < end; position += axis->period)
                for (int src = 0; src < length; src += 16)
                    bg_add_loop_span(spans, &count, position + src, src, start, end);
        }
    }
    return count;
}

static void bg_draw_layer(const BgOverrideLayer *layer, uint32_t depth,
                          const GlBgOverlayState *state, const BgLayerView *view) {
    if (state && (state->flags & GL_BG_LOOP)) {
        BgLoopAxis x = bg_loop_axis(state, 1), y = bg_loop_axis(state, 0);
        BgAxisSpan xs[BG_LOOP_SPANS], ys[BG_LOOP_SPANS];
        int nx = bg_loop_spans(&x, layer->source.x, layer->base_w, view->dw, view->left, view->right, xs);
        int ny = bg_loop_spans(&y, layer->source.y, layer->base_h, view->dh, view->top, view->bottom, ys);
        for (int j = 0; j < ny; j++)
            for (int i = 0; i < nx; i++)
                bg_draw_layer_spans(layer, depth, state, view, xs[i], ys[j]);
        return;
    }
    float x, y;
    if (state) {
        x = (float)(state->x + layer->source.x);
        y = (float)(state->y + layer->source.y);
    } else if (layer->has_origin) {
        if (!view->has_ofs)
            return;
        x = (float)(layer->origin_x + view->ofx);
        y = (float)(layer->origin_y + view->ofy);
    } else {
        x = (float)((view->has_ofs && bg_ov_has_dump_ofs) ? view->ofx - bg_ov_dump_ofx : 0);
        y = (float)((view->has_ofs && bg_ov_has_dump_ofs) ? view->ofy - bg_ov_dump_ofy : 0);
    }
    BgAxisSpan xs = {x, 0, (float)layer->base_w};
    BgAxisSpan ys = {y, 0, (float)layer->base_h};
    /* A lone SCREEN bit takes the ordinary PS1 branch. Its pixels still
     * belong to the center view, so it contributes no room-sized wings. */
    if (state && (state->flags & GL_BG_SCREEN) &&
        (!bg_clip_span(&xs, 0, (float)view->dw) || !bg_clip_span(&ys, 0, (float)view->dh)))
        return;
    bg_draw_layer_spans(layer, depth, state, view, xs, ys);
}

static void bg_ov_draw_single_layer(const BgOverrideLayer *layer, uint32_t depth,
                                    const GlBgOverlayState *state) {
    if (ot_bg_aw <= 0 || ot_bg_ah <= 0)
        return;
    const float sub_ox = interp_subframe_on ? interp_subframe_ofs_x : 0.0f;
    const float sub_oy = interp_subframe_on ? interp_subframe_ofs_y : 0.0f;
    const BgLayerView view = {
        .origin_x = ot_bg_ofs_x + sub_ox, .origin_y = ot_bg_ofs_y + sub_oy,
        .right = (float)ot_bg_aw, .bottom = (float)ot_bg_ah,
        .dw = ot_bg_aw, .dh = ot_bg_ah,
        .has_ofs = ot_bg_has_ofs, .ofx = ot_bg_ofx, .ofy = ot_bg_ofy
    };

    ot_flush_state_reset();
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(ot_bg_ax0 * fbo_scale, ot_bg_ay0 * fbo_scale, ot_bg_aw * fbo_scale, ot_bg_ah * fbo_scale);
    p_glDisable(GL_STENCIL_TEST);
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthFunc(GL_LEQUAL);

    p_glUseProgram(prog);
    p_glUniform1i(loc_textured, 1);
    p_glUniform2i(loc_twin_mask, 0, 0);
    p_glUniform2i(loc_twin_off, 0, 0);
    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindVertexArray(vao);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);

    bg_draw_layer(layer, depth, state, &view);

    p_glDepthMask(GL_TRUE);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindVertexArray(0);
    p_glUseProgram(0);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fbo_draw_gen++;
}

static void bg_ov_emit_up_to(uint32_t target_ot_slot, int native_overlay) {
    if (!ot_bg_active || !ot_bg_saw_bg || ot_bg_hidden || (psx_ot_side && native_overlay >= 0) ||
        ot_bg_field_id < 0 || bg_ov_field != ot_bg_field_id)
        return;

    const BgOverlayPass *pass = &ot_bg_pass->overlays;
    const int count = bg_ov_overlay_tiles ? pass->layer_count : bg_ov_layer_count;
    int flushed = 0;
    while (ot_bg_next_idx < count) {
        const BgFrameLayer *item = bg_ov_overlay_tiles ? &pass->layers[ot_bg_next_idx] : NULL;
        const BgOverrideLayer *layer = item ? item->layer : &bg_ov_layers[ot_bg_next_idx];
        const uint32_t depth = item ? item->ot_slot : layer->ot_slot;
        if (depth < target_ot_slot)
            break;
        if (depth == target_ot_slot &&
            (item ? layer->source.overlay < native_overlay : !layer->tex && target_ot_slot != 0))
            break;
        if (!flushed) {
            gl_backend_flush();
            flushed = 1;
        }
        const GlBgOverlayState *state = item ? &pass->scene.overlays[layer->source.overlay] : NULL;
        bg_ov_draw_single_layer(layer, depth, state);
        ot_bg_next_idx++;
    }
}

static inline void decode_vram_rgb_f(uint16_t raw, float out[3]) {
    const uint32_t r5 = raw & 31u;
    const uint32_t g5 = (raw >> 5) & 31u;
    const uint32_t b5 = (raw >> 10) & 31u;
    out[0] = (float)((r5 << 3) | (r5 >> 2)) / 255.0f;
    out[1] = (float)((g5 << 3) | (g5 >> 2)) / 255.0f;
    out[2] = (float)((b5 << 3) | (b5 >> 2)) / 255.0f;
}

static int ui_chrome_page(const Gp0Mode *m) {
    return hd_ui_enabled && overrides_enabled && ui_sprite_paths &&
           m->textured && m->depth == 0 && m->tx == 0x3C0 && m->ty == 0x100;
}

static int ui_chrome_has_clut(const UiChromePatch *p, const Gp0Mode *m) {
    int clut = (m->clut_y << 6) | (m->clut_x >> 4);
    return clut && (clut == p->cluts[0] || clut == p->cluts[1] || clut == p->cluts[2]);
}

static int ui_chrome_window(const UiChromePatch *p) {
    unsigned mx = ~(p->w - 1u) & 0xF8u, my = ~(p->h - 1u) & 0xF8u;
    return gp0_state.twin_mask_x == mx && gp0_state.twin_mask_y == my &&
           (gp0_state.twin_off_x & mx) == (p->u & mx) &&
           (gp0_state.twin_off_y & my) == (p->v & my);
}

static int ui_chrome_rect_patch(const Gp0Mode *m, const Gp0Vtx *v, int w, int h) {
    if (!ui_chrome_page(m)) return -1;
    int windowed = gp0_state.twin_mask_x || gp0_state.twin_mask_y;
    for (int i = 0; i < UI_CHROME_PATCH_COUNT; i++) {
        const UiChromePatch *p = &ff9_ui_chrome_patches[i];
        if (!ui_chrome_has_clut(p, m)) continue;
        if (!windowed) {
            if (v->u == p->u && v->v == p->v && w == p->w && h == p->h)
                return i;
        } else if (p->repeat && ui_chrome_window(p)) {
            int u = (v->u & ~gp0_state.twin_mask_x) | (gp0_state.twin_off_x & gp0_state.twin_mask_x);
            int t = (v->v & ~gp0_state.twin_mask_y) | (gp0_state.twin_off_y & gp0_state.twin_mask_y);
            /* Rule middles can start partway down an 8-texel hardware
             * window. Require their complete, fixed vertical span. */
            if (((p->repeat & UI_CHROME_REPEAT_X) || (u == p->u && w == p->w)) &&
                ((p->repeat & UI_CHROME_REPEAT_Y) || (t == p->v && h == p->h)))
                return i;
        }
    }
    return -1;
}

static int ui_chrome_tail_fill_patch(const Gp0Mode *m, const Gp0Vtx *v, int n) {
    const UiChromePatch *fill = &ff9_ui_chrome_patches[0];
    if (n != 4 || m->gouraud || !ui_chrome_page(m) ||
        !ui_chrome_has_clut(fill, m) || !ui_chrome_window(fill))
        return -1;
    for (size_t i = 0; i < sizeof(ff9_ui_chrome_tail_shapes) / sizeof(*ff9_ui_chrome_tail_shapes); i++) {
        const uint8_t *shape = ff9_ui_chrome_tail_shapes[i];
        int u = v[0].u - shape[0], t = v[0].v - shape[1];
        if ((unsigned)u >= fill->w || (unsigned)t >= fill->h) continue;
        int j;
        for (j = 1; j < 4; j++) {
            if (v[j].u != u + shape[2 * j] || v[j].v != t + shape[2 * j + 1] ||
                v[j].x - v[0].x != shape[2 * j] - shape[0] ||
                v[j].y - v[0].y != shape[2 * j + 1] - shape[1])
                break;
        }
        if (j == 4) return 0;
    }
    return -1;
}

static void emit_ui_chrome(const Gp0Mode *m, const Gp0Vtx v[4], int patch, GLuint tex) {
    bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);
    int wd = 0;
    const float z = current_ot_depth(&wd);
    BatchState next = capture_state(GL_TRIANGLES, 1, m->raw, m->semi, m->abr,
                                    UI_CHROME_OVERRIDE, 0, tex, wd, 0, 0, 0, -1, NULL);
    const UiChromePatch *p = &ff9_ui_chrome_patches[patch];
    next.chrome_x = ui_chrome.origin[patch].x - p->u * UI_CHROME_SCALE;
    next.chrome_y = ui_chrome.origin[patch].y - p->v * UI_CHROME_SCALE;
    const uint16_t *clut = psx_vram + (size_t)m->clut_y * VRAM_W + m->clut_x;
    for (int i = 0; i < 16; i++)
        next.chrome_clut[i] = clut[i];

    /* Keep both passes of a semi-transparent packet together in OT order. */
    if (batch_count && (m->semi || !state_equal(&batch_state, &next) || batch_count + 6 > BATCH_MAX_VERTS))
        gl_backend_flush();
    if (!batch_count) batch_state = next;

    static const uint8_t quad[] = {0, 1, 2, 2, 1, 3};
    const uint8_t r = clamp_u8(v[0].r), g = clamp_u8(v[0].g), b = clamp_u8(v[0].b);
    for (size_t i = 0; i < sizeof(quad); i++) {
        const Gp0Vtx *q = &v[quad[i]];
        emit_vtx(q->x, q->y, z, q->u, q->v, r, g, b);
    }
    fbo_draw_gen++;
    stat_tex_draws++;
    stat_overrides++;
}

static int emit_hd_font_glyph(const Gp0Mode *m, const Gp0Vtx *v, int w, int h) {
    if (!m->textured || m->depth != 0 || !psx_vram || w <= 0 || h <= 0)
        return 0;

    const uint16_t clut = (uint16_t)(((m->clut_y & 0x1FF) << 6) | ((m->clut_x >> 4) & 0x3F));
    const uint16_t base_clut = (uint16_t)(clut & ~0x0040u);
    const int is_text_pal =
        (base_clut >= 0x3827u && base_clut <= 0x3BA7u && ((base_clut - 0x3827u) & 0x7Fu) == 0u) ||
        base_clut == 0x3F26u || base_clut == 0x3FA6u;

    GLuint tex = 0;
    float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
    int fill_idx = 0, outline_idx = 0;

    if (m->tx == 0x380 && m->ty == 0x100) {
        if (h != 13 || w > 16 || !is_text_pal)
            return 0;
        const int clut_row = m->clut_y & 1;
        const HdFontGlyph *g = hd_font_lookup(v->u, v->v, clut_row, w);
        if (!g)
            return 0;
        tex = hd_font.texture;
        fill_idx = clut_row ? 4 : 1;
        outline_idx = clut_row ? 12 : 3;
        u0 = g->u0; v0 = g->v0; u1 = g->u1; v1 = g->v1;
    } else if (m->tx == 0x3C0 && m->ty == 0x100) {
        int clut_row;
        if (w == 8 && h == 8 && v->v >= 0x80 && v->v <= 0x90) {
            if (!is_text_pal)
                return 0;
            clut_row = m->clut_y & 1;
        } else {
            const int is_ui_clut =
                clut == 0x3EE4u || clut == 0x3F24u || clut == 0x3F64u || clut == 0x3FA4u ||
                clut == 0x38A4u || clut == 0x38E4u || clut == 0x3924u || clut == 0x3EA4u;
            if (!is_ui_clut)
                return 0;
            clut_row = 2;
        }
        const HdUiFontGlyph *ug = hd_ui_font_lookup(v->u, v->v, clut_row, w, h);
        if (!ug)
            return 0;
        tex = hd_font.ui_texture;
        fill_idx = ug->fill_idx;
        outline_idx = ug->outline_idx;
        u0 = ug->u0; v0 = ug->v0; u1 = ug->u1; v1 = ug->v1;
    } else {
        return 0;
    }

    const uint16_t *crow = psx_vram + (size_t)(m->clut_y & (VRAM_H - 1)) * VRAM_W;
    const uint16_t fill_raw = crow[(m->clut_x + fill_idx) & (VRAM_W - 1)];
    const uint16_t outline_raw = crow[(m->clut_x + outline_idx) & (VRAM_W - 1)];
    if (fill_raw == 0)
        return 0;

    float fill[4], outline[4];
    decode_vram_rgb_f(fill_raw, fill);
    if (outline_raw)
        decode_vram_rgb_f(outline_raw, outline);
    else
        outline[0] = outline[1] = outline[2] = 0.0f;

    const int font_semi = (m->semi && (fill_raw & 0x8000u) != 0) ? 1 : 0;
    fill[3] = (font_semi && (m->abr & 3) == 0) ? 0.5f
            : (font_semi && (m->abr & 3) == 3) ? 0.25f
            : 1.0f;
    outline[3] = outline_raw ? 1.0f : 0.0f;

    bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);
    int wd = 0;
    const float z = current_ot_depth(&wd);
    prepare_batch_font(m, font_semi, tex, wd, fill, outline);

    const uint8_t r = clamp_u8(v->r), gr = clamp_u8(v->g), b = clamp_u8(v->b);
    const float x0 = (float)v->x;
    const float y0 = (float)v->y;
    const float x1 = (float)(v->x + w);
    const float y1 = (float)(v->y + h);
    emit_vtx_a(x0, y0, z, u0, v0, r, gr, b, 255u);
    emit_vtx_a(x1, y0, z, u1, v0, r, gr, b, 255u);
    emit_vtx_a(x0, y1, z, u0, v1, r, gr, b, 255u);
    emit_vtx_a(x1, y0, z, u1, v0, r, gr, b, 255u);
    emit_vtx_a(x1, y1, z, u1, v1, r, gr, b, 255u);
    emit_vtx_a(x0, y1, z, u0, v1, r, gr, b, 255u);
    fbo_draw_gen++;
    return 1;
}

static void emit_rect_gl(const Gp0Mode *m, const Gp0Vtx *v, int w, int h,
                         int is_ov, GLuint tex, int is_field_bg, int tex_layer, const UiSpritePacket *ui) {
    bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);
    int wd = 0;
    const float z = current_ot_depth(&wd);
    const int use_array = (m->textured && tex_layer >= 0);
    const uint8_t va = use_array ? (uint8_t)tex_layer : 255u;
    const uint8_t r = clamp_u8(v->r), g = clamp_u8(v->g), b = clamp_u8(v->b);
    const float x0 = (float)v->x;
    const float y0 = (float)v->y;
    const float x1 = (float)(v->x + w);
    const float y1 = (float)(v->y + h);
    const float u0 = ui ? (ui->span_x ? (float)ui->col / ui->span_x : 0.0f) : (float)v->u;
    const float u1 = ui ? (ui->span_x ? (float)(ui->col + w) / ui->span_x : 1.0f) : (float)(v->u + w);
    const float v0 = ui ? (ui->span ? (float)ui->row / ui->span : 0.0f) : (float)v->v;
    const float v1 = ui ? (ui->span ? (float)(ui->row + h) / ui->span : 1.0f) : (float)(v->v + h);
    GLuint stp_tex = 0;
    int stp_layer = -1;
    float stp_uv[4];
    if (ui && m->semi) {
        int native_override;
        stp_tex = get_gl_texture_mode(m, &native_override, &stp_layer, 1);
        stp_uv[0] = (float)w / (u1 - u0);
        stp_uv[1] = (float)h / (v1 - v0);
        stp_uv[2] = v->u - u0 * stp_uv[0];
        stp_uv[3] = v->v - v0 * stp_uv[1];
    }
    prepare_batch(GL_TRIANGLES, m->textured, m->raw, m->semi, m->abr, is_ov, use_array, tex,
                  wd, is_field_bg, 0, 6, stp_tex, stp_layer, stp_tex ? stp_uv : NULL);

    emit_vtx_a(x0, y0, z, u0, v0, r, g, b, va);
    emit_vtx_a(x1, y0, z, u1, v0, r, g, b, va);
    emit_vtx_a(x0, y1, z, u0, v1, r, g, b, va);
    emit_vtx_a(x1, y0, z, u1, v0, r, g, b, va);
    emit_vtx_a(x1, y1, z, u1, v1, r, g, b, va);
    emit_vtx_a(x0, y1, z, u0, v1, r, g, b, va);
    fbo_draw_gen++;
}

static int capture_fb_sample(int src_x, int src_y, int src_w, int src_h, int wmode) {
    if (!initialized || !fbo || src_w <= 0 || src_h <= 0)
        return 0;
    if (fb_sample_valid && fb_sample_sx == src_x && fb_sample_sy == src_y &&
        fb_sample_sw == src_w && fb_sample_sh == src_h)
        return 1;

    gl_backend_flush();
    ot_flush_state_reset();

    const int s = fbo_scale;
    if (!ensure_sample_fbo(&fb_sample_fbo, &fb_sample_tex, &fb_sample_w, &fb_sample_h,
                           src_w * s, src_h * s))
        return 0;

    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    const WidePlane *swp = (widescreen_on && (wmode == 2 || wmode == 3))
        ? wide_plane_find(src_x, src_y, src_w, src_h, wmode) : NULL;
    if (wmode == 3 && swp && swp->fbo) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, swp->fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb_sample_fbo);
        p_glBlitFramebuffer(swp->margin_x * s, 0, (swp->margin_x + src_w) * s, src_h * s,
                            0, 0, src_w * s, src_h * s,
                            GL_COLOR_BUFFER_BIT, GL_NEAREST);
    } else {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb_sample_fbo);
        p_glBlitFramebuffer(src_x * s, src_y * s, (src_x + src_w) * s, (src_y + src_h) * s,
                            0, 0, src_w * s, src_h * s,
                            GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    fb_sample_wide_valid = 0;
    if (swp && swp->fbo && swp->tex_w > 0 && swp->tex_h > 0 &&
        ensure_sample_fbo(&fb_sample_wide_fbo, &fb_sample_wide_tex,
                          &fb_sample_wide_w, &fb_sample_wide_h,
                          swp->tex_w, swp->tex_h)) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, swp->fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb_sample_wide_fbo);
        p_glBlitFramebuffer(0, 0, swp->tex_w, swp->tex_h,
                            0, 0, swp->tex_w, swp->tex_h,
                            GL_COLOR_BUFFER_BIT, GL_NEAREST);
        fb_sample_wide_valid = 1;
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fb_sample_valid = 1;
    fb_sample_sx = src_x;
    fb_sample_sy = src_y;
    fb_sample_sw = src_w;
    fb_sample_sh = src_h;
    return 1;
}

static int is_fullscreen_untextured_size(int w, int h) {
    if (w <= 0 || h <= 0)
        return 0;
    const int aw = ot_bg_active ? ot_bg_aw : (gp0_state.area_x1 - gp0_state.area_x0 + 1);
    const int ah = ot_bg_active ? ot_bg_ah : (gp0_state.area_y1 - gp0_state.area_y0 + 1);
    return (w >= 320 && h >= 224) ||
           (aw >= 280 && ah >= 200 && w >= aw && h >= ah);
}

static void record_fullscreen_flat_fade(const Gp0Mode *m, uint8_t r, uint8_t g, uint8_t b,
                                        int w, int h, int is_poly) {
    const int semi = m->semi ? 1 : 0;
    const int abr = m->abr & 3;
    if (!fade_prim_logged) {
        port_log("gl_wide: large untextured %s (ot=%u side=%d semi=%d abr=%d rgb=%u,%u,%u size=%dx%d active=%d)\n",
                 is_poly ? "poly" : "rect",
                 (unsigned)psx_ot_slot, psx_ot_side, semi, abr,
                 (unsigned)r, (unsigned)g, (unsigned)b, w, h, ot_bg_active);
        fade_prim_logged = 1;
    }
    const int noop = (semi && (abr == 1 || abr == 2) && (r | g | b) == 0);
    if (noop)
        return;

    BgFadeQuad *dst = NULL;
    if (ot_bg_active) {
        if ((psx_ot_side || psx_ot_slot < 4000u) && ot_bg_fade_count < 4) {
            dst = &ot_bg_fades[ot_bg_fade_count++];
        }
    } else if (backend_active && widescreen_on) {
        /* Standalone DrawOTag overlay (e.g. fld_togglePause / wm_togglePause dimmer)
         * runs outside psx_main_ot, so attach it to the matching draw-buffer slot so
         * gl_backend_present_wide() replays it across the 16:9 wings too. */
        const int ax0 = gp0_state.area_x0;
        const int ay0 = gp0_state.area_y0;
        for (int i = 0; i < 2; i++) {
            BgPassSlot *slot = &bg_pass_done[i];
            if (!slot->valid || slot->dx != ax0 || slot->dy != ay0)
                continue;
            for (int k = 0; k < slot->fade_count; k++) {
                const BgFadeQuad *ex = &slot->fades[k];
                if (!ex->is_wipe && ex->semi == semi && ex->abr == abr &&
                    ex->r == r && ex->g == g && ex->b == b) {
                    return;
                }
            }
            if (slot->fade_count < 4)
                dst = &slot->fades[slot->fade_count++];
            break;
        }
    }
    if (!dst)
        return;
    memset(dst, 0, sizeof(*dst));
    dst->semi = semi;
    dst->abr = abr;
    dst->r = r;
    dst->g = g;
    dst->b = b;
}

static void gl_poly(const Gp0Mode *m, const Gp0Vtx *v, int n) {
    if (!ot_skip_soft_fallback && fallback_ops && fallback_ops->poly)
        fallback_ops->poly(m, v, n);
    if (!initialized || psx_wide_pass != 0)
        return;
    if (n != 3 && n != 4)
        return;

    GLuint tex = 0;
    GLuint arena_stp_tex = 0;
    int arena_stp_layer = -1;
    int is_ov = 0;
    int tex_layer = -1;
    float model_u[4], model_v[4];
    int world_mask = 0;
    float world_mask_uv[4];
    int is_fb_feedback = 0;
    int fb_src_x = 0, fb_src_y = 0, fb_src_w = 0, fb_src_h = 0;
    if (m->textured) {
        if (!psx_vram) {
            stat_fallback++;
            return;
        }
        const int chrome_patch = ui_chrome_tail_fill_patch(m, v, n);
        const GLuint chrome_tex = chrome_patch >= 0 ? ui_chrome_texture() : 0;
        if (chrome_tex) {
            emit_ui_chrome(m, v, chrome_patch, chrome_tex);
            stat_polys++;
            return;
        }
        const UiSpritePacket *ui = n == 4 ? ui_sprite_packet() : NULL;
        if (ui) {
            int u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v;
            for (int i = 1; i < 4; i++) {
                if (v[i].u < u0) u0 = v[i].u;
                if (v[i].u > u1) u1 = v[i].u;
                if (v[i].v < v0) v0 = v[i].v;
                if (v[i].v > v1) v1 = v[i].v;
            }
            if (u1 > u0 && v1 > v0)
                tex = ui_sprite_texture(ui);
            if (tex) {
                const float col = ui->span_x ? (float)ui->col / ui->span_x : 0.0f;
                const float extent_x = ui->span_x ? (float)(u1 - u0) / ui->span_x : 1.0f;
                const float row = ui->span ? (float)ui->row / ui->span : 0.0f;
                const float extent = ui->span ? (float)(v1 - v0) / ui->span : 1.0f;
                for (int i = 0; i < 4; i++) {
                    model_u[i] = col + extent_x * (v[i].u - u0) / (u1 - u0);
                    model_v[i] = row + extent * (v[i].v - v0) / (v1 - v0);
                }
                if (m->semi) {
                    int native_override;
                    arena_stp_tex = get_gl_texture_mode(m, &native_override, &arena_stp_layer, 1);
                    world_mask = arena_stp_tex != 0;
                    world_mask_uv[0] = (u1 - u0) / extent_x;
                    world_mask_uv[1] = (v1 - v0) / extent;
                    world_mask_uv[2] = u0 - col * world_mask_uv[0];
                    world_mask_uv[3] = v0 - row * world_mask_uv[1];
                }
                is_ov = UI_SPRITE_OVERRIDE;
            } else {
                tex = get_gl_texture_mode(m, &is_ov, &tex_layer, 1);
            }
        } else {
            if (m->depth == 2 && m->ty == 0 && n == 4 && backend_active) {
                int cur_fx = 0, cur_fy = 0, cur_fw = 0, cur_fh = 0;
                psx_gpu_draw_area(&cur_fx, &cur_fy, &cur_fw, &cur_fh);
                if (cur_fw == 320 && cur_fh >= 200 && cur_fh <= 240 &&
                    cur_fy == 0 && (cur_fx == 0 || cur_fx == 320)) {
                    const int other_fx = (cur_fx == 0) ? 320 : 0;
                    if (m->tx >= other_fx && m->tx < other_fx + cur_fw) {
                        is_fb_feedback = 1;
                        fb_src_x = other_fx;
                        fb_src_y = cur_fy;
                        fb_src_w = cur_fw;
                        fb_src_h = cur_fh;
                    }
                }
            }
            if (!is_fb_feedback)
                tex = bind_world_texture(m, v, n, model_u, model_v, &world_mask, world_mask_uv);
            if (tex)
                is_ov = WORLD_TEXTURE_OVERRIDE;
            else
                tex = bind_model_texture(m, v, n, model_u, model_v, &is_ov);
            if (tex && ((is_ov == ARENA_TEXTURE_OVERRIDE && m->semi) || world_mask)) {
                int native_override;
                arena_stp_tex = get_gl_texture(m, &native_override, &arena_stp_layer);
                if (!arena_stp_tex || native_override) {
                    tex = 0;
                    arena_stp_tex = 0;
                    arena_stp_layer = -1;
                    world_mask = 0;
                }
            }
            if (tex) {
                is_fb_feedback = 0;
            } else if (is_fb_feedback &&
                capture_fb_sample(fb_src_x, fb_src_y, fb_src_w, fb_src_h, wide_native_mode()) &&
                fb_sample_tex != 0) {
                tex = fb_sample_tex;
                is_ov = 4;
            } else {
                is_fb_feedback = 0;
                tex = get_gl_texture(m, &is_ov, &tex_layer);
            }
        }
        if (!tex) {
            stat_fallback++;
            return;
        }
    }

    bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);

    const int nverts = (n == 4) ? 6 : 3;
    int wd = 0;
    const float z = current_ot_depth(&wd);

    const uint8_t r0 = clamp_u8(v[0].r), g0 = clamp_u8(v[0].g), b0 = clamp_u8(v[0].b);
    const uint8_t r1 = clamp_u8(m->gouraud ? v[1].r : v[0].r);
    const uint8_t g1 = clamp_u8(m->gouraud ? v[1].g : v[0].g);
    const uint8_t b1 = clamp_u8(m->gouraud ? v[1].b : v[0].b);
    const uint8_t r2 = clamp_u8(m->gouraud ? v[2].r : v[0].r);
    const uint8_t g2 = clamp_u8(m->gouraud ? v[2].g : v[0].g);
    const uint8_t b2 = clamp_u8(m->gouraud ? v[2].b : v[0].b);
    const uint8_t r3 = (n == 4) ? clamp_u8(m->gouraud ? v[3].r : v[0].r) : 0;
    const uint8_t g3 = (n == 4) ? clamp_u8(m->gouraud ? v[3].g : v[0].g) : 0;
    const uint8_t b3 = (n == 4) ? clamp_u8(m->gouraud ? v[3].b : v[0].b) : 0;

    int qw = 0, qh = 0, is_flat_fade = 0, is_wipe_fade = 0, is_large_fade = 0;
    float wipe_mtop_x = 0.0f, wipe_mtop_y = 0.0f;
    float wipe_mbot_x = 0.0f, wipe_mbot_y = 0.0f;
    float wipe_ux = 1.0f, wipe_uy = 0.0f;
    float wipe_vx = 0.0f, wipe_vy = 1.0f;
    if (!m->textured && n == 4) {
        int min_x = v[0].x, max_x = v[0].x;
        int min_y = v[0].y, max_y = v[0].y;
        for (int k = 1; k < 4; k++) {
            if (v[k].x < min_x) min_x = v[k].x;
            if (v[k].x > max_x) max_x = v[k].x;
            if (v[k].y < min_y) min_y = v[k].y;
            if (v[k].y > max_y) max_y = v[k].y;
        }
        qw = max_x - min_x;
        qh = max_y - min_y;
        is_flat_fade = is_fullscreen_untextured_size(qw, qh);

        const int abr = m->abr & 3;
        if (ot_bg_active && m->gouraud && m->semi && (abr == 1 || abr == 2) &&
            !psx_ot_side && psx_ot_slot < 4000u &&
            r0 == r1 && g0 == g1 && b0 == b1 &&
            r2 == r3 && g2 == g3 && b2 == b3) {
            const float lx[4] = {
                (float)(v[0].x - ot_bg_ax0), (float)(v[1].x - ot_bg_ax0),
                (float)(v[2].x - ot_bg_ax0), (float)(v[3].x - ot_bg_ax0)
            };
            const float ly[4] = {
                (float)(v[0].y - ot_bg_ay0), (float)(v[1].y - ot_bg_ay0),
                (float)(v[2].y - ot_bg_ay0), (float)(v[3].y - ot_bg_ay0)
            };
            const float dux = lx[1] - lx[0], duy = ly[1] - ly[0];
            const float dvx = lx[2] - lx[0], dvy = ly[2] - ly[0];
            const float len_u_sq = dux * dux + duy * duy;
            const float len_v_sq = dvx * dvx + dvy * dvy;
            if (len_u_sq >= 16000.0f && len_v_sq >= 64000.0f) {
                const float inv_u = 1.0f / sqrtf(len_u_sq);
                const float inv_v = 1.0f / sqrtf(len_v_sq);
                const float ux = dux * inv_u, uy = duy * inv_u;
                const float vx = dvx * inv_v, vy = dvy * inv_v;
                if (fabsf(ux * vx + uy * vy) < 0.05f &&
                    fabsf((lx[3] - lx[2]) - dux) <= 3.0f &&
                    fabsf((ly[3] - ly[2]) - duy) <= 3.0f) {
                    is_wipe_fade = 1;
                    wipe_mtop_x = 0.5f * (lx[0] + lx[1]);
                    wipe_mtop_y = 0.5f * (ly[0] + ly[1]);
                    wipe_mbot_x = 0.5f * (lx[2] + lx[3]);
                    wipe_mbot_y = 0.5f * (ly[2] + ly[3]);
                    wipe_ux = ux;
                    wipe_uy = uy;
                    wipe_vx = vx;
                    wipe_vy = vy;
                }
            }
        }

        is_large_fade = (is_flat_fade || is_wipe_fade);
    }
    const int apply_bg_lights = (ot_bg_active && ot_bg_field_id >= 0 &&
                                 ot_bg_light_count > 0 &&
                                 !psx_ot_side && wd == 1 &&
                                 (!is_ov || is_ov == 7) && !is_large_fade &&
                                 !(m->semi && (m->abr & 3) != 0));
    const int use_array = (m->textured && tex_layer >= 0);
    const uint8_t va = use_array ? (uint8_t)tex_layer : 255u;
    prepare_batch(GL_TRIANGLES, m->textured, m->raw, m->semi, m->abr, is_ov, use_array, tex, wd,
                  is_large_fade, apply_bg_lights, nverts, arena_stp_tex, arena_stp_layer,
                  world_mask ? world_mask_uv : NULL);

    float fu[4] = { (float)v[0].u, (float)v[1].u, (float)v[2].u, (n == 4) ? (float)v[3].u : 0.0f };
    float fv[4] = { (float)v[0].v, (float)v[1].v, (float)v[2].v, (n == 4) ? (float)v[3].v : 0.0f };
    if (is_ov == 7 || is_ov == ARENA_TEXTURE_OVERRIDE || is_ov == WORLD_TEXTURE_OVERRIDE ||
        is_ov == UI_SPRITE_OVERRIDE) {
        for (int k = 0; k < n; k++) {
            fu[k] = model_u[k];
            fv[k] = model_v[k];
        }
    }
    if (is_fb_feedback) {
        int min_u = v[0].u, max_u = v[0].u;
        int min_v = v[0].v, max_v = v[0].v;
        for (int k = 1; k < 4; k++) {
            if (v[k].u < min_u) min_u = v[k].u;
            if (v[k].u > max_u) max_u = v[k].u;
            if (v[k].v < min_v) min_v = v[k].v;
            if (v[k].v > max_v) max_v = v[k].v;
        }
        for (int k = 0; k < 4; k++) {
            int ux = m->tx + v[k].u - fb_src_x;
            int vy = m->ty + v[k].v - fb_src_y;
            if (v[k].u == max_u && max_u > min_u) ux += 1;
            if (v[k].v == max_v && max_v > min_v) vy += 1;
            fu[k] = (float)ux / (float)fb_src_w;
            fv[k] = (float)vy / (float)fb_src_h;
        }
    }

    emit_vtx_a((float)v[0].x, (float)v[0].y, z, fu[0], fv[0], r0, g0, b0, va);
    emit_vtx_a((float)v[1].x, (float)v[1].y, z, fu[1], fv[1], r1, g1, b1, va);
    emit_vtx_a((float)v[2].x, (float)v[2].y, z, fu[2], fv[2], r2, g2, b2, va);
    if (n == 4) {
        emit_vtx_a((float)v[2].x, (float)v[2].y, z, fu[2], fv[2], r2, g2, b2, va);
        emit_vtx_a((float)v[1].x, (float)v[1].y, z, fu[1], fv[1], r1, g1, b1, va);
        emit_vtx_a((float)v[3].x, (float)v[3].y, z, fu[3], fv[3], r3, g3, b3, va);

        if (is_wipe_fade) {
            if ((r0 | g0 | b0 | r2 | g2 | b2) != 0) {
                const int abr = m->abr & 3;
                int dup = 0;
                for (int k = 0; k < ot_bg_fade_count; k++) {
                    const BgFadeQuad *ex = &ot_bg_fades[k];
                    if (ex->is_wipe && ex->semi == 1 && ex->abr == abr &&
                        ex->r == r0 && ex->g == g0 && ex->b == b0 &&
                        ex->r2 == r2 && ex->g2 == g2 && ex->b2 == b2) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup && ot_bg_fade_count < 4) {
                    BgFadeQuad *fq = &ot_bg_fades[ot_bg_fade_count++];
                    memset(fq, 0, sizeof(*fq));
                    fq->semi = 1;
                    fq->abr = abr;
                    fq->r = r0;
                    fq->g = g0;
                    fq->b = b0;
                    fq->is_wipe = 1;
                    fq->r2 = r2;
                    fq->g2 = g2;
                    fq->b2 = b2;
                    fq->mtop_x = wipe_mtop_x;
                    fq->mtop_y = wipe_mtop_y;
                    fq->mbot_x = wipe_mbot_x;
                    fq->mbot_y = wipe_mbot_y;
                    fq->ux = wipe_ux;
                    fq->uy = wipe_uy;
                    fq->vx = wipe_vx;
                    fq->vy = wipe_vy;
                }
            }
        } else if (is_flat_fade) {
            record_fullscreen_flat_fade(m, r0, g0, b0, qw, qh, 1);
        }
    }
    fbo_draw_gen++;
    stat_polys++;
    if (m->textured) stat_tex_draws++;
}

static void gl_line(const Gp0Mode *m, const Gp0Vtx *a, const Gp0Vtx *b) {
    if (!ot_skip_soft_fallback && fallback_ops && fallback_ops->line)
        fallback_ops->line(m, a, b);
    if (!initialized || psx_wide_pass != 0)
        return;

    bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);

    int wd = 0;
    const float z = current_ot_depth(&wd);
    prepare_batch(GL_LINES, 0, 0, m->semi, m->abr, 0, 0, 0, wd, 0, 0, 2, 0, -1, NULL);
    const uint8_t ra = clamp_u8(a->r), ga = clamp_u8(a->g), ba = clamp_u8(a->b);
    const uint8_t rb = clamp_u8(m->gouraud ? b->r : a->r);
    const uint8_t gb = clamp_u8(m->gouraud ? b->g : a->g);
    const uint8_t bb = clamp_u8(m->gouraud ? b->b : a->b);
    emit_vtx((float)a->x + 0.5f, (float)a->y + 0.5f, z, 0.0f, 0.0f, ra, ga, ba);
    emit_vtx((float)b->x + 0.5f, (float)b->y + 0.5f, z, 0.0f, 0.0f, rb, gb, bb);
    fbo_draw_gen++;
    stat_lines++;
}

static void gl_rect(const Gp0Mode *m, const Gp0Vtx *v, int w, int h) {
    if (!ot_skip_soft_fallback && fallback_ops && fallback_ops->rect)
        fallback_ops->rect(m, v, w, h);
    if (!initialized || psx_wide_pass != 0 || w <= 0 || h <= 0)
        return;

    GLuint tex = 0;
    int is_ov = 0;
    int tex_layer = -1;
    const UiSpritePacket *ui = NULL;
    if (m->textured) {
        if (!psx_vram) {
            stat_fallback++;
            return;
        }
        ui = ui_sprite_packet();
        const int chrome_patch = !ui ? ui_chrome_rect_patch(m, v, w, h) : -1;
        const GLuint chrome_tex = chrome_patch >= 0 ? ui_chrome_texture() : 0;
        if (chrome_tex) {
            Gp0Vtx q[4] = {*v, *v, *v, *v};
            q[1].x += w; q[1].u += w;
            q[2].y += h; q[2].v += h;
            q[3].x += w; q[3].u += w;
            q[3].y += h; q[3].v += h;
            emit_ui_chrome(m, q, chrome_patch, chrome_tex);
            stat_rects++;
            return;
        }
        if (!ui && emit_hd_font_glyph(m, v, w, h)) {
            stat_rects++;
            stat_tex_draws++;
            stat_overrides++;
            return;
        }
        tex = ui_sprite_texture(ui);
        if (tex)
            is_ov = UI_SPRITE_OVERRIDE;
        else
            tex = get_gl_texture_mode(m, &is_ov, &tex_layer, ui != NULL);
        if (!tex) {
            stat_fallback++;
            return;
        }
    }

    int is_large_fade = 0;
    if (!m->textured && is_fullscreen_untextured_size(w, h)) {
        is_large_fade = 1;
        record_fullscreen_flat_fade(m, clamp_u8(v->r), clamp_u8(v->g), clamp_u8(v->b), w, h, 0);
    }

    emit_rect_gl(m, v, w, h, is_ov, tex, is_large_fade, tex_layer,
                 is_ov == UI_SPRITE_OVERRIDE ? ui : NULL);
    stat_rects++;
    if (m->textured) stat_tex_draws++;
}

static inline int sext11_val(int v) {
    return (v & 0x7FF) - ((v & 0x400) << 1);
}

static int gl_sprite16(unsigned int tp, unsigned int cmd, unsigned int xy, unsigned int uvc) {
    if (!initialized || !psx_vram || psx_wide_pass != 0)
        return 0;
    if ((cmd >> 26) != (0x7Cu >> 2))
        return 0;

    Gp0Mode m;
    m.textured = 1;
    m.gouraud = 0;
    m.raw = (int)((cmd >> 24) & 1u);
    m.semi = (int)((cmd >> 25) & 1u);
    m.tx = (int)((tp & 15u) * 64u);
    m.ty = (int)(((tp >> 4) & 1u) * 256u);
    m.abr = (int)((tp >> 5) & 3u);
    m.depth = (int)((tp >> 7) & 3u);
    if (m.depth == 3) m.depth = 2;
    m.clut_x = (int)(((uvc >> 16) & 0x3Fu) * 16u);
    m.clut_y = (int)((uvc >> 22) & 0x1FFu);

    Gp0Vtx v;
    v.xyw = NULL;
    v.x = sext11_val((int)(xy & 0x7FFu)) + gp0_state.ofs_x;
    v.y = sext11_val((int)((xy >> 16) & 0x7FFu)) + gp0_state.ofs_y;
    v.r = (int)(cmd & 0xFFu);
    v.g = (int)((cmd >> 8) & 0xFFu);
    v.b = (int)((cmd >> 16) & 0xFFu);
    v.u = (int)(uvc & 0xFFu);
    v.v = (int)((uvc >> 8) & 0xFFu);

    const UiSpritePacket *ui = ui_sprite_packet();
    const int is_field_bg = (!ui && !psx_ot_side && psx_main_ot_n > 0u &&
                             psx_ot_slot >= 8u && psx_ot_slot < 0xFF9u &&
                             psx_ot_slot < psx_main_ot_n &&
                             bg_ov_field >= 0);
    if (is_field_bg && ot_bg_active) {
        ot_bg_saw_bg = 1;
    }
    if (is_field_bg && bg_dump_state == 2) {
        bg_dump_capture_tile(&m, &v, psx_ot_slot);
    }
    if (is_field_bg && backend_active && ot_bg_active && !ot_bg_hidden &&
        bg_ov_field == ot_bg_field_id) {
        if (bg_ov_overlay_tiles) {
            const BgOverlayPass *pass = &ot_bg_pass->overlays;
            int overlay = gl_scene_bg_packet_overlay(&pass->scene, psx_gpu_packet);
            if (overlay >= 0) {
                bg_ov_emit_up_to(psx_ot_slot, overlay);
                if (pass->replaced[overlay]) {
                    if (!ot_skip_soft_fallback && fallback_ops && fallback_ops->rect)
                        fallback_ops->rect(&m, &v, 16, 16);
                    stat_sprite16++;
                    return 1;
                }
            }
        } else if (bg_override_has_layer(psx_ot_slot, m.semi, m.abr)) {
            bg_ov_emit_up_to(psx_ot_slot, GL_BG_MAX_OVERLAYS);
            stat_sprite16++;
            return 1;
        }
    }

    int is_ov = 0;
    int tex_layer = -1;
    GLuint tex = ui_sprite_texture(ui);
    if (tex)
        is_ov = UI_SPRITE_OVERRIDE;
    else
        tex = get_gl_texture_mode(&m, &is_ov, &tex_layer, ui != NULL);
    if (!tex)
        return 0;

    if (!ot_skip_soft_fallback && fallback_ops && fallback_ops->rect)
        fallback_ops->rect(&m, &v, 16, 16);

    emit_rect_gl(&m, &v, 16, 16, is_ov, tex, is_field_bg, tex_layer,
                 is_ov == UI_SPRITE_OVERRIDE ? ui : NULL);
    stat_sprite16++;
    if (is_field_bg) stat_bg_sprite_tiles++;
    stat_tex_draws++;
    return 1;
}

static int split_fill_spans(int start, int len, int limit, int s0[2], int w0[2]) {
    if (len > limit) len = limit;
    int s = start & (limit - 1);
    int first = limit - s;
    if (first > len) first = len;
    s0[0] = s;
    w0[0] = first;
    if (first < len) {
        s0[1] = 0;
        w0[1] = len - first;
        return 2;
    }
    return 1;
}

static void gl_fill(int x, int y, int w, int h, unsigned int rgb) {
    if (!initialized || !fbo)
        return;
    gl_backend_flush();
    ot_flush_state_reset();
    invalidate_fb_sample();
    if (w <= 0 || h <= 0)
        return;

    int xs[2], ws[2], ys[2], hs[2];
    const int nx = split_fill_spans(x, w, VRAM_W, xs, ws);
    const int ny = split_fill_spans(y, h, VRAM_H, ys, hs);

    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glClearDepth(1.0);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glStencilMask(0x01);
    p_glClearStencil(0);
    const float cr = (float)(rgb & 0xFFu) / 255.0f;
    const float cg = (float)((rgb >> 8) & 0xFFu) / 255.0f;
    const float cb = (float)((rgb >> 16) & 0xFFu) / 255.0f;
    p_glClearColor(cr, cg, cb, 1.0f);

    for (int iy = 0; iy < ny; iy++) {
        for (int ix = 0; ix < nx; ix++) {
            p_glScissor(xs[ix] * fbo_scale, ys[iy] * fbo_scale,
                        ws[ix] * fbo_scale, hs[iy] * fbo_scale);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            invalidate_model_pass_rect(xs[ix], ys[iy],
                                       xs[ix] + ws[ix] - 1, ys[iy] + hs[iy] - 1);
        }
    }

    const int wmode = wide_native_mode();
    if (wmode == 2 || wmode == 3) {
        if (w == 320 && h >= 200 && h <= 240 && (x == 0 || x == 320) && y == 0) {
            (void)wide_plane_get(x, y, w, h, wmode);
        }
        p_glEnable(GL_SCISSOR_TEST);
        p_glDisable(GL_DEPTH_TEST);
        p_glDepthMask(GL_TRUE);
        p_glClearDepth(1.0);
        p_glDisable(GL_STENCIL_TEST);
        p_glDisable(GL_BLEND);
        p_glStencilMask(0x01);
        p_glClearStencil(0);
        p_glClearColor(cr, cg, cb, 1.0f);
        for (int k = 0; k < 2; k++) {
            WidePlane *wp = &wide_planes[k];
            if (!wp->used || !wp->fbo || wp->mode != wmode)
                continue;
            const int wide_w = wp->fw + 2 * wp->margin_x;
            for (int iy = 0; iy < ny; iy++) {
                int y0 = ys[iy];
                int y1 = ys[iy] + hs[iy];
                if (y0 < wp->fy) y0 = wp->fy;
                if (y1 > wp->fy + wp->fh) y1 = wp->fy + wp->fh;
                if (y0 >= y1) continue;
                for (int ix = 0; ix < nx; ix++) {
                    int x0 = xs[ix];
                    int x1 = xs[ix] + ws[ix];
                    if (x0 < wp->fx) x0 = wp->fx;
                    if (x1 > wp->fx + wp->fw) x1 = wp->fx + wp->fw;
                    if (x0 >= x1) continue;
                    const int wx0 = (x0 == wp->fx) ? 0 : (x0 - wp->fx + wp->margin_x);
                    const int wx1 = (x1 == wp->fx + wp->fw) ? wide_w : (x1 - wp->fx + wp->margin_x);
                    const int wy0 = y0 - wp->fy;
                    const int wy1 = y1 - wp->fy;
                    p_glBindFramebuffer(GL_FRAMEBUFFER, wp->fbo);
                    p_glViewport(0, 0, wp->tex_w, wp->tex_h);
                    p_glScissor(wx0 * fbo_scale, wy0 * fbo_scale,
                                (wx1 - wx0) * fbo_scale, (wy1 - wy0) * fbo_scale);
                    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
                }
            }
        }
    }

    p_glDisable(GL_SCISSOR_TEST);
    p_glStencilMask(0xFF);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    stat_fills++;
}

static int gl_copy(int sx, int sy, int dx, int dy, int w, int h) {
    invalidate_fb_sample();
    if (initialized && backend_active && fbo && w > 0 && h > 0) {
        gl_backend_flush();
        ot_flush_state_reset();
        const int non_overlap = (sx + w <= dx || dx + w <= sx || sy + h <= dy || dy + h <= sy);
        if (non_overlap && sx >= 0 && sy >= 0 && dx >= 0 && dy >= 0 &&
            sx + w <= VRAM_W && sy + h <= VRAM_H && dx + w <= VRAM_W && dy + h <= VRAM_H) {
            const int s = fbo_scale;
            const int wmode = wide_native_mode();
            WidePlane *ws_p = NULL, *wd_p = NULL;
            if (wmode == 2 || wmode == 3) {
                for (int k = 0; k < 2; k++) {
                    WidePlane *wp = &wide_planes[k];
                    if (!wp->used || !wp->fbo || wp->mode != wmode) continue;
                    if (sx >= wp->fx && sy >= wp->fy && sx + w <= wp->fx + wp->fw && sy + h <= wp->fy + wp->fh)
                        ws_p = wp;
                    if (dx >= wp->fx && dy >= wp->fy && dx + w <= wp->fx + wp->fw && dy + h <= wp->fy + wp->fh)
                        wd_p = wp;
                }
                if (wmode == 3 && ws_p && !wd_p && w == 320 && h >= 200 && h <= 240 &&
                    dy == 0 && (dx == 0 || dx == 320)) {
                    wd_p = wide_plane_get(dx, dy, w, h, wmode);
                }
            }
            p_glDisable(GL_SCISSOR_TEST);
            p_glDisable(GL_STENCIL_TEST);
            p_glDisable(GL_BLEND);
            /* Sync World Map wide_plane region into fbo before fbo->fbo copy so
             * skip_main_fbo never leaves stale pixels in fbo. */
            if (wmode == 3 && ws_p && ws_p->fbo) {
                const int wsx0 = sx - ws_p->fx + ws_p->margin_x;
                const int wsy0 = sy - ws_p->fy;
                p_glBindFramebuffer(GL_READ_FRAMEBUFFER, ws_p->fbo);
                p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
                p_glBlitFramebuffer(wsx0 * s, wsy0 * s, (wsx0 + w) * s, (wsy0 + h) * s,
                                    sx * s, sy * s, (sx + w) * s, (sy + h) * s,
                                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            p_glBlitFramebuffer(sx * s, sy * s, (sx + w) * s, (sy + h) * s,
                                dx * s, dy * s, (dx + w) * s, (dy + h) * s,
                                GL_COLOR_BUFFER_BIT, GL_NEAREST);
            if ((wmode == 2 || wmode == 3) &&
                ws_p && wd_p && ws_p != wd_p && ws_p->tex_w == wd_p->tex_w && ws_p->tex_h == wd_p->tex_h) {
                const int pmx = wd_p->margin_x;
                const int wide_w = wd_p->fw + 2 * pmx;
                const int ext_l = (sx == ws_p->fx && dx == wd_p->fx);
                const int ext_r = (sx + w == ws_p->fx + ws_p->fw && dx + w == wd_p->fx + wd_p->fw);
                const int sx0 = ext_l ? 0 : (sx - ws_p->fx + pmx);
                const int sx1 = ext_r ? wide_w : (sx + w - ws_p->fx + pmx);
                const int sy0 = sy - ws_p->fy;
                const int sy1 = sy + h - ws_p->fy;
                const int dx0 = ext_l ? 0 : (dx - wd_p->fx + pmx);
                const int dx1 = ext_r ? wide_w : (dx + w - wd_p->fx + pmx);
                const int dy0 = dy - wd_p->fy;
                const int dy1 = dy + h - wd_p->fy;
                p_glBindFramebuffer(GL_READ_FRAMEBUFFER, ws_p->fbo);
                p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, wd_p->fbo);
                p_glBlitFramebuffer(sx0 * s, sy0 * s, sx1 * s, sy1 * s,
                                    dx0 * s, dy0 * s, dx1 * s, dy1 * s,
                                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }
            p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
    }
    /* Return 0 so gpu.c also updates psx_vram cleanly for CPU readbacks/textures. */
    return 0;
}

static void gl_frame(void) {
    gl_backend_flush();
    ot_flush_state_reset();
}

/* Strong overrides of gpu.c weak hooks; no-ops unless GL backend is active. */
void psx_vram_filled(int x, int y, int w, int h, unsigned int rgb15) {
    if (!initialized || !backend_active)
        return;
    const unsigned int r5 = rgb15 & 31u;
    const unsigned int g5 = (rgb15 >> 5) & 31u;
    const unsigned int b5 = (rgb15 >> 10) & 31u;
    const unsigned int r = (r5 << 3) | (r5 >> 2);
    const unsigned int g = (g5 << 3) | (g5 >> 2);
    const unsigned int b = (b5 << 3) | (b5 >> 2);
    gl_fill(x, y, w, h, r | (g << 8) | (b << 16));
}

void psx_vram_read(int x, int y, int w, int h) {
    (void)x; (void)y; (void)w; (void)h;
    if (!initialized || !backend_active)
        return;
    gl_backend_flush();
    ot_flush_state_reset();
}

static int gather_bg_point_lights(int is_field, int fid, int has_bg_ofs,
                                  int ofs_x, int ofs_y, int margin_x,
                                  int cur_ofx, int cur_ofy,
                                  float cam_shift_x, float cam_shift_y,
                                  float wide_pan_x,
                                  GlBgPointLight out_lights[GL_MODEL_MAX_BG_LIGHTS]) {
    int count = 0;

    if (bg_emissive_on && is_field && has_bg_ofs && bg_ov_layer_count > 0 &&
        bg_ov_field == fid &&
        (bg_ov_camera_id < 0 || gl_scene_current_bg_camera_id() == bg_ov_camera_id)) {
        const double t = gl_model_clock_sec();
        for (int i = 0; i < bg_ov_layer_count && count < GL_MODEL_MAX_BG_LIGHTS; i++) {
            const BgOverrideLayer *ol = &bg_ov_layers[i];
            if (!ol->emissive.tex || ol->emissive.strength <= 0.0f ||
                ol->emissive.light_radius <= 0.0f)
                continue;

            float x0, y0;
            if (ol->has_origin) {
                x0 = (float)(ofs_x + ol->origin_x + cur_ofx + margin_x) + cam_shift_x + wide_pan_x;
                y0 = (float)(ofs_y + ol->origin_y + cur_ofy) + cam_shift_y;
            } else {
                const int sdx = bg_ov_has_dump_ofs ? (cur_ofx - bg_ov_dump_ofx) : 0;
                const int sdy = bg_ov_has_dump_ofs ? (cur_ofy - bg_ov_dump_ofy) : 0;
                x0 = (float)(ofs_x + sdx + margin_x) + cam_shift_x + wide_pan_x;
                y0 = (float)(ofs_y + sdy) + cam_shift_y;
            }

            float flick = 1.0f;
            if (ol->emissive.light_flicker) {
                const double phase = (double)ol->index * 2.173;
                const double w = 0.55 * sin(t * 7.3 + phase)
                               + 0.30 * sin(t * 17.9 + phase * 1.7)
                               + 0.15 * sin(t * 31.1 + phase * 2.9);
                flick = 1.0f + 0.14f * (float)w;
            }

            float strength = ol->emissive.strength;
            if (strength > 3.0f) strength = 3.0f;
            const float gain = 0.55f * strength * flick;

            GlBgPointLight *dst = &out_lights[count++];
            dst->x = x0 + 0.5f * (float)ol->base_w + ol->emissive.offset_x;
            dst->y = y0 + 0.5f * (float)ol->base_h + ol->emissive.offset_y;
            dst->r = ol->emissive.light_color[0] * gain;
            dst->g = ol->emissive.light_color[1] * gain;
            dst->b = ol->emissive.light_color[2] * gain;
            dst->radius = ol->emissive.light_radius;
        }
    }

    return count;
}

void psx_gpu_ot_begin(const unsigned int *ot) {
    if (!initialized || !backend_active || !fbo)
        return;
    if (!psx_main_ot || psx_main_ot_n == 0u ||
        (unsigned int)(ot - psx_main_ot) >= psx_main_ot_n)
        return;

    gl_backend_flush();
    ot_flush_state_reset();
    invalidate_fb_sample();

    int ax0 = gp0_state.area_x0;
    int ay0 = gp0_state.area_y0;
    int ax1 = gp0_state.area_x1;
    int ay1 = gp0_state.area_y1;
    if (ax0 < 0) ax0 = 0;
    if (ay0 < 0) ay0 = 0;
    if (ax1 > VRAM_W - 1) ax1 = VRAM_W - 1;
    if (ay1 > VRAM_H - 1) ay1 = VRAM_H - 1;
    if (ax1 < ax0 || ay1 < ay0)
        return;

    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(ax0 * fbo_scale, ay0 * fbo_scale,
                (ax1 - ax0 + 1) * fbo_scale, (ay1 - ay0 + 1) * fbo_scale);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glClearDepth(1.0);
    p_glClear(GL_DEPTH_BUFFER_BIT);
    {
        const int wmode = wide_native_mode();
        if (wmode) {
            int fx = 0, fy = 0, fw = 0, fh = 0;
            resolve_wide_fb_for_area(ax0, ay0, ax1, ay1, wmode, &fx, &fy, &fw, &fh);
            WidePlane *wp = wide_plane_get(fx, fy, fw, fh, wmode);
            int wx0, wy0, wx1, wy1;
            if (wp && wide_plane_scissor(wp, ax0, ay0, ax1, ay1, &wx0, &wy0, &wx1, &wy1)) {
                p_glBindFramebuffer(GL_FRAMEBUFFER, wp->fbo);
                p_glViewport(0, 0, wp->tex_w, wp->tex_h);
                if (wmode == 1) {
                    p_glDisable(GL_SCISSOR_TEST);
                    p_glDisable(GL_STENCIL_TEST);
                    p_glDisable(GL_BLEND);
                    p_glStencilMask(0xFF);
                    p_glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                    p_glClearStencil(0);
                    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
                } else {
                    p_glScissor(wx0 * fbo_scale, wy0 * fbo_scale,
                                (wx1 - wx0 + 1) * fbo_scale, (wy1 - wy0 + 1) * fbo_scale);
                    p_glClear(GL_DEPTH_BUFFER_BIT);
                }
            }
        }
    }
    p_glDisable(GL_SCISSOR_TEST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    invalidate_model_pass_rect(ax0, ay0, ax1, ay1);

    bg_sync_field();
    {
        const int cur_mode = gl_scene_current_mode();
        ot_skip_soft_fallback = (backend_active &&
            (cur_mode == 3 ||
             (interp_subframe_on && (cur_mode == 1 || cur_mode == 2)))) ? 1 : 0;
    }
    ot_bg_active = 1;
    ot_bg_pass = bg_pass_for_draw(ax0, ay0);
    ot_bg_next_idx = 0;
    ot_bg_ax0 = ax0;
    ot_bg_ay0 = ay0;
    ot_bg_aw = ax1 - ax0 + 1;
    ot_bg_ah = ay1 - ay0 + 1;
    ot_bg_ofs_x = gp0_state.ofs_x;
    ot_bg_ofs_y = gp0_state.ofs_y;
    ot_bg_ofx = 0;
    ot_bg_ofy = 0;
    ot_bg_has_ofs = gl_scene_live_bg_offset(&ot_bg_ofx, &ot_bg_ofy);
    ot_bg_field_id = gl_scene_current_field_id();
    if (!interp_subframe_on && ot_bg_field_id >= 0) {
        gl_scene_on_ot_commit(ax0, ay0);
    }
    ot_bg_saw_bg = 0;
    ot_bg_fade_count = 0;
    ot_bg_hidden = 0;
    {
        GlBgPointLight lights[GL_MODEL_MAX_BG_LIGHTS];
        ot_bg_light_count = gather_bg_point_lights(ot_bg_field_id >= 0, ot_bg_field_id,
                                                   ot_bg_has_ofs, ot_bg_ofs_x, ot_bg_ofs_y, 0,
                                                   ot_bg_ofx, ot_bg_ofy,
                                                   interp_subframe_on ? interp_subframe_ofs_x : 0.0f,
                                                   interp_subframe_on ? interp_subframe_ofs_y : 0.0f,
                                                   0.0f, lights);
        for (int i = 0; i < ot_bg_light_count; i++) {
            ot_bg_light_pos[i * 2 + 0] = lights[i].x;
            ot_bg_light_pos[i * 2 + 1] = lights[i].y;
            ot_bg_light_color[i * 3 + 0] = lights[i].r;
            ot_bg_light_color[i * 3 + 1] = lights[i].g;
            ot_bg_light_color[i * 3 + 2] = lights[i].b;
            ot_bg_light_radius[i] = lights[i].radius;
        }
    }
    {
        int f_hid = 0;
        gl_scene_current_fade(NULL, NULL, NULL, NULL, &f_hid);
        ot_bg_hidden = f_hid;
    }

    if (bg_dump_state == 1 && bg_dump_field >= 0 && bg_dump_field == bg_ov_field) {
        bg_dump_clear_layers();
        bg_dump_ax0 = ax0;
        bg_dump_ay0 = ay0;
        bg_dump_w = ax1 - ax0 + 1;
        bg_dump_h = ay1 - ay0 + 1;
        bg_dump_ofx = ot_bg_ofx;
        bg_dump_ofy = ot_bg_ofy;
        bg_dump_state = 2;
    }

    bg_prepare_overlay_pass(&ot_bg_pass->overlays, ot);
    if (ot_bg_pass->overlays.layer_count > 0)
        ot_bg_saw_bg = 1;
}

void psx_gpu_ot_done(void) {
    if (!ot_bg_active)
        return;
    bg_ov_emit_up_to(0u, -1);
    bg_ov_mark_done(ot_bg_ax0, ot_bg_ay0, ot_bg_field_id, ot_bg_saw_bg,
                    ot_bg_has_ofs, ot_bg_ofx, ot_bg_ofy,
                    ot_bg_ofs_x, ot_bg_ofs_y,
                    ot_bg_fade_count, ot_bg_fades,
                    ot_bg_hidden);
    if (bg_dump_state == 2) {
        bg_dump_flush();
    }
    gl_backend_flush();
    ot_flush_state_reset();
    ot_skip_soft_fallback = 0;
    ot_bg_light_count = 0;
    ot_bg_active = 0;
}

/* Upload pure-LoadImage splash/title frames into the FBO when no GL draws ran. */
void gl_backend_sync_display(int dx, int dy, int dw, int dh) {
    if (!initialized || !fbo || !psx_vram || dw <= 0 || dh <= 0)
        return;
    if (dx < 0 || dy < 0 || dx + dw > VRAM_W || dy + dh > VRAM_H)
        return;

    const uint32_t vgen = vram_dirty_rect_gen(dx, dy, dw, dh);
    if (vgen != last_sync_vram_gen && fbo_draw_gen == last_sync_draw_gen) {
        gl_backend_flush();
        invalidate_fb_sample();

        p_glActiveTexture(GL_TEXTURE0);
        if (!sync_tex) {
            p_glGenTextures(1, &sync_tex);
            p_glBindTexture(GL_TEXTURE_2D, sync_tex);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        } else {
            p_glBindTexture(GL_TEXTURE_2D, sync_tex);
        }

        const uint16_t *src = (const uint16_t *)psx_vram + (size_t)dy * VRAM_W + (size_t)dx;
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, VRAM_W);
        if (dw != sync_tex_w || dh != sync_tex_h) {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, dw, dh, 0,
                           GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, src);
            sync_tex_w = dw;
            sync_tex_h = dh;
        } else {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, dw, dh,
                              GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, src);
        }
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

        const float x0 = (float)dx, y0 = (float)dy;
        const float x1 = (float)(dx + dw), y1 = (float)(dy + dh);
        GlVtx q[6] = {
            { x0, y0, 0.0f, 0.0f, 0.0f, 128, 128, 128, 255 },
            { x1, y0, 0.0f, 1.0f, 0.0f, 128, 128, 128, 255 },
            { x0, y1, 0.0f, 0.0f, 1.0f, 128, 128, 128, 255 },
            { x1, y0, 0.0f, 1.0f, 0.0f, 128, 128, 128, 255 },
            { x1, y1, 0.0f, 1.0f, 1.0f, 128, 128, 128, 255 },
            { x0, y1, 0.0f, 0.0f, 1.0f, 128, 128, 128, 255 }
        };

        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
        p_glDisable(GL_SCISSOR_TEST);
        p_glDisable(GL_DEPTH_TEST);
        p_glDisable(GL_STENCIL_TEST);
        p_glDisable(GL_BLEND);

        p_glUseProgram(prog);
        p_glUniform1i(loc_textured, 1);
        p_glUniform1i(loc_raw, 1);
        p_glUniform1i(loc_stp_pass, 0);
        p_glUniform1i(loc_is_override, 2);
        p_glUniform2i(loc_twin_mask, 0, 0);
        p_glUniform2i(loc_twin_off, 0, 0);
        if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);

        p_glBindVertexArray(vao);
        const GLint first_vert = vbo_upload(q, 6);
        p_glDrawArrays(GL_TRIANGLES, first_vert, 6);
        p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    last_sync_vram_gen = vgen;
    last_sync_draw_gen = fbo_draw_gen;
}

static const Gp0Backend gl_ops = {
    gl_poly,
    gl_line,
    gl_rect,
    gl_fill,
    gl_frame,
    gl_sprite16,
    gl_copy,
    NULL /* poly1 */
};

static void refresh_override_paths(void) {
    size_t cursor = 0;
    char rel[MOD_REGISTRY_PATH_SIZE];
    tex_override_dir_exists = mod_registry_next_path("textures/", &cursor, rel);
    cursor = 0;
    bg_override_dir_exists = mod_registry_next_path("backgrounds/", &cursor, rel);
    cursor = 0;
    model_texture_paths = mod_registry_next_path("models/", &cursor, rel);
    if (!model_texture_paths) {
        cursor = 0;
        model_texture_paths = mod_registry_next_path("battlemap/battlemodel/6/", &cursor, rel);
    }
    cursor = 0;
    battle_bg_texture_paths = mod_registry_next_path("battlebg/", &cursor, rel);
    cursor = 0;
    world_texture_paths = mod_registry_next_path("worldmap/", &cursor, rel);
    cursor = 0;
    world_model_paths = mod_registry_next_path("models/5/", &cursor, rel);
    cursor = 0;
    ui_sprite_paths = mod_registry_next_path("ui/", &cursor, rel);
    /* Initialize GDI+ on the GL thread before queuing image jobs. */
    if (tex_override_dir_exists || bg_override_dir_exists || model_texture_paths || battle_bg_texture_paths ||
        world_texture_paths || ui_sprite_paths)
        ensure_gdiplus();
}

int gl_backend_init(const Gp0Backend *fallback) {
    gl_backend_shutdown();
    if (!load_procs())
        return 0;

    prog = create_program();
    if (!prog)
        return 0;

    p_glUseProgram(prog);
    loc_tex = p_glGetUniformLocation(prog, "u_tex");
    loc_page_array = p_glGetUniformLocation(prog, "u_page_array");
    loc_textured = p_glGetUniformLocation(prog, "u_textured");
    loc_raw = p_glGetUniformLocation(prog, "u_raw");
    loc_stp_pass = p_glGetUniformLocation(prog, "u_stp_pass");
    loc_arena_stp_tex = p_glGetUniformLocation(prog, "u_arena_stp_tex");
    loc_arena_stp_layer = p_glGetUniformLocation(prog, "u_arena_stp_layer");
    loc_world_mask = p_glGetUniformLocation(prog, "u_world_mask");
    loc_world_mask_scale = p_glGetUniformLocation(prog, "u_world_mask_scale");
    loc_world_mask_offset = p_glGetUniformLocation(prog, "u_world_mask_offset");
    loc_is_override = p_glGetUniformLocation(prog, "u_is_override");
    loc_font_fill = p_glGetUniformLocation(prog, "u_font_fill");
    loc_font_outline = p_glGetUniformLocation(prog, "u_font_outline");
    loc_chrome_offset = p_glGetUniformLocation(prog, "u_chrome_offset");
    loc_chrome_clut = p_glGetUniformLocation(prog, "u_chrome_clut[0]");
    loc_chrome_abr = p_glGetUniformLocation(prog, "u_chrome_abr");
    loc_twin_mask = p_glGetUniformLocation(prog, "u_twin_mask");
    loc_twin_off = p_glGetUniformLocation(prog, "u_twin_off");
    loc_pos_offset = p_glGetUniformLocation(prog, "u_pos_offset");
    loc_emissive_strength = p_glGetUniformLocation(prog, "u_emissive_strength");
    loc_bg_light_count = p_glGetUniformLocation(prog, "u_bg_light_count");
    loc_bg_light_pos = p_glGetUniformLocation(prog, "u_bg_light_pos[0]");
    loc_bg_light_color = p_glGetUniformLocation(prog, "u_bg_light_color[0]");
    loc_bg_light_radius = p_glGetUniformLocation(prog, "u_bg_light_radius[0]");
    if (loc_tex >= 0) p_glUniform1i(loc_tex, 0);
    if (loc_page_array >= 0) p_glUniform1i(loc_page_array, 1);
    if (loc_arena_stp_tex >= 0) p_glUniform1i(loc_arena_stp_tex, 2);
    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
    if (loc_emissive_strength >= 0) p_glUniform1f(loc_emissive_strength, 1.0f);
    if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, 0);
    ot_bg_light_count = 0;
    for (int i = 0; i < TEX_GL_SLOTS; i++)
        tex_cache[i].array_layer = -1;
    init_page_array();

    wide_wing_prog = create_wide_wing_program();
    if (wide_wing_prog) {
        p_glUseProgram(wide_wing_prog);
        loc_wing_size = p_glGetUniformLocation(wide_wing_prog, "u_size");
        loc_wing_color = p_glGetUniformLocation(wide_wing_prog, "u_color_tex");
        loc_wing_depth = p_glGetUniformLocation(wide_wing_prog, "u_depth_tex");
        if (loc_wing_color >= 0) p_glUniform1i(loc_wing_color, 0);
        if (loc_wing_depth >= 0) p_glUniform1i(loc_wing_depth, 1);
        p_glUseProgram(prog);
    }

    p_glGenVertexArrays(1, &vao);
    p_glGenBuffers(1, &vbo);
    p_glBindVertexArray(vao);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
    p_glBufferData(GL_ARRAY_BUFFER,
                   (GLsizeiptr)((size_t)VBO_RING_VERTS * sizeof(GlVtx)),
                   NULL, GL_STREAM_DRAW);
    vbo_vert_offset = 0;
    p_glEnableVertexAttribArray(0);
    p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlVtx),
                            (const void *)offsetof(GlVtx, x));
    p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlVtx),
                            (const void *)offsetof(GlVtx, u));
    p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)sizeof(GlVtx),
                            (const void *)offsetof(GlVtx, r));
    p_glBindVertexArray(0);

    if (!create_fbo(fbo_scale)) {
        gl_backend_shutdown();
        return 0;
    }

    refresh_override_paths();
    bg_ov_field = -2;
    bg_last_auto_dump_field = -2;
    bg_dump_state = 0;
    ot_bg_active = 0;
    ot_flush_bound = 0;
    ot_bound_fbo = 0;
    ot_scissor_w = -1;
    ot_bg_next_idx = 0;
    ot_skip_soft_fallback = 0;
    fast_forward_on = 0;
    interp_subframe_on = 0;
    interp_subframe_ofs_x = 0.0f;
    interp_subframe_ofs_y = 0.0f;

    fallback_ops = fallback;
    batch_count = 0;
    fbo_draw_gen = 1;
    last_sync_draw_gen = 0;
    last_sync_vram_gen = 0;
    stat_polys = stat_lines = stat_rects = stat_fills = stat_flushes = stat_fallback = 0;
    stat_tex_draws = stat_tex_hits = stat_tex_misses = stat_sprite16 = stat_overrides = 0;
    stat_bg_sprite_tiles = stat_bg_sprite_flushes = stat_wing_tiles = stat_wing_flushes = 0;
    initialized = 1;
    gl_model_init();
    async_start();
    gl_model_start_prewarm();
    port_log("gl_backend: initialized FBO %dx%d (scale=%d, tex_slots=%d, page_array=%d, overrides=%s)\n",
             VRAM_W * fbo_scale, VRAM_H * fbo_scale, fbo_scale, TEX_GL_SLOTS, page_array_cap,
             tex_override_dir_exists ? "enabled" : "none");
    return 1;
}

const Gp0Backend *gl_backend_get(void) {
    return initialized ? &gl_ops : NULL;
}

void gl_backend_set_active(int active) {
    if (!active && initialized) {
        gl_backend_flush();
        ot_flush_state_reset();
    }
    backend_active = active ? 1 : 0;
    if (!backend_active)
        ot_skip_soft_fallback = 0;
}

void gl_backend_shutdown(void) {
    if (initialized) {
        gl_backend_flush();
        ot_flush_state_reset();
    }
    /* Join the worker before releasing resident textures and the image decoder. */
    async_stop();
    backend_active = 0;
    bg_dump_clear_layers();
    bg_ov_clear_layers();
    free(bg_save_bgra_buf);
    bg_save_bgra_buf = NULL;
    bg_save_bgra_cap = 0;
    bg_ov_field = -2;
    bg_dump_state = 0;
    ot_bg_active = 0;
    ot_bg_next_idx = 0;
    ot_skip_soft_fallback = 0;
    fast_forward_on = 0;
    interp_subframe_on = 0;
    interp_subframe_ofs_x = 0.0f;
    interp_subframe_ofs_y = 0.0f;
    gl_model_shutdown();
    shutdown_gdiplus();
    destroy_tex_cache();
    if (sync_tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &sync_tex);
        sync_tex = 0;
    }
    sync_tex_w = sync_tex_h = 0;
    destroy_fbo();
    if (vbo && p_glDeleteBuffers) {
        p_glDeleteBuffers(1, &vbo);
        vbo = 0;
        vbo_vert_offset = 0;
    }
    if (vao && p_glDeleteVertexArrays) {
        p_glDeleteVertexArrays(1, &vao);
        vao = 0;
    }
    if (wide_wing_prog && p_glDeleteProgram) {
        p_glDeleteProgram(wide_wing_prog);
        wide_wing_prog = 0;
    }
    loc_wing_size = loc_wing_color = loc_wing_depth = -1;
    if (prog && p_glDeleteProgram) {
        p_glDeleteProgram(prog);
        prog = 0;
    }
    loc_tex = loc_page_array = loc_textured = loc_raw = loc_stp_pass = loc_is_override = -1;
    loc_font_fill = loc_font_outline = -1;
    loc_chrome_offset = loc_chrome_clut = loc_chrome_abr = -1;
    loc_twin_mask = loc_twin_off = loc_pos_offset = loc_emissive_strength = -1;
    loc_bg_light_count = loc_bg_light_pos = loc_bg_light_color = loc_bg_light_radius = -1;
    ot_bg_light_count = 0;
    fallback_ops = NULL;
    batch_count = 0;
    initialized = 0;
}

void gl_backend_set_scale(int scale) {
    if ((scale != 1 && scale != 2 && scale != 4) || scale == fbo_scale)
        return;
    fbo_scale = scale;
    if (initialized) {
        gl_backend_flush();
        if (!create_fbo(fbo_scale))
            port_log("gl_backend: failed to resize FBO to scale %d\n", fbo_scale);
        last_sync_draw_gen = 0;
        last_sync_vram_gen = 0;
    }
}

int gl_backend_scale(void) {
    return fbo_scale;
}

unsigned int gl_backend_fbo_tex(void) {
    return (unsigned int)fbo_color_tex;
}

void gl_backend_stats(uint32_t *out_polys, uint32_t *out_lines, uint32_t *out_rects,
                      uint32_t *out_fills, uint32_t *out_flushes, uint32_t *out_fallback) {
    if (out_polys) *out_polys = stat_polys;
    if (out_lines) *out_lines = stat_lines;
    if (out_rects) *out_rects = stat_rects;
    if (out_fills) *out_fills = stat_fills;
    if (out_flushes) *out_flushes = stat_flushes;
    if (out_fallback) *out_fallback = stat_fallback;
}

void gl_backend_tex_stats(uint32_t *out_tex_draws, uint32_t *out_tex_hits, uint32_t *out_tex_misses) {
    if (out_tex_draws) *out_tex_draws = stat_tex_draws;
    if (out_tex_hits) *out_tex_hits = stat_tex_hits;
    if (out_tex_misses) *out_tex_misses = stat_tex_misses;
}

void gl_backend_m3_stats(uint32_t *out_sprite16, uint32_t *out_overrides) {
    if (out_sprite16) *out_sprite16 = stat_sprite16;
    if (out_overrides) *out_overrides = stat_overrides;
}

void gl_backend_batch_stats(uint32_t *out_bg_tiles, uint32_t *out_bg_flushes,
                            uint32_t *out_wing_tiles, uint32_t *out_wing_flushes,
                            int *out_array_used, int *out_array_cap) {
    if (out_bg_tiles) *out_bg_tiles = stat_bg_sprite_tiles;
    if (out_bg_flushes) *out_bg_flushes = stat_bg_sprite_flushes;
    if (out_wing_tiles) *out_wing_tiles = stat_wing_tiles;
    if (out_wing_flushes) *out_wing_flushes = stat_wing_flushes;
    if (out_array_used) *out_array_used = page_array_used;
    if (out_array_cap) *out_array_cap = page_array_cap;
}

void gl_backend_set_dump_textures(int on) {
    if (on) {
        _mkdir("./mods");
        _mkdir("./mods/textures");
        _mkdir("./mods/textures/dump");
        const DWORD attrs = GetFileAttributesA("./mods/textures/dump");
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            port_log("Texture dump: could not prepare ./mods/textures/dump\n");
            on = 0;
        }
    }
    dump_textures_on = !!on;
}

int gl_backend_dump_textures(void) {
    return dump_textures_on;
}

uint32_t gl_backend_dumped_count(void) {
    return stat_dumped;
}

void gl_backend_request_bg_dump(void) {
    const int fid = gl_scene_current_field_id();
    if (fid < 0) {
        port_log("gl_bg: not in a field scene\n");
        return;
    }
    bg_dump_clear_layers();
    bg_dump_field = fid;
    bg_dump_state = 1;
    port_log("gl_bg: armed background layer dump for field %d\n", fid);
}

void gl_backend_set_dump_bg_auto(int on) {
    bg_dump_auto = on ? 1 : 0;
    bg_last_auto_dump_field = -2;
}

void gl_backend_draw_bg_overrides(int dx, int dy, int dw, int dh) {
    (void)dx;
    (void)dy;
    if (!initialized || !fbo || dw <= 0 || dh <= 0)
        return;

    bg_sync_field();
    if (bg_dump_state == 2) {
        bg_dump_flush();
    }
    /* Active field background overrides are emitted strictly in descending PS1
     * OT order via bg_ov_emit_up_to() during DrawOTagEnv (before characters,
     * UI, and FADE_WIPE / FADE_FLAT). Never draw them late at present time. */
}

void gl_backend_set_shader_mode(int mode) {
    if (mode < 0 || mode > 2)
        mode = 0;
    shader_mode = mode;
}

int gl_backend_is_active(void) {
    return initialized && backend_active;
}

int gl_backend_shader_mode(void) {
    return shader_mode;
}

void gl_backend_set_widescreen(int on) {
    const int next = on ? 1 : 0;
    if (next != widescreen_on) {
        wide_planes[0].used = 0;
        wide_planes[1].used = 0;
    }
    widescreen_on = next;
}

int gl_backend_widescreen(void) {
    return widescreen_on;
}

void gl_backend_set_bg_emissive(int on) {
    const int next = on ? 1 : 0;
    if (next != bg_emissive_on) {
        bg_emissive_on = next;
        model_bg_valid = 0;
        if (!next)
            ot_bg_light_count = 0;
    }
}

int gl_backend_bg_emissive(void) {
    return bg_emissive_on;
}

void gl_backend_set_overrides_enabled(int on) {
    const int next = on ? 1 : 0;
    if (next == overrides_enabled)
        return;
    overrides_enabled = next;
    if (initialized) {
        gl_backend_flush();
        destroy_tex_cache();
        init_page_array();
        bg_ov_field = -2;
        bg_sync_field();
        model_bg_valid = 0;
        bg_cam_hist.valid = 0;
        if (!next)
            ot_bg_light_count = 0;
    }
}

GlBackgroundInspection gl_backend_inspect_background(int field_id, int camera_id, int draw_x, int draw_y) {
    GlBackgroundInspection info = {.overrides_enabled = overrides_enabled};
    if (!overrides_enabled || field_id < 0 || field_id != bg_ov_field)
        return info;
    info.layers = bg_ov_layer_count;
    if (!bg_emissive_on || (bg_ov_camera_id >= 0 && camera_id != bg_ov_camera_id))
        return info;
    for (int i = 0; i < 2; ++i) {
        const BgPassSlot *pass = &bg_pass_done[i];
        if (!pass->valid || pass->field_id != field_id || pass->dx != draw_x || pass->dy != draw_y ||
            !pass->saw_bg || pass->bg_hidden)
            continue;
        for (int layer = 0; layer < bg_ov_layer_count; ++layer) {
            const BgEmissiveMeta *em = &bg_ov_layers[layer].emissive;
            if (!em->tex || em->strength <= 0.0f) continue;
            ++info.emissives;
            if (pass->has_ofs && em->light_radius > 0.0f && info.point_lights < GL_MODEL_MAX_BG_LIGHTS)
                ++info.point_lights;
        }
        break;
    }
    return info;
}

uint32_t gl_backend_texture_clock(void) {
    return tex_lru_clock;
}

unsigned gl_backend_inspect_textures(uint32_t since, uint64_t *hashes, unsigned capacity) {
    unsigned count = 0;
    const uint32_t elapsed = tex_lru_clock - since;
    for (int i = 0; i < TEX_GL_SLOTS && count < capacity; ++i) {
        const GlTexSlot *slot = &tex_cache[i];
        if (!slot->used || tex_lru_clock - slot->last_used >= elapsed)
            continue;
        unsigned j = 0;
        while (j < count && hashes[j] != slot->hash) ++j;
        if (j == count) hashes[count++] = slot->hash;
    }
    return count;
}

int gl_backend_overrides_enabled(void) {
    return overrides_enabled;
}

void gl_backend_set_fast_forward(int on) {
    fast_forward_on = on ? 1 : 0;
    if (!fast_forward_on && !interp_subframe_on &&
        !(ot_bg_active && backend_active && gl_scene_current_mode() == 3))
        ot_skip_soft_fallback = 0;
}

void gl_backend_set_interp_subframe(int on) {
    interp_subframe_on = on ? 1 : 0;
    if (interp_subframe_on && backend_active) {
        ot_skip_soft_fallback = 1;
    } else {
        interp_subframe_ofs_x = 0.0f;
        interp_subframe_ofs_y = 0.0f;
        if (!fast_forward_on &&
            !(ot_bg_active && backend_active && gl_scene_current_mode() == 3))
            ot_skip_soft_fallback = 0;
    }
    bg_subframe_source.count = 0;
    if (on && bg_ov_overlay_tiles && gl_scene_current_field_id() >= 0) {
        /* PutDrawEnv can clear the displayed buffer before OT begin. */
        PsxDisplayInfo display;
        psx_gpu_display_info(&display);
        const BgPassSlot *prior = bg_find_pass(display.x, display.y);
        if (prior && !prior->subframe && prior->field_id == bg_ov_field)
            bg_subframe_source = prior->overlays.scene;
    }
}

void gl_backend_set_interp_subframe_offset(float ox, float oy) {
    interp_subframe_ofs_x = ox;
    interp_subframe_ofs_y = oy;
}

void gl_backend_reset_cam_hist(void) {
    bg_cam_hist.valid = 0;
    model_bg_valid = 0;
}

static inline int round_f_to_i(float v) {
    return (v >= 0.0f) ? (int)(v + 0.5f) : (int)(v - 0.5f);
}

enum { WIDE16_MAX_WING_TILES = 4096 };

typedef struct {
    GlBgTile tile;
    uint32_t seq;
} Wide16WingTile;

static Wide16WingTile wide16_wing_tiles[WIDE16_MAX_WING_TILES];
static int wide16_wing_tile_count;

static int cmp_wide16_wing_tile(const void *pa, const void *pb) {
    const Wide16WingTile *a = (const Wide16WingTile *)pa;
    const Wide16WingTile *b = (const Wide16WingTile *)pb;
    /* Exact PS1 back-to-front OT order: larger ot_slot first. */
    if (a->tile.ot_slot != b->tile.ot_slot)
        return (a->tile.ot_slot > b->tile.ot_slot) ? -1 : 1;
    if (bg_ov_overlay_tiles && a->tile.overlay != b->tile.overlay)
        return b->tile.overlay - a->tile.overlay;
    /* Legacy layer ordering draws opaque tiles before semi-transparent lighting. */
    if (a->tile.semi != b->tile.semi)
        return (a->tile.semi < b->tile.semi) ? -1 : 1;
    /* PS1 addPrim LIFO order within an OT bucket. */
    if (a->seq != b->seq)
        return (a->seq > b->seq) ? -1 : 1;
    return 0;
}

typedef struct {
    int dx, dy, dw, dh;
    int ofs_x, ofs_y;
    int cur_ofx, cur_ofy;
    const BgOverlayPass *pass;
} OverscanTileCtx;

static int bg_replaces_border_tile(const BgOverlayPass *pass, const GlBgTile *tile) {
    if (bg_ov_overlay_tiles)
        return pass && pass->replaced[tile->overlay];
    return bg_ov_field == scene_last_field_id &&
           bg_override_has_layer(tile->ot_slot, tile->semi, tile->abr);
}

static int bg_border_layer_count(const BgOverlayPass *pass, int field) {
    if (bg_ov_field != field)
        return 0;
    if (bg_ov_overlay_tiles)
        return pass ? pass->layer_count : 0;
    return (bg_ov_camera_id < 0 || gl_scene_current_bg_camera_id() == bg_ov_camera_id)
        ? bg_ov_layer_count : 0;
}

static int bg_border_layer_first(const BgFrameLayer *layer, int tile_index) {
    if (tile_index >= wide16_wing_tile_count)
        return 1;
    const GlBgTile *tile = &wide16_wing_tiles[tile_index].tile;
    if (layer->ot_slot != tile->ot_slot)
        return layer->ot_slot > tile->ot_slot;
    if (bg_ov_overlay_tiles)
        return layer->layer->source.overlay > tile->overlay;
    return layer->layer->tex && !layer->layer->semi && tile->semi;
}

static BgFrameLayer bg_border_layer(const BgOverlayPass *pass, int index) {
    if (bg_ov_overlay_tiles)
        return pass->layers[index];
    return (BgFrameLayer){&bg_ov_layers[index], bg_ov_layers[index].ot_slot};
}

static void overscan_collect_border_tile_cb(const GlBgTile *tile, void *userdata) {
    const OverscanTileCtx *ctx = (const OverscanTileCtx *)userdata;
    const int sx = tile->wx + ctx->cur_ofx;
    const int sy = tile->wy + ctx->cur_ofy;
    /* Only paint tiles that intersect the ±BG_OVERSCAN_PX border ring. */
    if (sx + 16 <= -BG_OVERSCAN_PX || sx >= ctx->dw + BG_OVERSCAN_PX ||
        sy + 16 <= -BG_OVERSCAN_PX || sy >= ctx->dh + BG_OVERSCAN_PX)
        return;
    if (sx >= 0 && sx + 16 <= ctx->dw && sy >= 0 && sy + 16 <= ctx->dh)
        return;
    if (bg_replaces_border_tile(ctx->pass, tile))
        return;
    if (wide16_wing_tile_count < WIDE16_MAX_WING_TILES) {
        Wide16WingTile *dst = &wide16_wing_tiles[wide16_wing_tile_count];
        dst->tile = *tile;
        dst->seq = (uint32_t)wide16_wing_tile_count;
        wide16_wing_tile_count++;
    }
}

static void overscan_draw_border_tile(const GlBgTile *tile, const OverscanTileCtx *ctx,
                                      TileBatch *tb) {
    const int sx = tile->wx + ctx->cur_ofx;
    const int sy = tile->wy + ctx->cur_ofy;

    Gp0Mode m;
    memset(&m, 0, sizeof(m));
    m.textured = 1;
    m.raw = tile->raw;
    m.semi = tile->semi;
    m.abr = tile->abr;
    m.depth = tile->depth;
    m.tx = tile->tx;
    m.ty = tile->ty;
    m.clut_x = tile->clut_x;
    m.clut_y = tile->clut_y;

    float d = (float)tile->ot_slot / OT_DEPTH_SCALE;
    if (d < 0.0f) d = 0.0f;
    if (d > 1.0f) d = 1.0f;
    const float z = 2.0f * d - 1.0f;

    const float x0 = (float)(ctx->ofs_x + sx + BG_OVERSCAN_PX);
    const float y0 = (float)(ctx->ofs_y + sy + BG_OVERSCAN_PX);
    tile_batch_push(tb, &m, x0, y0, z, (float)tile->u, (float)tile->v,
                    clamp_u8(tile->r), clamp_u8(tile->g), clamp_u8(tile->b));
}

typedef struct {
    int fully_black;
    int field_ready;
    int in_holdoff;
    const BgOverlayPass *overlays;
    int fade_count;
    BgFadeQuad fades[4];
} ScenePresentState;

static void draw_flat_fades(const BgFadeQuad *fades, int fade_count,
                            int sc_x, int sc_y, int sc_w, int sc_h,
                            float ofs_x, float ofs_y) {
    if (!fades || fade_count <= 0)
        return;

    p_glViewport(sc_x, sc_y, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(sc_x, sc_y, sc_w, sc_h);
    p_glDisable(GL_CULL_FACE);
    p_glUseProgram(prog);
    p_glUniform1i(loc_textured, 0);
    p_glUniform1i(loc_raw, 1);
    p_glUniform1i(loc_is_override, 0);
    p_glUniform1i(loc_stp_pass, 0);
    if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, 0);
    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
    p_glBindVertexArray(vao);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);

    for (int k = 0; k < fade_count; k++) {
        const BgFadeQuad *fq = &fades[k];
        apply_blend_state(fq->semi, fq->abr);
        if (fq->is_wipe) {
            const float W = 700.0f;
            const float E = 450.0f;
            const float l1x = fq->mtop_x + ofs_x;
            const float l1y = fq->mtop_y + ofs_y;
            const float l2x = fq->mbot_x + ofs_x;
            const float l2y = fq->mbot_y + ofs_y;
            const float l0x = l1x - E * fq->vx;
            const float l0y = l1y - E * fq->vy;
            const float l3x = l2x + E * fq->vx;
            const float l3y = l2y + E * fq->vy;
            const float wu_x = W * fq->ux;
            const float wu_y = W * fq->uy;

            const float p0lx = l0x - wu_x, p0ly = l0y - wu_y;
            const float p0rx = l0x + wu_x, p0ry = l0y + wu_y;
            const float p1lx = l1x - wu_x, p1ly = l1y - wu_y;
            const float p1rx = l1x + wu_x, p1ry = l1y + wu_y;
            const float p2lx = l2x - wu_x, p2ly = l2y - wu_y;
            const float p2rx = l2x + wu_x, p2ry = l2y + wu_y;
            const float p3lx = l3x - wu_x, p3ly = l3y - wu_y;
            const float p3rx = l3x + wu_x, p3ry = l3y + wu_y;

            GlVtx wq_v[18] = {
                /* Strip 1: solid c_top above mtop */
                { p0lx, p0ly, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p0rx, p0ry, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p1lx, p1ly, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p0rx, p0ry, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p1rx, p1ry, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p1lx, p1ly, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                /* Strip 2: Gouraud gradient c_top -> c_bot */
                { p1lx, p1ly, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p1rx, p1ry, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p2lx, p2ly, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p1rx, p1ry, 0.0f, 0.0f, 0.0f, fq->r,  fq->g,  fq->b,  255 },
                { p2rx, p2ry, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p2lx, p2ly, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                /* Strip 3: solid c_bot below mbot */
                { p2lx, p2ly, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p2rx, p2ry, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p3lx, p3ly, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p2rx, p2ry, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p3rx, p3ry, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 },
                { p3lx, p3ly, 0.0f, 0.0f, 0.0f, fq->r2, fq->g2, fq->b2, 255 }
            };
            const GLint first_vert = vbo_upload(wq_v, 18);
            p_glDrawArrays(GL_TRIANGLES, first_vert, 18);
        } else {
            GlVtx fq_v[6] = {
                { 0.0f,    0.0f,   0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 },
                { 1024.0f, 0.0f,   0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 },
                { 0.0f,    512.0f, 0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 },
                { 1024.0f, 0.0f,   0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 },
                { 1024.0f, 512.0f, 0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 },
                { 0.0f,    512.0f, 0.0f, 0.0f, 0.0f, fq->r, fq->g, fq->b, 255 }
            };
            const GLint first_vert = vbo_upload(fq_v, 6);
            p_glDrawArrays(GL_TRIANGLES, first_vert, 6);
        }
    }

    p_glDisable(GL_BLEND);
}

static int snapshot_model_bg_overscan(int dx, int dy, int dw, int dh,
                                      int ofs_x, int ofs_y,
                                      int is_field, int has_bg_ofs,
                                      int cur_ofx, int cur_ofy,
                                      const ScenePresentState *ps) {
    const int s = fbo_scale;
    const int ov_px = BG_OVERSCAN_PX * s;
    const int bw = dw * s;
    const int bh = dh * s;
    const int ov_bw = bw + 2 * ov_px;
    const int ov_bh = bh + 2 * ov_px;
    const int src_x0 = dx * s;
    const int src_y0 = dy * s;
    const int src_x1 = src_x0 + bw;
    const int src_y1 = src_y0 + bh;

    if (!ensure_model_bg_fbo(ov_bw, ov_bh))
        return 0;

    /* 1. Seed overscan border ring with clamped edge color from fbo so
     *    even at a room's outer boundary there is never a black border,
     *    and clear overscan depth to 1.0 for real off-screen tiles. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, model_bg_fbo);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDepthMask(GL_TRUE);
    p_glClearDepth(1.0);
    p_glClear(GL_DEPTH_BUFFER_BIT);

    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, model_bg_fbo);
    /* Left & right clamped columns */
    p_glBlitFramebuffer(src_x0, src_y0, src_x0 + 1, src_y1,
                        0, ov_px, ov_px, ov_px + bh,
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBlitFramebuffer(src_x1 - 1, src_y0, src_x1, src_y1,
                        ov_px + bw, ov_px, ov_bw, ov_px + bh,
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    /* Top & bottom clamped rows */
    p_glBlitFramebuffer(src_x0, src_y0, src_x1, src_y0 + 1,
                        ov_px, 0, ov_px + bw, ov_px,
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBlitFramebuffer(src_x0, src_y1 - 1, src_x1, src_y1,
                        ov_px, ov_px + bh, ov_px + bw, ov_bh,
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    /* 4 clamped corners */
    p_glBlitFramebuffer(src_x0, src_y0, src_x0 + 1, src_y0 + 1,
                        0, 0, ov_px, ov_px, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBlitFramebuffer(src_x1 - 1, src_y0, src_x1, src_y0 + 1,
                        ov_px + bw, 0, ov_bw, ov_px, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBlitFramebuffer(src_x0, src_y1 - 1, src_x0 + 1, src_y1,
                        0, ov_px + bh, ov_px, ov_bh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBlitFramebuffer(src_x1 - 1, src_y1 - 1, src_x1, src_y1,
                        ov_px + bw, ov_px + bh, ov_bw, ov_bh, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    /* 2. Render real off-screen HD background overrides & border SPRT_16
     *    tiles into the overscan buffer (coordinates shifted by +BG_OVERSCAN_PX
     *    so x >= 0 stays inside NDC [-1, +1] even when dx == 0). */
    if (is_field && has_bg_ofs) {
        p_glBindFramebuffer(GL_FRAMEBUFFER, model_bg_fbo);
        p_glViewport(-dx * s, -dy * s, VRAM_W * s, VRAM_H * s);
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, ov_bw, ov_bh);
        p_glDisable(GL_STENCIL_TEST);
        p_glEnable(GL_DEPTH_TEST);
        p_glDepthFunc(GL_LEQUAL);

        if (batch_count > 0) gl_backend_flush();
        p_glUseProgram(prog);
        p_glUniform1i(loc_textured, 1);
        p_glUniform2i(loc_twin_mask, 0, 0);
        p_glUniform2i(loc_twin_off, 0, 0);
        if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, 0);
        if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindVertexArray(vao);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbo);

        /* 2a/2b. Collect native SPRT_16 border tiles, sort back-to-front by OT
         *        slot, and interleave with HD bg_ov_layers[] so additive lighting
         *        overlays in the ±BG_OVERSCAN_PX ring match the PS1 OT exactly. */
        int live_ofx = cur_ofx, live_ofy = cur_ofy;
        gl_scene_live_bg_offset(&live_ofx, &live_ofy);
        OverscanTileCtx octx;
        octx.dx = dx;
        octx.dy = dy;
        octx.dw = dw;
        octx.dh = dh;
        octx.ofs_x = ofs_x;
        octx.ofs_y = ofs_y;
        octx.cur_ofx = cur_ofx;
        octx.cur_ofy = cur_ofy;
        octx.pass = ps ? ps->overlays : NULL;
        const GlBgOverlayFrame *scene = octx.pass && octx.pass->scene.count ? &octx.pass->scene : NULL;
        wide16_wing_tile_count = 0;
        gl_scene_iter_field_bg_tiles(overscan_collect_border_tile_cb, &octx,
                                     scene ? cur_ofx : live_ofx, scene ? cur_ofy : live_ofy, scene);
        if (wide16_wing_tile_count > 1) {
            qsort(wide16_wing_tiles, (size_t)wide16_wing_tile_count,
                  sizeof(Wide16WingTile), cmp_wide16_wing_tile);
        }

        const BgLayerView view = {
            .origin_x = (float)(ofs_x + BG_OVERSCAN_PX), .origin_y = (float)(ofs_y + BG_OVERSCAN_PX),
            .left = -BG_OVERSCAN_PX, .top = -BG_OVERSCAN_PX,
            .right = (float)(dw + BG_OVERSCAN_PX), .bottom = (float)(dh + BG_OVERSCAN_PX),
            .dw = dw, .dh = dh, .has_ofs = has_bg_ofs, .ofx = cur_ofx, .ofy = cur_ofy
        };
        const int layers = bg_border_layer_count(octx.pass, scene_last_field_id);
        TileBatch tb = {0};
        active_tile_batch = &tb;
        int ov_i = 0, tile_i = 0;
        while (ov_i < layers || tile_i < wide16_wing_tile_count) {
            const BgFrameLayer item = ov_i < layers ? bg_border_layer(octx.pass, ov_i) : (BgFrameLayer){0};
            if (item.layer && bg_border_layer_first(&item, tile_i)) {
                tile_batch_flush(&tb);
                const GlBgOverlayState *state = scene ? &scene->overlays[item.layer->source.overlay] : NULL;
                bg_draw_layer(item.layer, item.ot_slot, state, &view);
                ov_i++;
            } else {
                overscan_draw_border_tile(&wide16_wing_tiles[tile_i++].tile, &octx, &tb);
            }
        }
        tile_batch_flush(&tb);
        active_tile_batch = NULL;

        /* Match fbo's screen fade on the overscan ring so sub-frame scrolling
         * during a fade never pulls bright un-faded border pixels onto the seam. */
        if (ps && ps->fade_count > 0) {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
            draw_flat_fades(ps->fades, ps->fade_count, 0, 0, ov_bw, ov_bh,
                            (float)BG_OVERSCAN_PX, (float)BG_OVERSCAN_PX);
        }

        p_glDepthMask(GL_TRUE);
        p_glDisable(GL_DEPTH_TEST);
        p_glDisable(GL_SCISSOR_TEST);
        p_glDisable(GL_BLEND);
        p_glBindTexture(GL_TEXTURE_2D, 0);
        p_glBindVertexArray(0);
        p_glUseProgram(0);
    }

    /* 3. Copy the exact rendered center viewport (color + OT depth) from fbo
     *    into the center of model_bg_fbo so interior pixels are 100% authentic. */
    p_glDisable(GL_SCISSOR_TEST);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, model_bg_fbo);
    p_glBlitFramebuffer(src_x0, src_y0, src_x1, src_y1,
                        ov_px, ov_px, ov_px + bw, ov_px + bh,
                        GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

static void restore_model_bg_shifted(int dx, int dy, int dw, int dh,
                                     int shift_x, int shift_y) {
    const int s = fbo_scale;
    const int ov_px = BG_OVERSCAN_PX * s;
    const int bw = dw * s;
    const int bh = dh * s;
    const int ov_bw = bw + 2 * ov_px;
    const int ov_bh = bh + 2 * ov_px;
    const int dst_x0 = dx * s;
    const int dst_y0 = dy * s;
    const int dst_x1 = dst_x0 + bw;
    const int dst_y1 = dst_y0 + bh;
    const GLbitfield mask = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT;

    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, model_bg_fbo);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(dst_x0, dst_y0, bw, bh);

    const int want_sx0 = ov_px - shift_x;
    const int want_sy0 = ov_px - shift_y;
    const int want_sx1 = want_sx0 + bw;
    const int want_sy1 = want_sy0 + bh;

    if (want_sx0 >= 0 && want_sx1 <= ov_bw &&
        want_sy0 >= 0 && want_sy1 <= ov_bh) {
        /* Fast path: entire shifted viewport pulls real overscan pixels. */
        p_glBlitFramebuffer(want_sx0, want_sy0, want_sx1, want_sy1,
                            dst_x0, dst_y0, dst_x1, dst_y1,
                            mask, GL_NEAREST);
    } else {
        /* Fallback when a single tick exceeds ±BG_OVERSCAN_PX: clamp edges. */
        const int src_x0 = (want_sx0 < 0) ? 0 : want_sx0;
        const int src_x1 = (want_sx1 > ov_bw) ? ov_bw : want_sx1;
        const int src_y0 = (want_sy0 < 0) ? 0 : want_sy0;
        const int src_y1 = (want_sy1 > ov_bh) ? ov_bh : want_sy1;
        const int bdx0 = dst_x0 + (src_x0 - want_sx0);
        const int bdy0 = dst_y0 + (src_y0 - want_sy0);
        const int bdx1 = bdx0 + (src_x1 - src_x0);
        const int bdy1 = bdy0 + (src_y1 - src_y0);

        if (src_x1 > src_x0 && src_y1 > src_y0) {
            p_glBlitFramebuffer(src_x0, src_y0, src_x1, src_y1,
                                bdx0, bdy0, bdx1, bdy1,
                                mask, GL_NEAREST);
        }
        if (bdx0 > dst_x0 && src_y1 > src_y0) {
            p_glBlitFramebuffer(0, src_y0, 1, src_y1,
                                dst_x0, bdy0, bdx0, bdy1,
                                mask, GL_NEAREST);
        }
        if (bdx1 < dst_x1 && src_y1 > src_y0) {
            p_glBlitFramebuffer(ov_bw - 1, src_y0, ov_bw, src_y1,
                                bdx1, bdy0, dst_x1, bdy1,
                                mask, GL_NEAREST);
        }
        if (bdy0 > dst_y0 && src_x1 > src_x0) {
            p_glBlitFramebuffer(src_x0, 0, src_x1, 1,
                                bdx0, dst_y0, bdx1, bdy0,
                                mask, GL_NEAREST);
        }
        if (bdy1 < dst_y1 && src_x1 > src_x0) {
            p_glBlitFramebuffer(src_x0, ov_bh - 1, src_x1, ov_bh,
                                bdx0, bdy1, bdx1, dst_y1,
                                mask, GL_NEAREST);
        }
    }

    p_glDisable(GL_SCISSOR_TEST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

static int resolve_buffer_bg_offset(int dx, int dy, int *out_ofx, int *out_ofy,
                                    int *out_ofs_x, int *out_ofs_y) {
    for (int i = 0; i < 2; i++) {
        if (bg_pass_done[i].valid &&
            bg_pass_done[i].dx == dx &&
            bg_pass_done[i].dy == dy &&
            bg_pass_done[i].has_ofs) {
            if (out_ofx) *out_ofx = bg_pass_done[i].ofx;
            if (out_ofy) *out_ofy = bg_pass_done[i].ofy;
            if (out_ofs_x) *out_ofs_x = bg_pass_done[i].ofs_x;
            if (out_ofs_y) *out_ofs_y = bg_pass_done[i].ofs_y;
            return 1;
        }
    }
    if (out_ofs_x) *out_ofs_x = dx;
    if (out_ofs_y) *out_ofs_y = dy;
    return gl_scene_live_bg_offset(out_ofx, out_ofy);
}

static void sync_scene_transition(int fid, int cam_id) {
    if (fid != scene_last_field_id) {
        bg_sync_field();
        wide16_bounds_cache.valid = 0;
        bg_cam_hist.valid = 0;
        model_bg_valid = 0;
        for (int i = 0; i < 2; i++) {
            if (bg_pass_done[i].valid && bg_pass_done[i].field_id != fid) {
                bg_pass_done[i].valid = 0;
            }
        }
        model_pass_done[0].valid = 0;
        model_pass_done[1].valid = 0;
        scene_field_holdoff = 0;
        scene_last_field_id = fid;
        scene_last_cam_id = cam_id;
    } else if (cam_id != scene_last_cam_id) {
        bg_sync_field();
        wide16_bounds_cache.valid = 0;
        bg_cam_hist.valid = 0;
        model_bg_valid = 0;
        scene_last_cam_id = cam_id;
    }
}

static void eval_scene_present_state(int dx, int dy, int fid, int is_field,
                                     ScenePresentState *out) {
    memset(out, 0, sizeof(*out));

    const BgPassSlot *buf_slot = bg_find_pass(dx, dy);

    int live_sub = 0, live_hidden = 0;
    uint8_t live_fr = 0, live_fg = 0, live_fb = 0;
    const int has_live_fade = gl_scene_current_fade(&live_sub, &live_fr, &live_fg, &live_fb, &live_hidden);

    int fully_black = 0;
    if (is_field && buf_slot) {
        /* Field uses a 3-stage pipeline: fbo[B] holds Tick T-2 while live
         * g_fade / GS_FLD_LEAVE already reflect Tick T. Source fades and
         * hidden state strictly from buf_slot so the 16:9 wings stay locked
         * to the exact frame baked into the 4:3 center. */
        if (buf_slot->fade_count > 0) {
            out->fade_count = buf_slot->fade_count;
            if (out->fade_count > 4) out->fade_count = 4;
            memcpy(out->fades, buf_slot->fades, (size_t)out->fade_count * sizeof(BgFadeQuad));
        }
        fully_black = buf_slot->bg_hidden ? 1 : 0;
    } else {
        if (has_live_fade) {
            if ((live_fr | live_fg | live_fb) != 0) {
                out->fades[0].semi = 1;
                out->fades[0].abr = live_sub ? 2 : 1;
                out->fades[0].r = live_fr;
                out->fades[0].g = live_fg;
                out->fades[0].b = live_fb;
                out->fade_count = 1;
            }
        } else if (buf_slot && buf_slot->fade_count > 0) {
            out->fade_count = buf_slot->fade_count;
            if (out->fade_count > 4) out->fade_count = 4;
            memcpy(out->fades, buf_slot->fades, (size_t)out->fade_count * sizeof(BgFadeQuad));
        }

        fully_black = (live_hidden || (buf_slot && buf_slot->bg_hidden)) ? 1 : 0;
        if (has_live_fade && live_sub && live_fr >= 248 && live_fg >= 248 && live_fb >= 248) {
            fully_black = 1;
        }
    }
    if (!fully_black) {
        for (int k = 0; k < out->fade_count; k++) {
            const BgFadeQuad *fq = &out->fades[k];
            if (fq->is_wipe) {
                if (fq->semi && fq->abr == 2 &&
                    fq->r >= 248 && fq->g >= 248 && fq->b >= 248 &&
                    fq->r2 >= 248 && fq->g2 >= 248 && fq->b2 >= 248) {
                    fully_black = 1;
                    break;
                }
            } else if ((!fq->semi && fq->r == 0 && fq->g == 0 && fq->b == 0) ||
                       (fq->semi && fq->abr == 2 && fq->r >= 248 && fq->g >= 248 && fq->b >= 248)) {
                fully_black = 1;
                break;
            }
        }
    }
    out->fully_black = fully_black;

    if (fully_black) {
        model_bg_valid = 0;
        bg_cam_hist.valid = 0;
    }

    const int bg_ov_ok = (bg_ov_layer_count == 0 || bg_ov_field == fid);
    out->field_ready = (is_field && buf_slot &&
                        buf_slot->saw_bg && !buf_slot->bg_hidden &&
                        buf_slot->field_id == fid &&
                        buf_slot->field_id == scene_last_field_id &&
                        bg_ov_ok && !fully_black);

    if (out->field_ready && bg_ov_overlay_tiles)
        out->overlays = &buf_slot->overlays;

    if (scene_field_holdoff > 0) {
        out->in_holdoff = 1;
        if (out->field_ready) {
            scene_field_holdoff--;
        }
    }
}

static void replay_stenciled_fades(const BgFadeQuad *fades, int fade_count,
                                   int sc_x, int sc_y, int sc_w, int sc_h,
                                   float ofs_x, float ofs_y,
                                   GLuint stencil_bit) {
    if (!fades || fade_count <= 0)
        return;

    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_FALSE);
    p_glEnable(GL_STENCIL_TEST);
    p_glStencilFunc(GL_EQUAL, (GLint)stencil_bit, stencil_bit);
    p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    p_glStencilMask(0x00);

    draw_flat_fades(fades, fade_count, sc_x, sc_y, sc_w, sc_h, ofs_x, ofs_y);

    p_glStencilMask(0xFF);
    p_glDisable(GL_STENCIL_TEST);
    p_glDepthMask(GL_TRUE);
}

static void replay_model_fades_stenciled(const BgFadeQuad *fades, int fade_count,
                                         int sc_x, int sc_y, int sc_w, int sc_h,
                                         float ofs_x, float ofs_y) {
    replay_stenciled_fades(fades, fade_count, sc_x, sc_y, sc_w, sc_h, ofs_x, ofs_y, 0x02u);
}

static void collect_bg_point_lights(int is_field, int fid, int has_bg_ofs,
                                    int ofs_x, int ofs_y, int margin_x,
                                    int cur_ofx, int cur_ofy,
                                    float cam_shift_x, float cam_shift_y,
                                    float wide_pan_x) {
    GlBgPointLight lights[GL_MODEL_MAX_BG_LIGHTS];
    const int count = gather_bg_point_lights(is_field, fid, has_bg_ofs,
                                             ofs_x, ofs_y, margin_x,
                                             cur_ofx, cur_ofy,
                                             cam_shift_x, cam_shift_y,
                                             wide_pan_x, lights);
    gl_model_set_bg_lights(lights, count);
}

void gl_backend_draw_scene_models(int dx, int dy, int dw, int dh) {
    if (!initialized || !fbo || dw <= 0 || dh <= 0)
        return;

    const int fid = gl_scene_current_field_id();
    const int is_field = (fid >= 0);
    const int cam_id = is_field ? gl_scene_current_bg_camera_id() : -1;
    sync_scene_transition(fid, cam_id);

    const int interp = gl_model_interp_enabled();
    const int field_interp_active = (is_field && gl_field_interp_enabled());
    const int field_subframe = (is_field && gl_field_interp_subframe_rendered());
    const int want_43_cam_pan = (is_field && interp && !field_interp_active);
    if (!gl_model_enabled() && !want_43_cam_pan)
        return;

    ScenePresentState ps;
    eval_scene_present_state(dx, dy, fid, is_field, &ps);
    if (ps.fully_black)
        return;

    const GlSceneFrame *frame = gl_scene_find_frame(dx, dy);
    if (!frame || frame->entity_count == 0)
        return;
    if (frame->cam.mode == 1u && !is_field)
        return;
    if (is_field && (!ps.field_ready || ps.in_holdoff || (int)frame->cam.scene_id != fid))
        return;

    int match_slot = -1;
    int already_drawn = 0;
    for (int i = 0; i < 2; i++) {
        if (model_pass_done[i].valid &&
            model_pass_done[i].dx == dx &&
            model_pass_done[i].dy == dy) {
            match_slot = i;
            if (model_pass_done[i].capture_tick == frame->capture_tick) {
                already_drawn = 1;
            }
            break;
        }
    }

    if (!interp || field_interp_active) {
        bg_cam_hist.valid = 0;
    }
    if (already_drawn && !field_subframe) {
        if (!interp || field_interp_active)
            return;
        if (!(model_bg_valid &&
              model_bg_dx == dx && model_bg_dy == dy &&
              model_bg_dw == dw && model_bg_dh == dh &&
              model_bg_tick == frame->capture_tick))
            return;
    }

    int any = 0;
    if (gl_model_enabled()) {
        for (uint32_t i = 0; i < frame->entity_count; i++) {
            const GlEntityPose *ent = &frame->entities[i];
            if (!(ent->flags & GL_ENTITY_WEAPON) && gl_model_has(ent->model_id)) {
                any = 1;
                break;
            }
        }
    }
    if (!any && !want_43_cam_pan)
        return;

    gl_backend_flush();

    const int is_field_cam = (is_field && frame->cam.mode == 1u);
    int cur_ofx = 0, cur_ofy = 0, ofs_x = dx, ofs_y = dy;
    const int has_bg_ofs = is_field_cam
        ? resolve_buffer_bg_offset(dx, dy, &cur_ofx, &cur_ofy, &ofs_x, &ofs_y) : 0;

    float cam_shift_x = 0.0f;
    float cam_shift_y = 0.0f;
    if (field_subframe && fbo_scale > 1) {
        gl_field_interp_subpixel_offset(&cam_shift_x, &cam_shift_y);
    }
    if (interp) {
        const float frame_alpha = gl_model_begin_frame_interp(frame->cam.mode,
                                                              frame->cam.scene_id,
                                                              frame->capture_tick);
        if (!field_subframe && !field_interp_active) {
            const int s = fbo_scale;
            int shift_x = 0;
            int shift_y = 0;

            if (!already_drawn) {
                if (snapshot_model_bg_overscan(dx, dy, dw, dh, ofs_x, ofs_y,
                                               is_field_cam, has_bg_ofs, cur_ofx, cur_ofy,
                                               &ps)) {
                    model_bg_valid = 1;
                    model_bg_dx = dx;
                    model_bg_dy = dy;
                    model_bg_dw = dw;
                    model_bg_dh = dh;
                    model_bg_tick = frame->capture_tick;
                }
            }

            if (is_field_cam && has_bg_ofs && !field_interp_active) {
                if (!bg_cam_hist.valid || frame->capture_tick != bg_cam_hist.last_capture_tick) {
                    const int dox = cur_ofx - bg_cam_hist.curr_ofx;
                    const int doy = cur_ofy - bg_cam_hist.curr_ofy;
                    const int snap = (!bg_cam_hist.valid ||
                                      bg_cam_hist.field_id != fid ||
                                      bg_cam_hist.cam_id != cam_id ||
                                      dox > 64 || dox < -64 ||
                                      doy > 64 || doy < -64);
                    if (snap) {
                        bg_cam_hist.prev_ofx = cur_ofx;
                        bg_cam_hist.prev_ofy = cur_ofy;
                    } else {
                        bg_cam_hist.prev_ofx = bg_cam_hist.curr_ofx;
                        bg_cam_hist.prev_ofy = bg_cam_hist.curr_ofy;
                    }
                    bg_cam_hist.curr_ofx = cur_ofx;
                    bg_cam_hist.curr_ofy = cur_ofy;
                    bg_cam_hist.field_id = fid;
                    bg_cam_hist.cam_id = cam_id;
                    bg_cam_hist.last_capture_tick = frame->capture_tick;
                    bg_cam_hist.valid = 1;
                }
                const float interp_ofx = (float)bg_cam_hist.prev_ofx +
                    frame_alpha * (float)(bg_cam_hist.curr_ofx - bg_cam_hist.prev_ofx);
                const float interp_ofy = (float)bg_cam_hist.prev_ofy +
                    frame_alpha * (float)(bg_cam_hist.curr_ofy - bg_cam_hist.prev_ofy);
                const float sub_dx = interp_ofx - (float)bg_cam_hist.curr_ofx;
                const float sub_dy = interp_ofy - (float)bg_cam_hist.curr_ofy;
                shift_x = round_f_to_i(sub_dx * (float)s);
                shift_y = round_f_to_i(sub_dy * (float)s);
                if (model_bg_valid && model_bg_tick == frame->capture_tick) {
                    cam_shift_x = (float)shift_x / (float)s;
                    cam_shift_y = (float)shift_y / (float)s;
                }
            } else {
                bg_cam_hist.valid = 0;
            }

            if (model_bg_valid && model_bg_tick == frame->capture_tick &&
                (already_drawn || shift_x != 0 || shift_y != 0)) {
                restore_model_bg_shifted(dx, dy, dw, dh, shift_x, shift_y);
            }
        }
    }

    if (!any) {
        if (match_slot < 0) {
            if (!model_pass_done[0].valid) match_slot = 0;
            else if (!model_pass_done[1].valid) match_slot = 1;
            else match_slot = (dx == 0) ? 0 : 1;
        }
        model_pass_done[match_slot].valid = 1;
        model_pass_done[match_slot].dx = dx;
        model_pass_done[match_slot].dy = dy;
        model_pass_done[match_slot].capture_tick = frame->capture_tick;
        return;
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(dx * fbo_scale, dy * fbo_scale, dw * fbo_scale, dh * fbo_scale);
    p_glDisable(GL_BLEND);
    p_glDisable(GL_CULL_FACE);

    /* Tag rendered .glb pixels in stencil bit 0x02 (preserving PS1 bit 0x01)
     * when a screen fade is active so we fade only the custom models. */
    if (ps.fade_count > 0) {
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilMask(0x02);
        p_glClearStencil(0);
        p_glClear(GL_STENCIL_BUFFER_BIT);
        p_glStencilFunc(GL_ALWAYS, 0x02, 0x02);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    } else {
        p_glDisable(GL_STENCIL_TEST);
    }

    /* Depth-test custom 3D models directly against the OT depth buffer
     * populated during DrawOTagEnv (do NOT clear GL_DEPTH_BUFFER_BIT here). */
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glDepthFunc(GL_LESS);

    collect_bg_point_lights(is_field_cam, fid, has_bg_ofs,
                            ofs_x, ofs_y, 0,
                            cur_ofx, cur_ofy,
                            cam_shift_x, cam_shift_y, 0.0f);

    for (uint32_t i = 0; i < frame->entity_count; i++) {
        const GlEntityPose *ent = &frame->entities[i];
        if (!(ent->flags & GL_ENTITY_WEAPON) && gl_model_has(ent->model_id))
            gl_model_draw(ent->model_id, &frame->cam, ent, frame->capture_tick,
                          dx, dy, cam_shift_x, cam_shift_y);
    }

    if (ps.fade_count > 0) {
        replay_model_fades_stenciled(ps.fades, ps.fade_count,
                                     dx * fbo_scale, dy * fbo_scale,
                                     dw * fbo_scale, dh * fbo_scale,
                                     cam_shift_x, cam_shift_y);
    }

    p_glStencilMask(0xFF);
    p_glDisable(GL_STENCIL_TEST);
    p_glDepthMask(GL_TRUE);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_BLEND);
    p_glBindVertexArray(0);
    p_glUseProgram(0);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (match_slot < 0) {
        if (!model_pass_done[0].valid) match_slot = 0;
        else if (!model_pass_done[1].valid) match_slot = 1;
        else match_slot = (dx == 0) ? 0 : 1;
    }
    model_pass_done[match_slot].valid = 1;
    model_pass_done[match_slot].dx = dx;
    model_pass_done[match_slot].dy = dy;
    model_pass_done[match_slot].capture_tick = frame->capture_tick;
}

typedef struct {
    int dx, dy, dw, dh;
    int ofs_x, ofs_y;
    int margin_x;
    int cur_ofx, cur_ofy;
    float cam_shift_x, cam_shift_y;
    float wide_pan_x;
    const BgOverlayPass *pass;
} Wide16TileCtx;

static void wide16_room_bounds_cb(const GlBgTile *tile, void *userdata) {
    Wide16RoomBounds *rb = (Wide16RoomBounds *)userdata;
    if (tile->wx < rb->min_wx) rb->min_wx = tile->wx;
    if (tile->wx + 16 > rb->max_wx) rb->max_wx = tile->wx + 16;
}

static int wide16_get_room_bounds_x(int fid, int cam_id, int live_ofx, int live_ofy,
                                    const BgOverlayPass *pass, int *out_min_x, int *out_max_x) {
    if (bg_ov_layer_count > 0 && bg_ov_field == fid &&
        (bg_ov_camera_id < 0 || bg_ov_camera_id == cam_id)) {
        int found = 0;
        int lo = 0x3FFFFFFF, hi = -0x3FFFFFFF;
        for (int i = 0; i < bg_ov_layer_count; i++) {
            const BgOverrideLayer *ol = &bg_ov_layers[i];
            if (!ol->tex || !ol->has_origin || ol->base_w <= 0)
                continue;
            if (bg_ov_overlay_tiles) {
                if (ol->source.dynamic || !bg_ov_overlay_tiles[ol->source.overlay])
                    continue;
                if (pass && ol->source.overlay < pass->scene.count &&
                    (pass->scene.overlays[ol->source.overlay].flags &
                     (GL_BG_SCREEN | GL_BG_LOOP | GL_BG_PARALLAX | GL_BG_SKEW_LOOP)))
                    continue;
            }
            if (ol->origin_x < lo) lo = ol->origin_x;
            if (ol->origin_x + ol->base_w > hi) hi = ol->origin_x + ol->base_w;
            found = 1;
        }
        if (found && hi > lo) {
            *out_min_x = lo;
            *out_max_x = hi;
            return 1;
        }
    }

    if (wide16_bounds_cache.valid &&
        wide16_bounds_cache.field_id == fid &&
        wide16_bounds_cache.cam_id == cam_id) {
        *out_min_x = wide16_bounds_cache.min_wx;
        *out_max_x = wide16_bounds_cache.max_wx;
        return 1;
    }

    Wide16RoomBounds rb;
    rb.valid = 0;
    rb.field_id = fid;
    rb.cam_id = cam_id;
    rb.min_wx = 0x3FFFFFFF;
    rb.max_wx = -0x3FFFFFFF;
    const int n = gl_scene_iter_field_bg_tiles(wide16_room_bounds_cb, &rb, live_ofx, live_ofy, NULL);
    if (n > 0 && rb.max_wx > rb.min_wx) {
        rb.valid = 1;
        wide16_bounds_cache = rb;
        *out_min_x = rb.min_wx;
        *out_max_x = rb.max_wx;
        return 1;
    }
    return 0;
}

static void wide16_collect_border_tile_cb(const GlBgTile *tile, void *userdata) {
    const Wide16TileCtx *ctx = (const Wide16TileCtx *)userdata;
    const int base_sx = tile->wx + ctx->cur_ofx;
    const float sx = (float)base_sx + ctx->cam_shift_x;
    const float sy = (float)(tile->wy + ctx->cur_ofy) + ctx->cam_shift_y;
    const float mx = (float)ctx->margin_x;
    const float wx = sx + mx + ctx->wide_pan_x; /* wide16_fbo X in [0 .. dw + 2*mx] */
    if (wx + 16.0f <= 0.0f || wx >= (float)ctx->dw + 2.0f * mx ||
        sy + 16.0f <= 0.0f || sy >= (float)ctx->dh)
        return;
    /* Keep a 2px overlap with the center. On field midpoints the wings also
     * cover the strip exposed when the first tile shifts into the center. */
    if (base_sx >= 2 && base_sx + 16 <= ctx->dw - 2)
        return;
    if (bg_replaces_border_tile(ctx->pass, tile))
        return;
    if (wide16_wing_tile_count < WIDE16_MAX_WING_TILES) {
        Wide16WingTile *dst = &wide16_wing_tiles[wide16_wing_tile_count];
        dst->tile = *tile;
        dst->seq = (uint32_t)wide16_wing_tile_count;
        wide16_wing_tile_count++;
    }
}

static void wide16_draw_border_tile(const GlBgTile *tile, const Wide16TileCtx *ctx,
                                    TileBatch *tb) {
    const float sx = (float)(tile->wx + ctx->cur_ofx) + ctx->cam_shift_x;
    const float sy = (float)(tile->wy + ctx->cur_ofy) + ctx->cam_shift_y;
    const float mx = (float)ctx->margin_x;
    const float wx = sx + mx + ctx->wide_pan_x;

    Gp0Mode m;
    memset(&m, 0, sizeof(m));
    m.textured = 1;
    m.raw = tile->raw;
    m.semi = tile->semi;
    m.abr = tile->abr;
    m.depth = tile->depth;
    m.tx = tile->tx;
    m.ty = tile->ty;
    m.clut_x = tile->clut_x;
    m.clut_y = tile->clut_y;

    float d = (float)tile->ot_slot / OT_DEPTH_SCALE;
    if (d < 0.0f) d = 0.0f;
    if (d > 1.0f) d = 1.0f;
    const float z = 2.0f * d - 1.0f;

    const float x0 = (float)ctx->ofs_x + wx;
    const float y0 = (float)ctx->ofs_y + sy;
    tile_batch_push(tb, &m, x0, y0, z, (float)tile->u, (float)tile->v,
                    clamp_u8(tile->r), clamp_u8(tile->g), clamp_u8(tile->b));
}

int gl_backend_present_wide(int dx, int dy, int dw, int dh,
                            unsigned int *out_tex, int *out_tex_w, int *out_tex_h,
                            int *out_target_w, int *out_target_h,
                            float *out_shift_x, float *out_shift_y) {
    if (!initialized || !fbo || !widescreen_on || dw != 320 || dh <= 0)
        return 0;

    const int fid = gl_scene_current_field_id();
    const int mode = gl_scene_current_mode();
    const GlSceneFrame *frame = gl_scene_find_frame(dx, dy);
    const int is_field = (fid >= 0);
    const int is_battle = (!is_field && mode == 2);
    const int is_world = (!is_field && mode == 3);
    if (!is_field && !is_battle && !is_world)
        return 0;

    const int s = fbo_scale;
    const int margin_x = WIDE16_MARGIN_X;
    const int wide_w = dw + 2 * margin_x; /* 426 px for 320p (16:9 Hor+) */
    const int bw = dw * s;
    const int bh = dh * s;
    const int mx_px = margin_x * s;
    const int wide_bw = wide_w * s;
    const int wide_bh = bh;

    if (!ensure_wide16_fbo(wide_bw, wide_bh))
        return 0;

    gl_backend_flush();
    invalidate_fb_sample();

    const WidePlane *native_wp = (is_battle || is_world)
        ? wide_plane_find(dx, dy, dw, dh, mode) : NULL;
    const int use_native_wide = (native_wp != NULL &&
                                 native_wp->tex_w == wide_bw &&
                                 native_wp->tex_h == wide_bh);
    const WidePlane *field_wp = (is_field)
        ? wide_plane_find(dx, dy, dw, dh, 1) : NULL;

    /* Unconditionally clear wide16_fbo to solid black + depth 1.0 + stencil 0
     * every call so stale tiles from a previous scene or frame can never persist
     * in the wings, and stencil bit 0x02 starts clean for model fade masking. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, wide16_fbo);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glDepthMask(GL_TRUE);
    p_glStencilMask(0xFF);
    p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    p_glClearDepth(1.0);
    p_glClearStencil(0);
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    const int cam_id = is_field ? gl_scene_current_bg_camera_id() : -1;
    sync_scene_transition(fid, cam_id);

    ScenePresentState ps;
    eval_scene_present_state(dx, dy, fid, is_field, &ps);
    const int draw_wings = (ps.field_ready && !ps.in_holdoff);

    int cur_ofx = 0, cur_ofy = 0, ofs_x = dx, ofs_y = dy;
    const int has_bg_ofs = draw_wings
        ? resolve_buffer_bg_offset(dx, dy, &cur_ofx, &cur_ofy, &ofs_x, &ofs_y) : 0;

    const int interp = gl_model_interp_enabled();
    const int field_interp_active = (is_field && gl_field_interp_enabled());
    const int field_subframe = (is_field && gl_field_interp_subframe_rendered());
    if (!interp || field_interp_active) {
        bg_cam_hist.valid = 0;
    }

    int shift_x = 0, shift_y = 0;
    float cam_shift_x = 0.0f, cam_shift_y = 0.0f;
    float present_shift_x = 0.0f, present_shift_y = 0.0f;
    int use_model_bg = 0;
    if (field_subframe) {
        if (s == 1)
            gl_field_interp_subpixel_offset(&present_shift_x, &present_shift_y);
        else
            gl_field_interp_subpixel_offset(&cam_shift_x, &cam_shift_y);
    }

    if (!ps.fully_black && interp && frame) {
        const float frame_alpha = gl_model_begin_frame_interp(frame->cam.mode,
                                                              frame->cam.scene_id,
                                                              frame->capture_tick);
        if (use_native_wide || field_interp_active) {
            /* Native 426px Battle/World wide_plane (or Phase 3 Field Ctrl+F12
             * interpolation) owns camera pacing, so skip model_bg_fbo shifting. */
            bg_cam_hist.valid = 0;
        } else {
            int match_slot = -1;
            int already_drawn = 0;
            for (int i = 0; i < 2; i++) {
                if (model_pass_done[i].valid &&
                    model_pass_done[i].dx == dx &&
                    model_pass_done[i].dy == dy) {
                    match_slot = i;
                    if (model_pass_done[i].capture_tick == frame->capture_tick)
                        already_drawn = 1;
                    break;
                }
            }
            if (!already_drawn) {
                if (snapshot_model_bg_overscan(dx, dy, dw, dh, ofs_x, ofs_y,
                                               is_field, has_bg_ofs, cur_ofx, cur_ofy,
                                               &ps)) {
                    model_bg_valid = 1;
                    model_bg_dx = dx;
                    model_bg_dy = dy;
                    model_bg_dw = dw;
                    model_bg_dh = dh;
                    model_bg_tick = frame->capture_tick;
                }
                if (match_slot < 0) {
                    if (!model_pass_done[0].valid) match_slot = 0;
                    else if (!model_pass_done[1].valid) match_slot = 1;
                    else match_slot = (dx == 0) ? 0 : 1;
                }
                model_pass_done[match_slot].valid = 1;
                model_pass_done[match_slot].dx = dx;
                model_pass_done[match_slot].dy = dy;
                model_pass_done[match_slot].capture_tick = frame->capture_tick;
            }

            if (is_field && has_bg_ofs) {
                const int cam_id = gl_scene_current_bg_camera_id();
                if (!bg_cam_hist.valid || frame->capture_tick != bg_cam_hist.last_capture_tick) {
                    const int dox = cur_ofx - bg_cam_hist.curr_ofx;
                    const int doy = cur_ofy - bg_cam_hist.curr_ofy;
                    const int snap = (!bg_cam_hist.valid ||
                                      bg_cam_hist.field_id != fid ||
                                      bg_cam_hist.cam_id != cam_id ||
                                      dox > 64 || dox < -64 ||
                                      doy > 64 || doy < -64);
                    if (snap) {
                        bg_cam_hist.prev_ofx = cur_ofx;
                        bg_cam_hist.prev_ofy = cur_ofy;
                    } else {
                        bg_cam_hist.prev_ofx = bg_cam_hist.curr_ofx;
                        bg_cam_hist.prev_ofy = bg_cam_hist.curr_ofy;
                    }
                    bg_cam_hist.curr_ofx = cur_ofx;
                    bg_cam_hist.curr_ofy = cur_ofy;
                    bg_cam_hist.field_id = fid;
                    bg_cam_hist.cam_id = cam_id;
                    bg_cam_hist.last_capture_tick = frame->capture_tick;
                    bg_cam_hist.valid = 1;
                }
                const float interp_ofx = (float)bg_cam_hist.prev_ofx +
                    frame_alpha * (float)(bg_cam_hist.curr_ofx - bg_cam_hist.prev_ofx);
                const float interp_ofy = (float)bg_cam_hist.prev_ofy +
                    frame_alpha * (float)(bg_cam_hist.curr_ofy - bg_cam_hist.prev_ofy);
                shift_x = round_f_to_i((interp_ofx - (float)bg_cam_hist.curr_ofx) * (float)s);
                shift_y = round_f_to_i((interp_ofy - (float)bg_cam_hist.curr_ofy) * (float)s);
                if (model_bg_valid && model_bg_tick == frame->capture_tick) {
                    cam_shift_x = (float)shift_x / (float)s;
                    cam_shift_y = (float)shift_y / (float)s;
                    use_model_bg = 1;
                }
            } else {
                bg_cam_hist.valid = 0;
                if (model_bg_valid && model_bg_tick == frame->capture_tick)
                    use_model_bg = 1;
            }
        }
    }

    /* Compute horizontal room-bounds clamping/centering so rooms wider than
     * 426px (like scene 115's 432px bell tower) fill the 16:9 viewport edge-
     * to-edge without a lopsided black bar, and narrower rooms stay centered. */
    int live_ofx = cur_ofx, live_ofy = cur_ofy;
    int wide_pan_px = 0;
    float wide_pan_x = 0.0f;
    int have_room_bounds = 0;
    int room_min_x = 0, room_max_x = 0;
    if (is_field && has_bg_ofs) {
        gl_scene_live_bg_offset(&live_ofx, &live_ofy);
        if (wide16_get_room_bounds_x(fid, cam_id, live_ofx, live_ofy, ps.overlays, &room_min_x, &room_max_x)) {
            have_room_bounds = 1;
            const float eff_ofx = (float)cur_ofx + cam_shift_x + present_shift_x;
            const int room_w = room_max_x - room_min_x;
            float target_ofx = eff_ofx;
            if (room_w >= wide_w) {
                const float min_ofx = (float)(dw + margin_x - room_max_x);
                const float max_ofx = (float)(-margin_x - room_min_x);
                if (target_ofx < min_ofx) target_ofx = min_ofx;
                if (target_ofx > max_ofx) target_ofx = max_ofx;
            } else {
                target_ofx = 0.5f * (float)(dw - room_min_x - room_max_x);
                if (field_interp_active && s == 1)
                    target_ofx = floorf(target_ofx + 0.5f);
            }
            float pan = target_ofx - eff_ofx;
            if (pan < -margin_x) pan = (float)-margin_x;
            if (pan > margin_x) pan = (float)margin_x;
            /* The blit takes whole framebuffer pixels. Round the combined
             * motion once so a clamped room stays still on midpoint frames. */
            const float total_pan = pan + present_shift_x;
            wide_pan_px = round_f_to_i(total_pan * (float)s);
            if (wide_pan_px < -mx_px) wide_pan_px = -mx_px;
            if (wide_pan_px > mx_px) wide_pan_px = mx_px;
            wide_pan_x = (float)wide_pan_px / (float)s;
            if (field_subframe && s == 1)
                present_shift_x = total_pan - wide_pan_x;
        }
    }

    const float fade_ox = (float)margin_x + wide_pan_x + (use_model_bg ? cam_shift_x : 0.0f);
    const float fade_oy = use_model_bg ? cam_shift_y : 0.0f;

    /* 2. Field mode: render real off-screen HD overrides & SPRT_16 tiles into
     *    the 16:9 wings ([-margin_x .. dw + margin_x]), then apply any active
     *    PS1 screen fade quads so the wings fade in lockstep with the center. */
    if (draw_wings && has_bg_ofs) {
        p_glBindFramebuffer(GL_FRAMEBUFFER, wide16_fbo);
        p_glViewport(-dx * s, -dy * s, VRAM_W * s, VRAM_H * s);
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, wide_bw, wide_bh);
        p_glEnable(GL_DEPTH_TEST);
        p_glDepthFunc(GL_LEQUAL);

        if (batch_count > 0) gl_backend_flush();
        p_glUseProgram(prog);
        p_glUniform1i(loc_textured, 1);
        p_glUniform2i(loc_twin_mask, 0, 0);
        p_glUniform2i(loc_twin_off, 0, 0);
        if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, 0);
        if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindVertexArray(vao);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbo);

        Wide16TileCtx wctx;
        wctx.dx = dx;
        wctx.dy = dy;
        wctx.dw = dw;
        wctx.dh = dh;
        wctx.ofs_x = ofs_x;
        wctx.ofs_y = ofs_y;
        wctx.margin_x = margin_x;
        wctx.cur_ofx = cur_ofx;
        wctx.cur_ofy = cur_ofy;
        wctx.cam_shift_x = cam_shift_x;
        wctx.cam_shift_y = cam_shift_y;
        wctx.wide_pan_x = wide_pan_x;
        wctx.pass = ps.overlays;
        const GlBgOverlayFrame *scene = wctx.pass && wctx.pass->scene.count ? &wctx.pass->scene : NULL;

        wide16_wing_tile_count = 0;
        gl_scene_iter_field_bg_tiles(wide16_collect_border_tile_cb, &wctx,
                                     scene ? cur_ofx : live_ofx, scene ? cur_ofy : live_ofy, scene);
        if (wide16_wing_tile_count > 1) {
            qsort(wide16_wing_tiles, (size_t)wide16_wing_tile_count,
                  sizeof(Wide16WingTile), cmp_wide16_wing_tile);
        }

        const float shift = (float)margin_x + cam_shift_x + wide_pan_x;
        const BgLayerView view = {
            .origin_x = ofs_x + shift, .origin_y = ofs_y + cam_shift_y,
            .left = -shift, .top = -cam_shift_y,
            .right = dw + 2.0f * margin_x - shift, .bottom = dh - cam_shift_y,
            .dw = dw, .dh = dh, .has_ofs = has_bg_ofs, .ofx = cur_ofx, .ofy = cur_ofy
        };
        const int layers = bg_border_layer_count(wctx.pass, fid);
        TileBatch tb = {0};
        active_tile_batch = &tb;
        int ov_i = 0, tile_i = 0;
        while (ov_i < layers || tile_i < wide16_wing_tile_count) {
            const BgFrameLayer item = ov_i < layers ? bg_border_layer(wctx.pass, ov_i) : (BgFrameLayer){0};
            if (item.layer && bg_border_layer_first(&item, tile_i)) {
                tile_batch_flush(&tb);
                const GlBgOverlayState *state = scene ? &scene->overlays[item.layer->source.overlay] : NULL;
                bg_draw_layer(item.layer, item.ot_slot, state, &view);
                ov_i++;
            } else {
                wide16_draw_border_tile(&wide16_wing_tiles[tile_i++].tile, &wctx, &tb);
            }
        }
        tile_batch_flush(&tb);
        active_tile_batch = NULL;

        /* 2c. Replay active PS1 screen fade over the wings before Step 3 blits
         *     the already-faded center safe area on top. */
        if (ps.fade_count > 0) {
            p_glDisable(GL_DEPTH_TEST);
            p_glDepthMask(GL_FALSE);
            draw_flat_fades(ps.fades, ps.fade_count, 0, 0, wide_bw, wide_bh, fade_ox, fade_oy);
        }

        p_glDepthMask(GL_TRUE);
        p_glDisable(GL_DEPTH_TEST);
        p_glDisable(GL_SCISSOR_TEST);
        p_glDisable(GL_BLEND);
        p_glBindTexture(GL_TEXTURE_2D, 0);
        p_glBindVertexArray(0);
        p_glUseProgram(0);
    }

    /* 3. Blit either the full 426xH native Battle/World wide plane (color + OT
     *    depth), or the unstretched 320xH PS1 safe center (Field mode / fallback)
     *    into wide16_fbo at [mx_px + wide_pan_px .. mx_px + wide_pan_px + bw]. */
    const GLbitfield mask = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT;
    const int dst_cx0 = mx_px + wide_pan_px;
    /* The center OT culls a sprite at x = -16 before the GL half-pixel shift.
     * The wing pass draws that sprite, so leave its exposed columns out of the
     * center blit. At 1x the fraction is applied after composition. */
    const int field_center_inset = (field_subframe && has_bg_ofs)
        ? round_f_to_i(cam_shift_x * (float)s) : 0;
    p_glDisable(GL_SCISSOR_TEST);
    if (use_native_wide) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, native_wp->fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, wide16_fbo);
        p_glBlitFramebuffer(0, 0, wide_bw, wide_bh,
                            0, 0, wide_bw, wide_bh,
                            mask, GL_NEAREST);
    } else if (use_model_bg) {
        /* Blit only the authentic [0..dw] center horizontally (shifted directly
         * by shift_x) so model_bg_fbo's horizontal overscan ring never leaks onto
         * the center_l/center_r seam in wide16_fbo; keep vertical ±8px overscan. */
        const int ov_px = BG_OVERSCAN_PX * s;
        const int ov_bh = bh + 2 * ov_px;
        int sy0 = ov_px - shift_y;
        if (sy0 < 0) sy0 = 0;
        if (sy0 + bh > ov_bh) sy0 = ov_bh - bh;
        const int c_dst_x0 = dst_cx0 + shift_x;
        const int c_dst_x1 = c_dst_x0 + bw;
        const int clip_l = (c_dst_x0 < 0) ? -c_dst_x0 : 0;
        const int clip_r = (c_dst_x1 > wide_bw) ? (c_dst_x1 - wide_bw) : 0;
        if (clip_l + clip_r < bw) {
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, model_bg_fbo);
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, wide16_fbo);
            p_glBlitFramebuffer(ov_px + clip_l, sy0, ov_px + bw - clip_r, sy0 + bh,
                                c_dst_x0 + clip_l, 0, c_dst_x1 - clip_r, bh,
                                mask, GL_NEAREST);
        }
    } else {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, wide16_fbo);
        p_glBlitFramebuffer(dx * s + field_center_inset, dy * s, (dx + dw) * s, (dy + dh) * s,
                            dst_cx0 + field_center_inset, 0, dst_cx0 + bw, bh,
                            mask, GL_NEAREST);
    }

    /* 3b. Field mode: composite native PS1 3D entities (NPCs, Moogles, party
     *     models, props) captured in the extended left/right wings of field_wp
     *     (±120px so full ±53px room-bounds panning + ±8px 60Hz overscan never
     *     clips at x=53 or x=373), depth-tested against wide16_fbo's OT depth. */
    if (is_field && draw_wings && !ps.fully_black && wide_wing_prog &&
        field_wp && field_wp->color_tex && field_wp->depth_tex &&
        field_wp->tex_w == (dw + 2 * field_wp->margin_x) * s &&
        field_wp->tex_h == wide_bh) {
        const float fw_f = (float)wide_w;
        const float fh_f = (float)dh;
        const float mx_f = (float)margin_x;
        const float dw_f = (float)dw;
        const float fpmx_f = (float)field_wp->margin_x;
        const float fpw_f = dw_f + 2.0f * fpmx_f;
        const float ox = wide_pan_x + (field_subframe ? 0.0f : cam_shift_x);
        const float oy = field_subframe ? 0.0f : cam_shift_y;
        const float center_l = mx_f + ox + (float)field_center_inset / (float)s;
        const float center_r = mx_f + dw_f + ox;

        float lx0 = 0.0f;
        float lx1 = center_l;
        if (lx1 < 0.0f) lx1 = 0.0f;
        if (lx1 > fw_f) lx1 = fw_f;

        float rx0 = center_r;
        float rx1 = fw_f;
        if (rx0 < 0.0f) rx0 = 0.0f;
        if (rx0 > fw_f) rx0 = fw_f;

        const float y0 = oy;
        const float y1 = oy + fh_f;

        GlVtx wq[12];
        int wq_verts = 0;
        if (lx1 > lx0) {
            const float u0 = (lx0 - (mx_f + ox) + fpmx_f) / fpw_f;
            const float u1 = (lx1 - (mx_f + ox) + fpmx_f) / fpw_f;
            wq[wq_verts++] = (GlVtx){ lx0, y0, 0.0f, u0, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ lx1, y0, 0.0f, u1, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ lx0, y1, 0.0f, u0, 1.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ lx1, y0, 0.0f, u1, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ lx1, y1, 0.0f, u1, 1.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ lx0, y1, 0.0f, u0, 1.0f, 255, 255, 255, 255 };
        }
        if (rx1 > rx0) {
            const float u0 = (rx0 - (mx_f + ox) + fpmx_f) / fpw_f;
            const float u1 = (rx1 - (mx_f + ox) + fpmx_f) / fpw_f;
            wq[wq_verts++] = (GlVtx){ rx0, y0, 0.0f, u0, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ rx1, y0, 0.0f, u1, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ rx0, y1, 0.0f, u0, 1.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ rx1, y0, 0.0f, u1, 0.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ rx1, y1, 0.0f, u1, 1.0f, 255, 255, 255, 255 };
            wq[wq_verts++] = (GlVtx){ rx0, y1, 0.0f, u0, 1.0f, 255, 255, 255, 255 };
        }

        if (wq_verts > 0) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, wide16_fbo);
            p_glViewport(0, 0, wide_bw, wide_bh);
            p_glEnable(GL_SCISSOR_TEST);
            p_glScissor(0, 0, wide_bw, wide_bh);
            p_glEnable(GL_DEPTH_TEST);
            p_glDepthFunc(GL_LEQUAL);
            p_glDepthMask(GL_TRUE);
            p_glEnable(GL_BLEND);
            p_glBlendEquation(GL_FUNC_ADD);
            p_glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

            if (ps.fade_count > 0) {
                p_glEnable(GL_STENCIL_TEST);
                p_glStencilMask(0x04);
                p_glStencilFunc(GL_ALWAYS, 0x04, 0x04);
                p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            } else {
                p_glDisable(GL_STENCIL_TEST);
            }

            p_glUseProgram(wide_wing_prog);
            if (loc_wing_size >= 0) p_glUniform2f(loc_wing_size, fw_f, fh_f);
            p_glActiveTexture(GL_TEXTURE0);
            p_glBindTexture(GL_TEXTURE_2D, field_wp->color_tex);
            p_glActiveTexture(GL_TEXTURE1);
            p_glBindTexture(GL_TEXTURE_2D, field_wp->depth_tex);

            p_glBindVertexArray(vao);
            const GLint first_vert = vbo_upload(wq, wq_verts);
            p_glDrawArrays(GL_TRIANGLES, first_vert, wq_verts);

            p_glActiveTexture(GL_TEXTURE1);
            p_glBindTexture(GL_TEXTURE_2D, 0);
            p_glActiveTexture(GL_TEXTURE0);
            p_glBindTexture(GL_TEXTURE_2D, 0);

            if (ps.fade_count > 0) {
                replay_stenciled_fades(ps.fades, ps.fade_count,
                                       0, 0, wide_bw, wide_bh, fade_ox, fade_oy, 0x04u);
            }

            p_glStencilMask(0xFF);
            p_glDisable(GL_STENCIL_TEST);
            p_glDepthMask(GL_TRUE);
            p_glDisable(GL_DEPTH_TEST);
            p_glDisable(GL_SCISSOR_TEST);
            p_glDisable(GL_BLEND);
            p_glBindVertexArray(0);
            p_glUseProgram(0);
        }
    }

    /* 4. Render custom .glb models across the full 16:9 Hor+ frustum (426px wide)
     *    depth-tested against wide16_fbo's OT depth buffer. */
    const int draw_models = (!ps.fully_black && gl_model_enabled() && frame && frame->entity_count > 0 &&
                             !(frame->cam.mode == 1u && !is_field) &&
                             (!is_field || (ps.field_ready && !ps.in_holdoff &&
                                            (int)frame->cam.scene_id == fid)));
    if (draw_models) {
        int any = 0;
        for (uint32_t i = 0; i < frame->entity_count; i++) {
            const GlEntityPose *ent = &frame->entities[i];
            if (!(ent->flags & GL_ENTITY_WEAPON) && gl_model_has(ent->model_id)) {
                any = 1;
                break;
            }
        }
        if (any) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, wide16_fbo);
            p_glViewport(-dx * s, -dy * s, VRAM_W * s, VRAM_H * s);
            p_glEnable(GL_SCISSOR_TEST);
            p_glScissor(0, 0, wide_bw, wide_bh);
            p_glDisable(GL_BLEND);
            p_glDisable(GL_CULL_FACE);

            /* Tag rendered .glb pixels in stencil bit 0x02 (already cleared to 0
             * at the top of gl_backend_present_wide and untouched by Step 3). */
            if (ps.fade_count > 0) {
                p_glEnable(GL_STENCIL_TEST);
                p_glStencilMask(0x02);
                p_glStencilFunc(GL_ALWAYS, 0x02, 0x02);
                p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            } else {
                p_glDisable(GL_STENCIL_TEST);
            }

            p_glEnable(GL_DEPTH_TEST);
            p_glDepthMask(GL_TRUE);
            p_glDepthFunc(GL_LESS);

            collect_bg_point_lights(is_field && frame->cam.mode == 1u, fid, has_bg_ofs,
                                    ofs_x, ofs_y, margin_x,
                                    cur_ofx, cur_ofy,
                                    cam_shift_x, cam_shift_y, wide_pan_x);

            for (uint32_t i = 0; i < frame->entity_count; i++) {
                const GlEntityPose *ent = &frame->entities[i];
                if (!(ent->flags & GL_ENTITY_WEAPON) && gl_model_has(ent->model_id)) {
                    gl_model_draw(ent->model_id, &frame->cam, ent, frame->capture_tick,
                                  dx + margin_x, dy,
                                  cam_shift_x + wide_pan_x, cam_shift_y);
                }
            }

            if (ps.fade_count > 0) {
                replay_model_fades_stenciled(ps.fades, ps.fade_count,
                                             0, 0, wide_bw, wide_bh, fade_ox, fade_oy);
            }

            p_glStencilMask(0xFF);
            p_glDisable(GL_STENCIL_TEST);
            p_glDepthMask(GL_TRUE);
            p_glDisable(GL_DEPTH_TEST);
            p_glDisable(GL_SCISSOR_TEST);
            p_glDisable(GL_BLEND);
            p_glBindVertexArray(0);
            p_glUseProgram(0);
        }
    }

    /* If a wide room (>= 426px) overshoots its left/right scroll limit by 1-2px
     * when wide_pan_px clamps at ±mx_px, clamp-fill the outer edge strip from
     * the adjacent valid column so no faint dark hairline appears at x=0 or x=wide_w-1. */
    if (is_field && draw_wings && !ps.fully_black && have_room_bounds &&
        (room_max_x - room_min_x) >= wide_w) {
        const float eff_ofx = (float)cur_ofx + cam_shift_x;
        const int left_px = round_f_to_i(((float)room_min_x + eff_ofx + (float)margin_x + wide_pan_x) * (float)s);
        const int right_px = round_f_to_i(((float)room_max_x + eff_ofx + (float)margin_x + wide_pan_x) * (float)s);
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, wide16_fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, wide16_fbo);
        if (left_px > 0 && left_px <= 4 * s && left_px + 1 <= wide_bw) {
            p_glBlitFramebuffer(left_px, 0, left_px + 1, wide_bh,
                                0, 0, left_px, wide_bh,
                                GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        if (right_px < wide_bw && right_px >= wide_bw - 4 * s && right_px > 0) {
            p_glBlitFramebuffer(right_px - 1, 0, right_px, wide_bh,
                                right_px, 0, wide_bw, wide_bh,
                                GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (out_tex) *out_tex = (unsigned int)wide16_color_tex;
    if (out_tex_w) *out_tex_w = wide_bw;
    if (out_tex_h) *out_tex_h = wide_bh;
    if (out_target_w) *out_target_w = 854;
    if (out_target_h) *out_target_h = 480;
    *out_shift_x = present_shift_x;
    *out_shift_y = present_shift_y;
    return 1;
}

static int dbg_project_ps1(const GlSceneCamera *cam, int dx, int dy,
                           float wx, float wy, float wz,
                           float *out_sx, float *out_sy) {
    const float *v = cam->view_mat;
    const float vx = v[0] * wx + v[4] * wy + v[8]  * wz + v[12];
    const float vy = v[1] * wx + v[5] * wy + v[9]  * wz + v[13];
    const float vz = v[2] * wx + v[6] * wy + v[10] * wz + v[14];
    if (vz <= 8.0f)
        return 0;
    const float h = (float)cam->proj_dist;
    *out_sx = (float)dx + (vx * h / vz) + (float)cam->ofx;
    *out_sy = (float)dy + (vy * h / vz) + (float)cam->ofy;
    return 1;
}

static void dbg_flush_lines(GlVtx *verts, int count, int dx, int dy, int dw, int dh) {
    if (count <= 0)
        return;
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, VRAM_W * fbo_scale, VRAM_H * fbo_scale);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(dx * fbo_scale, dy * fbo_scale, dw * fbo_scale, dh * fbo_scale);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);

    p_glUseProgram(prog);
    p_glUniform1i(loc_textured, 0);
    p_glUniform1i(loc_raw, 0);
    p_glUniform1i(loc_stp_pass, 0);
    p_glUniform1i(loc_is_override, 0);
    p_glUniform2i(loc_twin_mask, 0, 0);
    p_glUniform2i(loc_twin_off, 0, 0);
    if (loc_pos_offset >= 0) p_glUniform2f(loc_pos_offset, 0.0f, 0.0f);

    p_glBindVertexArray(vao);
    const GLint first_vert = vbo_upload(verts, count);
    p_glDrawArrays(GL_LINES, first_vert, count);

    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

static void dbg_push_seg(GlVtx *verts, int *count, int cap,
                         int dx, int dy, int dw, int dh,
                         float x0, float y0, float x1, float y1,
                         uint8_t r, uint8_t g, uint8_t b) {
    if (*count + 2 > cap) {
        dbg_flush_lines(verts, *count, dx, dy, dw, dh);
        *count = 0;
    }
    verts[*count].x = x0;
    verts[*count].y = y0;
    verts[*count].z = 0.0f;
    verts[*count].u = 0.0f;
    verts[*count].v = 0.0f;
    verts[*count].r = r;
    verts[*count].g = g;
    verts[*count].b = b;
    verts[*count].a = 255;
    (*count)++;

    verts[*count].x = x1;
    verts[*count].y = y1;
    verts[*count].z = 0.0f;
    verts[*count].u = 0.0f;
    verts[*count].v = 0.0f;
    verts[*count].r = r;
    verts[*count].g = g;
    verts[*count].b = b;
    verts[*count].a = 255;
    (*count)++;
}

static void dbg_push_line3d(GlVtx *verts, int *count, int cap,
                            const GlSceneCamera *cam, int dx, int dy, int dw, int dh,
                            float ax, float ay, float az,
                            float bx, float by, float bz,
                            uint8_t r, uint8_t g, uint8_t b) {
    float sx0, sy0, sx1, sy1;
    if (!dbg_project_ps1(cam, dx, dy, ax, ay, az, &sx0, &sy0))
        return;
    if (!dbg_project_ps1(cam, dx, dy, bx, by, bz, &sx1, &sy1))
        return;
    dbg_push_seg(verts, count, cap, dx, dy, dw, dh, sx0, sy0, sx1, sy1, r, g, b);
}

void gl_backend_draw_scene_debug(int dx, int dy, int dw, int dh) {
    if (!initialized || !fbo || !gl_scene_debug() || dw <= 0 || dh <= 0)
        return;

    const GlSceneFrame *frame = gl_scene_find_frame(dx, dy);
    if (!frame || frame->entity_count == 0)
        return;

    gl_backend_flush();

    enum { DBG_MAX_VERTS = 1024 };
    GlVtx dbg_verts[DBG_MAX_VERTS];
    int dbg_count = 0;

    static const int oct_edges[12][2] = {
        { 0, 2 }, { 0, 3 }, { 0, 4 }, { 0, 5 },
        { 1, 2 }, { 1, 3 }, { 1, 4 }, { 1, 5 },
        { 2, 4 }, { 4, 3 }, { 3, 5 }, { 5, 2 }
    };

    for (uint32_t i = 0; i < frame->entity_count; i++) {
        const GlEntityPose *ent = &frame->entities[i];
        const float *w = ent->world_mat;
        const float ox = w[12], oy = w[13], oz = w[14];

        /* Local RGB axes at entity origin. */
        const float axis_len = 160.0f;
        dbg_push_line3d(dbg_verts, &dbg_count, DBG_MAX_VERTS, &frame->cam, dx, dy, dw, dh,
                        ox, oy, oz,
                        ox + w[0] * axis_len, oy + w[1] * axis_len, oz + w[2] * axis_len,
                        255, 64, 64);
        dbg_push_line3d(dbg_verts, &dbg_count, DBG_MAX_VERTS, &frame->cam, dx, dy, dw, dh,
                        ox, oy, oz,
                        ox + w[4] * axis_len, oy + w[5] * axis_len, oz + w[6] * axis_len,
                        64, 255, 64);
        dbg_push_line3d(dbg_verts, &dbg_count, DBG_MAX_VERTS, &frame->cam, dx, dy, dw, dh,
                        ox, oy, oz,
                        ox + w[8] * axis_len, oy + w[9] * axis_len, oz + w[10] * axis_len,
                        64, 160, 255);

        /* Wireframe octahedron / diamond at entity origin. */
        const float rad = 60.0f;
        const float pts[6][3] = {
            { ox + w[0] * rad, oy + w[1] * rad, oz + w[2] * rad },
            { ox - w[0] * rad, oy - w[1] * rad, oz - w[2] * rad },
            { ox + w[4] * rad, oy + w[5] * rad, oz + w[6] * rad },
            { ox - w[4] * rad, oy - w[5] * rad, oz - w[6] * rad },
            { ox + w[8] * rad, oy + w[9] * rad, oz + w[10] * rad },
            { ox - w[8] * rad, oy - w[9] * rad, oz - w[10] * rad }
        };
        const int alt = (ent->flags & (GL_ENTITY_WEAPON | GL_ENTITY_MIRROR)) != 0;
        const uint8_t dr = alt ? 255 : 80;
        const uint8_t dg = alt ? 100 : 240;
        const uint8_t db = 255;
        for (int e = 0; e < 12; e++) {
            const int a = oct_edges[e][0];
            const int b = oct_edges[e][1];
            dbg_push_line3d(dbg_verts, &dbg_count, DBG_MAX_VERTS, &frame->cam, dx, dy, dw, dh,
                            pts[a][0], pts[a][1], pts[a][2],
                            pts[b][0], pts[b][1], pts[b][2],
                            dr, dg, db);
        }

        /* Yellow +/-1.5 px cross at each captured bone world origin. */
        for (uint8_t b = 0; b < ent->bone_pos_count; b++) {
            float sx, sy;
            if (dbg_project_ps1(&frame->cam, dx, dy,
                                ent->bone_pos[b][0], ent->bone_pos[b][1], ent->bone_pos[b][2],
                                &sx, &sy)) {
                dbg_push_seg(dbg_verts, &dbg_count, DBG_MAX_VERTS, dx, dy, dw, dh,
                             sx - 1.5f, sy, sx + 1.5f, sy, 255, 240, 80);
                dbg_push_seg(dbg_verts, &dbg_count, DBG_MAX_VERTS, dx, dy, dw, dh,
                             sx, sy - 1.5f, sx, sy + 1.5f, 255, 240, 80);
            }
        }
    }

    dbg_flush_lines(dbg_verts, dbg_count, dx, dy, dw, dh);
}

/* =========================================================================
 * Async mod-asset decoding & in-memory CPU caches
 * ========================================================================= */

enum {
    TEX_OV_CACHE_SLOTS = 256,
    TEX_OV_CACHE_MAX_BYTES = 128 * 1024 * 1024,
    TEX_OV_PREWARM_MAX = 16,
    BG_CACHE_SLOTS = 32
};

typedef struct {
    uint64_t hash;
    uint32_t *rgba; /* NULL on miss or while pending */
    int w, h;
    size_t bytes;
    uint32_t last_used;
    int8_t state;   /* 0 = empty, 1 = ready (hit or miss), 2 = pending, 3 = reload on bind */
    ModJob *pending;
} TexOvCacheEntry;

typedef struct {
    ModJob base;
    uint64_t hash;
    int hot;
    char path[MOD_REGISTRY_PATH_SIZE];
    uint32_t *rgba;
    int w, h;
} TexOvJob;

typedef struct {
    int field_id, camera_id;
    BgGpuField *field; /* non-NULL when state == 1 */
    uint32_t last_used;
    int8_t state;      /* 0 = empty, 1 = ready, 2 = pending without a prior field */
    ModJob *pending;
} BgCacheEntry;

typedef struct {
    ModJob base;
    int field_id, camera_id;
    uint32_t decode_ms;
    char changed[MOD_REGISTRY_PATH_SIZE];
    BgCpuField *field;
} BgLoadJob;

static TexOvCacheEntry tex_ov_cache[TEX_OV_CACHE_SLOTS];
static uint32_t tex_ov_clock;
static size_t tex_ov_bytes;

static BgCacheEntry bg_cache[BG_CACHE_SLOTS];
static uint32_t bg_cache_clock;
static size_t bg_cache_bytes;
static unsigned bg_cache_hits, bg_cache_evictions;

static int resolve_texture_override(uint64_t hash, char path[MOD_REGISTRY_PATH_SIZE]) {
    char rel[48];
    snprintf(rel, sizeof(rel), "textures/%08x%08x.png", (unsigned)(hash >> 32), (unsigned)hash);
    return mod_registry_resolve(rel, path, MOD_REGISTRY_PATH_SIZE);
}

static void tex_ov_evict_gl_slot(int idx) {
    GlTexSlot *s = &tex_cache[idx];
    if (s->array_layer >= 0) {
        const int layer = (int)s->array_layer;
        if (layer < page_array_cap && page_array_owner[layer] == (int16_t)idx) {
            page_array_owner[layer] = -1;
            if (page_array_used > 0) page_array_used--;
        }
        s->array_layer = -1;
    }
    if (s->tex && p_glDeleteTextures) {
        p_glDeleteTextures(1, &s->tex);
        s->tex = 0;
    }
    s->used = 0;
}

static int tex_ov_evict_hash_gl(uint64_t hash, int vanilla_only) {
    int affected = 0;
    const uint32_t home = (uint32_t)(hash ^ (hash >> 32)) & TEX_GL_MASK;
    for (uint32_t step = 0; step < TEX_GL_MAX_PROBE; step++) {
        const int idx = (int)((home + step) & TEX_GL_MASK);
        GlTexSlot *s = &tex_cache[idx];
        if (!s->used || s->hash != hash || (vanilla_only && s->is_override))
            continue;
        if (active_tile_batch && active_tile_batch->count > 0)
            tile_batch_flush(active_tile_batch);
        else if (batch_count > 0)
            gl_backend_flush();
        tex_ov_evict_gl_slot(idx);
        affected = 1;
    }
    return affected;
}

static TexOvCacheEntry *tex_ov_find(uint64_t hash) {
    for (int i = 0; i < TEX_OV_CACHE_SLOTS; i++) {
        if (tex_ov_cache[i].state != 0 && tex_ov_cache[i].hash == hash)
            return &tex_ov_cache[i];
    }
    return NULL;
}

static void tex_ov_trim_budget(uint64_t keep_hash) {
    while (tex_ov_bytes > (size_t)TEX_OV_CACHE_MAX_BYTES) {
        int victim = -1;
        uint32_t oldest = UINT32_MAX;
        for (int i = 0; i < TEX_OV_CACHE_SLOTS; i++) {
            if (tex_ov_cache[i].state == 1 && tex_ov_cache[i].rgba &&
                tex_ov_cache[i].hash != keep_hash &&
                tex_ov_cache[i].last_used < oldest) {
                oldest = tex_ov_cache[i].last_used;
                victim = i;
            }
        }
        if (victim < 0)
            break;
        free(tex_ov_cache[victim].rgba);
        tex_ov_bytes -= tex_ov_cache[victim].bytes;
        memset(&tex_ov_cache[victim], 0, sizeof(tex_ov_cache[victim]));
    }
}

static TexOvCacheEntry *tex_ov_alloc(uint64_t hash) {
    int victim = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < TEX_OV_CACHE_SLOTS; i++) {
        if (tex_ov_cache[i].state == 0) {
            victim = i;
            break;
        }
        if (tex_ov_cache[i].state != 2 && tex_ov_cache[i].last_used < oldest) {
            oldest = tex_ov_cache[i].last_used;
            victim = i;
        }
    }
    if (victim < 0)
        return NULL;
    if (tex_ov_cache[victim].state == 1 && tex_ov_cache[victim].rgba) {
        free(tex_ov_cache[victim].rgba);
        tex_ov_bytes -= tex_ov_cache[victim].bytes;
    }
    memset(&tex_ov_cache[victim], 0, sizeof(tex_ov_cache[victim]));
    tex_ov_cache[victim].hash = hash;
    return &tex_ov_cache[victim];
}

static void tex_ov_job_run(ModJob *base) {
    TexOvJob *j = (TexOvJob *)base;
    j->rgba = decode_texture_override(j->path, &j->w, &j->h);
}

static void tex_ov_job_discard(ModJob *base) {
    TexOvJob *j = (TexOvJob *)base;
    free(j->rgba);
    free(j);
}

static void tex_ov_job_complete(ModJob *base) {
    TexOvJob *j = (TexOvJob *)base;
    TexOvCacheEntry *e = tex_ov_find(j->hash);
    if (!e || e->pending != base) {
        tex_ov_job_discard(base);
        return;
    }
    e->pending = NULL;
    if (e->rgba) {
        free(e->rgba);
        tex_ov_bytes -= e->bytes;
    }
    e->rgba = j->rgba;
    e->w = j->w;
    e->h = j->h;
    e->bytes = j->rgba ? ((size_t)j->w * (size_t)j->h * 4u) : 0u;
    e->last_used = ++tex_ov_clock;
    e->state = 1;
    tex_ov_bytes += e->bytes;
    tex_ov_trim_budget(j->hash);
    if (j->rgba) {
        port_log("gl_backend: loaded override %s (%dx%d)\n", j->path, j->w, j->h);
        if (initialized)
            tex_ov_evict_hash_gl(j->hash, 1);
    }
    if (j->hot) {
        char rel[48];
        snprintf(rel, sizeof(rel), "textures/%08x%08x.png", (unsigned)(j->hash >> 32), (unsigned)j->hash);
        mod_watch_report(rel, j->rgba != NULL);
    }
    free(j);
}

static void tex_ov_submit(uint64_t hash, const char *path, int urgent) {
    TexOvCacheEntry *e = tex_ov_find(hash);
    if (e && e->state != 3) return;
    if (!e) e = tex_ov_alloc(hash);
    if (!e) return;
    TexOvJob *j = (TexOvJob *)calloc(1, sizeof(TexOvJob));
    if (!j) return;
    j->base.run = tex_ov_job_run;
    j->base.complete = tex_ov_job_complete;
    j->base.discard = tex_ov_job_discard;
    j->hash = hash;
    j->hot = e->state == 3;
    strcpy(j->path, path);
    e->pending = &j->base;
    e->state = 2;
    e->last_used = ++tex_ov_clock;
    mod_worker_submit(&j->base, urgent);
}

static const uint32_t *tex_ov_get(uint64_t hash, int *out_w, int *out_h) {
    if (!overrides_enabled || !tex_override_dir_exists)
        return NULL;
    TexOvCacheEntry *e = tex_ov_find(hash);
    if (e && e->state != 3) {
        e->last_used = ++tex_ov_clock;
        if (e->state == 1 && e->rgba) {
            *out_w = e->w;
            *out_h = e->h;
            return e->rgba;
        }
        return NULL;
    }

    char path[MOD_REGISTRY_PATH_SIZE];
    if (!resolve_texture_override(hash, path)) {
        TexOvCacheEntry *miss = e ? e : tex_ov_alloc(hash);
        if (miss) {
            miss->state = 1;
            miss->rgba = NULL;
            miss->last_used = ++tex_ov_clock;
        }
        return NULL;
    }
    /* File exists: decode asynchronously on the worker and fall back to vanilla until ready. */
    tex_ov_submit(hash, path, 1);
    return NULL;
}

static int parse_hex16_png_name(const char *name, uint64_t *out_hash) {
    if (!name || strlen(name) != 20)
        return 0;
    if (_stricmp(name + 16, ".png") != 0)
        return 0;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        const char c = name[i];
        uint64_t v;
        if (c >= '0' && c <= '9') v = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (uint64_t)(c - 'A' + 10);
        else return 0;
        h = (h << 4) | v;
    }
    *out_hash = h;
    return 1;
}

void gl_backend_reload_texture(const char *rel) {
    uint64_t hash;
    if (!parse_hex16_png_name(rel + sizeof("textures/") - 1, &hash))
        return;
    TexOvCacheEntry *e = tex_ov_find(hash);
    const int affected = tex_ov_evict_hash_gl(hash, 0);
    if (!e && !affected)
        return;

    char path[MOD_REGISTRY_PATH_SIZE];
    const int exists = mod_registry_resolve(rel, path, sizeof(path));
    if (e) {
        tex_ov_bytes -= e->bytes;
        free(e->rgba);
        memset(e, 0, sizeof(*e));
        e->hash = hash;
    } else if (exists) {
        e = tex_ov_alloc(hash);
    }
    if (e && exists) {
        e->state = 3;
        e->last_used = ++tex_ov_clock;
    }
    if (!exists)
        mod_watch_report(rel, 1);
}

static void tex_ov_prewarm_dir(void) {
    if (!overrides_enabled || !tex_override_dir_exists)
        return;
    size_t cursor = 0;
    char rel[MOD_REGISTRY_PATH_SIZE], path[MOD_REGISTRY_PATH_SIZE];
    int queued = 0;
    while (queued < TEX_OV_PREWARM_MAX && mod_registry_next_path("textures/", &cursor, rel)) {
        uint64_t hash;
        if (parse_hex16_png_name(rel + sizeof("textures/") - 1, &hash) &&
            mod_registry_resolve(rel, path, sizeof(path))) {
            tex_ov_submit(hash, path, 0);
            queued++;
        }
    }
}

static int bg_cache_active(const BgCacheEntry *e) {
    return e->field_id == bg_ov_field && e->camera_id == bg_ov_camera_id;
}

static BgCacheEntry *bg_cache_find(int field_id, int camera_id) {
    for (int i = 0; i < BG_CACHE_SLOTS; i++) {
        BgCacheEntry *e = &bg_cache[i];
        if (e->state && e->field_id == field_id && e->camera_id == camera_id)
            return e;
    }
    return NULL;
}

static void bg_cache_release(BgCacheEntry *e) {
    BgGpuField *pack = e->field;
    if (!pack)
        return;
    bg_cache_bytes -= pack->bytes;
    if (pack->atlas_count)
        p_glDeleteTextures(pack->atlas_count, pack->atlas_tex);
    for (int i = 0; i < pack->layer_count; i++) {
        if (pack->layers[i].owns_tex)
            p_glDeleteTextures(1, &pack->layers[i].tex);
        if (pack->layers[i].emissive.tex)
            p_glDeleteTextures(1, &pack->layers[i].emissive.tex);
    }
    free(pack);
}

static void bg_cache_evict(BgCacheEntry *e) {
    if (e->field && e->field->layer_count) {
        bg_cache_evictions++;
        port_log("gl_bg: evicted field %d camera %d (%u texture bytes, %u evictions)\n",
                 e->field_id, e->camera_id, (unsigned)e->field->bytes, bg_cache_evictions);
    }
    bg_cache_release(e);
    memset(e, 0, sizeof(*e));
}

static int bg_cache_make_room(size_t bytes, const BgCacheEntry *keep) {
    while (bg_cache_bytes + bytes > BG_CACHE_MAX_BYTES) {
        BgCacheEntry *victim = NULL;
        for (int i = 0; i < BG_CACHE_SLOTS; i++) {
            BgCacheEntry *e = &bg_cache[i];
            if (e != keep && e->field && e->field->bytes && !bg_cache_active(e) &&
                (!victim || e->last_used < victim->last_used))
                victim = e;
        }
        if (!victim)
            return 0;
        bg_cache_evict(victim);
    }
    return 1;
}

static BgCacheEntry *bg_cache_alloc(int field_id, int camera_id) {
    BgCacheEntry *victim = NULL;
    for (int i = 0; i < BG_CACHE_SLOTS; i++) {
        BgCacheEntry *e = &bg_cache[i];
        if (!e->state) {
            victim = e;
            break;
        }
        if (!bg_cache_active(e) && (!victim || e->last_used < victim->last_used))
            victim = e;
    }
    if (victim) {
        bg_cache_evict(victim);
        victim->field_id = field_id;
        victim->camera_id = camera_id;
    }
    return victim;
}

static void bg_job_run(ModJob *base) {
    BgLoadJob *j = (BgLoadJob *)base;
    const uint32_t start = SDL_GetTicks();
    j->field = calloc(1, sizeof(*j->field));
    if (j->field && !bg_parse_field_cpu(j->field_id, j->camera_id, j->field, j->changed[0] != 0)) {
        bg_cpu_field_free(j->field);
        j->field = NULL;
    }
    j->decode_ms = SDL_GetTicks() - start;
}

static void bg_job_discard(ModJob *base) {
    BgLoadJob *j = (BgLoadJob *)base;
    bg_cpu_field_free(j->field);
    free(j);
}

static void bg_job_complete(ModJob *base) {
    BgLoadJob *j = (BgLoadJob *)base;
    BgCacheEntry *e = bg_cache_find(j->field_id, j->camera_id);
    if (!e || e->pending != base) {
        bg_job_discard(base);
        return;
    }
    e->pending = NULL;
    BgGpuField *pack = NULL;
    const uint32_t start = SDL_GetTicks();
    if (j->field) {
        const size_t old_bytes = e->field ? e->field->bytes : 0;
        size_t bytes = j->field->bytes;
        if (p_glGenerateMipmap) {
            for (int i = 0; i < j->field->atlas_count; i++) {
                const BgCpuAtlas *a = &j->field->atlases[i];
                if (a->mipmapped) bytes += bg_mip_bytes(a->w, a->h);
            }
            for (int i = 0; i < j->field->layer_count; i++) {
                const BgCpuLayer *l = &j->field->layers[i];
                if (l->rgba) bytes += bg_mip_bytes(l->w, l->h);
            }
        }
        const size_t more_bytes = bytes > old_bytes ? bytes - old_bytes : 0;
        if (bytes > BG_CACHE_MAX_BYTES || !bg_cache_make_room(more_bytes, e)) {
            /* An opportunistic load must yield to the pinned active camera.
             * A later activation can try again after that camera is unpinned. */
            if (!e->field)
                memset(e, 0, sizeof(*e));
            if (j->changed[0])
                mod_watch_report(j->changed, 0);
            bg_job_discard(base);
            return;
        }
        pack = bg_upload_field(j->field);
    }
    if (pack) {
        const int active = bg_cache_active(e);
        if (active)
            bg_ov_clear_layers();
        bg_cache_release(e);
        e->field = pack;
        bg_cache_bytes += pack->bytes;
        if (active) {
            bg_ov_field = e->field_id;
            bg_ov_camera_id = e->camera_id;
            if (overrides_enabled)
                bg_activate_field(pack);
            model_bg_valid = 0;
            bg_cam_hist.valid = 0;
            wide16_bounds_cache.valid = 0;
        }
        if (pack->layer_count)
            port_log("gl_bg: loaded field %d camera %d: %d layers, %d textures, %u texture bytes, "
                     "decode %u ms, upload %u ms, cache hits %u evictions %u (%s)\n",
                     e->field_id, e->camera_id, pack->layer_count, pack->texture_count,
                     (unsigned)pack->bytes, j->decode_ms,
                     SDL_GetTicks() - start, bg_cache_hits, bg_cache_evictions, pack->manifest);
    } else if (j->field || !j->changed[0]) {
        port_log("gl_bg: could not load field %d camera %d\n", e->field_id, e->camera_id);
    }
    e->last_used = ++bg_cache_clock;
    e->state = 1; /* Cache a miss as well, so a missing camera does not repeatedly queue. */
    if (j->changed[0])
        mod_watch_report(j->changed, pack != NULL);
    bg_job_discard(base);
}

static void bg_queue_load(BgCacheEntry *e, int urgent, const char *changed) {
    BgLoadJob *j = calloc(1, sizeof(*j));
    if (!j)
        return;
    j->base.run = bg_job_run;
    j->base.complete = bg_job_complete;
    j->base.discard = bg_job_discard;
    j->field_id = e->field_id;
    j->camera_id = e->camera_id;
    if (changed)
        strcpy(j->changed, changed);
    e->pending = &j->base;
    if (!e->field)
        e->state = 2;
    e->last_used = ++bg_cache_clock;
    mod_worker_submit(&j->base, urgent);
}

static const BgGpuField *bg_cache_get(int field_id, int camera_id, int urgent) {
    if (field_id < 0 || camera_id < 0 || !overrides_enabled || !bg_override_dir_exists)
        return NULL;
    BgCacheEntry *e = bg_cache_find(field_id, camera_id);
    if (e) {
        e->last_used = ++bg_cache_clock;
        if (e->field && e->field->layer_count) {
            bg_cache_hits++;
            port_log("gl_bg: cache hit field %d camera %d: %d layers, hits %u evictions %u (%s)\n",
                     field_id, camera_id, e->field->layer_count,
                     bg_cache_hits, bg_cache_evictions, e->field->manifest);
        }
        return e->field;
    }
    e = bg_cache_alloc(field_id, camera_id);
    if (e)
        bg_queue_load(e, urgent, NULL);
    return NULL;
}

void gl_backend_reload_background(int field_id, int camera_id, const char *rel) {
    for (int i = 0; i < BG_CACHE_SLOTS; i++) {
        BgCacheEntry *e = &bg_cache[i];
        if (e->state && e->field_id == field_id && (camera_id < 0 || camera_id == e->camera_id))
            bg_queue_load(e, bg_cache_active(e), rel);
    }
    if (overrides_enabled && field_id == bg_ov_field && bg_ov_camera_id >= 0 &&
        (camera_id < 0 || camera_id == bg_ov_camera_id) && !bg_cache_find(field_id, bg_ov_camera_id)) {
        BgCacheEntry *e = bg_cache_alloc(field_id, bg_ov_camera_id);
        if (e)
            bg_queue_load(e, 1, rel);
    }
}

void gl_backend_prepare_mod_changes(void) {
    gl_backend_flush();
    refresh_override_paths();
}

static void bg_cache_invalidate_all(void) {
    bg_ov_clear_layers();
    for (int i = 0; i < BG_CACHE_SLOTS; i++) {
        bg_cache_release(&bg_cache[i]);
        memset(&bg_cache[i], 0, sizeof(bg_cache[i]));
    }
    bg_cache_bytes = 0;
    bg_cache_hits = bg_cache_evictions = 0;
}

static void tex_ov_cache_clear(void) {
    for (int i = 0; i < TEX_OV_CACHE_SLOTS; i++) {
        if (tex_ov_cache[i].state == 1)
            free(tex_ov_cache[i].rgba);
        memset(&tex_ov_cache[i], 0, sizeof(tex_ov_cache[i]));
    }
    tex_ov_bytes = 0;
}

static void async_start(void) {
    mod_worker_start();
    tex_ov_prewarm_dir();
}

static void async_stop(void) {
    mod_worker_stop();
    mod_watch_reset();
    bg_cache_invalidate_all();
    tex_ov_cache_clear();
    model_texture_clear();
    gl_backend_reload_ui_sprites();
}

void gl_backend_refresh_mods(void) {
    if (!initialized)
        return;

    gl_backend_flush();
    async_stop();
    refresh_override_paths();
    for (int i = 0; i < TEX_GL_SLOTS; i++) {
        const GlTexSlot *slot = &tex_cache[i];
        char path[MOD_REGISTRY_PATH_SIZE];
        if (slot->used && (slot->is_override ||
            (overrides_enabled && tex_override_dir_exists && resolve_texture_override(slot->hash, path))))
            tex_ov_evict_gl_slot(i);
    }
    bg_ov_clear_layers();
    bg_ov_field = -2;
    model_bg_valid = 0;
    bg_cam_hist.valid = 0;
    wide16_bounds_cache.valid = 0;
    ot_bg_light_count = 0;
    gl_model_refresh_mods();
    async_start();
    bg_sync_field();
    gl_model_start_prewarm();
}

void gl_backend_prewarm_field(int field_id) {
    if (!initialized || field_id < 0 || !overrides_enabled || !bg_override_dir_exists)
        return;
    (void)bg_cache_get(field_id, 0, 1);
}

void gl_backend_pump_async(int max_jobs) {
    if (!initialized || max_jobs <= 0)
        return;
    mod_worker_pump(max_jobs);
}
