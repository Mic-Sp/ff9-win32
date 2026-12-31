/* Self-contained glTF 2.0 binary (.glb) model loader and OpenGL 3.3 Core
 * renderer for ./mods/models/%u.glb overrides (static meshes, skeletal
 * skins, glTF animations, and optional ./mods/models/%u.json sidecars). */
#ifndef WIN32_GL_MODEL_H
#define WIN32_GL_MODEL_H

#include <stdint.h>
#include "gl_scene.h"

void gl_model_init(void);
void gl_model_start_prewarm(void);
/* Called with the mod worker stopped. */
void gl_model_refresh_mods(void);
void gl_model_update_override_paths(void);
void gl_model_reload_override(uint16_t model_id, const char *rel);
void gl_model_shutdown(void);
void gl_model_set_enabled(int on);
int gl_model_enabled(void);
void gl_model_set_interp(int on);
int gl_model_interp_enabled(void);
void gl_model_snap_interp(void);
void gl_model_set_forced_alpha(int active, float alpha);
float gl_model_begin_frame_interp(uint8_t mode, uint16_t scene_id, uint32_t capture_tick);
int gl_model_dir_exists(void);
int gl_model_has(uint16_t model_id);
int gl_model_override_loaded(uint16_t model_id);
uint32_t gl_model_loaded_count(void);
enum { GL_MODEL_MAX_BG_LIGHTS = 8 };

typedef struct {
    float x, y;      /* PS1 1x logical VRAM-space coordinates matching u_proj.yz */
    float r, g, b;   /* linear-scaled bounce color (flicker + strength already applied) */
    float radius;    /* falloff radius in PS1 1x logical pixels */
} GlBgPointLight;

double gl_model_clock_sec(void);
void gl_model_set_bg_lights(const GlBgPointLight *lights, int count);
void gl_model_draw(uint16_t model_id, const GlSceneCamera *cam,
                   const GlEntityPose *ent, uint32_t capture_tick,
                   int dx, int dy, float cam_shift_x, float cam_shift_y);

#endif
