/* OpenGL 3.3 Core presenter for the Win32 frontend (Milestone 1a).
 * Loads GL entry points dynamically via SDL_GL_GetProcAddress so no extra
 * loader library or -lopengl32 link dependency is required. */
#ifndef WIN32_GL_PRESENT_H
#define WIN32_GL_PRESENT_H

#include <stdint.h>
#include <SDL2/SDL.h>

int gl_present_init(SDL_Window *window);
void gl_present_shutdown(void);
void gl_present_set_overlay(void (*draw)(void));
void gl_present_vram(SDL_Window *window, const uint16_t *src, int stride_hw,
                     int w, int h, int is_rgb24, int target_w, int target_h);
void gl_present_rgba(SDL_Window *window, const void *rgba,
                     int w, int h, int target_w, int target_h);
void gl_present_vram_subrect(SDL_Window *window, unsigned int gl_tex,
                             int tex_w, int tex_h,
                             int src_x, int src_y, int src_w, int src_h,
                             int target_w, int target_h, int linear,
                             int shader_mode, float shift_x, float shift_y);
void gl_present_request_screenshot(void);
void gl_present_toast(const char *text);
void gl_present_set_fps_overlay(int on);
int gl_present_fps_overlay(void);
void gl_present_set_fast_forward(int on);
void gl_present_set_high_dpi_ui(int on);
int gl_present_high_dpi_ui(void);

#endif
