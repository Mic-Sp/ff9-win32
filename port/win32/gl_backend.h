/* OpenGL 3.3 Core Gp0Backend (Milestone 3).
 * Renders untextured, textured, and sprite16 primitives into an internal-
 * resolution 1024x512*scale RGBA8 + D24S8 FBO with 4 PS1 blend modes, STP/
 * alpha handling, texture-window masking, 2x modulation, stencil mask bits,
 * scissor, direct FBO presentation, and optional ./mods/textures/<hash>.png
 * HD overrides via dynamic Win32 GDI+. */
#ifndef WIN32_GL_BACKEND_H
#define WIN32_GL_BACKEND_H

#include <stdint.h>
#include "gp0.h"

int gl_backend_init(const Gp0Backend *fallback);
const Gp0Backend *gl_backend_get(void);
void gl_backend_shutdown(void);
void gl_backend_flush(void);
void gl_backend_set_active(int active);
void gl_backend_set_scale(int scale);
int gl_backend_scale(void);
unsigned int gl_backend_fbo_tex(void);
void gl_backend_sync_display(int dx, int dy, int dw, int dh);
void gl_backend_stats(uint32_t *out_polys, uint32_t *out_lines, uint32_t *out_rects,
                      uint32_t *out_fills, uint32_t *out_flushes, uint32_t *out_fallback);
void gl_backend_tex_stats(uint32_t *out_tex_draws, uint32_t *out_tex_hits, uint32_t *out_tex_misses);
void gl_backend_m3_stats(uint32_t *out_sprite16, uint32_t *out_overrides);
void gl_backend_batch_stats(uint32_t *out_bg_tiles, uint32_t *out_bg_flushes,
                            uint32_t *out_wing_tiles, uint32_t *out_wing_flushes,
                            int *out_array_used, int *out_array_cap);
void gl_backend_set_dump_textures(int on);
int gl_backend_dump_textures(void);
uint32_t gl_backend_dumped_count(void);
void gl_backend_request_bg_dump(void);
void gl_backend_set_dump_bg_auto(int on);
void gl_backend_draw_bg_overrides(int dx, int dy, int dw, int dh);
int gl_backend_is_active(void);
void gl_backend_set_shader_mode(int mode);
int gl_backend_shader_mode(void);
void gl_backend_set_widescreen(int on);
int gl_backend_widescreen(void);
void gl_backend_set_bg_emissive(int on);
int gl_backend_bg_emissive(void);
typedef struct {
    int overrides_enabled, layers, emissives, point_lights;
} GlBackgroundInspection;
GlBackgroundInspection gl_backend_inspect_background(int field_id, int camera_id, int draw_x, int draw_y);
uint32_t gl_backend_texture_clock(void);
unsigned gl_backend_inspect_textures(uint32_t since, uint64_t *hashes, unsigned capacity);
void gl_backend_set_overrides_enabled(int on);
int gl_backend_overrides_enabled(void);
void gl_backend_set_hd_ui_enabled(int on);
int gl_backend_hd_ui_enabled(void);
void gl_backend_reload_ui_sprites(void);
void gl_backend_set_fast_forward(int on);
void gl_backend_set_interp_subframe(int on);
void gl_backend_set_interp_subframe_offset(float ox, float oy);
void gl_backend_reset_cam_hist(void);
int gl_backend_present_wide(int dx, int dy, int dw, int dh,
                            unsigned int *out_tex, int *out_tex_w, int *out_tex_h,
                            int *out_target_w, int *out_target_h,
                            float *out_shift_x, float *out_shift_y);
void gl_backend_draw_scene_models(int dx, int dy, int dw, int dh);
void gl_backend_draw_scene_debug(int dx, int dy, int dw, int dh);

/* Non-blocking mod-asset worker helpers: prewarm a field's background overrides
 * ahead of its first rendered frame, and pump completed worker jobs on the GL thread. */
/* Apply a newly published mod registry on the GL thread after presentation. */
void gl_backend_refresh_mods(void);
void gl_backend_prepare_mod_changes(void);
void gl_backend_reload_background(int field_id, int camera_id, const char *rel);
void gl_backend_reload_model_texture(const char *path);
void gl_backend_reload_texture(const char *rel);
void gl_backend_prewarm_field(int field_id);
void gl_backend_pump_async(int max_jobs);

/* Write top-down BGRA8 using the Win32 PNG encoder, independent of the GP0 backend. */
int gl_backend_write_bgra_png(const char *path, int w, int h, uint32_t *bgra);

#endif
