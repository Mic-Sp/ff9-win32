/* OpenGL 3.3 Core presenter for the Win32 frontend (Milestone 1a).
 * Presents PS1 15-bit BGR555, 24-bit RGB, and external RGBA8888 FMV frames
 * on a fullscreen triangle-strip quad with aspect-preserving letterboxing. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/glcorearb.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_present.h"
#include "gl_backend.h"
#include "psx_runtime.h"

/* Dynamically loaded OpenGL 3.3 Core entry points. */
static PFNGLVIEWPORTPROC p_glViewport;
static PFNGLCLEARCOLORPROC p_glClearColor;
static PFNGLCLEARPROC p_glClear;
static PFNGLENABLEPROC p_glEnable;
static PFNGLDISABLEPROC p_glDisable;
static PFNGLBLENDEQUATIONPROC p_glBlendEquation;
static PFNGLBLENDFUNCPROC p_glBlendFunc;
static PFNGLCOLORMASKPROC p_glColorMask;
static PFNGLPIXELSTOREIPROC p_glPixelStorei;
static PFNGLBINDFRAMEBUFFERPROC p_glBindFramebuffer;
static PFNGLGETINTEGERVPROC p_glGetIntegerv;
static PFNGLGETERRORPROC p_glGetError;
static PFNGLREADBUFFERPROC p_glReadBuffer;
static PFNGLREADPIXELSPROC p_glReadPixels;
static PFNGLGENTEXTURESPROC p_glGenTextures;
static PFNGLDELETETEXTURESPROC p_glDeleteTextures;
static PFNGLACTIVETEXTUREPROC p_glActiveTexture;
static PFNGLBINDTEXTUREPROC p_glBindTexture;
static PFNGLTEXPARAMETERIPROC p_glTexParameteri;
static PFNGLTEXIMAGE2DPROC p_glTexImage2D;
static PFNGLTEXSUBIMAGE2DPROC p_glTexSubImage2D;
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
static PFNGLUNIFORM2FPROC p_glUniform2f;
static PFNGLUNIFORM4FPROC p_glUniform4f;
static PFNGLGENVERTEXARRAYSPROC p_glGenVertexArrays;
static PFNGLDELETEVERTEXARRAYSPROC p_glDeleteVertexArrays;
static PFNGLBINDVERTEXARRAYPROC p_glBindVertexArray;
static PFNGLDRAWARRAYSPROC p_glDrawArrays;

static SDL_GLContext gl_ctx;
static void (*draw_overlay)(void);
static GLuint prog;
static GLuint post_prog;
static GLuint hud_prog;
static GLuint vao;
static GLuint tex_vram;
static GLuint tex_rgba;
static GLuint tex_hud;
static GLuint tex_toast;
static GLint loc_uv_rect = -1;
static GLint loc_uv_shift = -1;
static GLint loc_sharp = -1;
static GLint loc_hud_uv_rect = -1;
static GLint loc_hud_opacity = -1;
static GLint loc_post_uv_rect = -1;
static GLint loc_post_uv_shift = -1;
static GLint loc_post_resolution = -1;
static GLint loc_post_time = -1;
static GLint loc_post_mode = -1;
static GLint loc_post_sharp = -1;
static uint32_t present_start_ms;
static int high_dpi_ui_on = 1;
static int screenshot_pending;

enum { HUD_TEX_W = 192, HUD_TEX_H = 16, HUD_PILL_H = 15, TOAST_MS = 1800, TOAST_FADE_MS = 400 };
static int fps_overlay_on;
static int fps_fast_forward_on;
static uint32_t fps_window_start_ms;
static uint32_t fps_window_frames;
static int fps_display_val;
static int hud_pill_w;
static char hud_last_text[32];
static uint32_t hud_rgba[HUD_TEX_W * HUD_TEX_H];
static char toast_text[32];
static uint32_t toast_start_ms;
static int toast_pill_w;

static int vram_tex_w, vram_tex_h, vram_tex_rgb24 = -1;
static int rgba_tex_w, rgba_tex_h;
static uint8_t *rgb24_stage;
static size_t rgb24_cap;

static int load_gl_sym(const char *name, void *dst) {
    void *sym = SDL_GL_GetProcAddress(name);
    if (!sym) {
        port_log("gl_present: missing OpenGL entry point %s\n", name);
        return 0;
    }
    memcpy(dst, &sym, sizeof(sym));
    return 1;
}

static int load_gl_procs(void) {
#define LOAD(fn) do { if (!load_gl_sym(#fn, &p_##fn)) return 0; } while (0)
    LOAD(glViewport);
    LOAD(glClearColor);
    LOAD(glClear);
    LOAD(glEnable);
    LOAD(glDisable);
    LOAD(glBlendEquation);
    LOAD(glBlendFunc);
    LOAD(glColorMask);
    LOAD(glPixelStorei);
    LOAD(glBindFramebuffer);
    LOAD(glGetIntegerv);
    LOAD(glGetError);
    LOAD(glReadBuffer);
    LOAD(glReadPixels);
    LOAD(glGenTextures);
    LOAD(glDeleteTextures);
    LOAD(glActiveTexture);
    LOAD(glBindTexture);
    LOAD(glTexParameteri);
    LOAD(glTexImage2D);
    LOAD(glTexSubImage2D);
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
    LOAD(glUniform2f);
    LOAD(glUniform4f);
    LOAD(glGenVertexArrays);
    LOAD(glDeleteVertexArrays);
    LOAD(glBindVertexArray);
    LOAD(glDrawArrays);
#undef LOAD
    return 1;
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
        port_log("gl_present: shader compile failed: %s\n", log);
        p_glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src) {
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
        port_log("gl_present: program link failed: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

static GLuint create_quad_program(void) {
    static const char *vs_src =
        "#version 330 core\n"
        "uniform vec4 u_uv_rect;\n"
        "uniform vec2 u_uv_shift;\n"
        "out vec2 v_uv;\n"
        "void main() {\n"
        "    vec2 base_uv = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
        "    vec2 pos = vec2(base_uv.x * 2.0 - 1.0, 1.0 - base_uv.y * 2.0);\n"
        "    v_uv = u_uv_rect.xy + base_uv * u_uv_rect.zw - u_uv_shift;\n"
        "    gl_Position = vec4(pos, 0.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "#version 330 core\n"
        "uniform sampler2D u_tex;\n"
        "uniform vec4 u_uv_rect;\n"
        "uniform int u_sharp;\n"
        "in vec2 v_uv;\n"
        "out vec4 o_color;\n"
        "void main() {\n"
        "    vec2 ts = vec2(textureSize(u_tex, 0));\n"
        "    vec2 uv = v_uv;\n"
        "    if (u_sharp != 0) {\n"
        "        vec2 p = uv * ts;\n"
        "        vec2 c = floor(p) + 0.5;\n"
        "        vec2 fw = max(fwidth(p), vec2(1e-5));\n"
        "        uv = (c + clamp((p - c) / fw, -0.5, 0.5)) / ts;\n"
        "    }\n"
        "    vec2 half_px = 0.5 / ts;\n"
        "    vec2 lo = u_uv_rect.xy + half_px;\n"
        "    vec2 hi = max(lo, u_uv_rect.xy + u_uv_rect.zw - half_px);\n"
        "    o_color = vec4(texture(u_tex, clamp(uv, lo, hi)).rgb, 1.0);\n"
        "}\n";
    return link_program(vs_src, fs_src);
}

static GLuint create_hud_program(void) {
    static const char *vs_src =
        "#version 330 core\n"
        "uniform vec4 u_uv_rect;\n"
        "out vec2 v_uv;\n"
        "void main() {\n"
        "    vec2 base_uv = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
        "    vec2 pos = vec2(base_uv.x * 2.0 - 1.0, 1.0 - base_uv.y * 2.0);\n"
        "    v_uv = u_uv_rect.xy + base_uv * u_uv_rect.zw;\n"
        "    gl_Position = vec4(pos, 0.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "#version 330 core\n"
        "uniform sampler2D u_tex;\n"
        "in vec2 v_uv;\n"
        "out vec4 o_color;\n"
        "uniform float u_opacity;\n"
        "void main() {\n"
        "    vec4 color = texture(u_tex, v_uv);\n"
        "    o_color = vec4(color.rgb, color.a * u_opacity);\n"
        "}\n";
    return link_program(vs_src, fs_src);
}

/* 5x7 monochrome glyphs shared by the FPS overlay and notifications. */
static const uint8_t *hud_glyph_5x7(char c) {
    static const uint8_t g_0[7] = { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E };
    static const uint8_t g_1[7] = { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E };
    static const uint8_t g_2[7] = { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F };
    static const uint8_t g_3[7] = { 0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E };
    static const uint8_t g_4[7] = { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 };
    static const uint8_t g_5[7] = { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E };
    static const uint8_t g_6[7] = { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E };
    static const uint8_t g_7[7] = { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 };
    static const uint8_t g_8[7] = { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E };
    static const uint8_t g_9[7] = { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C };
    static const uint8_t letters[26][7] = {
        { 14, 17, 17, 31, 17, 17, 17 }, /* A */
        { 30, 17, 17, 30, 17, 17, 30 }, /* B */
        { 14, 17, 16, 16, 16, 17, 14 }, /* C */
        { 30, 17, 17, 17, 17, 17, 30 }, /* D */
        { 31, 16, 16, 30, 16, 16, 31 }, /* E */
        { 31, 16, 16, 30, 16, 16, 16 }, /* F */
        { 14, 17, 16, 23, 17, 17, 15 }, /* G */
        { 17, 17, 17, 31, 17, 17, 17 }, /* H */
        { 14, 4, 4, 4, 4, 4, 14 },      /* I */
        { 7, 2, 2, 2, 18, 18, 12 },     /* J */
        { 17, 18, 20, 24, 20, 18, 17 }, /* K */
        { 16, 16, 16, 16, 16, 16, 31 }, /* L */
        { 17, 27, 21, 21, 17, 17, 17 }, /* M */
        { 17, 25, 21, 19, 17, 17, 17 }, /* N */
        { 14, 17, 17, 17, 17, 17, 14 }, /* O */
        { 30, 17, 17, 30, 16, 16, 16 }, /* P */
        { 14, 17, 17, 17, 21, 18, 13 }, /* Q */
        { 30, 17, 17, 30, 20, 18, 17 }, /* R */
        { 15, 16, 16, 14, 1, 1, 30 },   /* S */
        { 31, 4, 4, 4, 4, 4, 4 },       /* T */
        { 17, 17, 17, 17, 17, 17, 14 }, /* U */
        { 17, 17, 17, 17, 17, 10, 4 },  /* V */
        { 17, 17, 17, 21, 21, 21, 10 }, /* W */
        { 17, 17, 10, 4, 10, 17, 17 },  /* X */
        { 17, 17, 10, 4, 4, 4, 4 },     /* Y */
        { 31, 1, 2, 4, 8, 16, 31 },     /* Z */
    };
    static const uint8_t g_x[7] = { 0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11 };
    static const uint8_t g_colon[7] = { 0, 0, 4, 0, 0, 4, 0 };
    static const uint8_t g_plus[7] = { 0, 0, 4, 14, 4, 0, 0 };
    static const uint8_t g_lp[7] = { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 };
    static const uint8_t g_rp[7] = { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 };
    static const uint8_t g_sp[7] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= 'a' && c <= 'z' && c != 'x') return letters[c - 'a'];
    switch (c) {
    case '0': return g_0; case '1': return g_1; case '2': return g_2;
    case '3': return g_3; case '4': return g_4; case '5': return g_5;
    case '6': return g_6; case '7': return g_7; case '8': return g_8;
    case '9': return g_9; case ':': return g_colon; case '+': return g_plus;
    case 'x': return g_x; case '(': return g_lp;
    case ')': return g_rp; default: return g_sp;
    }
}

static int hud_update_texture(GLuint texture, const char *text, int fast_on, int rounded) {
    const int len = (int)strlen(text);
    const int pad_x = 5;
    const int pad_y = 4;
    int pill_w = pad_x * 2 + (len > 0 ? (len * 6 - 1) : 0);
    if (pill_w > HUD_TEX_W) pill_w = HUD_TEX_W;
    if (pill_w < 16) pill_w = 16;
    const int pill_h = HUD_PILL_H;

    memset(hud_rgba, 0, sizeof(hud_rgba));
    const uint32_t bg_col = 0xCC100C0Au;     /* RGBA8: dark translucent pill */
    const uint32_t border_col = 0x40FFFFFFu; /* subtle 1px border */
    const uint32_t shadow_col = 0xE6000000u; /* 1px drop shadow */
    const uint32_t fg_col = fast_on ? 0xFF64DCFFu : 0xFFFFFFFFu; /* gold (3x) or crisp white */

    for (int y = 0; y < pill_h; y++) {
        for (int x = 0; x < pill_w; x++) {
            const int edge_x = SDL_min(x, pill_w - 1 - x);
            const int edge_y = SDL_min(y, pill_h - 1 - y);
            int is_border = (edge_x == 0 || edge_y == 0);
            if (rounded) {
                /* Five-pixel corner radius, measured from each texel center. */
                const int dx = SDL_max(0, 9 - 2 * edge_x);
                const int dy = SDL_max(0, 9 - 2 * edge_y);
                const int distance = dx * dx + dy * dy;
                if (distance >= 100) continue;
                is_border |= distance >= 64;
            }
            hud_rgba[y * HUD_TEX_W + x] = is_border ? border_col : bg_col;
        }
    }

    int cx = pad_x;
    for (int i = 0; i < len && cx + 5 < pill_w - 1; i++) {
        const uint8_t *rows = hud_glyph_5x7(text[i]);
        for (int r = 0; r < 7; r++) {
            const uint8_t bits = rows[r];
            for (int col = 0; col < 5; col++) {
                if (bits & (0x10u >> col)) {
                    const int px = cx + col;
                    const int py = pad_y + r;
                    if (px + 1 < pill_w - 1 && py + 1 < pill_h - 1)
                        hud_rgba[(py + 1) * HUD_TEX_W + (px + 1)] = shadow_col;
                }
            }
        }
        for (int r = 0; r < 7; r++) {
            const uint8_t bits = rows[r];
            for (int col = 0; col < 5; col++) {
                if (bits & (0x10u >> col)) {
                    const int px = cx + col;
                    const int py = pad_y + r;
                    hud_rgba[py * HUD_TEX_W + px] = fg_col;
                }
            }
        }
        cx += 6;
    }

    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, texture);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, HUD_TEX_W, HUD_TEX_H,
                      GL_RGBA, GL_UNSIGNED_BYTE, hud_rgba);
    return pill_w;
}

static void draw_hud_pill(GLuint texture, int width, int x, int y, int scale, float opacity) {
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_CULL_FACE);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glViewport(x, y, width * scale, HUD_PILL_H * scale);
    p_glEnable(GL_BLEND);
    p_glBlendEquation(GL_FUNC_ADD);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glUseProgram(hud_prog);
    if (loc_hud_uv_rect >= 0) {
        p_glUniform4f(loc_hud_uv_rect, 0.0f, 0.0f,
                      (float)width / (float)HUD_TEX_W,
                      (float)HUD_PILL_H / (float)HUD_TEX_H);
    }
    if (loc_hud_opacity >= 0) p_glUniform1f(loc_hud_opacity, opacity);
    p_glBindVertexArray(vao);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, texture);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p_glDisable(GL_BLEND);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindVertexArray(0);
    p_glUseProgram(0);
}

static void draw_fps_overlay(int vp_x, int vp_y, int vp_w, int vp_h) {
    if (!fps_overlay_on || !hud_prog || !tex_hud || vp_w <= 0 || vp_h <= 0)
        return;

    const uint32_t now_ms = SDL_GetTicks();
    if (fps_window_start_ms == 0) {
        fps_window_start_ms = now_ms;
        fps_window_frames = 0;
    }
    fps_window_frames++;
    const uint32_t elapsed = now_ms - fps_window_start_ms;
    if (elapsed >= 300u) {
        fps_display_val = (int)((fps_window_frames * 1000u + elapsed / 2u) / elapsed);
        fps_window_start_ms = now_ms;
        fps_window_frames = 0;
    }

    char text[32];
    if (fps_fast_forward_on)
        snprintf(text, sizeof(text), "%d FPS (3x)", fps_display_val);
    else
        snprintf(text, sizeof(text), "%d FPS", fps_display_val);

    if (strcmp(text, hud_last_text) != 0) {
        strncpy(hud_last_text, text, sizeof(hud_last_text) - 1);
        hud_last_text[sizeof(hud_last_text) - 1] = '\0';
        hud_pill_w = hud_update_texture(tex_hud, hud_last_text, fps_fast_forward_on, 0);
    }

    if (hud_pill_w <= 0)
        return;

    const int scale = SDL_clamp(vp_h / 240, 1, 4);
    const int margin = 6 * scale;
    const int hx = vp_x + SDL_max(0, vp_w - hud_pill_w * scale - margin);
    const int hy = vp_y + SDL_max(0, vp_h - HUD_PILL_H * scale - margin);
    draw_hud_pill(tex_hud, hud_pill_w, hx, hy, scale, 1.0f);
}

void gl_present_toast(const char *text) {
    snprintf(toast_text, sizeof(toast_text), "%s", text);
    toast_pill_w = 0;
    toast_start_ms = SDL_GetTicks();
}

static void draw_toast(int vp_x, int vp_y, int vp_w, int vp_h) {
    if (!toast_text[0] || !tex_toast || !hud_prog || vp_w <= 0 || vp_h <= 0)
        return;

    const uint32_t elapsed = SDL_GetTicks() - toast_start_ms;
    if (elapsed >= TOAST_MS) {
        toast_text[0] = '\0';
        return;
    }
    if (!toast_pill_w)
        toast_pill_w = hud_update_texture(tex_toast, toast_text, 0, 1);

    const float fade = SDL_min(1.0f, (TOAST_MS - elapsed) / (float)TOAST_FADE_MS);
    const float opacity = fade * fade * (3.0f - 2.0f * fade);
    const int scale = SDL_clamp(SDL_min(vp_h / 240, vp_w / (toast_pill_w + 12)), 1, 4);
    const int margin_x = SDL_clamp(vp_w - toast_pill_w * scale, 0, 6 * scale);
    const int y = vp_y + SDL_max(0, vp_h - (HUD_PILL_H + 6) * scale);
    draw_hud_pill(tex_toast, toast_pill_w, vp_x + margin_x, y, scale, opacity);
}

/* Self-contained post-processing / lighting pass (drop-in target for future
 * .glsl overrides in ./mods/shaders/). Keeps multi-tap offsets clamped inside
 * u_uv_rect so neighboring PS1 VRAM pages and CLUTs never bleed in. */
static GLuint create_post_program(void) {
    static const char *post_vs_src =
        "#version 330 core\n"
        "uniform vec4 u_uv_rect;\n"
        "uniform vec2 u_uv_shift;\n"
        "out vec2 v_uv;\n"
        "out vec2 v_screen_uv;\n"
        "void main() {\n"
        "    vec2 base_uv = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
        "    vec2 pos = vec2(base_uv.x * 2.0 - 1.0, 1.0 - base_uv.y * 2.0);\n"
        "    v_screen_uv = base_uv;\n"
        "    v_uv = u_uv_rect.xy + base_uv * u_uv_rect.zw - u_uv_shift;\n"
        "    gl_Position = vec4(pos, 0.0, 1.0);\n"
        "}\n";
    static const char *post_fs_src =
        "#version 330 core\n"
        "uniform sampler2D u_tex;\n"
        "uniform vec4 u_uv_rect;\n"
        "uniform vec2 u_resolution;\n"
        "uniform float u_time;\n"
        "uniform int u_mode;\n"
        "uniform int u_sharp;\n"
        "in vec2 v_uv;\n"
        "in vec2 v_screen_uv;\n"
        "out vec4 o_color;\n"
        "\n"
        "vec3 sample_clamped(vec2 uv) {\n"
        "    vec2 half_px = 0.5 / vec2(textureSize(u_tex, 0));\n"
        "    vec2 lo = u_uv_rect.xy + half_px;\n"
        "    vec2 hi = max(lo, u_uv_rect.xy + u_uv_rect.zw - half_px);\n"
        "    return texture(u_tex, clamp(uv, lo, hi)).rgb;\n"
        "}\n"
        "\n"
        "vec3 sample_sharp(vec2 uv) {\n"
        "    if (u_sharp != 0) {\n"
        "        vec2 ts = vec2(textureSize(u_tex, 0));\n"
        "        vec2 p = uv * ts;\n"
        "        vec2 c = floor(p) + 0.5;\n"
        "        vec2 fw = max(fwidth(p), vec2(1e-5));\n"
        "        uv = (c + clamp((p - c) / fw, -0.5, 0.5)) / ts;\n"
        "    }\n"
        "    return sample_clamped(uv);\n"
        "}\n"
        "\n"
        "float luma(vec3 c) {\n"
        "    return dot(c, vec3(0.299, 0.587, 0.114));\n"
        "}\n"
        "\n"
        "vec3 bright_pass(vec3 c) {\n"
        "    float w = smoothstep(0.55, 0.98, luma(c));\n"
        "    return c * w;\n"
        "}\n"
        "\n"
        "void main() {\n"
        "    vec3 base = sample_sharp(v_uv);\n"
        "    if (u_mode == 0) {\n"
        "        o_color = vec4(base, 1.0);\n"
        "        return;\n"
        "    }\n"
        "\n"
        "    float aspect = u_resolution.x / max(u_resolution.y, 1.0);\n"
        "    vec2 step_uv = (u_uv_rect.zw / max(u_resolution, vec2(1.0))) * 2.5;\n"
        "\n"
        "    if (u_mode == 1) {\n"
        "        /* Mode 1: warm atmospheric bloom/glow + subtle vignette */\n"
        "        vec3 bloom = vec3(0.0);\n"
        "        vec2 d1 = step_uv;\n"
        "        vec2 d2 = step_uv * 2.1;\n"
        "        bloom += bright_pass(sample_clamped(v_uv + vec2( d1.x,  0.0)));\n"
        "        bloom += bright_pass(sample_clamped(v_uv + vec2(-d1.x,  0.0)));\n"
        "        bloom += bright_pass(sample_clamped(v_uv + vec2( 0.0,  d1.y)));\n"
        "        bloom += bright_pass(sample_clamped(v_uv + vec2( 0.0, -d1.y)));\n"
        "        bloom += 0.65 * bright_pass(sample_clamped(v_uv + vec2( d2.x,  d2.y)));\n"
        "        bloom += 0.65 * bright_pass(sample_clamped(v_uv + vec2(-d2.x,  d2.y)));\n"
        "        bloom += 0.65 * bright_pass(sample_clamped(v_uv + vec2( d2.x, -d2.y)));\n"
        "        bloom += 0.65 * bright_pass(sample_clamped(v_uv + vec2(-d2.x, -d2.y)));\n"
        "        bloom *= (1.0 / 6.6);\n"
        "\n"
        "        float pulse = 0.94 + 0.06 * sin(u_time * 1.4);\n"
        "        vec3 warm_bloom = bloom * vec3(1.12, 0.98, 0.78) * 0.42 * pulse;\n"
        "        vec3 graded = base * vec3(1.03, 1.00, 0.96) + warm_bloom;\n"
        "        /* Soft highlight roll-off */\n"
        "        graded = graded / (vec3(1.0) + max(graded - vec3(0.85), vec3(0.0)) * 0.65);\n"
        "\n"
        "        vec2 c = (v_screen_uv - 0.5) * vec2(aspect, 1.0);\n"
        "        float vig = 1.0 - smoothstep(0.45, 1.05, length(c)) * 0.24;\n"
        "        o_color = vec4(clamp(graded * vig, 0.0, 1.0), 1.0);\n"
        "        return;\n"
        "    }\n"
        "\n"
        "    if (u_mode == 2) {\n"
        "        /* Mode 2: PS1-style cool mist / contrast grade */\n"
        "        float drift = sin(u_time * 0.35 + v_screen_uv.y * 5.0) * 0.0012;\n"
        "        vec2 mstep = step_uv * vec2(1.8, 1.4);\n"
        "        vec3 mist = (\n"
        "            sample_clamped(v_uv + vec2( mstep.x + drift,  mstep.y)) +\n"
        "            sample_clamped(v_uv + vec2(-mstep.x + drift,  mstep.y)) +\n"
        "            sample_clamped(v_uv + vec2( mstep.x - drift, -mstep.y)) +\n"
        "            sample_clamped(v_uv + vec2(-mstep.x - drift, -mstep.y))\n"
        "        ) * 0.25;\n"
        "\n"
        "        /* Gentle S-curve contrast boost */\n"
        "        vec3 s = clamp(base, 0.0, 1.0);\n"
        "        vec3 curved = mix(s, s * s * (3.0 - 2.0 * s), 0.32);\n"
        "\n"
        "        float depth_hint = clamp(1.0 - v_screen_uv.y * 0.65, 0.0, 1.0);\n"
        "        vec3 cool_tint = mix(vec3(0.92, 0.96, 1.08), vec3(0.97, 1.00, 1.05), luma(curved));\n"
        "        vec3 haze = mix(mist, vec3(0.60, 0.68, 0.80), 0.28);\n"
        "        vec3 out_col = mix(curved * cool_tint, haze, 0.14 * (0.45 + 0.55 * depth_hint));\n"
        "\n"
        "        vec2 c = (v_screen_uv - 0.5) * vec2(aspect, 1.0);\n"
        "        float vig = 1.0 - smoothstep(0.50, 1.12, length(c)) * 0.18;\n"
        "        o_color = vec4(clamp(out_col * vig, 0.0, 1.0), 1.0);\n"
        "        return;\n"
        "    }\n"
        "\n"
        "    o_color = vec4(base, 1.0);\n"
        "}\n";
    return link_program(post_vs_src, post_fs_src);
}

static void init_texture_params(GLuint tex) {
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

int gl_present_init(SDL_Window *window) {
    gl_ctx = SDL_GL_CreateContext(window);
    if (!gl_ctx) {
        port_log("gl_present: SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return 0;
    }
    if (SDL_GL_SetSwapInterval(0) < 0)
        port_log("gl_present: swap interval 0 failed: %s\n", SDL_GetError());

    if (!load_gl_procs()) {
        SDL_GL_DeleteContext(gl_ctx);
        gl_ctx = NULL;
        return 0;
    }

    prog = create_quad_program();
    if (!prog) {
        SDL_GL_DeleteContext(gl_ctx);
        gl_ctx = NULL;
        return 0;
    }

    p_glUseProgram(prog);
    GLint loc = p_glGetUniformLocation(prog, "u_tex");
    if (loc >= 0) p_glUniform1i(loc, 0);
    loc_uv_rect = p_glGetUniformLocation(prog, "u_uv_rect");
    loc_uv_shift = p_glGetUniformLocation(prog, "u_uv_shift");
    loc_sharp = p_glGetUniformLocation(prog, "u_sharp");
    if (loc_uv_rect >= 0) p_glUniform4f(loc_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    if (loc_sharp >= 0) p_glUniform1i(loc_sharp, 0);

    present_start_ms = SDL_GetTicks();
    post_prog = create_post_program();
    if (post_prog) {
        p_glUseProgram(post_prog);
        GLint post_tex = p_glGetUniformLocation(post_prog, "u_tex");
        if (post_tex >= 0) p_glUniform1i(post_tex, 0);
        loc_post_uv_rect = p_glGetUniformLocation(post_prog, "u_uv_rect");
        loc_post_uv_shift = p_glGetUniformLocation(post_prog, "u_uv_shift");
        loc_post_resolution = p_glGetUniformLocation(post_prog, "u_resolution");
        loc_post_time = p_glGetUniformLocation(post_prog, "u_time");
        loc_post_mode = p_glGetUniformLocation(post_prog, "u_mode");
        loc_post_sharp = p_glGetUniformLocation(post_prog, "u_sharp");
        if (loc_post_uv_rect >= 0) p_glUniform4f(loc_post_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
        if (loc_post_mode >= 0) p_glUniform1i(loc_post_mode, 0);
        if (loc_post_sharp >= 0) p_glUniform1i(loc_post_sharp, 0);
    } else {
        port_log("gl_present: warning: post-pass shader unavailable, falling back to vanilla passthrough\n");
    }
    hud_prog = create_hud_program();
    if (hud_prog) {
        p_glUseProgram(hud_prog);
        GLint hud_tex = p_glGetUniformLocation(hud_prog, "u_tex");
        if (hud_tex >= 0) p_glUniform1i(hud_tex, 0);
        loc_hud_uv_rect = p_glGetUniformLocation(hud_prog, "u_uv_rect");
        loc_hud_opacity = p_glGetUniformLocation(hud_prog, "u_opacity");
        if (loc_hud_uv_rect >= 0) p_glUniform4f(loc_hud_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    }
    p_glUseProgram(prog);

    p_glGenVertexArrays(1, &vao);
    p_glGenTextures(1, &tex_vram);
    p_glGenTextures(1, &tex_rgba);
    p_glGenTextures(1, &tex_hud);
    p_glGenTextures(1, &tex_toast);
    init_texture_params(tex_vram);
    init_texture_params(tex_rgba);
    init_texture_params(tex_hud);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, HUD_TEX_W, HUD_TEX_H, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    init_texture_params(tex_toast);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, HUD_TEX_W, HUD_TEX_H, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    hud_last_text[0] = '\0';
    hud_pill_w = 0;
    fps_window_start_ms = 0;
    fps_window_frames = 0;
    fps_display_val = 0;

    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_BLEND);

    vram_tex_w = vram_tex_h = 0;
    vram_tex_rgb24 = -1;
    rgba_tex_w = rgba_tex_h = 0;
    return 1;
}

void gl_present_shutdown(void) {
    free(rgb24_stage);
    rgb24_stage = NULL;
    rgb24_cap = 0;

    if (gl_ctx) {
        if (tex_hud && p_glDeleteTextures) p_glDeleteTextures(1, &tex_hud);
        if (tex_toast && p_glDeleteTextures) p_glDeleteTextures(1, &tex_toast);
        if (tex_vram && p_glDeleteTextures) p_glDeleteTextures(1, &tex_vram);
        if (tex_rgba && p_glDeleteTextures) p_glDeleteTextures(1, &tex_rgba);
        if (vao && p_glDeleteVertexArrays) p_glDeleteVertexArrays(1, &vao);
        if (hud_prog && p_glDeleteProgram) p_glDeleteProgram(hud_prog);
        if (post_prog && p_glDeleteProgram) p_glDeleteProgram(post_prog);
        if (prog && p_glDeleteProgram) p_glDeleteProgram(prog);
        SDL_GL_DeleteContext(gl_ctx);
        gl_ctx = NULL;
    }
    tex_hud = tex_toast = tex_vram = tex_rgba = vao = hud_prog = post_prog = prog = 0;
    loc_uv_rect = loc_uv_shift = loc_sharp = loc_hud_uv_rect = loc_hud_opacity = -1;
    hud_last_text[0] = '\0';
    toast_text[0] = '\0';
    hud_pill_w = 0;
    fps_window_start_ms = 0;
    fps_window_frames = 0;
    fps_display_val = 0;
    loc_post_uv_rect = loc_post_uv_shift = loc_post_resolution = loc_post_time = loc_post_mode = loc_post_sharp = -1;
    present_start_ms = 0;
    vram_tex_w = vram_tex_h = 0;
    vram_tex_rgb24 = -1;
    rgba_tex_w = rgba_tex_h = 0;
}

void gl_present_set_overlay(void (*draw)(void)) {
    draw_overlay = draw;
}

void gl_present_request_screenshot(void) {
    screenshot_pending = 1;
}

static int save_screenshot(int w, int h) {
    if (w > INT_MAX / 4 || (size_t)h > SIZE_MAX / (size_t)w / 4) {
        port_log("screenshot: drawable is too large\n");
        return 0;
    }

    const size_t count = (size_t)w * h;
    uint32_t *pixels = malloc(count * sizeof(*pixels));
    if (!pixels) {
        port_log("screenshot: could not allocate pixel buffer\n");
        return 0;
    }

    /* Both GP0 backends use this GL back buffer for the final presentation. */
    GLint framebuffer, read_buffer, alignment;
    p_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &framebuffer);
    p_glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    p_glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    p_glReadBuffer(GL_BACK);
    p_glPixelStorei(GL_PACK_ALIGNMENT, 4);
    p_glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
    const GLenum error = p_glGetError();
    p_glPixelStorei(GL_PACK_ALIGNMENT, alignment);
    p_glReadBuffer((GLenum)read_buffer);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)framebuffer);
    if (error != GL_NO_ERROR) {
        port_log("screenshot: GL readback failed (0x%x)\n", (unsigned)error);
        free(pixels);
        return 0;
    }

    for (int y = 0; y < h / 2; y++) {
        uint32_t *top = pixels + (size_t)y * w;
        uint32_t *bottom = pixels + (size_t)(h - 1 - y) * w;
        for (int x = 0; x < w; x++) {
            const uint32_t pixel = top[x];
            top[x] = bottom[x];
            bottom[x] = pixel;
        }
    }
    for (size_t i = 0; i < count; i++) pixels[i] |= 0xff000000u;

    if (!CreateDirectoryA("./screenshots", NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        port_log("screenshot: could not create ./screenshots (Windows error %lu)\n",
                 (unsigned long)GetLastError());
        free(pixels);
        return 0;
    }

    SYSTEMTIME time;
    GetLocalTime(&time);
    char path[80];
    snprintf(path, sizeof(path), "./screenshots/ff9_%04u%02u%02u_%02u%02u%02u_%03u.png",
             (unsigned)time.wYear, (unsigned)time.wMonth, (unsigned)time.wDay,
             (unsigned)time.wHour, (unsigned)time.wMinute, (unsigned)time.wSecond,
             (unsigned)time.wMilliseconds);
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    int saved = 0;
    if (file == INVALID_HANDLE_VALUE) {
        port_log("screenshot: could not create %s (Windows error %lu)\n", path,
                 (unsigned long)GetLastError());
    } else {
        CloseHandle(file);
        saved = gl_backend_write_bgra_png(path, w, h, pixels);
        if (saved)
            port_log("screenshot: saved %s\n", path);
        else {
            DeleteFileA(path);
            port_log("screenshot: PNG encoding failed for %s\n", path);
        }
    }
    free(pixels);
    return saved;
}

static void draw_quad(SDL_Window *window, GLuint tex, int target_w, int target_h,
                      float u0, float v0, float uw, float vh, int shader_mode, int sharp,
                      float shift_u, float shift_v) {
    int dw = 0, dh = 0;
    SDL_GL_GetDrawableSize(window, &dw, &dh);
    if (dw <= 0 || dh <= 0) return;

    p_glViewport(0, 0, dw, dh);
    p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);

    int vp_x = 0, vp_y = 0, vp_w = dw, vp_h = dh;
    if (tex != 0 && target_w > 0 && target_h > 0) {
        if ((long long)dw * target_h >= (long long)dh * target_w) {
            vp_h = dh;
            vp_w = (int)((long long)dh * target_w / target_h);
        } else {
            vp_w = dw;
            vp_h = (int)((long long)dw * target_h / target_w);
        }
        vp_x = (dw - vp_w) / 2;
        vp_y = (dh - vp_h) / 2;

        p_glViewport(vp_x, vp_y, vp_w, vp_h);
        if (shader_mode > 0 && post_prog != 0) {
            p_glUseProgram(post_prog);
            if (loc_post_uv_rect >= 0) p_glUniform4f(loc_post_uv_rect, u0, v0, uw, vh);
            if (loc_post_uv_shift >= 0) p_glUniform2f(loc_post_uv_shift, shift_u, shift_v);
            if (loc_post_resolution >= 0) p_glUniform2f(loc_post_resolution, (float)vp_w, (float)vp_h);
            if (loc_post_time >= 0) {
                const float elapsed = (float)(SDL_GetTicks() - present_start_ms) * 0.001f;
                p_glUniform1f(loc_post_time, elapsed);
            }
            if (loc_post_mode >= 0) p_glUniform1i(loc_post_mode, shader_mode);
            if (loc_post_sharp >= 0) p_glUniform1i(loc_post_sharp, sharp ? 1 : 0);
        } else {
            p_glUseProgram(prog);
            if (loc_uv_rect >= 0) p_glUniform4f(loc_uv_rect, u0, v0, uw, vh);
            if (loc_uv_shift >= 0) p_glUniform2f(loc_uv_shift, shift_u, shift_v);
            if (loc_sharp >= 0) p_glUniform1i(loc_sharp, sharp ? 1 : 0);
        }
        p_glBindVertexArray(vao);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    draw_fps_overlay(vp_x, vp_y, vp_w, vp_h);

    if (screenshot_pending) {
        screenshot_pending = 0;
        gl_present_toast(save_screenshot(dw, dh) ? "Screenshot Saved" : "Screenshot Failed");
    }
    /* Draw every toast after readback, including one already active when F12 was pressed. */
    draw_toast(vp_x, vp_y, vp_w, vp_h);
    if (draw_overlay) draw_overlay();
    SDL_GL_SwapWindow(window);
}

void gl_present_set_fps_overlay(int on) {
    fps_overlay_on = on ? 1 : 0;
    if (fps_overlay_on) {
        fps_window_start_ms = SDL_GetTicks();
        fps_window_frames = 0;
        hud_last_text[0] = '\0';
    }
}

int gl_present_fps_overlay(void) {
    return fps_overlay_on;
}

void gl_present_set_fast_forward(int on) {
    fps_fast_forward_on = on ? 1 : 0;
}

void gl_present_set_high_dpi_ui(int on) {
    high_dpi_ui_on = on ? 1 : 0;
}

int gl_present_high_dpi_ui(void) {
    return high_dpi_ui_on;
}

void gl_present_vram(SDL_Window *window, const uint16_t *src, int stride_hw,
                     int w, int h, int is_rgb24, int target_w, int target_h) {
    if (!gl_ctx) return;
    if (!src || w <= 0 || h <= 0) {
        draw_quad(window, 0, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
        return;
    }

    const GLint filter = is_rgb24 ? GL_LINEAR : GL_NEAREST;
    p_glBindTexture(GL_TEXTURE_2D, tex_vram);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);

    if (!is_rgb24) {
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, stride_hw);
        if (w != vram_tex_w || h != vram_tex_h || vram_tex_rgb24 != 0) {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                           GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, src);
            vram_tex_w = w;
            vram_tex_h = h;
            vram_tex_rgb24 = 0;
        } else {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                              GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, src);
        }
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    } else {
        const size_t row_bytes = (size_t)w * 3u;
        const size_t need = row_bytes * (size_t)h;
        if (need > rgb24_cap) {
            uint8_t *nb = (uint8_t *)realloc(rgb24_stage, need);
            if (!nb) {
                draw_quad(window, 0, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
                return;
            }
            rgb24_stage = nb;
            rgb24_cap = need;
        }
        for (int y = 0; y < h; y++) {
            const uint8_t *srow = (const uint8_t *)(src + (size_t)y * (size_t)stride_hw);
            memcpy(rgb24_stage + (size_t)y * row_bytes, srow, row_bytes);
        }
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (w != vram_tex_w || h != vram_tex_h || vram_tex_rgb24 != 1) {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, w, h, 0,
                           GL_RGB, GL_UNSIGNED_BYTE, rgb24_stage);
            vram_tex_w = w;
            vram_tex_h = h;
            vram_tex_rgb24 = 1;
        } else {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                              GL_RGB, GL_UNSIGNED_BYTE, rgb24_stage);
        }
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }

    draw_quad(window, tex_vram, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
}

void gl_present_rgba(SDL_Window *window, const void *rgba,
                     int w, int h, int target_w, int target_h) {
    if (!gl_ctx) return;
    if (w <= 0 || h <= 0) {
        draw_quad(window, 0, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
        return;
    }

    if (rgba) {
        p_glBindTexture(GL_TEXTURE_2D, tex_rgba);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (w != rgba_tex_w || h != rgba_tex_h) {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                           GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            rgba_tex_w = w;
            rgba_tex_h = h;
        } else {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                              GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        }
    }

    if (rgba_tex_w > 0 && rgba_tex_h > 0)
        draw_quad(window, tex_rgba, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
    else
        draw_quad(window, 0, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
}

void gl_present_vram_subrect(SDL_Window *window, unsigned int gl_tex,
                             int tex_w, int tex_h,
                             int src_x, int src_y, int src_w, int src_h,
                             int target_w, int target_h, int linear,
                             int shader_mode, float shift_x, float shift_y) {
    if (!gl_ctx) return;
    if (!gl_tex || tex_w <= 0 || tex_h <= 0 || src_w <= 0 || src_h <= 0) {
        draw_quad(window, 0, target_w, target_h, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0.0f, 0.0f);
        return;
    }

    const int use_sharp = high_dpi_ui_on ? 1 : 0;
    const GLint filter = (use_sharp || linear || shift_x != 0.0f || shift_y != 0.0f)
        ? GL_LINEAR : GL_NEAREST;
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, (GLuint)gl_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);

    const float u0 = (float)src_x / (float)tex_w;
    const float v0 = (float)src_y / (float)tex_h;
    const float uw = (float)src_w / (float)tex_w;
    const float vh = (float)src_h / (float)tex_h;
    draw_quad(window, (GLuint)gl_tex, target_w, target_h, u0, v0, uw, vh, shader_mode, use_sharp,
              shift_x / (float)tex_w, shift_y / (float)tex_h);
}
