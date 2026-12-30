/* Opt-in 60 FPS sub-frame interpolation for native PS1 Field (mode == 1, VSync(2)).
 * Snapshots Field background scroll and active 3D actor/bone poses at each 30 Hz
 * logic tick and renders the intermediate sub-frame (alpha = 1/2) into the idle
 * currently displayed draw buffer, leaving scripts, dialogs, collision, encounters,
 * FMVs, and audio strictly at 30 Hz. */
#ifndef WIN32_GL_FIELD_INTERP_H
#define WIN32_GL_FIELD_INTERP_H

void gl_field_interp_set_enabled(int on);
int gl_field_interp_enabled(void);
void gl_field_interp_reset(void);
void gl_field_interp_on_vsync_begin(unsigned int frames);
void gl_field_interp_render_subframe(int sub_idx, int total_subs, int fast_forward);
void gl_field_interp_post_present(void);
int gl_field_interp_in_subframe(void);
int gl_field_interp_subframe_rendered(void);
void gl_field_interp_subpixel_offset(float *out_x, float *out_y);

#endif
