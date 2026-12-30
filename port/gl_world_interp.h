/* Opt-in 60 FPS sub-frame interpolation for World Map (mode == 3, VSync(3)).
 * Snapshots World Map camera and active actor transforms at each 20 Hz logic
 * tick and renders two intermediate sub-frames (alpha = 1/3, 2/3) into the
 * currently displayed draw buffer without mutating game logic, chunk reads,
 * collision, or audio timing. */
#ifndef WIN32_GL_WORLD_INTERP_H
#define WIN32_GL_WORLD_INTERP_H

void gl_world_interp_set_enabled(int on);
int gl_world_interp_enabled(void);
void gl_world_interp_reset(void);
void gl_world_interp_on_vsync_begin(unsigned int frames);
void gl_world_interp_render_subframe(int sub_idx, int total_subs, int fast_forward);
int gl_world_is_battle_swirl(void);

#endif
