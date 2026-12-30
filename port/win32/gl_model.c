/* Self-contained glTF 2.0 binary (.glb) loader and OpenGL 3.3 Core renderer
 * for ./mods/models/%u.glb overrides (static meshes, skeletal skinning,
 * glTF animations, and optional ./mods/models/%u.json sidecars).
 * Loads GL entry points dynamically via SDL_GL_GetProcAddress and optional
 * embedded PNG/JPEG textures via dynamic ole32.dll + gdiplus.dll. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/glcorearb.h>
#include <SDL2/SDL.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_model.h"
#include "mod_worker.h"
#include "psx_runtime.h"

enum {
    MODEL_CACHE_SLOTS = 256,
    GL_MODEL_MAX_JOINTS = 64,
    GLB_MAGIC = 0x46546C67u,      /* "glTF" */
    GLB_CHUNK_JSON = 0x4E4F534Au, /* "JSON" */
    GLB_CHUNK_BIN = 0x004E4942u,  /* "BIN\0" */
    GLTF_BYTE_S8 = 5120,
    GLTF_BYTE_U8 = 5121,
    GLTF_SHORT_S16 = 5122,
    GLTF_USHORT = 5123,
    GLTF_UINT = 5125,
    GLTF_FLOAT = 5126,
    MAX_JSON_DEPTH = 64,
    GL_ANIM_MODE_GLTF = 0,
    GL_ANIM_MODE_FF9_BONES = 1,
    ANIM_PATH_T = 0,
    ANIM_PATH_R = 1,
    ANIM_PATH_S = 2
};

typedef struct {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
    float j0, j1, j2, j3;
    float w0, w1, w2, w3;
} GlModelVtx;

typedef struct {
    uint32_t first_index;
    uint32_t index_count;
    float base_color[4];
    GLuint tex;
    GLuint normal_tex;
    float normal_scale;
    GLuint emissive_tex;
    float emissive_factor[3];
    float emissive_strength;
    int tex_idx;
    int normal_tex_idx;
    int emissive_tex_idx;
    int skin_idx; /* -1 for unskinned static primitives */
} GlModelPrim;

typedef struct {
    int parent;
    int has_matrix;
    float rest_t[3];
    float rest_r[4];
    float rest_s[3];
    float rest_mat[16];
} GlModelNode;

typedef struct {
    int joint_nodes[GL_MODEL_MAX_JOINTS];
    float inv_bind[GL_MODEL_MAX_JOINTS][16];
    uint32_t joint_count;
} GlModelSkin;

typedef struct {
    int target_node;
    uint8_t path;    /* ANIM_PATH_T / R / S */
    uint8_t is_step; /* 1 = STEP, 0 = LINEAR */
    uint32_t key_count;
    float *times;
    float *values;
} GlAnimChannel;

typedef struct {
    char *name;
    float duration;
    GlAnimChannel *channels;
    uint32_t channel_count;
} GlAnimClip;

typedef struct {
    uint16_t ff9_anim_id;
    int clip_idx;
} GlAnimMapEntry;

typedef struct {
    uint16_t model_id;
    int8_t state; /* 0 = empty, 1 = loaded, 2 = loading (worker), -1 = miss/error */
    GLuint vao;
    GLuint vbo;
    GLuint ebo;
    GlModelPrim *prims;
    uint32_t prim_count;
    GLuint *owned_tex;
    uint32_t owned_tex_count;
    uint32_t vert_count;
    uint32_t tri_count;

    /* Skeleton & animations */
    GlModelNode *nodes;
    int *node_order;
    uint32_t node_count;
    GlModelSkin *skins;
    uint32_t skin_count;
    GlAnimClip *anims;
    uint32_t anim_count;

    /* Reusable evaluation scratch (allocated once if skin_count > 0) */
    float *eval_t;
    float *eval_r;
    float *eval_s;
    uint8_t *eval_anim_mask;
    float *eval_local;
    float *eval_global;

    /* Optional sidecar configuration */
    int has_sidecar;
    int anim_mode;
    float anim_speed;
    int loop;
    float sidecar_mat[16];
    float light_dir[3];
    float light_color[3];
    float ambient_color[3];
    uint8_t light_override_mask; /* bit 0: dir, bit 1: color, bit 2: ambient */
    GlAnimMapEntry *anim_map;
    uint32_t anim_map_count;
    int bone_map[GL_MODEL_MAX_JOINTS];
    uint32_t bone_map_count;

    /* Runtime animation playback state */
    int cur_clip;
    float cur_time;
    uint32_t last_tick_ms;
} GlModelSlot;

/* Minimal dynamic ole32 + GDI+ API for embedded GLB textures. */
typedef struct {
    HRESULT (WINAPI *QueryInterface)(void *self, const void *riid, void **ppv);
    ULONG (WINAPI *AddRef)(void *self);
    ULONG (WINAPI *Release)(void *self);
} ComVtbl;

typedef struct {
    const ComVtbl *vtbl;
} ComObj;

typedef struct {
    UINT32 GdiplusVersion;
    void *DebugEventCallback;
    BOOL SuppressBackgroundThread;
    BOOL SuppressExternalCodecs;
} GpStartupInputM;

typedef struct {
    INT X, Y, Width, Height;
} GpRectM;

typedef struct {
    UINT Width;
    UINT Height;
    INT Stride;
    INT PixelFormat;
    void *Scan0;
    UINT_PTR Reserved;
} GpBitmapDataM;

typedef HRESULT (WINAPI *PFN_CreateStreamOnHGlobal)(HGLOBAL, BOOL, void **);
typedef int (WINAPI *PFN_GdiplusStartup)(ULONG_PTR *, const GpStartupInputM *, void *);
typedef void (WINAPI *PFN_GdiplusShutdown)(ULONG_PTR);
typedef int (WINAPI *PFN_GdipCreateBitmapFromStream)(void *, void **);
typedef int (WINAPI *PFN_GdipGetImageWidth)(void *, UINT *);
typedef int (WINAPI *PFN_GdipGetImageHeight)(void *, UINT *);
typedef int (WINAPI *PFN_GdipBitmapLockBits)(void *, const GpRectM *, UINT, int, GpBitmapDataM *);
typedef int (WINAPI *PFN_GdipBitmapUnlockBits)(void *, GpBitmapDataM *);
typedef int (WINAPI *PFN_GdipDisposeImage)(void *);

static HMODULE ole32_dll;
static HMODULE gdiplus_dll;
static ULONG_PTR gdiplus_token;
static int img_api_state; /* 0 = untried, 1 = ready, -1 = unavailable */
static PFN_CreateStreamOnHGlobal p_CreateStreamOnHGlobal;
static PFN_GdiplusShutdown p_GdiplusShutdown;
static PFN_GdipCreateBitmapFromStream p_GdipCreateBitmapFromStream;
static PFN_GdipGetImageWidth p_GdipGetImageWidth;
static PFN_GdipGetImageHeight p_GdipGetImageHeight;
static PFN_GdipBitmapLockBits p_GdipBitmapLockBits;
static PFN_GdipBitmapUnlockBits p_GdipBitmapUnlockBits;
static PFN_GdipDisposeImage p_GdipDisposeImage;

/* Dynamically loaded OpenGL 3.3 Core entry points. */
static PFNGLGENVERTEXARRAYSPROC p_glGenVertexArrays;
static PFNGLDELETEVERTEXARRAYSPROC p_glDeleteVertexArrays;
static PFNGLBINDVERTEXARRAYPROC p_glBindVertexArray;
static PFNGLGENBUFFERSPROC p_glGenBuffers;
static PFNGLDELETEBUFFERSPROC p_glDeleteBuffers;
static PFNGLBINDBUFFERPROC p_glBindBuffer;
static PFNGLBUFFERDATAPROC p_glBufferData;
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
static PFNGLUNIFORM2FVPROC p_glUniform2fv;
static PFNGLUNIFORM3FPROC p_glUniform3f;
static PFNGLUNIFORM3FVPROC p_glUniform3fv;
static PFNGLUNIFORM4FPROC p_glUniform4f;
static PFNGLUNIFORMMATRIX4FVPROC p_glUniformMatrix4fv;

static PFNGLGENTEXTURESPROC p_glGenTextures;
static PFNGLDELETETEXTURESPROC p_glDeleteTextures;
static PFNGLACTIVETEXTUREPROC p_glActiveTexture;
static PFNGLBINDTEXTUREPROC p_glBindTexture;
static PFNGLTEXIMAGE2DPROC p_glTexImage2D;
static PFNGLTEXPARAMETERIPROC p_glTexParameteri;
static PFNGLPIXELSTOREIPROC p_glPixelStorei;
static PFNGLDRAWELEMENTSPROC p_glDrawElements;

typedef struct {
    float t[3];
    float q[4];
    float s[3];
} GlBoneTrs;

typedef struct {
    int valid;
    uint16_t model_id;
    const void *entity_key; /* ent->bones_raw (unique per instance) */
    uint8_t mode;
    uint16_t scene_id;
    uint8_t bone_count;
    uint16_t prev_anim_id;
    uint16_t prev_frame;
    uint32_t last_capture_tick;
    double last_tick_sec;
    double tick_dt_sec;
    uint32_t last_used;
    GlBoneTrs prev_world;
    GlBoneTrs curr_world;
    GlBoneTrs prev_bones[GL_SCENE_MAX_BONES];
    GlBoneTrs curr_bones[GL_SCENE_MAX_BONES];
} GlPoseCacheEntry;

typedef struct {
    int valid;
    uint8_t mode;
    uint16_t scene_id;
    uint32_t last_capture_tick;
    double last_tick_sec;
    double tick_dt_sec;
    double cur_now_sec;
    float cur_alpha;
} GlFrameClock;

static int gl_ready;
static int models_enabled = 1;
static int interp_enabled = 1;
static int forced_alpha_active = 0;
static float forced_alpha_val = 1.0f;
static int models_dir_exists;
static uint32_t loaded_count;
static GlModelSlot cache[MODEL_CACHE_SLOTS];
static GlPoseCacheEntry pose_cache[GL_SCENE_MAX_ENTITIES];
static uint32_t pose_lru_clock;
static GlFrameClock frame_clock;

static GLuint model_prog;
static GLint loc_view = -1;
static GLint loc_world = -1;
static GLint loc_proj = -1;
static GLint loc_has_skin = -1;
static GLint loc_bones = -1;
static GLint loc_base_color = -1;
static GLint loc_has_tex = -1;
static GLint loc_tex = -1;
static GLint loc_has_normal_map = -1;
static GLint loc_normal_tex = -1;
static GLint loc_normal_scale = -1;
static GLint loc_has_emissive_map = -1;
static GLint loc_emissive_tex = -1;
static GLint loc_emissive_factor = -1;
static GLint loc_emissive_strength = -1;
static GLint loc_light_dir = -1;
static GLint loc_light_color = -1;
static GLint loc_ambient_color = -1;
static GLint loc_cam_pos = -1;
static GLint loc_bg_light_count = -1;
static GLint loc_bg_light_pos = -1;
static GLint loc_bg_light_color = -1;
static GLint loc_bg_light_radius = -1;

static int bg_light_count;
static float bg_light_pos[GL_MODEL_MAX_BG_LIGHTS * 2];
static float bg_light_color[GL_MODEL_MAX_BG_LIGHTS * 3];
static float bg_light_radius[GL_MODEL_MAX_BG_LIGHTS];

/* Default lighting in FF9 Y-down world space (+Y down, -Y up):
 * calibrated near PS1 0x80 = 1.0 brightness so midtones stay faithful
 * without crushing dark materials. */
static const float DEFAULT_LIGHT_DIR[3]     = { 0.40f, -0.78f, -0.48f };
static const float DEFAULT_LIGHT_COLOR[3]   = { 0.36f,  0.34f,  0.30f };
static const float DEFAULT_AMBIENT_COLOR[3] = { 0.78f,  0.78f,  0.80f };

static int load_gl_sym(const char *name, void *dst) {
    void *sym = SDL_GL_GetProcAddress(name);
    if (!sym) {
        port_log("gl_model: missing OpenGL entry point %s\n", name);
        return 0;
    }
    memcpy(dst, &sym, sizeof(sym));
    return 1;
}

static int load_gl_procs(void) {
#define LOAD(fn) do { if (!load_gl_sym(#fn, &p_##fn)) return 0; } while (0)
    LOAD(glGenVertexArrays);
    LOAD(glDeleteVertexArrays);
    LOAD(glBindVertexArray);
    LOAD(glGenBuffers);
    LOAD(glDeleteBuffers);
    LOAD(glBindBuffer);
    LOAD(glBufferData);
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
    LOAD(glUniform2fv);
    LOAD(glUniform3f);
    LOAD(glUniform3fv);
    LOAD(glUniform4f);
    LOAD(glUniformMatrix4fv);

    LOAD(glGenTextures);
    LOAD(glDeleteTextures);
    LOAD(glActiveTexture);
    LOAD(glBindTexture);
    LOAD(glTexImage2D);
    LOAD(glTexParameteri);
    LOAD(glPixelStorei);
    LOAD(glDrawElements);
#undef LOAD
    return 1;
}

static int load_dll_sym(HMODULE dll, const char *name, void *dst) {
    FARPROC sym = GetProcAddress(dll, name);
    if (!sym) return 0;
    memcpy(dst, &sym, sizeof(sym));
    return 1;
}

static int ensure_img_api(void) {
    if (img_api_state != 0)
        return img_api_state > 0;
    ole32_dll = LoadLibraryA("ole32.dll");
    gdiplus_dll = LoadLibraryA("gdiplus.dll");
    if (!ole32_dll || !gdiplus_dll) {
        if (ole32_dll) { FreeLibrary(ole32_dll); ole32_dll = NULL; }
        if (gdiplus_dll) { FreeLibrary(gdiplus_dll); gdiplus_dll = NULL; }
        img_api_state = -1;
        return 0;
    }
    PFN_GdiplusStartup p_GdiplusStartup = NULL;
    if (!load_dll_sym(ole32_dll, "CreateStreamOnHGlobal", &p_CreateStreamOnHGlobal) ||
        !load_dll_sym(gdiplus_dll, "GdiplusStartup", &p_GdiplusStartup) ||
        !load_dll_sym(gdiplus_dll, "GdiplusShutdown", &p_GdiplusShutdown) ||
        !load_dll_sym(gdiplus_dll, "GdipCreateBitmapFromStream", &p_GdipCreateBitmapFromStream) ||
        !load_dll_sym(gdiplus_dll, "GdipGetImageWidth", &p_GdipGetImageWidth) ||
        !load_dll_sym(gdiplus_dll, "GdipGetImageHeight", &p_GdipGetImageHeight) ||
        !load_dll_sym(gdiplus_dll, "GdipBitmapLockBits", &p_GdipBitmapLockBits) ||
        !load_dll_sym(gdiplus_dll, "GdipBitmapUnlockBits", &p_GdipBitmapUnlockBits) ||
        !load_dll_sym(gdiplus_dll, "GdipDisposeImage", &p_GdipDisposeImage)) {
        FreeLibrary(gdiplus_dll);
        FreeLibrary(ole32_dll);
        gdiplus_dll = NULL;
        ole32_dll = NULL;
        img_api_state = -1;
        return 0;
    }
    GpStartupInputM in;
    memset(&in, 0, sizeof(in));
    in.GdiplusVersion = 1;
    if (p_GdiplusStartup(&gdiplus_token, &in, NULL) != 0) {
        FreeLibrary(gdiplus_dll);
        FreeLibrary(ole32_dll);
        gdiplus_dll = NULL;
        ole32_dll = NULL;
        img_api_state = -1;
        return 0;
    }
    img_api_state = 1;
    return 1;
}

static void shutdown_img_api(void) {
    if (img_api_state > 0 && p_GdiplusShutdown)
        p_GdiplusShutdown(gdiplus_token);
    if (gdiplus_dll) {
        FreeLibrary(gdiplus_dll);
        gdiplus_dll = NULL;
    }
    if (ole32_dll) {
        FreeLibrary(ole32_dll);
        ole32_dll = NULL;
    }
    gdiplus_token = 0;
    img_api_state = 0;
}

/* Mod worker thread: decode embedded PNG/JPEG bytes via ole32 + GDI+. No GL calls. */
static uint8_t *decode_embedded_image(const uint8_t *bytes, uint32_t len, int *out_w, int *out_h) {
    if (!bytes || len == 0 || !ensure_img_api())
        return NULL;

    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
    if (!hmem)
        return NULL;
    void *locked = GlobalLock(hmem);
    if (!locked) {
        GlobalFree(hmem);
        return NULL;
    }
    memcpy(locked, bytes, (size_t)len);
    GlobalUnlock(hmem);

    void *stream = NULL;
    if (p_CreateStreamOnHGlobal(hmem, TRUE, &stream) != 0 || !stream) {
        GlobalFree(hmem);
        return NULL;
    }

    void *bmp = NULL;
    const int st = p_GdipCreateBitmapFromStream(stream, &bmp);
    ((ComObj *)stream)->vtbl->Release(stream);
    if (st != 0 || !bmp)
        return NULL;

    UINT w = 0, h = 0;
    if (p_GdipGetImageWidth(bmp, &w) != 0 || p_GdipGetImageHeight(bmp, &h) != 0 ||
        w == 0 || h == 0 || w > 4096 || h > 4096) {
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    GpRectM rect = { 0, 0, (INT)w, (INT)h };
    GpBitmapDataM bd;
    memset(&bd, 0, sizeof(bd));
    if (p_GdipBitmapLockBits(bmp, &rect, 1u, 0x26200A, &bd) != 0 || !bd.Scan0) {
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) {
        p_GdipBitmapUnlockBits(bmp, &bd);
        p_GdipDisposeImage(bmp);
        return NULL;
    }

    for (UINT y = 0; y < h; y++) {
        const uint8_t *srow = (const uint8_t *)bd.Scan0 + (ptrdiff_t)y * (ptrdiff_t)bd.Stride;
        uint8_t *drow = rgba + (size_t)y * (size_t)w * 4u;
        for (UINT x = 0; x < w; x++) {
            drow[x * 4u + 0u] = srow[x * 4u + 2u];
            drow[x * 4u + 1u] = srow[x * 4u + 1u];
            drow[x * 4u + 2u] = srow[x * 4u + 0u];
            drow[x * 4u + 3u] = srow[x * 4u + 3u];
        }
    }

    p_GdipBitmapUnlockBits(bmp, &bd);
    p_GdipDisposeImage(bmp);
    if (out_w) *out_w = (int)w;
    if (out_h) *out_h = (int)h;
    return rgba;
}

/* Main thread: GL upload of a decoded embedded model texture. */
static GLuint upload_model_rgba(const uint8_t *rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0)
        return 0;
    GLuint tex = 0;
    p_glGenTextures(1, &tex);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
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
        port_log("gl_model: shader compile failed: %s\n", log);
        p_glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint create_model_program(void) {
    static const char *vs_src =
        "#version 330 core\n"
        "layout(location = 0) in vec3 a_pos;\n"
        "layout(location = 1) in vec3 a_norm;\n"
        "layout(location = 2) in vec2 a_uv;\n"
        "layout(location = 3) in vec4 a_joints;\n"
        "layout(location = 4) in vec4 a_weights;\n"
        "uniform mat4 u_view;\n"
        "uniform mat4 u_world;\n"
        "uniform vec4 u_proj;\n"
        "uniform int u_has_skin;\n"
        "uniform mat4 u_bones[64];\n"
        "out vec3 v_world_pos;\n"
        "out vec3 v_world_norm;\n"
        "out vec2 v_uv;\n"
        "out float v_cam_z;\n"
        "noperspective out vec2 v_screen_pos;\n"
        "void main() {\n"
        "    vec4 pos = vec4(a_pos, 1.0);\n"
        "    vec3 norm = a_norm;\n"
        "    if (u_has_skin != 0) {\n"
        "        vec4 w = max(a_weights, vec4(0.0));\n"
        "        float wsum = w.x + w.y + w.z + w.w;\n"
        "        if (wsum > 1e-5) {\n"
        "            w /= wsum;\n"
        "            ivec4 j = clamp(ivec4(a_joints + vec4(0.5)), ivec4(0), ivec4(63));\n"
        "            mat4 skin = w.x * u_bones[j.x]\n"
        "                      + w.y * u_bones[j.y]\n"
        "                      + w.z * u_bones[j.z]\n"
        "                      + w.w * u_bones[j.w];\n"
        "            pos = skin * pos;\n"
        "            norm = mat3(skin) * norm;\n"
        "        }\n"
        "    }\n"
        "    vec4 world_pos = u_world * pos;\n"
        "    vec3 world_norm = mat3(u_world) * norm;\n"
        "    vec4 cam_pos = u_view * world_pos;\n"
        "    float vz = cam_pos.z;\n"
        "    float cx = (u_proj.x / 512.0) * cam_pos.x + (u_proj.y / 512.0 - 1.0) * vz;\n"
        "    float cy = (u_proj.x / 256.0) * cam_pos.y + (u_proj.z / 256.0 - 1.0) * vz;\n"
        "    float zn = 16.0;\n"
        "    float zf = 65536.0;\n"
        "    float cz = ((zf + zn) / (zf - zn)) * vz - (2.0 * zf * zn) / (zf - zn);\n"
        "    gl_Position = vec4(cx, cy, cz, vz);\n"
        "    float inv_vz = (abs(vz) > 1e-4) ? (1.0 / vz) : 0.0;\n"
        "    v_screen_pos = vec2(cam_pos.x * u_proj.x * inv_vz + u_proj.y,\n"
        "                        cam_pos.y * u_proj.x * inv_vz + u_proj.z);\n"
        "    v_world_pos = world_pos.xyz;\n"
        "    v_world_norm = world_norm;\n"
        "    v_uv = a_uv;\n"
        "    v_cam_z = vz;\n"
        "}\n";
    static const char *fs_src =
        "#version 330 core\n"
        "uniform mat4 u_view;\n"
        "uniform vec4 u_base_color;\n"
        "uniform int u_has_tex;\n"
        "uniform sampler2D u_tex;\n"
        "uniform int u_has_normal_map;\n"
        "uniform sampler2D u_normal_tex;\n"
        "uniform float u_normal_scale;\n"
        "uniform int u_has_emissive_map;\n"
        "uniform sampler2D u_emissive_tex;\n"
        "uniform vec3 u_emissive_factor;\n"
        "uniform float u_emissive_strength;\n"
        "uniform vec3 u_light_dir;\n"
        "uniform vec3 u_light_color;\n"
        "uniform vec3 u_ambient_color;\n"
        "uniform vec3 u_cam_pos;\n"
        "uniform vec4 u_proj;\n"
        "uniform int u_bg_light_count;\n"
        "uniform vec2 u_bg_light_pos[8];\n"
        "uniform vec3 u_bg_light_color[8];\n"
        "uniform float u_bg_light_radius[8];\n"
        "in vec3 v_world_pos;\n"
        "in vec3 v_world_norm;\n"
        "in vec2 v_uv;\n"
        "in float v_cam_z;\n"
        "noperspective in vec2 v_screen_pos;\n"
        "out vec4 o_color;\n"
        "vec3 perturb_normal(vec3 N, vec3 p, vec2 uv, vec3 map_n) {\n"
        "    vec3 dp1 = dFdx(p);\n"
        "    vec3 dp2 = dFdy(p);\n"
        "    vec2 duv1 = dFdx(uv);\n"
        "    vec2 duv2 = dFdy(uv);\n"
        "    vec3 dp2perp = cross(dp2, N);\n"
        "    vec3 dp1perp = cross(N, dp1);\n"
        "    vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;\n"
        "    vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;\n"
        "    float invmax = max(dot(T, T), dot(B, B));\n"
        "    if (invmax < 1e-10) return N;\n"
        "    invmax = inversesqrt(invmax);\n"
        "    mat3 TBN = mat3(T * invmax, B * invmax, N);\n"
        "    return normalize(TBN * map_n);\n"
        "}\n"
        "void main() {\n"
        "    vec4 base = u_base_color;\n"
        "    if (u_has_tex != 0) {\n"
        "        base *= texture(u_tex, v_uv);\n"
        "    }\n"
        "    if (base.a < 0.1) discard;\n"
        "    gl_FragDepth = clamp((v_cam_z * 0.25 + u_proj.w) / 4112.0, 0.0, 1.0);\n"
        "    float nlen = length(v_world_norm);\n"
        "    vec3 N = (nlen > 1e-5) ? (v_world_norm / nlen) : vec3(0.0, -1.0, 0.0);\n"
        "    if (!gl_FrontFacing) N = -N;\n"
        "    if (u_has_normal_map != 0) {\n"
        "        vec3 map_n = texture(u_normal_tex, v_uv).xyz * 2.0 - 1.0;\n"
        "        map_n.xy *= u_normal_scale;\n"
        "        N = perturb_normal(N, v_world_pos, v_uv, map_n);\n"
        "    }\n"
        "    float llen = length(u_light_dir);\n"
        "    vec3 L = (llen > 1e-5) ? (u_light_dir / llen) : normalize(vec3(0.40, -0.78, -0.48));\n"
        "    vec3 vdir = u_cam_pos - v_world_pos;\n"
        "    float vlen = length(vdir);\n"
        "    vec3 V = (vlen > 1e-5) ? (vdir / vlen) : vec3(0.0, 0.0, -1.0);\n"
        "    float diffuse = dot(N, L) * 0.5 + 0.5;\n"
        "    float rim = pow(clamp(1.0 - max(dot(N, V), 0.0), 0.0, 1.0), 3.0) * 0.18;\n"
        "    vec3 rim_color = mix(u_ambient_color, u_light_color, 0.65);\n"
        "    vec3 lit = base.rgb * (u_ambient_color + u_light_color * diffuse)\n"
        "             + rim_color * rim * (0.35 + 0.65 * base.rgb);\n"
        "    if (u_bg_light_count > 0) {\n"
        "        vec3 Vn = mat3(u_view) * N;\n"
        "        float vn_len = length(Vn);\n"
        "        Vn = (vn_len > 1e-5) ? (Vn / vn_len) : vec3(0.0, 0.0, -1.0);\n"
        "        vec3 bg_bounce = vec3(0.0);\n"
        "        int nlights = min(u_bg_light_count, 8);\n"
        "        for (int i = 0; i < nlights; i++) {\n"
        "            float rad = u_bg_light_radius[i];\n"
        "            if (rad <= 0.0) continue;\n"
        "            vec2 to_l = u_bg_light_pos[i] - v_screen_pos;\n"
        "            float dist = length(to_l);\n"
        "            float atten = clamp(1.0 - dist / rad, 0.0, 1.0);\n"
        "            atten = atten * atten;\n"
        "            if (atten <= 0.0) continue;\n"
        "            vec3 ldir = normalize(vec3(to_l, -rad * 0.35));\n"
        "            float ndl = clamp(dot(Vn, ldir) * 0.5 + 0.5, 0.30, 1.0);\n"
        "            bg_bounce += u_bg_light_color[i] * (atten * ndl);\n"
        "        }\n"
        "        lit += bg_bounce * (0.20 + 0.80 * base.rgb);\n"
        "    }\n"
        "    vec3 emissive = u_emissive_factor * u_emissive_strength;\n"
        "    if (u_has_emissive_map != 0) {\n"
        "        vec3 em_srgb = max(texture(u_emissive_tex, v_uv).rgb, vec3(0.0));\n"
        "        emissive *= pow(em_srgb, vec3(2.2));\n"
        "    }\n"
        "    lit += emissive;\n"
        "    o_color = vec4(clamp(lit, 0.0, 1.0), 1.0);\n"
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
        port_log("gl_model: program link failed: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

/* ---- Minimal recursive-descent JSON DOM parser for glTF 2.0 & sidecars -- */

typedef enum {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} JType;

typedef struct JVal JVal;

typedef struct {
    char *key;
    JVal *val;
} JMember;

struct JVal {
    JType type;
    union {
        int b;
        double num;
        char *str;
        struct { JVal **items; size_t count; size_t cap; } arr;
        struct { JMember *items; size_t count; size_t cap; } obj;
    } u;
};

typedef struct {
    const char *p;
    const char *end;
    int depth;
} JParser;

static void jval_free(JVal *v) {
    if (!v) return;
    if (v->type == J_STR) {
        free(v->u.str);
    } else if (v->type == J_ARR) {
        for (size_t i = 0; i < v->u.arr.count; i++)
            jval_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == J_OBJ) {
        for (size_t i = 0; i < v->u.obj.count; i++) {
            free(v->u.obj.items[i].key);
            jval_free(v->u.obj.items[i].val);
        }
        free(v->u.obj.items);
    }
    free(v);
}

static void j_skip_ws(JParser *jp) {
    while (jp->p < jp->end) {
        const char c = *jp->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            jp->p++;
        else
            break;
    }
}

static char *j_parse_string(JParser *jp) {
    if (jp->p >= jp->end || *jp->p != '"')
        return NULL;
    jp->p++;
    size_t cap = 32, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    while (jp->p < jp->end) {
        char c = *jp->p++;
        if (c == '"') {
            buf[len] = '\0';
            return buf;
        }
        if (c == '\\') {
            if (jp->p >= jp->end) break;
            const char e = *jp->p++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u':
                if (jp->end - jp->p >= 4)
                    jp->p += 4;
                c = '?';
                break;
            default: c = e; break;
            }
        }
        if (len + 2 > cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        buf[len++] = c;
    }
    free(buf);
    return NULL;
}

static JVal *j_parse_value(JParser *jp) {
    if (jp->depth >= MAX_JSON_DEPTH)
        return NULL;
    j_skip_ws(jp);
    if (jp->p >= jp->end)
        return NULL;

    JVal *v = (JVal *)calloc(1, sizeof(JVal));
    if (!v) return NULL;

    const char c = *jp->p;
    if (c == 'n' && jp->end - jp->p >= 4 && !memcmp(jp->p, "null", 4)) {
        v->type = J_NULL;
        jp->p += 4;
        return v;
    }
    if (c == 't' && jp->end - jp->p >= 4 && !memcmp(jp->p, "true", 4)) {
        v->type = J_BOOL;
        v->u.b = 1;
        jp->p += 4;
        return v;
    }
    if (c == 'f' && jp->end - jp->p >= 5 && !memcmp(jp->p, "false", 5)) {
        v->type = J_BOOL;
        v->u.b = 0;
        jp->p += 5;
        return v;
    }
    if (c == '"') {
        v->type = J_STR;
        v->u.str = j_parse_string(jp);
        if (!v->u.str) { free(v); return NULL; }
        return v;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *num_end = NULL;
        v->type = J_NUM;
        v->u.num = strtod(jp->p, &num_end);
        if (num_end == jp->p || num_end > jp->end) {
            free(v);
            return NULL;
        }
        jp->p = num_end;
        return v;
    }
    if (c == '[') {
        v->type = J_ARR;
        jp->p++;
        jp->depth++;
        j_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ']') {
            jp->p++;
            jp->depth--;
            return v;
        }
        while (jp->p < jp->end) {
            JVal *item = j_parse_value(jp);
            if (!item) { jp->depth--; jval_free(v); return NULL; }
            if (v->u.arr.count == v->u.arr.cap) {
                size_t ncap = v->u.arr.cap ? v->u.arr.cap * 2 : 8;
                JVal **ni = (JVal **)realloc(v->u.arr.items, ncap * sizeof(JVal *));
                if (!ni) { jval_free(item); jp->depth--; jval_free(v); return NULL; }
                v->u.arr.items = ni;
                v->u.arr.cap = ncap;
            }
            v->u.arr.items[v->u.arr.count++] = item;
            j_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',') {
                jp->p++;
                continue;
            }
            if (jp->p < jp->end && *jp->p == ']') {
                jp->p++;
                jp->depth--;
                return v;
            }
            break;
        }
        jp->depth--;
        jval_free(v);
        return NULL;
    }
    if (c == '{') {
        v->type = J_OBJ;
        jp->p++;
        jp->depth++;
        j_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == '}') {
            jp->p++;
            jp->depth--;
            return v;
        }
        while (jp->p < jp->end) {
            j_skip_ws(jp);
            char *key = j_parse_string(jp);
            if (!key) { jp->depth--; jval_free(v); return NULL; }
            j_skip_ws(jp);
            if (jp->p >= jp->end || *jp->p != ':') {
                free(key);
                jp->depth--;
                jval_free(v);
                return NULL;
            }
            jp->p++;
            JVal *val = j_parse_value(jp);
            if (!val) {
                free(key);
                jp->depth--;
                jval_free(v);
                return NULL;
            }
            if (v->u.obj.count == v->u.obj.cap) {
                size_t ncap = v->u.obj.cap ? v->u.obj.cap * 2 : 8;
                JMember *nm = (JMember *)realloc(v->u.obj.items, ncap * sizeof(JMember));
                if (!nm) {
                    free(key);
                    jval_free(val);
                    jp->depth--;
                    jval_free(v);
                    return NULL;
                }
                v->u.obj.items = nm;
                v->u.obj.cap = ncap;
            }
            v->u.obj.items[v->u.obj.count].key = key;
            v->u.obj.items[v->u.obj.count].val = val;
            v->u.obj.count++;
            j_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',') {
                jp->p++;
                continue;
            }
            if (jp->p < jp->end && *jp->p == '}') {
                jp->p++;
                jp->depth--;
                return v;
            }
            break;
        }
        jp->depth--;
        jval_free(v);
        return NULL;
    }

    free(v);
    return NULL;
}

static const JVal *j_get(const JVal *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return NULL;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (!strcmp(obj->u.obj.items[i].key, key))
            return obj->u.obj.items[i].val;
    }
    return NULL;
}

static const JVal *j_at(const JVal *arr, size_t idx) {
    if (!arr || arr->type != J_ARR || idx >= arr->u.arr.count) return NULL;
    return arr->u.arr.items[idx];
}

static int j_int(const JVal *v, int def) {
    return (v && v->type == J_NUM) ? (int)v->u.num : def;
}

static double j_num(const JVal *v, double def) {
    return (v && v->type == J_NUM) ? v->u.num : def;
}

static int j_bool(const JVal *v, int def) {
    return (v && v->type == J_BOOL) ? v->u.b : def;
}

static const char *j_str(const JVal *v) {
    return (v && v->type == J_STR) ? v->u.str : NULL;
}

/* ---- Math helpers (column-major 4x4) ----------------------------------- */

static void mat4_identity(float m[16]) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_mul(const float a[16], const float b[16], float out[16]) {
    float r[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            r[col * 4 + row] =
                a[0 * 4 + row] * b[col * 4 + 0] +
                a[1 * 4 + row] * b[col * 4 + 1] +
                a[2 * 4 + row] * b[col * 4 + 2] +
                a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void mat4_from_trs(const float t[3], const float q[4], const float s[3], float m[16]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    m[0]  = (1.0f - 2.0f * (yy + zz)) * s[0];
    m[1]  = (2.0f * (xy + wz)) * s[0];
    m[2]  = (2.0f * (xz - wy)) * s[0];
    m[3]  = 0.0f;

    m[4]  = (2.0f * (xy - wz)) * s[1];
    m[5]  = (1.0f - 2.0f * (xx + zz)) * s[1];
    m[6]  = (2.0f * (yz + wx)) * s[1];
    m[7]  = 0.0f;

    m[8]  = (2.0f * (xz + wy)) * s[2];
    m[9]  = (2.0f * (yz - wx)) * s[2];
    m[10] = (1.0f - 2.0f * (xx + yy)) * s[2];
    m[11] = 0.0f;

    m[12] = t[0];
    m[13] = t[1];
    m[14] = t[2];
    m[15] = 1.0f;
}

static void mat4_from_euler_sidecar(const float offset[3], const float rot_deg[3],
                                    float scale, float out[16]) {
    const float deg2rad = 3.14159265358979323846f / 180.0f;
    const float rx = rot_deg[0] * deg2rad;
    const float ry = rot_deg[1] * deg2rad;
    const float rz = rot_deg[2] * deg2rad;
    const float cx = cosf(rx), sx = sinf(rx);
    const float cy = cosf(ry), sy = sinf(ry);
    const float cz = cosf(rz), sz = sinf(rz);

    /* R = Rz * Ry * Rx, scaled uniformly, translated by offset. */
    out[0]  = (cz * cy) * scale;
    out[1]  = (sz * cy) * scale;
    out[2]  = (-sy) * scale;
    out[3]  = 0.0f;

    out[4]  = (cz * sy * sx - sz * cx) * scale;
    out[5]  = (sz * sy * sx + cz * cx) * scale;
    out[6]  = (cy * sx) * scale;
    out[7]  = 0.0f;

    out[8]  = (cz * sy * cx + sz * sx) * scale;
    out[9]  = (sz * sy * cx - cz * sx) * scale;
    out[10] = (cy * cx) * scale;
    out[11] = 0.0f;

    out[12] = offset[0];
    out[13] = offset[1];
    out[14] = offset[2];
    out[15] = 1.0f;
}

static void quat_slerp(const float a[4], const float b_in[4], float t, float out[4]) {
    float b[4] = { b_in[0], b_in[1], b_in[2], b_in[3] };
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (dot < 0.0f) {
        dot = -dot;
        b[0] = -b[0]; b[1] = -b[1]; b[2] = -b[2]; b[3] = -b[3];
    }
    if (dot > 0.9995f) {
        for (int i = 0; i < 4; i++)
            out[i] = a[i] + t * (b[i] - a[i]);
    } else {
        if (dot > 1.0f) dot = 1.0f;
        const float theta = acosf(dot);
        const float sin_t = sinf(theta);
        const float w0 = sinf((1.0f - t) * theta) / sin_t;
        const float w1 = sinf(t * theta) / sin_t;
        for (int i = 0; i < 4; i++)
            out[i] = w0 * a[i] + w1 * b[i];
    }
    const float len = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
    if (len > 1e-6f) {
        out[0] /= len; out[1] /= len; out[2] /= len; out[3] /= len;
    } else {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    }
}

static void mat4_to_trs(const float m[16], float t[3], float q[4], float s[3]) {
    t[0] = m[12];
    t[1] = m[13];
    t[2] = m[14];

    float c0[3] = { m[0], m[1], m[2] };
    float c1[3] = { m[4], m[5], m[6] };
    float c2[3] = { m[8], m[9], m[10] };

    float sx = sqrtf(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
    float sy = sqrtf(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]);
    float sz = sqrtf(c2[0] * c2[0] + c2[1] * c2[1] + c2[2] * c2[2]);

    if (sx < 1e-6f || sy < 1e-6f || sz < 1e-6f) {
        s[0] = s[1] = s[2] = 1.0f;
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
        return;
    }

    c0[0] /= sx; c0[1] /= sx; c0[2] /= sx;
    c1[0] /= sy; c1[1] /= sy; c1[2] /= sy;
    c2[0] /= sz; c2[1] /= sz; c2[2] /= sz;

    const float det = c0[0] * (c1[1] * c2[2] - c1[2] * c2[1]) -
                      c1[0] * (c0[1] * c2[2] - c0[2] * c2[1]) +
                      c2[0] * (c0[1] * c1[2] - c0[2] * c1[1]);
    if (det < 0.0f) {
        sx = -sx;
        c0[0] = -c0[0]; c0[1] = -c0[1]; c0[2] = -c0[2];
    }

    s[0] = sx;
    s[1] = sy;
    s[2] = sz;

    const float r00 = c0[0], r10 = c0[1], r20 = c0[2];
    const float r01 = c1[0], r11 = c1[1], r21 = c1[2];
    const float r02 = c2[0], r12 = c2[1], r22 = c2[2];
    const float trace = r00 + r11 + r22;

    if (trace > 0.0f) {
        const float k = 0.5f / sqrtf(trace + 1.0f);
        q[3] = 0.25f / k;
        q[0] = (r21 - r12) * k;
        q[1] = (r02 - r20) * k;
        q[2] = (r10 - r01) * k;
    } else if (r00 > r11 && r00 > r22) {
        const float k = 2.0f * sqrtf(1.0f + r00 - r11 - r22);
        q[3] = (r21 - r12) / k;
        q[0] = 0.25f * k;
        q[1] = (r01 + r10) / k;
        q[2] = (r02 + r20) / k;
    } else if (r11 > r22) {
        const float k = 2.0f * sqrtf(1.0f + r11 - r00 - r22);
        q[3] = (r02 - r20) / k;
        q[0] = (r01 + r10) / k;
        q[1] = 0.25f * k;
        q[2] = (r12 + r21) / k;
    } else {
        const float k = 2.0f * sqrtf(1.0f + r22 - r00 - r11);
        q[3] = (r10 - r01) / k;
        q[0] = (r02 + r20) / k;
        q[1] = (r12 + r21) / k;
        q[2] = 0.25f * k;
    }

    const float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len > 1e-6f) {
        q[0] /= len; q[1] /= len; q[2] /= len; q[3] /= len;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }
}

static double now_seconds(void) {
    const Uint64 freq = SDL_GetPerformanceFrequency();
    if (freq == 0)
        return (double)SDL_GetTicks() * 0.001;
    return (double)SDL_GetPerformanceCounter() / (double)freq;
}

static double default_tick_dt(uint8_t mode) {
    return (mode == 2u) ? (1.0 / 15.0) : (1.0 / 30.0); /* GS_MODE_BATTLE=2, field=30fps */
}

static GlPoseCacheEntry *find_or_alloc_pose_entry(uint16_t model_id, const void *entity_key) {
    GlPoseCacheEntry *empty = NULL;
    GlPoseCacheEntry *lru = &pose_cache[0];
    for (int i = 0; i < GL_SCENE_MAX_ENTITIES; i++) {
        GlPoseCacheEntry *e = &pose_cache[i];
        if (e->valid && e->model_id == model_id && e->entity_key == entity_key) {
            e->last_used = ++pose_lru_clock;
            return e;
        }
        if (!e->valid && !empty)
            empty = e;
        if (e->last_used < lru->last_used)
            lru = e;
    }
    GlPoseCacheEntry *dst = empty ? empty : lru;
    memset(dst, 0, sizeof(*dst));
    dst->model_id = model_id;
    dst->entity_key = entity_key;
    dst->last_used = ++pose_lru_clock;
    return dst;
}

static int is_anim_discontinuous(const GlPoseCacheEntry *pe, const GlSceneCamera *cam,
                                 const GlEntityPose *ent, const GlBoneTrs *new_world,
                                 double dt) {
    if (!pe->valid) return 1;
    if (pe->mode != cam->mode || pe->scene_id != cam->scene_id) return 1;
    if (pe->bone_count != ent->bone_pos_count) return 1;
    if (dt < 0.0 || dt > 0.25) return 1;
    if (ent->anim_id != pe->prev_anim_id) return 1;
    if (ent->anim_id != 0xFFFFu) {
        const int df = (int)ent->anim_frame - (int)pe->prev_frame;
        const int normal_step = (df >= 0 && df <= 4);
        const int loop_wrap = (ent->anim_frame <= 2u && pe->prev_frame >= 4u);
        if (!normal_step && !loop_wrap)
            return 1;
    }
    const float dx = new_world->t[0] - pe->curr_world.t[0];
    const float dy = new_world->t[1] - pe->curr_world.t[1];
    const float dz = new_world->t[2] - pe->curr_world.t[2];
    const float max_step = (cam->mode == 2u) ? 1024.0f : 512.0f;
    if (dx * dx + dy * dy + dz * dz > max_step * max_step)
        return 1;
    return 0;
}

static void update_pose_cache(GlPoseCacheEntry *pe, const GlSceneCamera *cam,
                              const GlEntityPose *ent, uint32_t capture_tick,
                              double now_sec, float *out_alpha) {
    if (!pe->valid || capture_tick != pe->last_capture_tick) {
        GlBoneTrs new_world;
        mat4_to_trs(ent->world_mat, new_world.t, new_world.q, new_world.s);
        const double dt = pe->valid ? (now_sec - pe->last_tick_sec) : 0.0;
        const int snap = is_anim_discontinuous(pe, cam, ent, &new_world, dt);

        if (snap) {
            pe->curr_world = new_world;
            pe->prev_world = new_world;
            for (uint8_t b = 0; b < ent->bone_pos_count; b++) {
                mat4_to_trs(ent->bone_mats[b],
                            pe->curr_bones[b].t, pe->curr_bones[b].q, pe->curr_bones[b].s);
                pe->prev_bones[b] = pe->curr_bones[b];
            }
            pe->tick_dt_sec = default_tick_dt(cam->mode);
        } else {
            pe->prev_world = pe->curr_world;
            pe->curr_world = new_world;
            memcpy(pe->prev_bones, pe->curr_bones,
                   (size_t)ent->bone_pos_count * sizeof(GlBoneTrs));
            for (uint8_t b = 0; b < ent->bone_pos_count; b++) {
                mat4_to_trs(ent->bone_mats[b],
                            pe->curr_bones[b].t, pe->curr_bones[b].q, pe->curr_bones[b].s);
            }
            if (dt >= (1.0 / 75.0) && dt <= (1.0 / 6.0)) {
                pe->tick_dt_sec = (pe->tick_dt_sec > 0.0)
                    ? (pe->tick_dt_sec * 0.8 + dt * 0.2)
                    : dt;
            }
        }

        pe->valid = 1;
        pe->mode = cam->mode;
        pe->scene_id = cam->scene_id;
        pe->bone_count = ent->bone_pos_count;
        pe->prev_anim_id = ent->anim_id;
        pe->prev_frame = ent->anim_frame;
        pe->last_capture_tick = capture_tick;
        pe->last_tick_sec = now_sec;
    }

    const double elapsed = now_sec - pe->last_tick_sec;
    const double denom = (pe->tick_dt_sec > 1e-4) ? pe->tick_dt_sec : default_tick_dt(cam->mode);
    float alpha = (float)(elapsed / denom);
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    *out_alpha = alpha;
}

static void interp_trs_to_mat4(const GlBoneTrs *a, const GlBoneTrs *b,
                               float alpha, float out[16]) {
    float t[3], q[4], s[3];
    t[0] = a->t[0] + alpha * (b->t[0] - a->t[0]);
    t[1] = a->t[1] + alpha * (b->t[1] - a->t[1]);
    t[2] = a->t[2] + alpha * (b->t[2] - a->t[2]);
    quat_slerp(a->q, b->q, alpha, q);
    if (a->s[0] * b->s[0] < 0.0f) {
        s[0] = b->s[0]; s[1] = b->s[1]; s[2] = b->s[2];
    } else {
        s[0] = a->s[0] + alpha * (b->s[0] - a->s[0]);
        s[1] = a->s[1] + alpha * (b->s[1] - a->s[1]);
        s[2] = a->s[2] + alpha * (b->s[2] - a->s[2]);
    }
    mat4_from_trs(t, q, s, out);
}

static void normal_mat3_from_mat4(const float m[16], float n[9]) {
    const float a00 = m[0], a01 = m[4], a02 = m[8];
    const float a10 = m[1], a11 = m[5], a12 = m[9];
    const float a20 = m[2], a21 = m[6], a22 = m[10];

    n[0] = a11 * a22 - a12 * a21;
    n[3] = a12 * a20 - a10 * a22;
    n[6] = a10 * a21 - a11 * a20;

    n[1] = a02 * a21 - a01 * a22;
    n[4] = a00 * a22 - a02 * a20;
    n[7] = a01 * a20 - a00 * a21;

    n[2] = a01 * a12 - a02 * a11;
    n[5] = a02 * a10 - a00 * a12;
    n[8] = a00 * a11 - a01 * a10;

    const float det = a00 * n[0] + a01 * n[3] + a02 * n[6];
    if (det < 0.0f) {
        for (int i = 0; i < 9; i++)
            n[i] = -n[i];
    }
}

/* ---- GLB accessors & geometry builder ---------------------------------- */

typedef struct {
    uint8_t *rgba;
    int w, h;
    uint8_t tried;
} GlbCpuImage;

typedef struct {
    GlModelVtx *verts;
    uint32_t vert_count;
    uint32_t *indices;
    uint32_t idx_count;
    GlModelPrim *prims;
    uint32_t prim_count;
    GlbCpuImage *imgs;
    uint32_t img_count;
    GlModelNode *nodes;
    int *node_order;
    uint32_t node_count;
    GlModelSkin *skins;
    uint32_t skin_count;
    GlAnimClip *anims;
    uint32_t anim_count;
} GlbCpuModel;

typedef struct {
    const uint8_t *bin;
    uint32_t bin_len;
    const JVal *buffer_views;
    const JVal *accessors;
    const JVal *materials;
    const JVal *textures;
    const JVal *images;
    const JVal *meshes;
    const JVal *nodes;

    GlModelVtx *verts;
    uint32_t vert_count;
    uint32_t vert_cap;

    uint32_t *indices;
    uint32_t idx_count;
    uint32_t idx_cap;

    GlModelPrim *prims;
    uint32_t prim_count;
    uint32_t prim_cap;

    GlbCpuImage *img_cpu;
    uint32_t img_count;

    GlModelSkin *skins;
    uint32_t skin_count;
} GlbBuild;

static uint32_t component_size(int comp_type) {
    switch (comp_type) {
    case GLTF_BYTE_S8: case GLTF_BYTE_U8: return 1;
    case GLTF_SHORT_S16: case GLTF_USHORT: return 2;
    case GLTF_UINT: case GLTF_FLOAT: return 4;
    default: return 0;
    }
}

static uint32_t accessor_arity(const char *type_str) {
    if (!type_str) return 0;
    if (!strcmp(type_str, "SCALAR")) return 1;
    if (!strcmp(type_str, "VEC2")) return 2;
    if (!strcmp(type_str, "VEC3")) return 3;
    if (!strcmp(type_str, "VEC4")) return 4;
    if (!strcmp(type_str, "MAT4")) return 16;
    return 0;
}

typedef struct {
    const uint8_t *base;
    uint32_t count;
    uint32_t stride;
    int comp_type;
    uint32_t arity;
} AccView;

static int open_accessor(const GlbBuild *b, int acc_idx, AccView *out) {
    if (acc_idx < 0) return 0;
    const JVal *acc = j_at(b->accessors, (size_t)acc_idx);
    if (!acc) return 0;
    const int bv_idx = j_int(j_get(acc, "bufferView"), -1);
    const JVal *bv = (bv_idx >= 0) ? j_at(b->buffer_views, (size_t)bv_idx) : NULL;
    if (!bv) return 0;

    const int count_i = j_int(j_get(acc, "count"), 0);
    const int comp_type = j_int(j_get(acc, "componentType"), 0);
    const uint32_t arity = accessor_arity(j_str(j_get(acc, "type")));
    const uint32_t csz = component_size(comp_type);
    if (count_i <= 0 || arity == 0 || csz == 0)
        return 0;

    const int bv_off_i = j_int(j_get(bv, "byteOffset"), 0);
    const int bv_len_i = j_int(j_get(bv, "byteLength"), 0);
    const int acc_off_i = j_int(j_get(acc, "byteOffset"), 0);
    const int bv_stride_i = j_int(j_get(bv, "byteStride"), 0);
    if (bv_off_i < 0 || bv_len_i <= 0 || acc_off_i < 0 || bv_stride_i < 0)
        return 0;

    const uint32_t elem_sz = arity * csz;
    const uint32_t stride = bv_stride_i ? (uint32_t)bv_stride_i : elem_sz;
    if (stride < elem_sz)
        return 0;

    const uint64_t bv_off = (uint64_t)bv_off_i;
    const uint64_t bv_len = (uint64_t)bv_len_i;
    const uint64_t acc_off = (uint64_t)acc_off_i;
    const uint64_t count = (uint64_t)count_i;
    if (bv_off + bv_len > (uint64_t)b->bin_len)
        return 0;
    const uint64_t span = (count - 1u) * (uint64_t)stride + (uint64_t)elem_sz;
    if (acc_off + span > bv_len)
        return 0;

    out->base = b->bin + bv_off + acc_off;
    out->count = (uint32_t)count;
    out->stride = stride;
    out->comp_type = comp_type;
    out->arity = arity;
    return 1;
}

static float read_acc_float(const AccView *av, uint32_t i, uint32_t comp) {
    const uint8_t *p = av->base + (size_t)i * (size_t)av->stride + (size_t)comp * component_size(av->comp_type);
    if (av->comp_type == GLTF_FLOAT) {
        float f = 0.0f;
        memcpy(&f, p, 4);
        return f;
    }
    if (av->comp_type == GLTF_BYTE_U8)
        return (float)(*p) / 255.0f;
    if (av->comp_type == GLTF_BYTE_S8) {
        int8_t s = (int8_t)(*p);
        float f = (float)s / 127.0f;
        return (f < -1.0f) ? -1.0f : f;
    }
    if (av->comp_type == GLTF_USHORT) {
        uint16_t u = 0;
        memcpy(&u, p, 2);
        return (float)u / 65535.0f;
    }
    if (av->comp_type == GLTF_SHORT_S16) {
        int16_t s = 0;
        memcpy(&s, p, 2);
        float f = (float)s / 32767.0f;
        return (f < -1.0f) ? -1.0f : f;
    }
    return 0.0f;
}

static uint32_t read_acc_uint_comp(const AccView *av, uint32_t i, uint32_t comp) {
    const uint8_t *p = av->base + (size_t)i * (size_t)av->stride + (size_t)comp * component_size(av->comp_type);
    if (av->comp_type == GLTF_BYTE_U8)
        return (uint32_t)(*p);
    if (av->comp_type == GLTF_USHORT) {
        uint16_t u = 0;
        memcpy(&u, p, 2);
        return (uint32_t)u;
    }
    if (av->comp_type == GLTF_UINT) {
        uint32_t u = 0;
        memcpy(&u, p, 4);
        return u;
    }
    return 0;
}

static uint32_t read_acc_index(const AccView *av, uint32_t i) {
    return read_acc_uint_comp(av, i, 0);
}

static int load_gltf_tex_info(GlbBuild *b, const JVal *tex_info) {
    if (!tex_info || !b->img_cpu) return -1;
    const int tex_idx = j_int(j_get(tex_info, "index"), -1);
    const JVal *tex_obj = (tex_idx >= 0) ? j_at(b->textures, (size_t)tex_idx) : NULL;
    if (!tex_obj) return -1;
    const int img_idx = j_int(j_get(tex_obj, "source"), -1);
    if (img_idx < 0 || (uint32_t)img_idx >= b->img_count)
        return -1;

    if (!b->img_cpu[img_idx].tried) {
        b->img_cpu[img_idx].tried = 1;
        const JVal *img = j_at(b->images, (size_t)img_idx);
        const int bv_idx = j_int(j_get(img, "bufferView"), -1);
        const JVal *bv = (bv_idx >= 0) ? j_at(b->buffer_views, (size_t)bv_idx) : NULL;
        if (bv) {
            const int off_i = j_int(j_get(bv, "byteOffset"), 0);
            const int len_i = j_int(j_get(bv, "byteLength"), 0);
            if (off_i >= 0 && len_i > 0 && (uint64_t)off_i + (uint64_t)len_i <= (uint64_t)b->bin_len) {
                b->img_cpu[img_idx].rgba = decode_embedded_image(
                    b->bin + (size_t)off_i, (uint32_t)len_i,
                    &b->img_cpu[img_idx].w, &b->img_cpu[img_idx].h);
            }
        }
    }
    return b->img_cpu[img_idx].rgba ? img_idx : -1;
}

static void load_material_props(GlbBuild *b, int mat_idx, GlModelPrim *gp) {
    gp->base_color[0] = gp->base_color[1] = gp->base_color[2] = gp->base_color[3] = 1.0f;
    gp->tex = 0;
    gp->normal_tex = 0;
    gp->normal_scale = 1.0f;
    gp->emissive_tex = 0;
    gp->emissive_factor[0] = gp->emissive_factor[1] = gp->emissive_factor[2] = 0.0f;
    gp->emissive_strength = 1.0f;
    gp->tex_idx = -1;
    gp->normal_tex_idx = -1;
    gp->emissive_tex_idx = -1;

    if (mat_idx < 0) return;
    const JVal *mat = j_at(b->materials, (size_t)mat_idx);
    if (!mat) return;

    const JVal *pbr = j_get(mat, "pbrMetallicRoughness");
    if (pbr) {
        const JVal *bcf = j_get(pbr, "baseColorFactor");
        if (bcf && bcf->type == J_ARR && bcf->u.arr.count >= 4) {
            for (int i = 0; i < 4; i++)
                gp->base_color[i] = (float)j_num(bcf->u.arr.items[i], 1.0);
        }
        gp->tex_idx = load_gltf_tex_info(b, j_get(pbr, "baseColorTexture"));
    }

    const JVal *nt = j_get(mat, "normalTexture");
    if (nt) {
        gp->normal_tex_idx = load_gltf_tex_info(b, nt);
        gp->normal_scale = (float)j_num(j_get(nt, "scale"), 1.0);
    }

    const JVal *et = j_get(mat, "emissiveTexture");
    if (et) {
        gp->emissive_tex_idx = load_gltf_tex_info(b, et);
    }

    const JVal *ef = j_get(mat, "emissiveFactor");
    if (ef && ef->type == J_ARR && ef->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            gp->emissive_factor[i] = (float)j_num(ef->u.arr.items[i], 0.0);
    }

    const JVal *exts = j_get(mat, "extensions");
    const JVal *em_ext = exts ? j_get(exts, "KHR_materials_emissive_strength") : NULL;
    if (em_ext) {
        gp->emissive_strength = (float)j_num(j_get(em_ext, "emissiveStrength"), 1.0);
        if (gp->emissive_strength < 0.0f) gp->emissive_strength = 0.0f;
    }
}

static int ensure_verts(GlbBuild *b, uint32_t add) {
    if (b->vert_count + add <= b->vert_cap) return 1;
    uint32_t ncap = b->vert_cap ? b->vert_cap * 2u : 256u;
    while (ncap < b->vert_count + add) ncap *= 2u;
    GlModelVtx *nv = (GlModelVtx *)realloc(b->verts, (size_t)ncap * sizeof(GlModelVtx));
    if (!nv) return 0;
    b->verts = nv;
    b->vert_cap = ncap;
    return 1;
}

static int ensure_indices(GlbBuild *b, uint32_t add) {
    if (b->idx_count + add <= b->idx_cap) return 1;
    uint32_t ncap = b->idx_cap ? b->idx_cap * 2u : 512u;
    while (ncap < b->idx_count + add) ncap *= 2u;
    uint32_t *ni = (uint32_t *)realloc(b->indices, (size_t)ncap * sizeof(uint32_t));
    if (!ni) return 0;
    b->indices = ni;
    b->idx_cap = ncap;
    return 1;
}

static int ensure_prims(GlbBuild *b) {
    if (b->prim_count < b->prim_cap) return 1;
    uint32_t ncap = b->prim_cap ? b->prim_cap * 2u : 8u;
    GlModelPrim *np = (GlModelPrim *)realloc(b->prims, (size_t)ncap * sizeof(GlModelPrim));
    if (!np) return 0;
    b->prims = np;
    b->prim_cap = ncap;
    return 1;
}

static void append_mesh(GlbBuild *b, int mesh_idx, const float xf[16], int skin_idx) {
    const JVal *mesh = (mesh_idx >= 0) ? j_at(b->meshes, (size_t)mesh_idx) : NULL;
    const JVal *prims = j_get(mesh, "primitives");
    if (!prims || prims->type != J_ARR)
        return;

    float ident[16];
    mat4_identity(ident);

    for (size_t pi = 0; pi < prims->u.arr.count; pi++) {
        const JVal *prim = prims->u.arr.items[pi];
        const int mode = j_int(j_get(prim, "mode"), 4);
        if (mode != 4) /* TRIANGLES only */
            continue;

        const JVal *attrs = j_get(prim, "attributes");
        if (!attrs) continue;

        AccView pos_av;
        if (!open_accessor(b, j_int(j_get(attrs, "POSITION"), -1), &pos_av) ||
            pos_av.comp_type != GLTF_FLOAT || pos_av.arity != 3)
            continue;

        AccView norm_av;
        const int has_norm = open_accessor(b, j_int(j_get(attrs, "NORMAL"), -1), &norm_av) &&
                             norm_av.comp_type == GLTF_FLOAT && norm_av.arity == 3 &&
                             norm_av.count == pos_av.count;

        AccView uv_av;
        const int has_uv = open_accessor(b, j_int(j_get(attrs, "TEXCOORD_0"), -1), &uv_av) &&
                           uv_av.arity == 2 && uv_av.count == pos_av.count;

        AccView jnt_av, wgt_av;
        const int has_jnt = open_accessor(b, j_int(j_get(attrs, "JOINTS_0"), -1), &jnt_av) &&
                            jnt_av.arity == 4 && jnt_av.count == pos_av.count &&
                            (jnt_av.comp_type == GLTF_BYTE_U8 || jnt_av.comp_type == GLTF_USHORT);
        const int has_wgt = open_accessor(b, j_int(j_get(attrs, "WEIGHTS_0"), -1), &wgt_av) &&
                            wgt_av.arity == 4 && wgt_av.count == pos_av.count &&
                            (wgt_av.comp_type == GLTF_FLOAT || wgt_av.comp_type == GLTF_BYTE_U8 ||
                             wgt_av.comp_type == GLTF_USHORT);

        const int is_skinned = (skin_idx >= 0 && (uint32_t)skin_idx < b->skin_count &&
                                b->skins[skin_idx].joint_count > 0 && has_jnt && has_wgt);
        const uint32_t max_joint = is_skinned ? (b->skins[skin_idx].joint_count - 1u) : 0u;

        /* Per glTF 2.0 spec, skinned meshes ignore the mesh node's transform. */
        const float *use_xf = is_skinned ? ident : xf;
        float nmat[9];
        normal_mat3_from_mat4(use_xf, nmat);

        AccView idx_av;
        const int has_idx = open_accessor(b, j_int(j_get(prim, "indices"), -1), &idx_av) &&
                            idx_av.arity == 1 &&
                            (idx_av.comp_type == GLTF_BYTE_U8 ||
                             idx_av.comp_type == GLTF_USHORT ||
                             idx_av.comp_type == GLTF_UINT);

        const uint32_t raw_idx_count = has_idx ? idx_av.count : pos_av.count;
        const uint32_t tri_idx_count = (raw_idx_count / 3u) * 3u;
        if (tri_idx_count == 0)
            continue;

        const uint32_t base_v = b->vert_count;
        const uint32_t first_i = b->idx_count;
        if (!ensure_verts(b, pos_av.count) || !ensure_indices(b, tri_idx_count) || !ensure_prims(b))
            return;

        for (uint32_t v = 0; v < pos_av.count; v++) {
            const float lx = read_acc_float(&pos_av, v, 0);
            const float ly = read_acc_float(&pos_av, v, 1);
            const float lz = read_acc_float(&pos_av, v, 2);

            GlModelVtx *dst = &b->verts[base_v + v];
            dst->px = use_xf[0] * lx + use_xf[4] * ly + use_xf[8]  * lz + use_xf[12];
            dst->py = use_xf[1] * lx + use_xf[5] * ly + use_xf[9]  * lz + use_xf[13];
            dst->pz = use_xf[2] * lx + use_xf[6] * ly + use_xf[10] * lz + use_xf[14];

            if (has_norm) {
                const float lnx = read_acc_float(&norm_av, v, 0);
                const float lny = read_acc_float(&norm_av, v, 1);
                const float lnz = read_acc_float(&norm_av, v, 2);
                float wx = nmat[0] * lnx + nmat[3] * lny + nmat[6] * lnz;
                float wy = nmat[1] * lnx + nmat[4] * lny + nmat[7] * lnz;
                float wz = nmat[2] * lnx + nmat[5] * lny + nmat[8] * lnz;
                const float len = sqrtf(wx * wx + wy * wy + wz * wz);
                if (len > 1e-6f) {
                    wx /= len;
                    wy /= len;
                    wz /= len;
                }
                dst->nx = wx;
                dst->ny = wy;
                dst->nz = wz;
            } else {
                dst->nx = 0.0f;
                dst->ny = 0.0f;
                dst->nz = 0.0f;
            }

            if (has_uv) {
                dst->u = read_acc_float(&uv_av, v, 0);
                dst->v = read_acc_float(&uv_av, v, 1);
            } else {
                dst->u = 0.0f;
                dst->v = 0.0f;
            }

            if (is_skinned) {
                uint32_t j0 = read_acc_uint_comp(&jnt_av, v, 0);
                uint32_t j1 = read_acc_uint_comp(&jnt_av, v, 1);
                uint32_t j2 = read_acc_uint_comp(&jnt_av, v, 2);
                uint32_t j3 = read_acc_uint_comp(&jnt_av, v, 3);
                if (j0 > max_joint) j0 = 0;
                if (j1 > max_joint) j1 = 0;
                if (j2 > max_joint) j2 = 0;
                if (j3 > max_joint) j3 = 0;
                dst->j0 = (float)j0;
                dst->j1 = (float)j1;
                dst->j2 = (float)j2;
                dst->j3 = (float)j3;
                dst->w0 = read_acc_float(&wgt_av, v, 0);
                dst->w1 = read_acc_float(&wgt_av, v, 1);
                dst->w2 = read_acc_float(&wgt_av, v, 2);
                dst->w3 = read_acc_float(&wgt_av, v, 3);
            } else {
                dst->j0 = dst->j1 = dst->j2 = dst->j3 = 0.0f;
                dst->w0 = dst->w1 = dst->w2 = dst->w3 = 0.0f;
            }
        }

        uint32_t valid_indices = 0;
        for (uint32_t k = 0; k < tri_idx_count; k += 3u) {
            const uint32_t i0 = has_idx ? read_acc_index(&idx_av, k + 0u) : (k + 0u);
            const uint32_t i1 = has_idx ? read_acc_index(&idx_av, k + 1u) : (k + 1u);
            const uint32_t i2 = has_idx ? read_acc_index(&idx_av, k + 2u) : (k + 2u);
            if (i0 >= pos_av.count || i1 >= pos_av.count || i2 >= pos_av.count)
                continue;
            b->indices[first_i + valid_indices + 0u] = base_v + i0;
            b->indices[first_i + valid_indices + 1u] = base_v + i1;
            b->indices[first_i + valid_indices + 2u] = base_v + i2;
            valid_indices += 3u;

            if (!has_norm) {
                const GlModelVtx *p0 = &b->verts[base_v + i0];
                const GlModelVtx *p1 = &b->verts[base_v + i1];
                const GlModelVtx *p2 = &b->verts[base_v + i2];
                const float ex1 = p1->px - p0->px, ey1 = p1->py - p0->py, ez1 = p1->pz - p0->pz;
                const float ex2 = p2->px - p0->px, ey2 = p2->py - p0->py, ez2 = p2->pz - p0->pz;
                const float fnx = ey1 * ez2 - ez1 * ey2;
                const float fny = ez1 * ex2 - ex1 * ez2;
                const float fnz = ex1 * ey2 - ey1 * ex2;
                b->verts[base_v + i0].nx += fnx;
                b->verts[base_v + i0].ny += fny;
                b->verts[base_v + i0].nz += fnz;
                b->verts[base_v + i1].nx += fnx;
                b->verts[base_v + i1].ny += fny;
                b->verts[base_v + i1].nz += fnz;
                b->verts[base_v + i2].nx += fnx;
                b->verts[base_v + i2].ny += fny;
                b->verts[base_v + i2].nz += fnz;
            }
        }

        if (valid_indices == 0)
            continue;

        if (!has_norm) {
            for (uint32_t v = 0; v < pos_av.count; v++) {
                GlModelVtx *dst = &b->verts[base_v + v];
                const float len = sqrtf(dst->nx * dst->nx + dst->ny * dst->ny + dst->nz * dst->nz);
                if (len > 1e-6f) {
                    dst->nx /= len;
                    dst->ny /= len;
                    dst->nz /= len;
                } else {
                    dst->nx = 0.0f;
                    dst->ny = -1.0f;
                    dst->nz = 0.0f;
                }
            }
        }

        b->vert_count += pos_av.count;
        b->idx_count += valid_indices;

        GlModelPrim *gp = &b->prims[b->prim_count++];
        gp->first_index = first_i;
        gp->index_count = valid_indices;
        gp->skin_idx = is_skinned ? skin_idx : -1;
        const int mat_idx = j_int(j_get(prim, "material"), -1);
        load_material_props(b, mat_idx, gp);
    }
}

static void walk_node(GlbBuild *b, int node_idx, const float parent_xf[16], int depth) {
    if (depth > 32 || node_idx < 0) return;
    const JVal *node = j_at(b->nodes, (size_t)node_idx);
    if (!node) return;

    float local[16];
    const JVal *mat_arr = j_get(node, "matrix");
    if (mat_arr && mat_arr->type == J_ARR && mat_arr->u.arr.count == 16) {
        for (int i = 0; i < 16; i++)
            local[i] = (float)j_num(mat_arr->u.arr.items[i], (i % 5 == 0) ? 1.0 : 0.0);
    } else {
        float t[3] = { 0.0f, 0.0f, 0.0f };
        float q[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        float s[3] = { 1.0f, 1.0f, 1.0f };
        const JVal *tv = j_get(node, "translation");
        const JVal *rv = j_get(node, "rotation");
        const JVal *sv = j_get(node, "scale");
        if (tv && tv->type == J_ARR && tv->u.arr.count >= 3) {
            for (int i = 0; i < 3; i++) t[i] = (float)j_num(tv->u.arr.items[i], 0.0);
        }
        if (rv && rv->type == J_ARR && rv->u.arr.count >= 4) {
            for (int i = 0; i < 4; i++) q[i] = (float)j_num(rv->u.arr.items[i], i == 3 ? 1.0 : 0.0);
        }
        if (sv && sv->type == J_ARR && sv->u.arr.count >= 3) {
            for (int i = 0; i < 3; i++) s[i] = (float)j_num(sv->u.arr.items[i], 1.0);
        }
        mat4_from_trs(t, q, s, local);
    }

    float world[16];
    mat4_mul(parent_xf, local, world);

    const int mesh_idx = j_int(j_get(node, "mesh"), -1);
    const int skin_idx = j_int(j_get(node, "skin"), -1);
    if (mesh_idx >= 0)
        append_mesh(b, mesh_idx, world, skin_idx);

    const JVal *children = j_get(node, "children");
    if (children && children->type == J_ARR) {
        for (size_t i = 0; i < children->u.arr.count; i++)
            walk_node(b, j_int(children->u.arr.items[i], -1), world, depth + 1);
    }
}

/* ---- Skeleton (nodes, skins, animations) parsing ----------------------- */

static void topo_dfs(const JVal *nodes_arr, int idx, uint8_t *visited,
                     int *order, uint32_t *out_count, uint32_t node_count) {
    if (idx < 0 || (uint32_t)idx >= node_count || visited[idx])
        return;
    visited[idx] = 1;
    order[(*out_count)++] = idx;
    const JVal *node = j_at(nodes_arr, (size_t)idx);
    const JVal *ch = j_get(node, "children");
    if (ch && ch->type == J_ARR) {
        for (size_t i = 0; i < ch->u.arr.count; i++) {
            const int c = j_int(ch->u.arr.items[i], -1);
            topo_dfs(nodes_arr, c, visited, order, out_count, node_count);
        }
    }
}

static void parse_nodes(const JVal *nodes_arr, GlModelNode **out_nodes,
                        int **out_order, uint32_t *out_count) {
    *out_nodes = NULL;
    *out_order = NULL;
    *out_count = 0;
    if (!nodes_arr || nodes_arr->type != J_ARR || nodes_arr->u.arr.count == 0)
        return;

    const uint32_t n = (uint32_t)nodes_arr->u.arr.count;
    GlModelNode *nodes = (GlModelNode *)calloc(n, sizeof(GlModelNode));
    int *order = (int *)malloc((size_t)n * sizeof(int));
    uint8_t *visited = (uint8_t *)calloc(n, 1);
    if (!nodes || !order || !visited) {
        free(nodes);
        free(order);
        free(visited);
        return;
    }

    for (uint32_t i = 0; i < n; i++) {
        nodes[i].parent = -1;
        nodes[i].rest_r[3] = 1.0f;
        nodes[i].rest_s[0] = nodes[i].rest_s[1] = nodes[i].rest_s[2] = 1.0f;
        mat4_identity(nodes[i].rest_mat);
    }

    for (uint32_t i = 0; i < n; i++) {
        const JVal *nd = nodes_arr->u.arr.items[i];
        const JVal *mat_arr = j_get(nd, "matrix");
        if (mat_arr && mat_arr->type == J_ARR && mat_arr->u.arr.count == 16) {
            nodes[i].has_matrix = 1;
            for (int k = 0; k < 16; k++)
                nodes[i].rest_mat[k] = (float)j_num(mat_arr->u.arr.items[k], (k % 5 == 0) ? 1.0 : 0.0);
        } else {
            const JVal *tv = j_get(nd, "translation");
            const JVal *rv = j_get(nd, "rotation");
            const JVal *sv = j_get(nd, "scale");
            if (tv && tv->type == J_ARR && tv->u.arr.count >= 3) {
                for (int k = 0; k < 3; k++) nodes[i].rest_t[k] = (float)j_num(tv->u.arr.items[k], 0.0);
            }
            if (rv && rv->type == J_ARR && rv->u.arr.count >= 4) {
                for (int k = 0; k < 4; k++) nodes[i].rest_r[k] = (float)j_num(rv->u.arr.items[k], k == 3 ? 1.0 : 0.0);
            }
            if (sv && sv->type == J_ARR && sv->u.arr.count >= 3) {
                for (int k = 0; k < 3; k++) nodes[i].rest_s[k] = (float)j_num(sv->u.arr.items[k], 1.0);
            }
            mat4_from_trs(nodes[i].rest_t, nodes[i].rest_r, nodes[i].rest_s, nodes[i].rest_mat);
        }
        const JVal *ch = j_get(nd, "children");
        if (ch && ch->type == J_ARR) {
            for (size_t k = 0; k < ch->u.arr.count; k++) {
                const int c = j_int(ch->u.arr.items[k], -1);
                if (c >= 0 && (uint32_t)c < n && c != (int)i)
                    nodes[c].parent = (int)i;
            }
        }
    }

    uint32_t ord_cnt = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (nodes[i].parent < 0)
            topo_dfs(nodes_arr, (int)i, visited, order, &ord_cnt, n);
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!visited[i])
            topo_dfs(nodes_arr, (int)i, visited, order, &ord_cnt, n);
    }
    free(visited);

    *out_nodes = nodes;
    *out_order = order;
    *out_count = n;
}

static void parse_skins(const GlbBuild *b, const JVal *skins_arr, uint32_t node_count,
                        GlModelSkin **out_skins, uint32_t *out_count) {
    *out_skins = NULL;
    *out_count = 0;
    if (!skins_arr || skins_arr->type != J_ARR || skins_arr->u.arr.count == 0 || node_count == 0)
        return;

    const uint32_t n = (uint32_t)skins_arr->u.arr.count;
    GlModelSkin *skins = (GlModelSkin *)calloc(n, sizeof(GlModelSkin));
    if (!skins) return;

    for (uint32_t si = 0; si < n; si++) {
        const JVal *sk = skins_arr->u.arr.items[si];
        const JVal *jarr = j_get(sk, "joints");
        if (!jarr || jarr->type != J_ARR)
            continue;
        uint32_t jc = (uint32_t)jarr->u.arr.count;
        if (jc > GL_MODEL_MAX_JOINTS)
            jc = GL_MODEL_MAX_JOINTS;

        AccView ibm_av;
        const int has_ibm = open_accessor(b, j_int(j_get(sk, "inverseBindMatrices"), -1), &ibm_av) &&
                            ibm_av.comp_type == GLTF_FLOAT && ibm_av.arity == 16 &&
                            ibm_av.count >= jc;

        for (uint32_t j = 0; j < jc; j++) {
            int jn = j_int(jarr->u.arr.items[j], -1);
            if (jn < 0 || (uint32_t)jn >= node_count)
                jn = -1;
            skins[si].joint_nodes[j] = jn;
            if (has_ibm) {
                for (uint32_t c = 0; c < 16u; c++)
                    skins[si].inv_bind[j][c] = read_acc_float(&ibm_av, j, c);
            } else {
                mat4_identity(skins[si].inv_bind[j]);
            }
        }
        skins[si].joint_count = jc;
    }

    *out_skins = skins;
    *out_count = n;
}

static void parse_animations(const GlbBuild *b, const JVal *anims_arr, uint32_t node_count,
                             GlAnimClip **out_anims, uint32_t *out_count) {
    *out_anims = NULL;
    *out_count = 0;
    if (!anims_arr || anims_arr->type != J_ARR || anims_arr->u.arr.count == 0 || node_count == 0)
        return;

    const uint32_t n = (uint32_t)anims_arr->u.arr.count;
    GlAnimClip *clips = (GlAnimClip *)calloc(n, sizeof(GlAnimClip));
    if (!clips) return;

    for (uint32_t ai = 0; ai < n; ai++) {
        const JVal *an = anims_arr->u.arr.items[ai];
        const char *name = j_str(j_get(an, "name"));
        if (name) {
            const size_t slen = strlen(name) + 1u;
            clips[ai].name = (char *)malloc(slen);
            if (clips[ai].name) memcpy(clips[ai].name, name, slen);
        }

        const JVal *samplers = j_get(an, "samplers");
        const JVal *channels = j_get(an, "channels");
        if (!samplers || samplers->type != J_ARR || !channels || channels->type != J_ARR)
            continue;

        const uint32_t ch_cap = (uint32_t)channels->u.arr.count;
        GlAnimChannel *ch_list = (GlAnimChannel *)calloc(ch_cap, sizeof(GlAnimChannel));
        if (!ch_list) continue;

        uint32_t ch_out = 0;
        for (uint32_t ci = 0; ci < ch_cap; ci++) {
            const JVal *ch = channels->u.arr.items[ci];
            const JVal *tgt = j_get(ch, "target");
            const int node_idx = j_int(j_get(tgt, "node"), -1);
            const char *path_str = j_str(j_get(tgt, "path"));
            const int samp_idx = j_int(j_get(ch, "sampler"), -1);
            if (node_idx < 0 || (uint32_t)node_idx >= node_count || !path_str || samp_idx < 0)
                continue;

            uint8_t path = 0;
            uint32_t comps = 0;
            if (!strcmp(path_str, "translation")) { path = ANIM_PATH_T; comps = 3; }
            else if (!strcmp(path_str, "rotation")) { path = ANIM_PATH_R; comps = 4; }
            else if (!strcmp(path_str, "scale")) { path = ANIM_PATH_S; comps = 3; }
            else continue;

            const JVal *samp = j_at(samplers, (size_t)samp_idx);
            if (!samp) continue;
            const char *interp = j_str(j_get(samp, "interpolation"));
            const int is_step = (interp && !strcmp(interp, "STEP")) ? 1 : 0;
            const int is_cubic = (interp && !strcmp(interp, "CUBICSPLINE")) ? 1 : 0;

            AccView in_av, out_av;
            if (!open_accessor(b, j_int(j_get(samp, "input"), -1), &in_av) ||
                in_av.comp_type != GLTF_FLOAT || in_av.arity != 1 || in_av.count == 0)
                continue;
            if (!open_accessor(b, j_int(j_get(samp, "output"), -1), &out_av) ||
                out_av.arity != comps)
                continue;

            const uint32_t kc = in_av.count;
            const uint32_t needed_out = is_cubic ? (kc * 3u) : kc;
            if (out_av.count < needed_out)
                continue;

            float *times = (float *)malloc((size_t)kc * sizeof(float));
            float *values = (float *)malloc((size_t)kc * (size_t)comps * sizeof(float));
            if (!times || !values) {
                free(times);
                free(values);
                continue;
            }

            for (uint32_t k = 0; k < kc; k++) {
                times[k] = read_acc_float(&in_av, k, 0);
                const uint32_t ok = is_cubic ? (k * 3u + 1u) : k;
                for (uint32_t c = 0; c < comps; c++)
                    values[k * comps + c] = read_acc_float(&out_av, ok, c);
            }
            if (times[kc - 1u] > clips[ai].duration)
                clips[ai].duration = times[kc - 1u];

            ch_list[ch_out].target_node = node_idx;
            ch_list[ch_out].path = path;
            ch_list[ch_out].is_step = (uint8_t)is_step;
            ch_list[ch_out].key_count = kc;
            ch_list[ch_out].times = times;
            ch_list[ch_out].values = values;
            ch_out++;
        }

        clips[ai].channels = ch_list;
        clips[ai].channel_count = ch_out;
    }

    *out_anims = clips;
    *out_count = n;
}

/* ---- Optional ./mods/models/<id>.json sidecar -------------------------- */

static void load_model_sidecar(uint16_t model_id, GlModelSlot *slot) {
    slot->has_sidecar = 0;
    slot->anim_mode = GL_ANIM_MODE_GLTF;
    slot->anim_speed = 1.0f;
    slot->loop = 1;
    mat4_identity(slot->sidecar_mat);
    memcpy(slot->light_dir, DEFAULT_LIGHT_DIR, sizeof(slot->light_dir));
    memcpy(slot->light_color, DEFAULT_LIGHT_COLOR, sizeof(slot->light_color));
    memcpy(slot->ambient_color, DEFAULT_AMBIENT_COLOR, sizeof(slot->ambient_color));
    slot->light_override_mask = 0;
    slot->anim_map = NULL;
    slot->anim_map_count = 0;
    slot->bone_map_count = 0;

    char jpath[260];
    int n = snprintf(jpath, sizeof(jpath), "./mods/models/%u.json", (unsigned)model_id);
    if (n <= 0 || (size_t)n >= sizeof(jpath))
        return;

    DWORD attr = GetFileAttributesA(jpath);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return;

    FILE *fp = fopen(jpath, "rb");
    if (!fp) return;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return; }
    const long fsize_l = ftell(fp);
    if (fsize_l <= 0 || fsize_l > 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }
    const size_t fsize = (size_t)fsize_l;
    char *buf = (char *)malloc(fsize + 1u);
    if (!buf) { fclose(fp); return; }
    if (fread(buf, 1, fsize, fp) != fsize) {
        free(buf);
        fclose(fp);
        return;
    }
    fclose(fp);
    buf[fsize] = '\0';

    JParser jp = { buf, buf + fsize, 0 };
    JVal *root = j_parse_value(&jp);
    free(buf);
    if (!root || root->type != J_OBJ) {
        jval_free(root);
        return;
    }

    const float scale = (float)j_num(j_get(root, "scale"), 1.0);
    float offset[3] = { 0.0f, 0.0f, 0.0f };
    float rot_deg[3] = { 0.0f, 0.0f, 0.0f };

    const JVal *off_arr = j_get(root, "offset");
    if (off_arr && off_arr->type == J_ARR && off_arr->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            offset[i] = (float)j_num(off_arr->u.arr.items[i], 0.0);
    }
    const JVal *rot_arr = j_get(root, "rot");
    if (rot_arr && rot_arr->type == J_ARR && rot_arr->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            rot_deg[i] = (float)j_num(rot_arr->u.arr.items[i], 0.0);
    }
    mat4_from_euler_sidecar(offset, rot_deg, scale, slot->sidecar_mat);

    const JVal *ldir_arr = j_get(root, "light_dir");
    if (ldir_arr && ldir_arr->type == J_ARR && ldir_arr->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            slot->light_dir[i] = (float)j_num(ldir_arr->u.arr.items[i], DEFAULT_LIGHT_DIR[i]);
        slot->light_override_mask |= 1u;
    }
    const JVal *lcol_arr = j_get(root, "light_color");
    if (lcol_arr && lcol_arr->type == J_ARR && lcol_arr->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            slot->light_color[i] = (float)j_num(lcol_arr->u.arr.items[i], DEFAULT_LIGHT_COLOR[i]);
        slot->light_override_mask |= 2u;
    }
    const JVal *acol_arr = j_get(root, "ambient_color");
    if (acol_arr && acol_arr->type == J_ARR && acol_arr->u.arr.count >= 3) {
        for (int i = 0; i < 3; i++)
            slot->ambient_color[i] = (float)j_num(acol_arr->u.arr.items[i], DEFAULT_AMBIENT_COLOR[i]);
        slot->light_override_mask |= 4u;
    }

    const char *mode_str = j_str(j_get(root, "anim_mode"));
    if (mode_str && !strcmp(mode_str, "ff9_bones"))
        slot->anim_mode = GL_ANIM_MODE_FF9_BONES;
    else
        slot->anim_mode = GL_ANIM_MODE_GLTF;

    slot->anim_speed = (float)j_num(j_get(root, "anim_speed"), 1.0);
    slot->loop = j_bool(j_get(root, "loop"), 1);

    const JVal *amap = j_get(root, "anim_map");
    if (amap && amap->type == J_OBJ && amap->u.obj.count > 0 && slot->anim_count > 0) {
        GlAnimMapEntry *entries = (GlAnimMapEntry *)calloc(amap->u.obj.count, sizeof(GlAnimMapEntry));
        if (entries) {
            uint32_t mcnt = 0;
            for (size_t i = 0; i < amap->u.obj.count; i++) {
                const char *kstr = amap->u.obj.items[i].key;
                const JVal *val = amap->u.obj.items[i].val;
                char *endp = NULL;
                unsigned long ff9_id = strtoul(kstr, &endp, 10);
                if (endp == kstr || ff9_id > 0xFFFFul)
                    continue;
                int clip_idx = -1;
                if (val && val->type == J_NUM) {
                    const int idx = (int)val->u.num;
                    if (idx >= 0 && (uint32_t)idx < slot->anim_count)
                        clip_idx = idx;
                } else if (val && val->type == J_STR && val->u.str) {
                    for (uint32_t a = 0; a < slot->anim_count; a++) {
                        if (slot->anims[a].name && !strcmp(slot->anims[a].name, val->u.str)) {
                            clip_idx = (int)a;
                            break;
                        }
                    }
                }
                if (clip_idx >= 0) {
                    entries[mcnt].ff9_anim_id = (uint16_t)ff9_id;
                    entries[mcnt].clip_idx = clip_idx;
                    mcnt++;
                }
            }
            if (mcnt > 0) {
                slot->anim_map = entries;
                slot->anim_map_count = mcnt;
            } else {
                free(entries);
            }
        }
    }

    const JVal *bmap = j_get(root, "bone_map");
    if (bmap && bmap->type == J_ARR && bmap->u.arr.count > 0) {
        uint32_t bc = (uint32_t)bmap->u.arr.count;
        if (bc > GL_MODEL_MAX_JOINTS)
            bc = GL_MODEL_MAX_JOINTS;
        for (uint32_t i = 0; i < bc; i++)
            slot->bone_map[i] = j_int(bmap->u.arr.items[i], -1);
        slot->bone_map_count = bc;
    }

    slot->has_sidecar = 1;
    jval_free(root);
}

static uint32_t read_u32_le(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

static void free_anim_clips(GlAnimClip *anims, uint32_t anim_count) {
    if (!anims) return;
    for (uint32_t i = 0; i < anim_count; i++) {
        free(anims[i].name);
        if (anims[i].channels) {
            for (uint32_t c = 0; c < anims[i].channel_count; c++) {
                free(anims[i].channels[c].times);
                free(anims[i].channels[c].values);
            }
            free(anims[i].channels);
        }
    }
    free(anims);
}

static void glb_cpu_model_free(GlbCpuModel *m) {
    if (!m) return;
    if (m->imgs) {
        for (uint32_t i = 0; i < m->img_count; i++)
            free(m->imgs[i].rgba);
        free(m->imgs);
    }
    free(m->verts);
    free(m->indices);
    free(m->prims);
    free(m->nodes);
    free(m->node_order);
    free(m->skins);
    free_anim_clips(m->anims, m->anim_count);
    free(m);
}

/* Mod worker thread: read .glb, parse JSON/meshes/skins/anims and decode embedded images. No GL. */
static GlbCpuModel *decode_glb_cpu(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    const long fsize_l = ftell(fp);
    if (fsize_l < 20 || fsize_l > 64 * 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    const size_t fsize = (size_t)fsize_l;
    uint8_t *file_buf = (uint8_t *)malloc(fsize);
    if (!file_buf) {
        fclose(fp);
        return NULL;
    }
    if (fread(file_buf, 1, fsize, fp) != fsize) {
        free(file_buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);

    const uint32_t magic = read_u32_le(file_buf + 0);
    const uint32_t version = read_u32_le(file_buf + 4);
    const uint32_t total_len = read_u32_le(file_buf + 8);
    if (magic != GLB_MAGIC || version != 2u || total_len > (uint32_t)fsize || total_len < 20u) {
        free(file_buf);
        return NULL;
    }

    const char *json_ptr = NULL;
    uint32_t json_len = 0;
    const uint8_t *bin_ptr = NULL;
    uint32_t bin_len = 0;

    uint32_t off = 12u;
    while (off + 8u <= total_len) {
        const uint32_t clen = read_u32_le(file_buf + off);
        const uint32_t ctype = read_u32_le(file_buf + off + 4u);
        off += 8u;
        if (clen > total_len - off) {
            free(file_buf);
            return NULL;
        }
        if (ctype == GLB_CHUNK_JSON && !json_ptr) {
            json_ptr = (const char *)(file_buf + off);
            json_len = clen;
        } else if (ctype == GLB_CHUNK_BIN && !bin_ptr) {
            bin_ptr = file_buf + off;
            bin_len = clen;
        }
        off += clen;
    }

    if (!json_ptr || json_len == 0 || !bin_ptr || bin_len == 0) {
        free(file_buf);
        return NULL;
    }

    JParser jp = { json_ptr, json_ptr + json_len, 0 };
    JVal *root = j_parse_value(&jp);
    if (!root || root->type != J_OBJ) {
        jval_free(root);
        free(file_buf);
        return NULL;
    }

    GlbBuild b;
    memset(&b, 0, sizeof(b));
    b.bin = bin_ptr;
    b.bin_len = bin_len;
    b.buffer_views = j_get(root, "bufferViews");
    b.accessors = j_get(root, "accessors");
    b.materials = j_get(root, "materials");
    b.textures = j_get(root, "textures");
    b.images = j_get(root, "images");
    b.meshes = j_get(root, "meshes");
    b.nodes = j_get(root, "nodes");

    if (b.images && b.images->type == J_ARR && b.images->u.arr.count > 0) {
        b.img_count = (uint32_t)b.images->u.arr.count;
        b.img_cpu = (GlbCpuImage *)calloc(b.img_count, sizeof(GlbCpuImage));
    }

    GlModelNode *nodes = NULL;
    int *node_order = NULL;
    uint32_t node_count = 0;
    parse_nodes(b.nodes, &nodes, &node_order, &node_count);

    parse_skins(&b, j_get(root, "skins"), node_count, &b.skins, &b.skin_count);

    GlAnimClip *anims = NULL;
    uint32_t anim_count = 0;
    parse_animations(&b, j_get(root, "animations"), node_count, &anims, &anim_count);

    float ident[16];
    mat4_identity(ident);

    const JVal *scenes = j_get(root, "scenes");
    const int scene_idx = j_int(j_get(root, "scene"), 0);
    const JVal *scene_obj = (scenes && scenes->type == J_ARR) ? j_at(scenes, (size_t)(scene_idx >= 0 ? scene_idx : 0)) : NULL;
    const JVal *scene_nodes = j_get(scene_obj, "nodes");

    if (b.nodes && scene_nodes && scene_nodes->type == J_ARR && scene_nodes->u.arr.count > 0) {
        for (size_t i = 0; i < scene_nodes->u.arr.count; i++)
            walk_node(&b, j_int(scene_nodes->u.arr.items[i], -1), ident, 0);
    } else if (b.nodes && b.nodes->type == J_ARR && b.nodes->u.arr.count > 0) {
        for (size_t i = 0; i < b.nodes->u.arr.count; i++)
            walk_node(&b, (int)i, ident, 0);
    } else if (b.meshes && b.meshes->type == J_ARR) {
        for (size_t i = 0; i < b.meshes->u.arr.count; i++)
            append_mesh(&b, (int)i, ident, -1);
    }

    jval_free(root);
    free(file_buf);

    GlbCpuModel *cpu = (GlbCpuModel *)calloc(1, sizeof(GlbCpuModel));
    if (!cpu || b.prim_count == 0 || b.vert_count == 0 || b.idx_count == 0) {
        free(cpu);
        if (b.img_cpu) {
            for (uint32_t i = 0; i < b.img_count; i++)
                free(b.img_cpu[i].rgba);
            free(b.img_cpu);
        }
        free(nodes);
        free(node_order);
        free(b.skins);
        free_anim_clips(anims, anim_count);
        free(b.verts);
        free(b.indices);
        free(b.prims);
        return NULL;
    }

    cpu->verts = b.verts;
    cpu->vert_count = b.vert_count;
    cpu->indices = b.indices;
    cpu->idx_count = b.idx_count;
    cpu->prims = b.prims;
    cpu->prim_count = b.prim_count;
    cpu->imgs = b.img_cpu;
    cpu->img_count = b.img_count;
    cpu->nodes = nodes;
    cpu->node_order = node_order;
    cpu->node_count = node_count;
    cpu->skins = b.skins;
    cpu->skin_count = b.skin_count;
    cpu->anims = anims;
    cpu->anim_count = anim_count;
    return cpu;
}

/* Main thread: fast GL texture + VBO/EBO upload of a decoded GlbCpuModel. Consumes and frees `cpu`. */
static int upload_glb_cpu(uint16_t model_id, const char *path, GlbCpuModel *cpu, GlModelSlot *slot) {
    if (!cpu) return 0;

    GLuint *owned_tex = NULL;
    if (cpu->img_count > 0 && cpu->imgs) {
        owned_tex = (GLuint *)calloc(cpu->img_count, sizeof(GLuint));
        if (owned_tex) {
            for (uint32_t i = 0; i < cpu->img_count; i++) {
                if (cpu->imgs[i].rgba)
                    owned_tex[i] = upload_model_rgba(cpu->imgs[i].rgba, cpu->imgs[i].w, cpu->imgs[i].h);
                free(cpu->imgs[i].rgba);
                cpu->imgs[i].rgba = NULL;
            }
        }
    }
    if (cpu->imgs) {
        for (uint32_t i = 0; i < cpu->img_count; i++)
            free(cpu->imgs[i].rgba);
        free(cpu->imgs);
        cpu->imgs = NULL;
    }

    for (uint32_t i = 0; i < cpu->prim_count; i++) {
        GlModelPrim *gp = &cpu->prims[i];
        gp->tex = (owned_tex && gp->tex_idx >= 0 && (uint32_t)gp->tex_idx < cpu->img_count)
                  ? owned_tex[gp->tex_idx] : 0;
        gp->normal_tex = (owned_tex && gp->normal_tex_idx >= 0 && (uint32_t)gp->normal_tex_idx < cpu->img_count)
                         ? owned_tex[gp->normal_tex_idx] : 0;
        gp->emissive_tex = (owned_tex && gp->emissive_tex_idx >= 0 && (uint32_t)gp->emissive_tex_idx < cpu->img_count)
                           ? owned_tex[gp->emissive_tex_idx] : 0;
    }

    GLuint vao = 0, vbo = 0, ebo = 0;
    p_glGenVertexArrays(1, &vao);
    p_glGenBuffers(1, &vbo);
    p_glGenBuffers(1, &ebo);

    p_glBindVertexArray(vao);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)cpu->vert_count * sizeof(GlModelVtx)),
                   cpu->verts, GL_STATIC_DRAW);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)cpu->idx_count * sizeof(uint32_t)),
                   cpu->indices, GL_STATIC_DRAW);

    p_glEnableVertexAttribArray(0);
    p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlModelVtx),
                            (const void *)offsetof(GlModelVtx, px));
    p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlModelVtx),
                            (const void *)offsetof(GlModelVtx, nx));
    p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlModelVtx),
                            (const void *)offsetof(GlModelVtx, u));
    p_glEnableVertexAttribArray(3);
    p_glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlModelVtx),
                            (const void *)offsetof(GlModelVtx, j0));
    p_glEnableVertexAttribArray(4);
    p_glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GlModelVtx),
                            (const void *)offsetof(GlModelVtx, w0));

    p_glBindVertexArray(0);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    p_glBindTexture(GL_TEXTURE_2D, 0);

    free(cpu->verts);
    free(cpu->indices);

    slot->model_id = model_id;
    slot->state = 1;
    slot->vao = vao;
    slot->vbo = vbo;
    slot->ebo = ebo;
    slot->prims = cpu->prims;
    slot->prim_count = cpu->prim_count;
    slot->owned_tex = owned_tex;
    slot->owned_tex_count = owned_tex ? cpu->img_count : 0;
    slot->vert_count = cpu->vert_count;
    slot->tri_count = cpu->idx_count / 3u;

    slot->nodes = cpu->nodes;
    slot->node_order = cpu->node_order;
    slot->node_count = cpu->node_count;
    slot->skins = cpu->skins;
    slot->skin_count = cpu->skin_count;
    slot->anims = cpu->anims;
    slot->anim_count = cpu->anim_count;
    free(cpu);

    if (slot->skin_count > 0 && slot->node_count > 0) {
        slot->eval_t = (float *)malloc((size_t)slot->node_count * 3u * sizeof(float));
        slot->eval_r = (float *)malloc((size_t)slot->node_count * 4u * sizeof(float));
        slot->eval_s = (float *)malloc((size_t)slot->node_count * 3u * sizeof(float));
        slot->eval_anim_mask = (uint8_t *)malloc((size_t)slot->node_count);
        slot->eval_local = (float *)malloc((size_t)slot->node_count * 16u * sizeof(float));
        slot->eval_global = (float *)malloc((size_t)slot->node_count * 16u * sizeof(float));
    }

    slot->cur_clip = -1;
    slot->cur_time = 0.0f;
    slot->last_tick_ms = SDL_GetTicks();

    load_model_sidecar(model_id, slot);
    loaded_count++;

    uint32_t nmap_cnt = 0, emap_cnt = 0;
    for (uint32_t pi = 0; pi < slot->prim_count; pi++) {
        if (slot->prims[pi].normal_tex) nmap_cnt++;
        if (slot->prims[pi].emissive_tex ||
            slot->prims[pi].emissive_factor[0] > 0.0f ||
            slot->prims[pi].emissive_factor[1] > 0.0f ||
            slot->prims[pi].emissive_factor[2] > 0.0f) emap_cnt++;
    }

    port_log("gl_model: loaded %s (verts=%u tris=%u skins=%u anims=%u nmaps=%u emaps=%u sidecar=%s anim_mode=%s bone_map=%u)\n",
             path, (unsigned)slot->vert_count, (unsigned)slot->tri_count,
             (unsigned)slot->skin_count, (unsigned)slot->anim_count,
             (unsigned)nmap_cnt, (unsigned)emap_cnt,
             slot->has_sidecar ? "yes" : "no",
             slot->anim_mode == GL_ANIM_MODE_FF9_BONES ? "ff9_bones" : "gltf",
             (unsigned)slot->bone_map_count);
    return 1;
}

/* ---- Runtime animation evaluation -------------------------------------- */

static int resolve_anim_clip(const GlModelSlot *s, uint16_t ff9_anim_id) {
    if (s->anim_count == 0)
        return -1;
    for (uint32_t i = 0; i < s->anim_map_count; i++) {
        if (s->anim_map[i].ff9_anim_id == ff9_anim_id)
            return s->anim_map[i].clip_idx;
    }
    return 0;
}

static void sample_channel(const GlAnimChannel *ch, float t, float *dst) {
    const uint32_t n = ch->key_count;
    const uint32_t comps = (ch->path == ANIM_PATH_R) ? 4u : 3u;
    if (n == 0) return;

    if (n == 1u || t <= ch->times[0]) {
        memcpy(dst, ch->values, (size_t)comps * sizeof(float));
        return;
    }
    if (t >= ch->times[n - 1u]) {
        memcpy(dst, ch->values + (size_t)(n - 1u) * (size_t)comps, (size_t)comps * sizeof(float));
        return;
    }

    uint32_t lo = 0, hi = n - 1u;
    while (lo + 1u < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (ch->times[mid] <= t) lo = mid;
        else hi = mid;
    }

    const float *v0 = ch->values + (size_t)lo * (size_t)comps;
    if (ch->is_step) {
        memcpy(dst, v0, (size_t)comps * sizeof(float));
        return;
    }

    const float *v1 = ch->values + (size_t)(lo + 1u) * (size_t)comps;
    const float span = ch->times[lo + 1u] - ch->times[lo];
    const float alpha = (span > 1e-6f) ? ((t - ch->times[lo]) / span) : 0.0f;

    if (ch->path == ANIM_PATH_R) {
        quat_slerp(v0, v1, alpha, dst);
    } else {
        for (uint32_t c = 0; c < comps; c++)
            dst[c] = v0[c] + alpha * (v1[c] - v0[c]);
    }
}

static void eval_skeleton(GlModelSlot *s, uint16_t ff9_anim_id) {
    if (!s->eval_t || !s->eval_r || !s->eval_s || !s->eval_anim_mask ||
        !s->eval_local || !s->eval_global)
        return;

    const uint32_t n = s->node_count;
    for (uint32_t i = 0; i < n; i++) {
        memcpy(s->eval_t + i * 3u, s->nodes[i].rest_t, 3u * sizeof(float));
        memcpy(s->eval_r + i * 4u, s->nodes[i].rest_r, 4u * sizeof(float));
        memcpy(s->eval_s + i * 3u, s->nodes[i].rest_s, 3u * sizeof(float));
        s->eval_anim_mask[i] = 0;
    }

    if (s->anim_mode == GL_ANIM_MODE_GLTF && s->anim_count > 0) {
        const int clip_idx = resolve_anim_clip(s, ff9_anim_id);
        if (clip_idx >= 0 && (uint32_t)clip_idx < s->anim_count) {
            const uint32_t now_ms = SDL_GetTicks();
            if (clip_idx != s->cur_clip) {
                s->cur_clip = clip_idx;
                s->cur_time = 0.0f;
                s->last_tick_ms = now_ms;
            } else if (now_ms != s->last_tick_ms) {
                float dt = (float)(now_ms - s->last_tick_ms) * 0.001f;
                if (dt > 0.1f) dt = 0.1f;
                s->last_tick_ms = now_ms;
                s->cur_time += dt * s->anim_speed;
            }

            const GlAnimClip *clip = &s->anims[clip_idx];
            if (clip->duration > 1e-6f) {
                if (s->loop) {
                    s->cur_time = fmodf(s->cur_time, clip->duration);
                    if (s->cur_time < 0.0f) s->cur_time += clip->duration;
                } else {
                    if (s->cur_time < 0.0f) s->cur_time = 0.0f;
                    if (s->cur_time > clip->duration) s->cur_time = clip->duration;
                }
            } else {
                s->cur_time = 0.0f;
            }

            for (uint32_t ci = 0; ci < clip->channel_count; ci++) {
                const GlAnimChannel *ch = &clip->channels[ci];
                const uint32_t ni = (uint32_t)ch->target_node;
                if (ni >= n) continue;
                s->eval_anim_mask[ni] = 1;
                if (ch->path == ANIM_PATH_T)
                    sample_channel(ch, s->cur_time, s->eval_t + ni * 3u);
                else if (ch->path == ANIM_PATH_R)
                    sample_channel(ch, s->cur_time, s->eval_r + ni * 4u);
                else if (ch->path == ANIM_PATH_S)
                    sample_channel(ch, s->cur_time, s->eval_s + ni * 3u);
            }
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        if (s->nodes[i].has_matrix && !s->eval_anim_mask[i]) {
            memcpy(s->eval_local + i * 16u, s->nodes[i].rest_mat, 16u * sizeof(float));
        } else {
            mat4_from_trs(s->eval_t + i * 3u, s->eval_r + i * 4u, s->eval_s + i * 3u,
                          s->eval_local + i * 16u);
        }
    }

    for (uint32_t oi = 0; oi < n; oi++) {
        const int idx = s->node_order[oi];
        const int par = s->nodes[idx].parent;
        if (par >= 0) {
            mat4_mul(s->eval_global + (size_t)par * 16u,
                     s->eval_local + (size_t)idx * 16u,
                     s->eval_global + (size_t)idx * 16u);
        } else {
            memcpy(s->eval_global + (size_t)idx * 16u,
                   s->eval_local + (size_t)idx * 16u, 16u * sizeof(float));
        }
    }
}

/* ---- Cache & public API ------------------------------------------------ */

static GlModelSlot *find_slot(uint16_t model_id) {
    for (int i = 0; i < MODEL_CACHE_SLOTS; i++) {
        if (cache[i].state != 0 && cache[i].model_id == model_id)
            return &cache[i];
    }
    return NULL;
}

static GlModelSlot *alloc_slot(uint16_t model_id) {
    for (int i = 0; i < MODEL_CACHE_SLOTS; i++) {
        if (cache[i].state == 0) {
            cache[i].model_id = model_id;
            return &cache[i];
        }
    }
    return NULL;
}

void gl_model_init(void) {
    gl_model_shutdown();

    DWORD attr = GetFileAttributesA("./mods/models");
    models_dir_exists = (attr != INVALID_FILE_ATTRIBUTES) &&
                        ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);

    if (!load_gl_procs())
        return;

    model_prog = create_model_program();
    if (!model_prog)
        return;

    loc_view = p_glGetUniformLocation(model_prog, "u_view");
    loc_world = p_glGetUniformLocation(model_prog, "u_world");
    loc_proj = p_glGetUniformLocation(model_prog, "u_proj");
    loc_has_skin = p_glGetUniformLocation(model_prog, "u_has_skin");
    loc_bones = p_glGetUniformLocation(model_prog, "u_bones[0]");
    loc_base_color = p_glGetUniformLocation(model_prog, "u_base_color");
    loc_has_tex = p_glGetUniformLocation(model_prog, "u_has_tex");
    loc_tex = p_glGetUniformLocation(model_prog, "u_tex");
    loc_has_normal_map = p_glGetUniformLocation(model_prog, "u_has_normal_map");
    loc_normal_tex = p_glGetUniformLocation(model_prog, "u_normal_tex");
    loc_normal_scale = p_glGetUniformLocation(model_prog, "u_normal_scale");
    loc_has_emissive_map = p_glGetUniformLocation(model_prog, "u_has_emissive_map");
    loc_emissive_tex = p_glGetUniformLocation(model_prog, "u_emissive_tex");
    loc_emissive_factor = p_glGetUniformLocation(model_prog, "u_emissive_factor");
    loc_emissive_strength = p_glGetUniformLocation(model_prog, "u_emissive_strength");
    loc_light_dir = p_glGetUniformLocation(model_prog, "u_light_dir");
    loc_light_color = p_glGetUniformLocation(model_prog, "u_light_color");
    loc_ambient_color = p_glGetUniformLocation(model_prog, "u_ambient_color");
    loc_cam_pos = p_glGetUniformLocation(model_prog, "u_cam_pos");
    loc_bg_light_count = p_glGetUniformLocation(model_prog, "u_bg_light_count");
    loc_bg_light_pos = p_glGetUniformLocation(model_prog, "u_bg_light_pos[0]");
    loc_bg_light_color = p_glGetUniformLocation(model_prog, "u_bg_light_color[0]");
    loc_bg_light_radius = p_glGetUniformLocation(model_prog, "u_bg_light_radius[0]");

    p_glUseProgram(model_prog);
    if (loc_tex >= 0) p_glUniform1i(loc_tex, 0);
    if (loc_normal_tex >= 0) p_glUniform1i(loc_normal_tex, 1);
    if (loc_emissive_tex >= 0) p_glUniform1i(loc_emissive_tex, 2);
    if (loc_has_skin >= 0) p_glUniform1i(loc_has_skin, 0);
    if (loc_has_normal_map >= 0) p_glUniform1i(loc_has_normal_map, 0);
    if (loc_normal_scale >= 0) p_glUniform1f(loc_normal_scale, 1.0f);
    if (loc_has_emissive_map >= 0) p_glUniform1i(loc_has_emissive_map, 0);
    if (loc_emissive_factor >= 0) p_glUniform3f(loc_emissive_factor, 0.0f, 0.0f, 0.0f);
    if (loc_emissive_strength >= 0) p_glUniform1f(loc_emissive_strength, 1.0f);
    if (loc_bg_light_count >= 0) p_glUniform1i(loc_bg_light_count, 0);
    p_glUseProgram(0);

    /* Initialize ole32 + GDI+ on the main thread before any worker jobs decode embedded textures. */
    if (models_dir_exists)
        ensure_img_api();

    gl_ready = 1;
    port_log("gl_model: ready (models_dir=%s)\n", models_dir_exists ? "enabled" : "none");
}

static uint32_t model_cache_gen = 1;

typedef struct {
    ModJob base;
    uint16_t model_id;
    uint32_t gen;
    char path[260];
    GlbCpuModel *cpu;
} ModelLoadJob;

static void model_job_run(ModJob *base) {
    ModelLoadJob *j = (ModelLoadJob *)base;
    j->cpu = decode_glb_cpu(j->path);
}

static void model_job_discard(ModJob *base) {
    ModelLoadJob *j = (ModelLoadJob *)base;
    glb_cpu_model_free(j->cpu);
    free(j);
}

static void model_job_complete(ModJob *base) {
    ModelLoadJob *j = (ModelLoadJob *)base;
    if (j->gen != model_cache_gen || !gl_ready) {
        glb_cpu_model_free(j->cpu);
        free(j);
        return;
    }
    GlModelSlot *s = find_slot(j->model_id);
    if (!s) s = alloc_slot(j->model_id);
    if (!s || s->state == 1) {
        glb_cpu_model_free(j->cpu);
        free(j);
        return;
    }
    if (!j->cpu || !upload_glb_cpu(j->model_id, j->path, j->cpu, s)) {
        port_log("gl_model: failed to load %s\n", j->path);
        s->state = -1;
    }
    free(j);
}

static void model_submit_async(uint16_t model_id, const char *path, int urgent) {
    GlModelSlot *s = find_slot(model_id);
    if (s) return;
    s = alloc_slot(model_id);
    if (!s) return;
    ModelLoadJob *j = (ModelLoadJob *)calloc(1, sizeof(ModelLoadJob));
    if (!j) {
        s->state = -1;
        return;
    }
    j->base.run = model_job_run;
    j->base.complete = model_job_complete;
    j->base.discard = model_job_discard;
    j->model_id = model_id;
    j->gen = model_cache_gen;
    snprintf(j->path, sizeof(j->path), "%s", path);
    s->state = 2; /* loading on worker; gl_model_has() returns 0 (vanilla fallback) until complete */
    mod_worker_submit(&j->base, urgent);
}

void gl_model_start_prewarm(void) {
    if (!models_dir_exists || !gl_ready || !models_enabled)
        return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("./mods/models/*.glb", &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    int queued = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        char *end = NULL;
        unsigned long id = strtoul(fd.cFileName, &end, 10);
        if (end && end != fd.cFileName && _stricmp(end, ".glb") == 0 && id < 0xFFFFul) {
            char path[260];
            int n = snprintf(path, sizeof(path), "./mods/models/%s", fd.cFileName);
            if (n > 0 && (size_t)n < sizeof(path)) {
                model_submit_async((uint16_t)id, path, 0);
                if (++queued >= 16)
                    break;
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

void gl_model_shutdown(void) {
    /* Stop worker before freeing cache or shutting down GDI+/ole32. */
    mod_worker_stop();
    model_cache_gen++;
    for (int i = 0; i < MODEL_CACHE_SLOTS; i++) {
        GlModelSlot *s = &cache[i];
        if (s->state == 1) {
            if (s->owned_tex) {
                for (uint32_t t = 0; t < s->owned_tex_count; t++) {
                    if (s->owned_tex[t] && p_glDeleteTextures)
                        p_glDeleteTextures(1, &s->owned_tex[t]);
                }
                free(s->owned_tex);
            }
            free(s->prims);
            free(s->nodes);
            free(s->node_order);
            free(s->skins);
            free_anim_clips(s->anims, s->anim_count);
            free(s->eval_t);
            free(s->eval_r);
            free(s->eval_s);
            free(s->eval_anim_mask);
            free(s->eval_local);
            free(s->eval_global);
            free(s->anim_map);
            if (s->ebo && p_glDeleteBuffers) p_glDeleteBuffers(1, &s->ebo);
            if (s->vbo && p_glDeleteBuffers) p_glDeleteBuffers(1, &s->vbo);
            if (s->vao && p_glDeleteVertexArrays) p_glDeleteVertexArrays(1, &s->vao);
        }
    }
    memset(cache, 0, sizeof(cache));
    memset(pose_cache, 0, sizeof(pose_cache));
    memset(&frame_clock, 0, sizeof(frame_clock));
    forced_alpha_active = 0;
    forced_alpha_val = 1.0f;
    pose_lru_clock = 0;
    loaded_count = 0;

    if (model_prog && p_glDeleteProgram)
        p_glDeleteProgram(model_prog);
    model_prog = 0;
    loc_view = loc_world = loc_proj = loc_has_skin = loc_bones = -1;
    loc_base_color = loc_has_tex = loc_tex = -1;
    loc_has_normal_map = loc_normal_tex = loc_normal_scale = -1;
    loc_has_emissive_map = loc_emissive_tex = loc_emissive_factor = loc_emissive_strength = -1;
    loc_light_dir = loc_light_color = loc_ambient_color = loc_cam_pos = -1;
    loc_bg_light_count = loc_bg_light_pos = loc_bg_light_color = loc_bg_light_radius = -1;
    bg_light_count = 0;
    gl_ready = 0;
    models_dir_exists = 0;
    shutdown_img_api();
}

void gl_model_set_enabled(int on) {
    models_enabled = on ? 1 : 0;
}

int gl_model_enabled(void) {
    return models_enabled;
}

void gl_model_set_interp(int on) {
    const int v = on ? 1 : 0;
    if (v != interp_enabled) {
        interp_enabled = v;
        memset(pose_cache, 0, sizeof(pose_cache));
        memset(&frame_clock, 0, sizeof(frame_clock));
        pose_lru_clock = 0;
    }
}

int gl_model_interp_enabled(void) {
    return interp_enabled;
}

void gl_model_snap_interp(void) {
    frame_clock.valid = 0;
    frame_clock.cur_alpha = 1.0f;
    for (int i = 0; i < (int)(sizeof(pose_cache) / sizeof(pose_cache[0])); i++) {
        GlPoseCacheEntry *pe = &pose_cache[i];
        if (!pe->valid) continue;
        pe->prev_world = pe->curr_world;
        memcpy(pe->prev_bones, pe->curr_bones, sizeof(pe->prev_bones));
    }
}

void gl_model_set_forced_alpha(int active, float alpha) {
    forced_alpha_active = active ? 1 : 0;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    forced_alpha_val = alpha;
}

double gl_model_clock_sec(void) {
    return now_seconds();
}

void gl_model_set_bg_lights(const GlBgPointLight *lights, int count) {
    if (!lights || count <= 0) {
        bg_light_count = 0;
        return;
    }
    if (count > GL_MODEL_MAX_BG_LIGHTS)
        count = GL_MODEL_MAX_BG_LIGHTS;
    for (int i = 0; i < count; i++) {
        bg_light_pos[i * 2 + 0] = lights[i].x;
        bg_light_pos[i * 2 + 1] = lights[i].y;
        bg_light_color[i * 3 + 0] = lights[i].r;
        bg_light_color[i * 3 + 1] = lights[i].g;
        bg_light_color[i * 3 + 2] = lights[i].b;
        bg_light_radius[i] = lights[i].radius;
    }
    bg_light_count = count;
}

float gl_model_begin_frame_interp(uint8_t mode, uint16_t scene_id, uint32_t capture_tick) {
    const double now_sec = now_seconds();
    frame_clock.cur_now_sec = now_sec;
    if (!interp_enabled) {
        frame_clock.cur_alpha = 1.0f;
        return 1.0f;
    }
    if (forced_alpha_active) {
        frame_clock.valid = 1;
        frame_clock.mode = mode;
        frame_clock.scene_id = scene_id;
        frame_clock.last_capture_tick = capture_tick;
        frame_clock.last_tick_sec = now_sec;
        frame_clock.cur_alpha = forced_alpha_val;
        return forced_alpha_val;
    }

    if (!frame_clock.valid || capture_tick != frame_clock.last_capture_tick) {
        const double dt = frame_clock.valid ? (now_sec - frame_clock.last_tick_sec) : 0.0;
        const int reset = (!frame_clock.valid ||
                           frame_clock.mode != mode ||
                           frame_clock.scene_id != scene_id ||
                           dt < 0.0 || dt > 0.25);
        if (reset) {
            frame_clock.tick_dt_sec = default_tick_dt(mode);
        } else if (dt >= (1.0 / 75.0) && dt <= (1.0 / 6.0)) {
            frame_clock.tick_dt_sec = (frame_clock.tick_dt_sec > 0.0)
                ? (frame_clock.tick_dt_sec * 0.8 + dt * 0.2)
                : dt;
        }
        frame_clock.valid = 1;
        frame_clock.mode = mode;
        frame_clock.scene_id = scene_id;
        frame_clock.last_capture_tick = capture_tick;
        frame_clock.last_tick_sec = now_sec;
    }

    const double elapsed = now_sec - frame_clock.last_tick_sec;
    const double denom = (frame_clock.tick_dt_sec > 1e-4)
        ? frame_clock.tick_dt_sec : default_tick_dt(mode);
    float alpha = (float)(elapsed / denom);
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    frame_clock.cur_alpha = alpha;
    return alpha;
}

int gl_model_dir_exists(void) {
    return models_dir_exists;
}

uint32_t gl_model_loaded_count(void) {
    return loaded_count;
}

int gl_model_override_loaded(uint16_t model_id) {
    const GlModelSlot *slot = find_slot(model_id);
    return slot && slot->state == 1;
}

int gl_model_has(uint16_t model_id) {
    if (!models_dir_exists || !gl_ready || model_id == 0xFFFFu)
        return 0;

    GlModelSlot *s = find_slot(model_id);
    if (s)
        return s->state == 1;

    char path[260];
    int n = snprintf(path, sizeof(path), "./mods/models/%u.glb", (unsigned)model_id);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return 0;

    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        s = alloc_slot(model_id);
        if (s) s->state = -1;
        return 0;
    }

    /* Queue non-blocking GLB decode on the worker; fall back to vanilla PS1 model until ready. */
    model_submit_async(model_id, path, 1);
    return 0;
}

void gl_model_draw(uint16_t model_id, const GlSceneCamera *cam,
                   const GlEntityPose *ent, uint32_t capture_tick,
                   int dx, int dy, float cam_shift_x, float cam_shift_y) {
    if (!gl_ready || !model_prog || !cam || !ent)
        return;

    GlModelSlot *s = find_slot(model_id);
    if (!s || s->state != 1)
        return;

    float final_world[16];
    float ident[16];
    mat4_mul(ent->world_mat, s->sidecar_mat, final_world);
    mat4_identity(ident);

    const int use_ff9_bones = (s->anim_mode == GL_ANIM_MODE_FF9_BONES &&
                               s->skin_count > 0 && ent->bone_pos_count > 0);
    const int has_gltf_skel = (!use_ff9_bones && s->skin_count > 0 &&
                               s->node_count > 0 && s->eval_global != NULL);
    if (has_gltf_skel)
        eval_skeleton(s, ent->anim_id);

    const GlPoseCacheEntry *pose_entry = NULL;
    float interp_alpha = 1.0f;
    float interp_world[16];
    if (use_ff9_bones && interp_enabled && ent->bones_raw != NULL) {
        GlPoseCacheEntry *pe = find_or_alloc_pose_entry(model_id, ent->bones_raw);
        const int use_shared = (frame_clock.valid && frame_clock.last_capture_tick == capture_tick);
        const double ts = use_shared ? frame_clock.cur_now_sec : now_seconds();
        update_pose_cache(pe, cam, ent, capture_tick, ts, &interp_alpha);
        if (forced_alpha_active)
            interp_alpha = forced_alpha_val;
        else if (use_shared)
            interp_alpha = frame_clock.cur_alpha;
        interp_trs_to_mat4(&pe->prev_world, &pe->curr_world, interp_alpha, interp_world);
        pose_entry = pe;
    }

    p_glUseProgram(model_prog);
    if (loc_view >= 0) p_glUniformMatrix4fv(loc_view, 1, GL_FALSE, cam->view_mat);
    if (loc_world >= 0) p_glUniformMatrix4fv(loc_world, 1, GL_FALSE, final_world);
    if (loc_proj >= 0) {
        p_glUniform4f(loc_proj, (float)cam->proj_dist,
                      (float)(dx + cam->ofx) + cam_shift_x,
                      (float)(dy + cam->ofy) + cam_shift_y,
                      (float)cam->ot_bias);
    }
    /* 3-tier lighting priority: sidecar override -> live FF9 scene -> default */
    const float *ldir = (s->light_override_mask & 1u) ? s->light_dir : DEFAULT_LIGHT_DIR;
    const float *lcol = (s->light_override_mask & 2u) ? s->light_color
                      : (cam->has_dir_light ? cam->dir_light_color : DEFAULT_LIGHT_COLOR);
    const float *acol = (s->light_override_mask & 4u) ? s->ambient_color
                      : (cam->has_ambient ? cam->ambient_color : DEFAULT_AMBIENT_COLOR);
    if (loc_light_dir >= 0)
        p_glUniform3f(loc_light_dir, ldir[0], ldir[1], ldir[2]);
    if (loc_light_color >= 0)
        p_glUniform3f(loc_light_color, lcol[0], lcol[1], lcol[2]);
    if (loc_ambient_color >= 0)
        p_glUniform3f(loc_ambient_color, acol[0], acol[1], acol[2]);
    if (loc_cam_pos >= 0) {
        /* Camera world position from rigid view matrix [R | t]: -R^T * t */
        const float *vm = cam->view_mat;
        const float tx = vm[12], ty = vm[13], tz = vm[14];
        const float cx = -(vm[0] * tx + vm[1] * ty + vm[2] * tz);
        const float cy = -(vm[4] * tx + vm[5] * ty + vm[6] * tz);
        const float cz = -(vm[8] * tx + vm[9] * ty + vm[10] * tz);
        p_glUniform3f(loc_cam_pos, cx, cy, cz);
    }
    if (loc_bg_light_count >= 0)
        p_glUniform1i(loc_bg_light_count, bg_light_count);
    if (bg_light_count > 0) {
        if (loc_bg_light_pos >= 0)
            p_glUniform2fv(loc_bg_light_pos, bg_light_count, bg_light_pos);
        if (loc_bg_light_color >= 0)
            p_glUniform3fv(loc_bg_light_color, bg_light_count, bg_light_color);
        if (loc_bg_light_radius >= 0)
            p_glUniform1fv(loc_bg_light_radius, bg_light_count, bg_light_radius);
    }

    p_glBindVertexArray(s->vao);
    p_glActiveTexture(GL_TEXTURE0);

    int uploaded_skin = -2;
    int world_is_ident = 0;
    float bone_mats[GL_MODEL_MAX_JOINTS][16];

    for (uint32_t i = 0; i < s->prim_count; i++) {
        const GlModelPrim *gp = &s->prims[i];
        const int use_skin = ((use_ff9_bones || has_gltf_skel) &&
                              gp->skin_idx >= 0 && (uint32_t)gp->skin_idx < s->skin_count)
                             ? gp->skin_idx : -1;

        if (use_skin != uploaded_skin) {
            if (use_skin >= 0) {
                const GlModelSkin *sk = &s->skins[use_skin];
                if (use_ff9_bones) {
                    /* FF9 bone_mats are already in world space; set u_world = identity
                     * so ent->world_mat is never double-applied. */
                    if (!world_is_ident && loc_world >= 0) {
                        p_glUniformMatrix4fv(loc_world, 1, GL_FALSE, ident);
                        world_is_ident = 1;
                    }
                    for (uint32_t j = 0; j < sk->joint_count; j++) {
                        const int ff9_idx = (s->bone_map_count > 0)
                            ? ((j < s->bone_map_count) ? s->bone_map[j] : -1)
                            : (int)j;
                        float local_bind[16];
                        mat4_mul(s->sidecar_mat, sk->inv_bind[j], local_bind);
                        if (ff9_idx >= 0 && (uint32_t)ff9_idx < (uint32_t)ent->bone_pos_count) {
                            if (pose_entry) {
                                float interp_bone[16];
                                interp_trs_to_mat4(&pose_entry->prev_bones[ff9_idx],
                                                   &pose_entry->curr_bones[ff9_idx],
                                                   interp_alpha, interp_bone);
                                mat4_mul(interp_bone, local_bind, bone_mats[j]);
                            } else {
                                mat4_mul(ent->bone_mats[ff9_idx], local_bind, bone_mats[j]);
                            }
                        } else {
                            mat4_mul(pose_entry ? interp_world : ent->world_mat,
                                     local_bind, bone_mats[j]);
                        }
                    }
                } else {
                    if (world_is_ident && loc_world >= 0) {
                        p_glUniformMatrix4fv(loc_world, 1, GL_FALSE, final_world);
                        world_is_ident = 0;
                    }
                    for (uint32_t j = 0; j < sk->joint_count; j++) {
                        const int jn = sk->joint_nodes[j];
                        if (jn >= 0 && (uint32_t)jn < s->node_count) {
                            mat4_mul(s->eval_global + (size_t)jn * 16u,
                                     sk->inv_bind[j], bone_mats[j]);
                        } else {
                            mat4_identity(bone_mats[j]);
                        }
                    }
                }
                if (loc_has_skin >= 0) p_glUniform1i(loc_has_skin, 1);
                if (loc_bones >= 0 && sk->joint_count > 0)
                    p_glUniformMatrix4fv(loc_bones, (GLsizei)sk->joint_count, GL_FALSE, &bone_mats[0][0]);
            } else {
                if (world_is_ident && loc_world >= 0) {
                    p_glUniformMatrix4fv(loc_world, 1, GL_FALSE, final_world);
                    world_is_ident = 0;
                }
                if (loc_has_skin >= 0) p_glUniform1i(loc_has_skin, 0);
            }
            uploaded_skin = use_skin;
        }

        if (loc_base_color >= 0) {
            p_glUniform4f(loc_base_color, gp->base_color[0], gp->base_color[1],
                          gp->base_color[2], gp->base_color[3]);
        }
        p_glActiveTexture(GL_TEXTURE0);
        if (gp->tex) {
            if (loc_has_tex >= 0) p_glUniform1i(loc_has_tex, 1);
            p_glBindTexture(GL_TEXTURE_2D, gp->tex);
        } else {
            if (loc_has_tex >= 0) p_glUniform1i(loc_has_tex, 0);
        }
        p_glActiveTexture(GL_TEXTURE1);
        if (gp->normal_tex) {
            if (loc_has_normal_map >= 0) p_glUniform1i(loc_has_normal_map, 1);
            if (loc_normal_scale >= 0) p_glUniform1f(loc_normal_scale, gp->normal_scale);
            p_glBindTexture(GL_TEXTURE_2D, gp->normal_tex);
        } else {
            if (loc_has_normal_map >= 0) p_glUniform1i(loc_has_normal_map, 0);
            p_glBindTexture(GL_TEXTURE_2D, 0);
        }
        p_glActiveTexture(GL_TEXTURE2);
        if (loc_emissive_factor >= 0) {
            p_glUniform3f(loc_emissive_factor,
                          gp->emissive_factor[0], gp->emissive_factor[1], gp->emissive_factor[2]);
        }
        if (loc_emissive_strength >= 0) {
            p_glUniform1f(loc_emissive_strength, gp->emissive_strength);
        }
        if (gp->emissive_tex) {
            if (loc_has_emissive_map >= 0) p_glUniform1i(loc_has_emissive_map, 1);
            p_glBindTexture(GL_TEXTURE_2D, gp->emissive_tex);
        } else {
            if (loc_has_emissive_map >= 0) p_glUniform1i(loc_has_emissive_map, 0);
            p_glBindTexture(GL_TEXTURE_2D, 0);
        }
        p_glDrawElements(GL_TRIANGLES, (GLsizei)gp->index_count, GL_UNSIGNED_INT,
                         (const void *)(uintptr_t)((size_t)gp->first_index * sizeof(uint32_t)));
    }
    p_glActiveTexture(GL_TEXTURE2);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, 0);
}
