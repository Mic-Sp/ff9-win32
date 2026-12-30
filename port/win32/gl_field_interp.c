/* Opt-in 60 FPS sub-frame interpolation for native PS1 Field (mode == 1, VSync(2)).
 *
 * Phase alignment:
 *   fld_main() computes logic tick T and builds OT[drawBuf] (not yet drawn).
 *   fld_endFrame() calls VSync(2) -> plat_vsync_begin(2) once, followed by
 *   2 VBlank waits (sub_idx = 0, 1). At that moment dispEnv already displays
 *   shown = drawBuf ^ 1 (containing tick T - 1, alpha = 0/2), and OT[shown]
 *   + g_drawBufs.prims[shown] are idle.
 *     - sub_idx == 0: present tick T - 1 as-is (alpha = 0/2).
 *     - sub_idx == 1: render interpolated scene (alpha = 1/2) into shown.
 *   After VSync(2) returns, fld_endFrame() submits OT[drawBuf] (tick T,
 *   alpha = 2/2 = 1.0) and flips drawBuf.
 *
 * Every mutated scroll, BgFile, actor, bone, and packet-buffer field is saved
 * before sub-frame rendering and restored verbatim immediately afterward so
 * 30 Hz field simulation stays bit-identical. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "psyq_port.h"
#include "ovl_0a.h"
#pragma GCC diagnostic pop

#include <stdint.h>

#include "gl_backend.h"
#include "gl_field_interp.h"
#include "gl_model.h"
#include "gl_scene.h"
#include "gp0.h"
#include "psx_display.h"

/* Avoid <math.h> conflicts with psyq.h declarations. */
extern float sqrtf(float);
extern float acosf(float);
extern float sinf(float);

/* Overlay 0x0A functions linked with the o0a_ namespace prefix. */
extern s32 o0a_fld_collectVisibleModels(FieldObjSlot **list);
extern void o0a_fldbg_applyGeomOffset(void);
extern void o0a_fldbg_resetGeomOffset(void);
extern void o0a_fldbg_drawOverlay(BgOverlay *ovl, u8 *rgb);
extern void o0a_fldmdl_projectMesh(ModelObj *mdl, u8 group);
extern void o0a_fldmdl_drawMesh(ModelObj *mdl, u8 group);
extern void o0a_fldmdl_projectMeshClipY(ModelObj *mdl, u8 group);
extern void o0a_fldmdl_drawMeshClipY(ModelObj *mdl, u8 group);
extern void o0a_fld_drawShadow(FieldObjPlace *places, s32 slot);
extern void o0a_fld_drawSprites(void);

enum {
    FLD_INTERP_MAX_SLOTS = 16,
    FLD_INTERP_MAX_BONES = 64,
    FLD_INTERP_SCROLL_SNAP = 64,
    FLD_INTERP_ACTOR_SNAP = 512,
};

typedef struct {
    float w, x, y, z;
} FldQuat;

typedef struct {
    FldQuat q;
    float sx, sy, sz;
    s32 tx, ty, tz;
} FldBoneSnap;

typedef struct {
    FieldObjSlot *slot;
    ModelObj *model;
    WmModel *wm_model;
    EvtObject *actor;
    u32 slot_flags;
    s32 pos[3];
    s16 rotX, rotY, rotZ;
    MATRIX raw_world;
    FldBoneSnap world;
    int bone_count;
    MATRIX raw_bones[FLD_INTERP_MAX_BONES];
    FldBoneSnap bones[FLD_INTERP_MAX_BONES];
} FldSlotSnap;

typedef struct {
    s32 pos[3];
    s16 rotX, rotY, rotZ;
    MATRIX raw_world;
    MATRIX raw_bones[FLD_INTERP_MAX_BONES];
} FldLiveSave;

typedef struct {
    int valid;
    s16 field_id;
    u8 camera_id;
    s16 scroll_x;
    s16 scroll_y;
    s16 screen_x;
    s16 screen_y;
    s16 geom_ofs_x;
    s16 geom_ofs_y;
    int bubble_active;
    s32 bubble_variant;
    s32 bubble_color;
    s32 bubble_half_w;
    s32 bubble_height;
    s32 bubble_lift;
    int here_active;
    s32 here_timer;
    s32 here_flipped;
    int slot_count;
    FldSlotSnap slots[FLD_INTERP_MAX_SLOTS];
} FldInterpSnap;

static int fld_interp_on = 0; /* default OFF (shared F5 toggle) */
static FldInterpSnap snap_t2; /* Tick T - 2: displayed in drawEnv[drawBuf] */
static FldInterpSnap snap_t1; /* Tick T - 1: waiting in drawEnv[drawBuf ^ 1] */
static FldInterpSnap snap_t0; /* Tick T: pending in ot[drawBuf] */
static FldLiveSave live_saved[FLD_INTERP_MAX_SLOTS];
static int in_subframe;
static int subframe_rendered;
static float subframe_ofs_x;
static float subframe_ofs_y;

static inline s32 iabs32(s32 v) {
    return (v < 0) ? -v : v;
}

static inline s32 round_f32(float v) {
    return (v >= 0.0f) ? (s32)(v + 0.5f) : (s32)(v - 0.5f);
}

static inline s16 clamp_s16(s32 v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (s16)v;
}

static inline s32 lerp_s32(s32 a, s32 b, float t) {
    return a + round_f32((float)(b - a) * t);
}

static inline s32 floor_mid2(s32 a, s32 b) {
    const s32 sum = a + b;
    return (sum - (sum & 1)) / 2;
}

static inline s32 ceil_mid2(s32 a, s32 b) {
    const s32 sum = a + b;
    return (sum + (sum & 1)) / 2;
}

static inline float lerp_f32(float a, float b, float t) {
    return a + (b - a) * t;
}

static inline s16 lerp_angle12_u16(int a, int b, float t) {
    int diff = (b - a) & 0xFFF;
    if (diff >= 0x800) diff -= 0x1000;
    return (s16)((a + round_f32((float)diff * t)) & 0xFFF);
}

static inline s16 lerp_angle12_s16(int a, int b, float t) {
    int diff = (b - a) & 0xFFF;
    if (diff >= 0x800) diff -= 0x1000;
    int v = (a + round_f32((float)diff * t)) & 0xFFF;
    if (v >= 0x800) v -= 0x1000;
    return (s16)v;
}

static FldQuat quat_normalize(FldQuat q) {
    float len_sq = q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z;
    if (len_sq < 1e-12f) {
        FldQuat id = { 1.0f, 0.0f, 0.0f, 0.0f };
        return id;
    }
    float inv = 1.0f / sqrtf(len_sq);
    q.w *= inv;
    q.x *= inv;
    q.y *= inv;
    q.z *= inv;
    return q;
}

static FldQuat mat3_to_quat(float m00, float m01, float m02,
                            float m10, float m11, float m12,
                            float m20, float m21, float m22) {
    FldQuat q;
    float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (m21 - m12) / s;
        q.y = (m02 - m20) / s;
        q.z = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        float s = sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
        q.w = (m21 - m12) / s;
        q.x = 0.25f * s;
        q.y = (m01 + m10) / s;
        q.z = (m02 + m20) / s;
    } else if (m11 > m22) {
        float s = sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
        q.w = (m02 - m20) / s;
        q.x = (m01 + m10) / s;
        q.y = 0.25f * s;
        q.z = (m12 + m21) / s;
    } else {
        float s = sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
        q.w = (m10 - m01) / s;
        q.x = (m02 + m20) / s;
        q.y = (m12 + m21) / s;
        q.z = 0.25f * s;
    }
    return quat_normalize(q);
}

static void mat3_decompose(const MATRIX *m, FldQuat *out_q,
                           float *out_sx, float *out_sy, float *out_sz) {
    const float inv = 1.0f / 4096.0f;
    float c0x = (float)m->m[0][0] * inv, c0y = (float)m->m[1][0] * inv, c0z = (float)m->m[2][0] * inv;
    float c1x = (float)m->m[0][1] * inv, c1y = (float)m->m[1][1] * inv, c1z = (float)m->m[2][1] * inv;
    float c2x = (float)m->m[0][2] * inv, c2y = (float)m->m[1][2] * inv, c2z = (float)m->m[2][2] * inv;

    float sx = sqrtf(c0x * c0x + c0y * c0y + c0z * c0z);
    float sy = sqrtf(c1x * c1x + c1y * c1y + c1z * c1z);
    float sz = sqrtf(c2x * c2x + c2y * c2y + c2z * c2z);
    if (sx < 1e-5f || sy < 1e-5f || sz < 1e-5f) {
        FldQuat id = { 1.0f, 0.0f, 0.0f, 0.0f };
        *out_q = id;
        *out_sx = sx;
        *out_sy = sy;
        *out_sz = sz;
        return;
    }
    float isx = 1.0f / sx, isy = 1.0f / sy, isz = 1.0f / sz;
    c0x *= isx; c0y *= isx; c0z *= isx;
    c1x *= isy; c1y *= isy; c1z *= isy;
    c2x *= isz; c2y *= isz; c2z *= isz;

    *out_q = mat3_to_quat(c0x, c1x, c2x,
                          c0y, c1y, c2y,
                          c0z, c1z, c2z);
    *out_sx = sx;
    *out_sy = sy;
    *out_sz = sz;
}

static void mat3_compose(FldQuat q, float sx, float sy, float sz, MATRIX *dst) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;

    float r00 = 1.0f - 2.0f * (yy + zz), r01 = 2.0f * (xy - wz),        r02 = 2.0f * (xz + wy);
    float r10 = 2.0f * (xy + wz),        r11 = 1.0f - 2.0f * (xx + zz), r12 = 2.0f * (yz - wx);
    float r20 = 2.0f * (xz - wy),        r21 = 2.0f * (yz + wx),        r22 = 1.0f - 2.0f * (xx + yy);

    const float f0 = sx * 4096.0f;
    const float f1 = sy * 4096.0f;
    const float f2 = sz * 4096.0f;
    dst->m[0][0] = clamp_s16(round_f32(r00 * f0));
    dst->m[1][0] = clamp_s16(round_f32(r10 * f0));
    dst->m[2][0] = clamp_s16(round_f32(r20 * f0));
    dst->m[0][1] = clamp_s16(round_f32(r01 * f1));
    dst->m[1][1] = clamp_s16(round_f32(r11 * f1));
    dst->m[2][1] = clamp_s16(round_f32(r21 * f1));
    dst->m[0][2] = clamp_s16(round_f32(r02 * f2));
    dst->m[1][2] = clamp_s16(round_f32(r12 * f2));
    dst->m[2][2] = clamp_s16(round_f32(r22 * f2));
}

static FldQuat quat_slerp(FldQuat a, FldQuat b, float t) {
    float dot = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    if (dot < 0.0f) {
        dot = -dot;
        b.w = -b.w; b.x = -b.x; b.y = -b.y; b.z = -b.z;
    }
    if (dot > 0.9995f) {
        FldQuat r = {
            a.w + (b.w - a.w) * t,
            a.x + (b.x - a.x) * t,
            a.y + (b.y - a.y) * t,
            a.z + (b.z - a.z) * t
        };
        return quat_normalize(r);
    }
    if (dot < -1.0f) dot = -1.0f;
    if (dot > 1.0f) dot = 1.0f;
    float theta = acosf(dot);
    float sin_theta = sinf(theta);
    if (sin_theta < 1e-6f)
        return a;
    float wa = sinf((1.0f - t) * theta) / sin_theta;
    float wb = sinf(t * theta) / sin_theta;
    FldQuat r = {
        a.w * wa + b.w * wb,
        a.x * wa + b.x * wb,
        a.y * wa + b.y * wb,
        a.z * wa + b.z * wb
    };
    return quat_normalize(r);
}

static int is_valid_psx_ptr(const void *p, uint32_t size) {
    const uintptr_t addr = (uintptr_t)p;
    if (addr < 0x10000000u || addr >= 0x10200000u) return 0;
    if (addr + size > 0x10200000u || addr + size < addr) return 0;
    return 1;
}

static int field_has_active_overlay(void) {
    if (g_msgFocus != NULL) return 1;
    if (g_menu.open != 0 || g_menu.fadingOut != 0 ||
        g_menu.state != MENU_STATE_CLOSED || g_menu.reading != 0 || g_menuReading != 0)
        return 1;
    for (int i = 0; i < 10; i++) {
        if (g_windows[i].state != WIN_STATE_CLOSED)
            return 1;
        if (g_msgWindows[i].open != 0)
            return 1;
    }
    int f_sub = 0, f_hid = 0;
    uint8_t f_r = 0, f_g = 0, f_b = 0;
    if (gl_scene_current_fade(&f_sub, &f_r, &f_g, &f_b, &f_hid) || f_hid)
        return 1;
    return 0;
}

static int field_interp_context_ready(void) {
    if (!g_gameState || !g_gameState->gameData) return 0;
    if (g_gameState->mode != GS_MODE_FIELD) return 0;
    if (g_gameState->flags & (GS_RESET | GS_FLD_LEAVE | GS_FLD_NEW_AREA | GS_FLD_NEW_FIELD | GS_RELOAD_FILE_TABLES))
        return 0;
    if (g_gameState->vsyncMode != 2) return 0;
    if (mbg_getStatus() & MBG_STATUS_PLAYING) return 0;
    if (g_fieldMovieFlags & (FLD_MVF_RUNNING | FLD_MVF_CAMERA)) return 0;

    GameData *gd = g_gameState->gameData;
    if (gd->flags & (GD_PAUSED | GD_MENU_OPEN | GD_NO_FLIP | GD_HIDE_BG | GD_HIDE_MODELS))
        return 0;
    if ((gd->flags & GD_HIDE_ALL) == GD_HIDE_ALL) return 0;

    FieldMap *fm = gd->ctx.field;
    if (!fm || !is_valid_psx_ptr(fm, sizeof(*fm))) return 0;
    if (!(fm->flags & FLD_MAP_ACTIVE)) return 0;
    if (fm->flags & (FLD_MAP_NO_DRAW | FLD_MAP_CLEAR_ONLY | FLD_MAP_NO_DISPENV | FLD_MAP_SHADOW_MASK))
        return 0;
    if (!fm->area || !is_valid_psx_ptr(fm->area, sizeof(*fm->area))) return 0;
    if (!fm->area->scene || !is_valid_psx_ptr(fm->area->scene, sizeof(*fm->area->scene))) return 0;
    if (!g_fieldBgCtx.data || !is_valid_psx_ptr(g_fieldBgCtx.data, sizeof(BgFile))) return 0;
    if (field_has_active_overlay()) return 0;
    return 1;
}

static void capture_snapshot(FldInterpSnap *dst) {
    __builtin_memset(dst, 0, sizeof(*dst));
    GameData *gd = g_gameState->gameData;
    BgFile *h = g_fieldBgCtx.data;
    dst->field_id = gd->fieldId;
    dst->camera_id = g_fieldBgState.cameraId;
    dst->scroll_x = g_fieldBgState.scroll.x;
    dst->scroll_y = g_fieldBgState.scroll.y;
    dst->screen_x = (s16)h->screenX;
    dst->screen_y = (s16)h->screenY;
    dst->geom_ofs_x = g_fieldBgState.geomOffsetX;
    dst->geom_ofs_y = g_fieldBgState.geomOffsetY;

    if (g_bubbleScript != NULL && g_evtCameraChanged == 0 && !(gd->flags & GD_HIDE_ALL)) {
        dst->bubble_active = 1;
        dst->bubble_variant = g_bubbleVariant;
        dst->bubble_color = g_bubbleColor;
        dst->bubble_half_w = g_bubbleHalfWidth;
        dst->bubble_height = g_bubbleHeight;
        dst->bubble_lift = g_bubbleLift;
    }
    if (g_hereIconTimer > 0 && g_hereIconTimer < 58 && g_evtCameraChanged == 0 &&
        g_evtMode == EVT_MODE_FIELD && !(gd->flags & GD_HIDE_ALL)) {
        dst->here_active = 1;
        dst->here_timer = g_hereIconTimer;
        dst->here_flipped = g_hereIconFlipped;
    }

    FieldObjSlot *list[FLD_INTERP_MAX_SLOTS];
    s32 raw_count = o0a_fld_collectVisibleModels(list);
    if (raw_count > FLD_INTERP_MAX_SLOTS) raw_count = FLD_INTERP_MAX_SLOTS;

    int count = 0;
    for (s32 i = 0; i < raw_count; i++) {
        FieldObjSlot *slot = list[i];
        if (!slot || !is_valid_psx_ptr(slot, sizeof(*slot))) continue;
        ModelObj *mdl = slot->model;
        EvtObject *act = slot->actor;
        if (!mdl || !act || !is_valid_psx_ptr(mdl, sizeof(*mdl)) || !is_valid_psx_ptr(act, sizeof(*act)))
            continue;
        if (!mdl->model || !is_valid_psx_ptr(mdl->model, sizeof(*mdl->model))) continue;
        if (!mdl->boneMatrices || !is_valid_psx_ptr(mdl->boneMatrices, sizeof(MATRIX))) continue;

        int bc = (int)mdl->model->boneCount;
        if (bc <= 0) continue;
        if (bc > FLD_INTERP_MAX_BONES) bc = FLD_INTERP_MAX_BONES;
        if (!is_valid_psx_ptr(mdl->boneMatrices, (uint32_t)bc * (uint32_t)sizeof(MATRIX)))
            continue;

        FldSlotSnap *s = &dst->slots[count++];
        s->slot = slot;
        s->model = mdl;
        s->wm_model = mdl->model;
        s->actor = act;
        s->slot_flags = slot->flags;
        s->pos[0] = act->pos.vx;
        s->pos[1] = act->pos.vy;
        s->pos[2] = act->pos.vz;
        s->rotX = act->pos.rotX;
        s->rotY = act->pos.rotY;
        s->rotZ = act->rotZ;
        s->raw_world = mdl->worldMatrix;
        mat3_decompose(&mdl->worldMatrix,
                       &s->world.q,
                       &s->world.sx,
                       &s->world.sy,
                       &s->world.sz);
        s->world.tx = mdl->worldMatrix.t[0];
        s->world.ty = mdl->worldMatrix.t[1];
        s->world.tz = mdl->worldMatrix.t[2];
        s->bone_count = bc;
        const MATRIX *bones = (const MATRIX *)mdl->boneMatrices;
        for (int b = 0; b < bc; b++) {
            s->raw_bones[b] = bones[b];
            mat3_decompose(&bones[b],
                           &s->bones[b].q,
                           &s->bones[b].sx,
                           &s->bones[b].sy,
                           &s->bones[b].sz);
            s->bones[b].tx = bones[b].t[0];
            s->bones[b].ty = bones[b].t[1];
            s->bones[b].tz = bones[b].t[2];
        }
    }
    dst->slot_count = count;
    dst->valid = 1;
}

static const FldSlotSnap *find_slot_snap(const FldInterpSnap *snap, const FldSlotSnap *cur) {
    for (int i = 0; i < snap->slot_count; i++) {
        const FldSlotSnap *p = &snap->slots[i];
        if (p->model == cur->model && p->actor == cur->actor &&
            p->wm_model == cur->wm_model && p->bone_count == cur->bone_count) {
            return p;
        }
    }
    return NULL;
}

void gl_field_interp_set_enabled(int on) {
    int next = on ? 1 : 0;
    if (fld_interp_on != next) {
        fld_interp_on = next;
        gl_field_interp_reset();
    }
}

int gl_field_interp_enabled(void) {
    return fld_interp_on;
}

void gl_field_interp_reset(void) {
    snap_t2.valid = 0;
    snap_t1.valid = 0;
    snap_t0.valid = 0;
    in_subframe = 0;
    subframe_rendered = 0;
    subframe_ofs_x = 0.0f;
    subframe_ofs_y = 0.0f;
    gl_scene_clear_field_interp_frame();
    gl_backend_reset_cam_hist();
    gl_model_snap_interp();
    gl_model_set_forced_alpha(0, 1.0f);
}

int gl_field_interp_in_subframe(void) {
    return in_subframe;
}

int gl_field_interp_subframe_rendered(void) {
    return subframe_rendered;
}

void gl_field_interp_subpixel_offset(float *out_x, float *out_y) {
    if (out_x) *out_x = subframe_rendered ? subframe_ofs_x : 0.0f;
    if (out_y) *out_y = subframe_rendered ? subframe_ofs_y : 0.0f;
}

void gl_field_interp_on_vsync_begin(unsigned int frames) {
    if (frames != 2 || !field_interp_context_ready()) {
        if (snap_t0.valid || snap_t1.valid || snap_t2.valid || subframe_rendered) {
            gl_field_interp_reset();
        } else if (fld_interp_on && g_gameState && g_gameState->mode == GS_MODE_FIELD) {
            gl_scene_clear_field_interp_frame();
            gl_backend_reset_cam_hist();
            gl_model_snap_interp();
        }
        return;
    }

    FldInterpSnap next;
    capture_snapshot(&next);

    if (snap_t0.valid &&
        snap_t0.field_id == next.field_id &&
        snap_t0.camera_id == next.camera_id &&
        iabs32((s32)next.scroll_x - (s32)snap_t0.scroll_x) <= FLD_INTERP_SCROLL_SNAP &&
        iabs32((s32)next.scroll_y - (s32)snap_t0.scroll_y) <= FLD_INTERP_SCROLL_SNAP) {
        snap_t2 = snap_t1;
        snap_t1 = snap_t0;
    } else {
        /* Wait for consecutive clean ticks before interpolating so the displayed
         * buffer (tick T - 2) is guaranteed free of closing overlays, fades, or cuts. */
        snap_t2.valid = 0;
        snap_t1.valid = 0;
    }
    snap_t0 = next;
}

void gl_field_interp_render_subframe(int sub_idx, int total_subs, int fast_forward) {
    subframe_rendered = 0;
    subframe_ofs_x = 0.0f;
    subframe_ofs_y = 0.0f;
    gl_scene_clear_field_interp_frame();
    if (!fld_interp_on || fast_forward || !gl_backend_is_active() ||
        !g_gameState || g_gameState->mode != GS_MODE_FIELD) {
        gl_model_set_forced_alpha(0, 1.0f);
        return;
    }
    if (!field_interp_context_ready()) {
        if (snap_t0.valid || snap_t1.valid || snap_t2.valid)
            gl_field_interp_reset();
        gl_model_set_forced_alpha(1, 1.0f);
        return;
    }
    if (total_subs != 2 || sub_idx != 1 || !snap_t2.valid || !snap_t1.valid) {
        /* Lock .glb models to exact committed tick on sub == 0 (or warm-up ticks)
         * so wall-clock GlFrameClock never drifts against gl_field_interp. */
        gl_model_set_forced_alpha(1, 1.0f);
        return;
    }

    GameData *gd = g_gameState->gameData;
    FieldScene *scene = gd->ctx.field->area->scene;
    BgFile *h = g_fieldBgCtx.data;

    const u8 orig_drawBuf = gd->drawBuf & 1u;
    const u8 idle = orig_drawBuf ^ 1u;
    PsxDisplayInfo disp;
    psx_gpu_display_info(&disp);
    if (g_gameState->drawEnv[orig_drawBuf].clip.x != disp.x ||
        g_gameState->drawEnv[orig_drawBuf].clip.y != disp.y) {
        gl_model_set_forced_alpha(1, 1.0f);
        return;
    }

    /* Ensure every snapshotted slot pointer is still valid and bound. */
    for (int i = 0; i < snap_t1.slot_count; i++) {
        const FldSlotSnap *c = &snap_t1.slots[i];
        if (!is_valid_psx_ptr(c->slot, sizeof(*c->slot)) ||
            c->slot->model != c->model ||
            c->slot->actor != c->actor ||
            c->model->model != c->wm_model ||
            !c->model->boneMatrices ||
            !is_valid_psx_ptr(c->model->boneMatrices, (uint32_t)c->bone_count * (uint32_t)sizeof(MATRIX))) {
            gl_model_set_forced_alpha(1, 1.0f);
            return;
        }
    }

    /* Save live Tick T actor, worldMatrix, and bone state before applying lerp(T-2, T-1). */
    for (int i = 0; i < snap_t1.slot_count; i++) {
        const FldSlotSnap *c = &snap_t1.slots[i];
        FldLiveSave *ls = &live_saved[i];
        ls->pos[0] = c->actor->pos.vx;
        ls->pos[1] = c->actor->pos.vy;
        ls->pos[2] = c->actor->pos.vz;
        ls->rotX = c->actor->pos.rotX;
        ls->rotY = c->actor->pos.rotY;
        ls->rotZ = c->actor->rotZ;
        ls->raw_world = c->model->worldMatrix;
        const MATRIX *bones = (const MATRIX *)c->model->boneMatrices;
        for (int b = 0; b < c->bone_count; b++) {
            ls->raw_bones[b] = bones[b];
        }
    }

    const u8 saved_cur = g_drawBufs.cur;
    const s32 saved_free = g_drawBufs.freeBytes;
    u32 *const saved_ot = g_ot;
    u8 *const saved_prim = g_primPtr;
    const s16 saved_scroll_x = g_fieldBgState.scroll.x;
    const s16 saved_scroll_y = g_fieldBgState.scroll.y;
    const u16 saved_screen_x = h->screenX;
    const u16 saved_screen_y = h->screenY;
    const s16 saved_geom_ofs_x = g_fieldBgState.geomOffsetX;
    const s16 saved_geom_ofs_y = g_fieldBgState.geomOffsetY;
    unsigned int *const saved_main_ot = psx_main_ot;
    const unsigned int saved_main_ot_n = psx_main_ot_n;
    const unsigned int saved_ot_slot = psx_ot_slot;
    const unsigned int saved_ot_gen = psx_ot_generation;

    const float alpha = 0.5f;
    const s16 interp_scroll_x = (s16)ceil_mid2(snap_t2.scroll_x, snap_t1.scroll_x);
    const s16 interp_scroll_y = (s16)ceil_mid2(snap_t2.scroll_y, snap_t1.scroll_y);
    const s16 interp_screen_x = (s16)floor_mid2(snap_t2.screen_x, snap_t1.screen_x);
    const s16 interp_screen_y = (s16)floor_mid2(snap_t2.screen_y, snap_t1.screen_y);
    const s16 interp_geom_x = (s16)floor_mid2(snap_t2.geom_ofs_x, snap_t1.geom_ofs_x);
    const s16 interp_geom_y = (s16)floor_mid2(snap_t2.geom_ofs_y, snap_t1.geom_ofs_y);

    /* Carry exact +0.5 PS1 px remainder when background screenX/Y and 3D
     * geomOffsetX/Y move in lockstep by an odd delta. */
    const s32 dsx = (s32)snap_t1.screen_x - (s32)snap_t2.screen_x;
    const s32 dsy = (s32)snap_t1.screen_y - (s32)snap_t2.screen_y;
    const s32 dgx = (s32)snap_t1.geom_ofs_x - (s32)snap_t2.geom_ofs_x;
    const s32 dgy = (s32)snap_t1.geom_ofs_y - (s32)snap_t2.geom_ofs_y;
    const float sub_frac_x = (dsx == dgx && ((dsx & 1) != 0)) ? 0.5f : 0.0f;
    const float sub_frac_y = (dsy == dgy && ((dsy & 1) != 0)) ? 0.5f : 0.0f;

    /* Apply interpolated background scroll, screen origin, & 3D geom offset. */
    g_fieldBgState.scroll.x = interp_scroll_x;
    g_fieldBgState.scroll.y = interp_scroll_y;
    h->screenX = (u16)interp_screen_x;
    h->screenY = (u16)interp_screen_y;
    g_fieldBgState.geomOffsetX = interp_geom_x;
    g_fieldBgState.geomOffsetY = interp_geom_y;

    /* Apply interpolated actor, worldMatrix, & skeletal bone transforms. */
    for (int i = 0; i < snap_t1.slot_count; i++) {
        const FldSlotSnap *c = &snap_t1.slots[i];
        const FldSlotSnap *p = find_slot_snap(&snap_t2, c);
        const int snap_only = (!p ||
                               iabs32(c->pos[0] - p->pos[0]) > FLD_INTERP_ACTOR_SNAP ||
                               iabs32(c->pos[1] - p->pos[1]) > FLD_INTERP_ACTOR_SNAP ||
                               iabs32(c->pos[2] - p->pos[2]) > FLD_INTERP_ACTOR_SNAP);
        MATRIX *bones = (MATRIX *)c->model->boneMatrices;
        if (snap_only) {
            c->actor->pos.vx = c->pos[0];
            c->actor->pos.vy = c->pos[1];
            c->actor->pos.vz = c->pos[2];
            c->actor->pos.rotX = c->rotX;
            c->actor->pos.rotY = c->rotY;
            c->actor->rotZ = c->rotZ;
            c->model->worldMatrix = c->raw_world;
            for (int b = 0; b < c->bone_count; b++) {
                bones[b] = c->raw_bones[b];
            }
        } else {
            c->actor->pos.vx = lerp_s32(p->pos[0], c->pos[0], alpha);
            c->actor->pos.vy = lerp_s32(p->pos[1], c->pos[1], alpha);
            c->actor->pos.vz = lerp_s32(p->pos[2], c->pos[2], alpha);
            c->actor->pos.rotX = lerp_angle12_s16(p->rotX, c->rotX, alpha);
            c->actor->pos.rotY = lerp_angle12_u16(p->rotY, c->rotY, alpha);
            c->actor->rotZ = lerp_angle12_s16(p->rotZ, c->rotZ, alpha);
            FldQuat wq = quat_slerp(p->world.q, c->world.q, alpha);
            float wsx = lerp_f32(p->world.sx, c->world.sx, alpha);
            float wsy = lerp_f32(p->world.sy, c->world.sy, alpha);
            float wsz = lerp_f32(p->world.sz, c->world.sz, alpha);
            mat3_compose(wq, wsx, wsy, wsz, &c->model->worldMatrix);
            c->model->worldMatrix.t[0] = lerp_s32(p->world.tx, c->world.tx, alpha);
            c->model->worldMatrix.t[1] = lerp_s32(p->world.ty, c->world.ty, alpha);
            c->model->worldMatrix.t[2] = lerp_s32(p->world.tz, c->world.tz, alpha);
            for (int b = 0; b < c->bone_count; b++) {
                const FldBoneSnap *pb = &p->bones[b];
                const FldBoneSnap *cb = &c->bones[b];
                FldQuat q = quat_slerp(pb->q, cb->q, alpha);
                float sx = lerp_f32(pb->sx, cb->sx, alpha);
                float sy = lerp_f32(pb->sy, cb->sy, alpha);
                float sz = lerp_f32(pb->sz, cb->sz, alpha);
                mat3_compose(q, sx, sy, sz, &bones[b]);
                bones[b].t[0] = lerp_s32(pb->tx, cb->tx, alpha);
                bones[b].t[1] = lerp_s32(pb->ty, cb->ty, alpha);
                bones[b].t[2] = lerp_s32(pb->tz, cb->tz, alpha);
            }
        }
    }

    /* Build scene into idle OT[idle] / prims[idle], targeting currently displayed drawEnv[orig_drawBuf]. */
    gd->drawBuf = idle;
    gfx_setBuffer(idle);
    ClearOTagR(gd->ot[idle], OT_LEN);

    /* 1. Pre-rendered background overlays at interpolated scroll (pure draw). */
    BgOverlay *ovls = (BgOverlay *)((u8 *)h + h->overlayOffset);
    for (u32 j = 0; j < h->overlayCount; j++) {
        if ((ovls[j].flags & FLDBG_OVL_VISIBLE) && ovls[j].cameraId == g_fieldBgState.cameraId) {
            o0a_fldbg_drawOverlay(&ovls[j], g_fieldBgCtx.overlayRgb + j * 3);
        }
    }

    /* 2. 3D field models & shadows at interpolated scroll & bone poses. */
    o0a_fldbg_applyGeomOffset();
    u32 *const orig_ot_ptr = gd->ot[idle];
    gd->ot[idle] = orig_ot_ptr + scene->otBias;
    SetRotMatrix(&gd->viewMatrix);
    SetTransMatrix(&gd->viewMatrix);

    gl_scene_begin_field_interp_frame(disp.x, disp.y);
    in_subframe = 1;
    for (int i = 0; i < snap_t1.slot_count; i++) {
        const FldSlotSnap *c = &snap_t1.slots[i];
        ModelObj *mdl = c->model;
        const MATRIX *bones = (const MATRIX *)mdl->boneMatrices;
        const s32 rx = bones[0].t[0];
        const s32 ry = bones[0].t[1];
        const s32 rz = bones[0].t[2];
        const s32 vz = ((gd->viewMatrix.m[2][0] * rx +
                         gd->viewMatrix.m[2][1] * ry +
                         gd->viewMatrix.m[2][2] * rz) >> 12) + gd->viewMatrix.t[2];
        const s32 z = vz / 4 + scene->otBias;
        if (z < 100 || z > OT_LEN - 100)
            continue;

        const u32 group_cnt = mdl->model->groupCount;
        if (c->slot_flags & FLD_OBJ_CLIP_Y) {
            for (u32 g = 0; g < group_cnt; g++) {
                if (!(mdl->hiddenGroups & (1u << g))) {
                    o0a_fldmdl_projectMeshClipY(mdl, (u8)g);
                    o0a_fldmdl_drawMeshClipY(mdl, (u8)g);
                }
            }
        } else {
            for (u32 g = 0; g < group_cnt; g++) {
                if (!(mdl->hiddenGroups & (1u << g))) {
                    o0a_fldmdl_projectMesh(mdl, (u8)g);
                    o0a_fldmdl_drawMesh(mdl, (u8)g);
                }
            }
        }
        o0a_fld_drawShadow(scene->shadows, c->actor->modelSlot);
    }
    in_subframe = 0;

    gd->ot[idle] = orig_ot_ptr;
    o0a_fldbg_resetGeomOffset();

    /* 3. Field 3D sprites (!/? icons, sparkles) without advancing sprite frame. */
    if (!(gd->flags & GD_HIDE_SPRITES) && scene->sprites &&
        is_valid_psx_ptr(scene->sprites, sizeof(FieldSpriteSet))) {
        FieldSpriteSet *ss = scene->sprites;
        enum { MAX_SAVED_SPRITES = 32 };
        s16 saved_spr_frame[MAX_SAVED_SPRITES];
        s16 saved_spr_pos[MAX_SAVED_SPRITES][3];
        const int sc = (ss->count <= MAX_SAVED_SPRITES) ? (int)ss->count : MAX_SAVED_SPRITES;
        if (sc > 0 && ss->entries && is_valid_psx_ptr(ss->entries, (uint32_t)sc * sizeof(FieldSprite))) {
            for (int i = 0; i < sc; i++) {
                saved_spr_frame[i] = ss->entries[i].frame;
                saved_spr_pos[i][0] = ss->entries[i].pos[0];
                saved_spr_pos[i][1] = ss->entries[i].pos[1];
                saved_spr_pos[i][2] = ss->entries[i].pos[2];
            }
            o0a_fld_drawSprites();
            for (int i = 0; i < sc; i++) {
                ss->entries[i].frame = saved_spr_frame[i];
                ss->entries[i].pos[0] = saved_spr_pos[i][0];
                ss->entries[i].pos[1] = saved_spr_pos[i][1];
                ss->entries[i].pos[2] = saved_spr_pos[i][2];
            }
        }
    }

    /* 4. Field interaction icons (!/? bubble & SELECT hand pointer) anchored
     *    to the interpolated player position and geomOffset (main OT slot 0). */
    if (!(gd->flags & GD_HIDE_ALL) && g_evtState != NULL &&
        ((snap_t2.bubble_active && snap_t1.bubble_active) ||
         (snap_t2.here_active && snap_t1.here_active))) {
        EvtObject *player = evt_getPlayer();
        if (player != NULL && is_valid_psx_ptr(player, sizeof(*player)) &&
            player->kind == EVT_KIND_ACTOR) {
            u32 *const saved_pen_ot = g_penOt;
            u8 **const saved_pen_pkt = g_penPktPtr;
            u8 *const saved_msg_start = g_msgDrawPktStart;
            const s32 saved_msg_mode = g_msgDrawBufMode;
            const PenPos saved_pen_pos = g_penPos;

            msg_beginDraw();

            if (snap_t2.bubble_active && snap_t1.bubble_active) {
                const s32 saved_bvar = g_bubbleVariant;
                const s32 saved_bcol = g_bubbleColor;
                const s32 saved_bhw = g_bubbleHalfWidth;
                const s32 saved_bh = g_bubbleHeight;
                const s32 saved_blift = g_bubbleLift;

                g_bubbleVariant = snap_t1.bubble_variant;
                g_bubbleColor = lerp_s32(snap_t2.bubble_color, snap_t1.bubble_color, alpha);
                g_bubbleHalfWidth = lerp_s32(snap_t2.bubble_half_w, snap_t1.bubble_half_w, alpha);
                g_bubbleHeight = lerp_s32(snap_t2.bubble_height, snap_t1.bubble_height, alpha);
                g_bubbleLift = lerp_s32(snap_t2.bubble_lift, snap_t1.bubble_lift, alpha);

                pen_begin();
                evt_setDrawPosAtObject(player, -2, 0);
                msg_drawPlayerBubble();
                pen_end();

                g_bubbleVariant = saved_bvar;
                g_bubbleColor = saved_bcol;
                g_bubbleHalfWidth = saved_bhw;
                g_bubbleHeight = saved_bh;
                g_bubbleLift = saved_blift;
            }

            if (snap_t2.here_active && snap_t1.here_active) {
                Unk80068790 *sprite = &g_hereIconSprite;
                pen_begin();
                pen_pushPos();
                evt_setDrawPosAtObject(player, 0, 0);
                s32 pos = g_penPos.w;
                if ((pos >> 16) < 16) {
                    pen_setPos(pos & 0xFFFF, 16);
                }
                pen_move(0, -((snap_t1.here_timer >> 2) % 3));
                POLY_FT4 *poly = pen_addPolyFT4();
                poly->x1 = poly->x3 = poly->x0;
                s32 x = poly->x0;
                s32 nx = snap_t1.here_flipped ? (x + sprite->w) : (x - sprite->w);
                poly->x2 = poly->x0 = nx;
                poly->y2 = poly->y3 = poly->y0;
                poly->y1 = poly->y0 = poly->y0 - sprite->h;
                poly->u0 = poly->u2 = sprite->u;
                poly->v0 = poly->v1 = sprite->v;
                poly->u1 = poly->u3 = sprite->u + sprite->w - (u8)snap_t1.here_flipped;
                poly->v2 = poly->v3 = sprite->v + sprite->h;
                poly->tpage = getTPage(0, 2, VRAM_UI_SHEET_X, VRAM_UI_SHEET_Y);
                poly->clut = sprite->clut;
                pen_popPos();
                pen_end();
            }

            g_penOt = saved_pen_ot;
            g_penPktPtr = saved_pen_pkt;
            g_msgDrawPktStart = saved_msg_start;
            g_msgDrawBufMode = saved_msg_mode;
            g_penPos = saved_pen_pos;
        }
    }

    gl_backend_set_interp_subframe(1);
    /* At 1x, a half-pixel lands on raster sample centers. Apply it at
     * presentation so the center and wings share the same sample grid. */
    if (gl_backend_scale() > 1)
        gl_backend_set_interp_subframe_offset(sub_frac_x, sub_frac_y);
    DrawOTagEnv(&gd->ot[idle][OT_LAST], &g_gameState->drawEnv[orig_drawBuf]);
    gl_backend_flush();
    gl_backend_set_interp_subframe(0);

    /* Restore psx_main_ot metadata clobbered by ClearOTagR(gd->ot[idle], OT_LEN). */
    psx_main_ot = saved_main_ot;
    psx_main_ot_n = saved_main_ot_n;
    psx_ot_slot = saved_ot_slot;
    psx_ot_generation = saved_ot_gen;

    gl_scene_finish_field_interp_frame();
    gl_model_set_forced_alpha(1, 1.0f);
    subframe_ofs_x = sub_frac_x;
    subframe_ofs_y = sub_frac_y;
    subframe_rendered = 1;

    /* Restore all live Tick T actor, worldMatrix, bone, scroll, BgFile, and packet-buffer state verbatim. */
    for (int i = 0; i < snap_t1.slot_count; i++) {
        const FldSlotSnap *c = &snap_t1.slots[i];
        const FldLiveSave *ls = &live_saved[i];
        c->actor->pos.vx = ls->pos[0];
        c->actor->pos.vy = ls->pos[1];
        c->actor->pos.vz = ls->pos[2];
        c->actor->pos.rotX = ls->rotX;
        c->actor->pos.rotY = ls->rotY;
        c->actor->rotZ = ls->rotZ;
        c->model->worldMatrix = ls->raw_world;
        MATRIX *bones = (MATRIX *)c->model->boneMatrices;
        for (int b = 0; b < c->bone_count; b++) {
            bones[b] = ls->raw_bones[b];
        }
    }
    g_fieldBgState.scroll.x = saved_scroll_x;
    g_fieldBgState.scroll.y = saved_scroll_y;
    h->screenX = saved_screen_x;
    h->screenY = saved_screen_y;
    g_fieldBgState.geomOffsetX = saved_geom_ofs_x;
    g_fieldBgState.geomOffsetY = saved_geom_ofs_y;
    g_drawBufs.cur = saved_cur;
    g_drawBufs.freeBytes = saved_free;
    g_ot = saved_ot;
    g_primPtr = saved_prim;
    gd->drawBuf = orig_drawBuf;
}

void gl_field_interp_post_present(void) {
    subframe_rendered = 0;
    subframe_ofs_x = 0.0f;
    subframe_ofs_y = 0.0f;
    gl_scene_clear_field_interp_frame();
    gl_model_set_forced_alpha(0, 1.0f);
}
