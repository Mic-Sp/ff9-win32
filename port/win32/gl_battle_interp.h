/* Opt-in 60 FPS sub-frame interpolation for Battle (mode == 2, VSync(4)).
 * Snapshots Battle camera and active unit/bone poses across a 3-tick history
 * and renders three intermediate sub-frames (alpha = 1/4, 2/4, 3/4) into the
 * currently displayed draw buffer using the idle ordering table and primitive
 * buffer, leaving ATB, turn timers, hit frames, popups, and audio at 15 Hz. */
#ifndef WIN32_GL_BATTLE_INTERP_H
#define WIN32_GL_BATTLE_INTERP_H

void gl_battle_interp_set_enabled(int on);
int gl_battle_interp_enabled(void);
void gl_battle_interp_reset(void);
void gl_battle_interp_on_vsync_begin(unsigned int frames);
void gl_battle_interp_render_subframe(int fast_forward);
void gl_battle_interp_post_present(void);
int gl_battle_interp_in_subframe(void);
/* True after the current VBlank's scene redraw completes, through presentation. */
int gl_battle_interp_subframe_redrawn(void);

#endif
