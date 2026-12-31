/* Read-only camera and entity pose bridge for future 3D model injection.
 * Pure C header (stdint only) so Win32 GL code can include it cleanly
 * without pulling in decomp overlay headers. */
#ifndef WIN32_GL_SCENE_H
#define WIN32_GL_SCENE_H

#include <stdint.h>

enum {
    GL_SCENE_MAX_ENTITIES = 32,
    GL_SCENE_MAX_BONES = 64
};

enum {
    GL_ENTITY_WEAPON = 1 << 0,
    GL_ENTITY_MIRROR = 1 << 1,
    GL_ENTITY_CLIP_Y = 1 << 2
};

typedef struct {
    uint8_t mode;
    uint16_t scene_id;
    uint16_t proj_dist;
    int16_t ofx, ofy;
    int16_t draw_x, draw_y;
    int16_t ot_bias;
    uint8_t has_ambient;
    uint8_t has_dir_light;
    float ambient_color[3];
    float dir_light_color[3];
    float view_mat[16];
} GlSceneCamera;

typedef struct {
    uint16_t model_id;
    uint16_t anim_id;
    uint16_t anim_frame;
    uint8_t bone_count;
    uint8_t bone_pos_count;
    uint8_t flags;
    int16_t clip_y;
    float world_mat[16];
    const void *bones_raw;
    float bone_pos[GL_SCENE_MAX_BONES][3];
    float bone_mats[GL_SCENE_MAX_BONES][16];
} GlEntityPose;

typedef struct {
    int valid;
    uint32_t capture_tick;
    GlSceneCamera cam;
    uint32_t entity_count;
    GlEntityPose entities[GL_SCENE_MAX_ENTITIES];
} GlSceneFrame;

typedef struct {
    int mode, id, field_camera_id, has_camera;
    GlSceneCamera camera;
    const GlSceneFrame *frame;
} GlSceneInspection;

enum { GL_SCENE_WARP_FIELD = 1, GL_SCENE_WARP_BATTLE = 2 };

enum {
    GL_BG_MAX_OVERLAYS = 256,
    GL_BG_SCREEN = 0x01,
    GL_BG_VISIBLE = 0x02,
    GL_BG_LOOP = 0x04,
    GL_BG_PARALLAX = 0x08,
    GL_BG_SKEW_LOOP = 0x80
};

typedef struct {
    int x, y;           /* Live overlay origin, including BgFile.screenX/Y */
    int width, height;
    int depth;          /* BgFile.baseDepth + BgOverlay.depth */
    int scroll_x, scroll_y, frac_x, frac_y;
    int viewport_x, viewport_y, viewport_w, viewport_h;
    uint8_t flags, camera, raw, r, g, b;
    uint16_t tile_count;
    uintptr_t packets;  /* First BgSprt (24 bytes each) in this draw buffer */
} GlBgOverlayState;

typedef struct {
    const uint8_t *data;
    int camera, count;
    int screen_x, screen_y, base_depth;
    int packet_count;
    uint8_t packet_overlays[GL_BG_MAX_OVERLAYS];
    GlBgOverlayState overlays[GL_BG_MAX_OVERLAYS];
} GlBgOverlayFrame;

typedef struct {
    int overlay;
    int wx, wy;          /* scroll-invariant world-space top-left (px) */
    uint32_t ot_slot;    /* main OT slot (8..0xFF8) */
    int semi, abr, raw;
    int depth;           /* 0=4bpp, 1=8bpp, 2=15bpp */
    int tx, ty;
    int clut_x, clut_y;
    int u, v;
    int r, g, b;
} GlBgTile;

typedef void (*GlBgTileCb)(const GlBgTile *tile, void *userdata);

void gl_scene_set_debug(int on);
int gl_scene_debug(void);
void gl_scene_on_present(void);
const GlSceneFrame *gl_scene_find_frame(int draw_x, int draw_y);
const GlSceneFrame *gl_scene_last_frame(void);
void gl_scene_log_summary(void);
void gl_scene_dump_bones(void);
int gl_scene_current_mode(void);
int gl_scene_current_field_id(void);
void gl_scene_inspect(int draw_x, int draw_y, GlSceneInspection *out);
int gl_scene_peek_field_id(void);
int gl_scene_current_field_offset(int *out_ofx, int *out_ofy);
int gl_scene_field_offset_for_buffer(int draw_x, int draw_y, int *out_ofx, int *out_ofy);
int gl_scene_current_bg_camera_id(void);
/* 64-byte buffer covers any field/camera ID and keeps legacy camera 0 at the root. */
void gl_scene_bg_override_dir(char dir[64], int field_id, int camera_id);
int gl_scene_live_bg_offset(int *out_ofx, int *out_ofy);
int gl_scene_snapshot_bg(const uint32_t *ot, GlBgOverlayFrame *out);
int gl_scene_bg_packet_overlay(const GlBgOverlayFrame *frame, const void *packet);
int gl_scene_iter_field_bg_tiles(GlBgTileCb cb, void *userdata, int cur_ofx, int cur_ofy,
                                 const GlBgOverlayFrame *frame);
int gl_scene_current_fade(int *out_subtract, uint8_t *out_r, uint8_t *out_g, uint8_t *out_b, int *out_hidden);
int gl_scene_request_world_map_warp(void);
/* Returns an error message, or NULL if the warp was queued. */
const char *gl_scene_request_inspector_warp(int mode, int id);
void gl_scene_tick_dev_warp(void);
void gl_scene_set_battle_interp_cam(const float view_mat[16], int proj_dist);
void gl_scene_clear_battle_interp_cam(void);
void gl_scene_on_ot_commit(int draw_x, int draw_y);
void gl_scene_begin_field_interp_frame(int draw_x, int draw_y);
void gl_scene_finish_field_interp_frame(void);
void gl_scene_clear_field_interp_frame(void);

#endif
