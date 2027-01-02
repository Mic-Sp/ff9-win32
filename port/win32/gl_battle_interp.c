/* Opt-in 60 FPS sub-frame interpolation for Battle (mode == 2, VSync(4)).
 *
 * Phase alignment:
 *   Battle runs at 15 Hz (vsyncMode == 4), split across two VSync calls in
 *   btlui_waitFrame():
 *     1. VSync(3) (VBlanks 0, 1, 2; g_btluiState.frameReady == 0)
 *     2. VSync(0) (VBlank 3; g_btluiState.frameReady == 1)
 *
 *   On logic tick T (gd->drawBuf == B):
 *     - During VSync(3), the display shows dispEnv[B ^ 1] == drawEnv[B]
 *       (tick T - 2), drawEnv[B ^ 1] holds tick T - 1 waiting for VBlank 3,
 *       OT[B]/work->ot[B]/prims[B] hold tick T waiting for btl_endFrame(),
 *       and OT[B ^ 1]/work->ot[B ^ 1]/prims[B ^ 1] are completely idle.
 *     - VBlank 0 (sub == 0): render lerp(T - 2, T - 1, 1/4) into drawEnv[B]
 *                            using idle OT[B ^ 1], before the VBlank UI draw.
 *     - VBlank 1 (sub == 1): same at alpha = 2/4.
 *     - VBlank 2 (sub == 2): same at alpha = 3/4.
 *     - VBlank 3 (sub == 3): VSync(0) flips naturally to drawEnv[B ^ 1]
 *                            (tick T - 1, alpha = 4/4 = 1.0) with fresh UI.
 *
 * Every mutated camera, unit, bone, banner, popup, and BG global is saved
 * before sub-frame rendering and restored verbatim immediately afterward so
 * 15 Hz battle simulation stays bit-identical. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "psyq_port.h"
#include "ovl_0b.h"
#pragma GCC diagnostic pop

#include <stdint.h>

#include "gl_backend.h"
#include "gl_battle_interp.h"
#include "gl_scene.h"
#include "gp0.h"

/* Avoid <math.h> conflicts with psyq.h declarations. */
extern float sqrtf(float);
extern float acosf(float);
extern float sinf(float);

extern const u32 *psx_gpu_packet;

/* Overlay 0x0B functions linked with the o0b_ namespace prefix. */
extern u8 *o0b_btlbg_draw(MATRIX *view, s32 bgData, s32 prim, u32 *ot, s32 bgOt);
extern void o0b_btl_updateModelVisibility(BtlModel *model);
extern void o0b_btl_projectMesh(BtlModel *model, u8 meshIndex);
extern u8 *o0b_btl_drawMesh(BtlModel *model, u8 meshIndex, u8 *prim);
extern u8 *o0b_btl_drawShadow(BtlShadow *shadows, s32 slot, s32 groundY, s32 bones, u8 *prim);
extern void o0b_btl_drawActiveMarker(GameData *gd, Battle *battle, BtlUnit *unit);
extern BtlUnit *o0b_btlui_getActiveUnit(void);
extern u8 *o0b_btl_drawPopups(u8 *pkt);
extern u8 *o0b_btl_buildBanner(u8 *pkt);
extern s32 *o0b_btl_getBannerOt(s32 drawBuf);

enum {
    BTL_INTERP_MAX_UNITS = 10,
    BTL_INTERP_MAX_BONES = 64,
    BTL_INTERP_UNIT_SNAP_POS = 1024,
    BTL_INTERP_CAM_SNAP_PROJ = 160,
};

typedef struct {
    float w, x, y, z;
} BtlQuat;

typedef struct {
    BtlQuat q;
    float sx, sy, sz;
    s32 tx, ty, tz;
} BtlBoneSnap;

typedef struct {
    BtlModel *model;
    BtlModelHeader *header;
    u16 orig_flags;
    s32 orig_prims;
    int bone_count;
    MATRIX matrix;
    MATRIX raw_bones[BTL_INTERP_MAX_BONES];
    BtlBoneSnap bones[BTL_INTERP_MAX_BONES];
} BtlModelSnap;

typedef struct {
    BtlUnit *unit;
    s32 pos[3];
    u32 flags;
    u8 koState;
    u8 shadowBone;
    u8 shadowDirBone;
    BtlModelSnap body;
    BtlModelSnap weapon;
} BtlUnitSnap;

typedef struct {
    int valid;
    MATRIX view_mat;
    BtlQuat cam_q;
    float cam_eye[3];
    s32 proj_dist;
    int fx_active;
    int unit_count;
    BtlUnitSnap units[BTL_INTERP_MAX_UNITS];
} BtlInterpSnap;

static int btl_interp_on = 0; /* default OFF (shared F5 toggle) */
static BtlInterpSnap snap_t2;
static BtlInterpSnap snap_t1;
static BtlInterpSnap snap_t0;
static int cycle_active;
static int cycle_sub;
static int in_subframe;
static int subframe_redrawn;

static inline float fabs_f32(float v) {
    return (v < 0.0f) ? -v : v;
}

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

static inline float lerp_f32(float a, float b, float t) {
    return a + (b - a) * t;
}

static BtlQuat quat_normalize(BtlQuat q) {
    float len_sq = q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z;
    if (len_sq < 1e-12f) {
        BtlQuat id = { 1.0f, 0.0f, 0.0f, 0.0f };
        return id;
    }
    float inv = 1.0f / sqrtf(len_sq);
    q.w *= inv;
    q.x *= inv;
    q.y *= inv;
    q.z *= inv;
    return q;
}

static BtlQuat mat3_to_quat(float m00, float m01, float m02,
                            float m10, float m11, float m12,
                            float m20, float m21, float m22) {
    BtlQuat q;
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

static void mat3_decompose(const MATRIX *m, BtlQuat *out_q,
                           float *out_sx, float *out_sy, float *out_sz) {
    const float inv = 1.0f / 4096.0f;
    float c0x = (float)m->m[0][0] * inv, c0y = (float)m->m[1][0] * inv, c0z = (float)m->m[2][0] * inv;
    float c1x = (float)m->m[0][1] * inv, c1y = (float)m->m[1][1] * inv, c1z = (float)m->m[2][1] * inv;
    float c2x = (float)m->m[0][2] * inv, c2y = (float)m->m[1][2] * inv, c2z = (float)m->m[2][2] * inv;

    float sx = sqrtf(c0x * c0x + c0y * c0y + c0z * c0z);
    float sy = sqrtf(c1x * c1x + c1y * c1y + c1z * c1z);
    float sz = sqrtf(c2x * c2x + c2y * c2y + c2z * c2z);
    if (sx < 1e-5f || sy < 1e-5f || sz < 1e-5f) {
        BtlQuat id = { 1.0f, 0.0f, 0.0f, 0.0f };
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

static void quat_to_mat3(BtlQuat q, float r[3][3]) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;

    r[0][0] = 1.0f - 2.0f * (yy + zz);
    r[0][1] = 2.0f * (xy - wz);
    r[0][2] = 2.0f * (xz + wy);
    r[1][0] = 2.0f * (xy + wz);
    r[1][1] = 1.0f - 2.0f * (xx + zz);
    r[1][2] = 2.0f * (yz - wx);
    r[2][0] = 2.0f * (xz - wy);
    r[2][1] = 2.0f * (yz + wx);
    r[2][2] = 1.0f - 2.0f * (xx + yy);
}

static void mat3_compose(BtlQuat q, float sx, float sy, float sz, MATRIX *dst) {
    float r[3][3];
    quat_to_mat3(q, r);
    const float f0 = sx * 4096.0f;
    const float f1 = sy * 4096.0f;
    const float f2 = sz * 4096.0f;
    dst->m[0][0] = clamp_s16(round_f32(r[0][0] * f0));
    dst->m[1][0] = clamp_s16(round_f32(r[1][0] * f0));
    dst->m[2][0] = clamp_s16(round_f32(r[2][0] * f0));
    dst->m[0][1] = clamp_s16(round_f32(r[0][1] * f1));
    dst->m[1][1] = clamp_s16(round_f32(r[1][1] * f1));
    dst->m[2][1] = clamp_s16(round_f32(r[2][1] * f1));
    dst->m[0][2] = clamp_s16(round_f32(r[0][2] * f2));
    dst->m[1][2] = clamp_s16(round_f32(r[1][2] * f2));
    dst->m[2][2] = clamp_s16(round_f32(r[2][2] * f2));
}

static BtlQuat quat_slerp(BtlQuat a, BtlQuat b, float t) {
    float dot = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    if (dot < 0.0f) {
        dot = -dot;
        b.w = -b.w; b.x = -b.x; b.y = -b.y; b.z = -b.z;
    }
    if (dot > 0.9995f) {
        BtlQuat r = {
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
    if (sin_theta < 1e-6f) {
        return a;
    }
    float wa = sinf((1.0f - t) * theta) / sin_theta;
    float wb = sinf(t * theta) / sin_theta;
    BtlQuat r = {
        a.w * wa + b.w * wb,
        a.x * wa + b.x * wb,
        a.y * wa + b.y * wb,
        a.z * wa + b.z * wb
    };
    return quat_normalize(r);
}

static void cam_extract_eye(const MATRIX *view, float out_eye[3]) {
    const float inv = 1.0f / 4096.0f;
    float r00 = (float)view->m[0][0] * inv, r01 = (float)view->m[0][1] * inv, r02 = (float)view->m[0][2] * inv;
    float r10 = (float)view->m[1][0] * inv, r11 = (float)view->m[1][1] * inv, r12 = (float)view->m[1][2] * inv;
    float r20 = (float)view->m[2][0] * inv, r21 = (float)view->m[2][1] * inv, r22 = (float)view->m[2][2] * inv;
    float tx = (float)view->t[0];
    float ty = (float)view->t[1];
    float tz = (float)view->t[2];
    /* view.t = -R * eye  =>  eye = -R^T * view.t */
    out_eye[0] = -(r00 * tx + r10 * ty + r20 * tz);
    out_eye[1] = -(r01 * tx + r11 * ty + r21 * tz);
    out_eye[2] = -(r02 * tx + r12 * ty + r22 * tz);
}

static void mat_to_f4x4(const MATRIX *src, float dst[16]) {
    const float inv = 1.0f / 4096.0f;
    dst[0]  = (float)src->m[0][0] * inv;
    dst[1]  = (float)src->m[1][0] * inv;
    dst[2]  = (float)src->m[2][0] * inv;
    dst[3]  = 0.0f;
    dst[4]  = (float)src->m[0][1] * inv;
    dst[5]  = (float)src->m[1][1] * inv;
    dst[6]  = (float)src->m[2][1] * inv;
    dst[7]  = 0.0f;
    dst[8]  = (float)src->m[0][2] * inv;
    dst[9]  = (float)src->m[1][2] * inv;
    dst[10] = (float)src->m[2][2] * inv;
    dst[11] = 0.0f;
    dst[12] = (float)src->t[0];
    dst[13] = (float)src->t[1];
    dst[14] = (float)src->t[2];
    dst[15] = 1.0f;
}

static int is_valid_psx_ptr(const void *p, uint32_t size) {
    const uintptr_t addr = (uintptr_t)p;
    if (addr < 0x10000000u || addr >= 0x10200000u) return 0;
    if (addr + size > 0x10200000u || addr + size < addr) return 0;
    return 1;
}

static int btlfx_is_active(void) {
    if (!g_btlfxEnv || !is_valid_psx_ptr(g_btlfxEnv, sizeof(*g_btlfxEnv)))
        return 0;
    if (!g_btlfxEnv->state || !is_valid_psx_ptr(g_btlfxEnv->state, sizeof(*g_btlfxEnv->state)))
        return 0;
    return (g_btlfxEnv->state->phase != BTLFX_PHASE_IDLE);
}

static int battle_interp_context_ready(void) {
    if (!g_gameState || !g_gameState->gameData) return 0;
    if (g_gameState->mode != GS_MODE_BATTLE) return 0;
    if (g_gameState->flags & (GS_RESET | GS_BTL_LEAVE | GS_BTL_NEXT)) return 0;
    if (g_gameState->vsyncMode != 4) return 0;

    GameData *gd = g_gameState->gameData;
    if (gd->flags & (GD_PAUSED | GD_NO_FLIP)) return 0;
    if ((gd->flags & GD_HIDE_ALL) == GD_HIDE_ALL) return 0;

    Battle *bt = gd->ctx.battle;
    if (!bt || !is_valid_psx_ptr(bt, sizeof(*bt))) return 0;
    if (!bt->work || !is_valid_psx_ptr(bt->work, sizeof(*bt->work))) return 0;
    if (!bt->work->bgData) return 0;
    if (bt->flags & (BTL_FLAG_OVER | BTL_FLAG_DISC_COVER_OPEN | BTL_FLAG_NO_DRAW)) return 0;
    if ((bt->loadFlags & BTL_LOAD_READY) != BTL_LOAD_READY) return 0;
    if (g_btluiState.started == 0) return 0;
    if (bt->phase < BTL_PHASE_INTRO || bt->phase > BTL_PHASE_EXIT_OTHER) return 0;
    return 1;
}

static void capture_model(BtlModelSnap *dst, BtlModel *mdl) {
    dst->model = NULL;
    dst->header = NULL;
    dst->orig_flags = 0;
    dst->orig_prims = 0;
    dst->bone_count = 0;
    if (!mdl || !is_valid_psx_ptr(mdl, sizeof(*mdl))) return;
    if (!mdl->header || !is_valid_psx_ptr(mdl->header, sizeof(*mdl->header))) return;
    if (!mdl->bones || !is_valid_psx_ptr(mdl->bones, sizeof(MATRIX))) return;

    int bc = (int)mdl->header->boneCount;
    if (bc <= 0) return;
    if (bc > BTL_INTERP_MAX_BONES) bc = BTL_INTERP_MAX_BONES;
    if (!is_valid_psx_ptr(mdl->bones, (uint32_t)bc * (uint32_t)sizeof(MATRIX))) return;

    dst->model = mdl;
    dst->header = mdl->header;
    dst->orig_flags = mdl->flags;
    dst->orig_prims = mdl->prims;
    dst->bone_count = bc;
    dst->matrix = mdl->matrix;
    const MATRIX *bones = (const MATRIX *)mdl->bones;
    for (int i = 0; i < bc; i++) {
        dst->raw_bones[i] = bones[i];
        mat3_decompose(&bones[i],
                       &dst->bones[i].q,
                       &dst->bones[i].sx,
                       &dst->bones[i].sy,
                       &dst->bones[i].sz);
        dst->bones[i].tx = bones[i].t[0];
        dst->bones[i].ty = bones[i].t[1];
        dst->bones[i].tz = bones[i].t[2];
    }
}

static void capture_snapshot(BtlInterpSnap *dst) {
    __builtin_memset(dst, 0, sizeof(*dst));
    GameData *gd = g_gameState->gameData;
    Battle *bt = gd->ctx.battle;

    dst->view_mat = gd->viewMatrix;
    float dummy_sx, dummy_sy, dummy_sz;
    mat3_decompose(&gd->viewMatrix, &dst->cam_q, &dummy_sx, &dummy_sy, &dummy_sz);
    cam_extract_eye(&gd->viewMatrix, dst->cam_eye);
    dst->proj_dist = gd->projDist;
    dst->fx_active = btlfx_is_active();

    int count = 0;
    for (BtlUnit *u = bt->unitList;
         u != NULL && count < BTL_INTERP_MAX_UNITS && is_valid_psx_ptr(u, sizeof(*u));
         u = u->next) {
        if ((u->flags >> BTL_UNIT_HIDDEN_BIT) & 1)
            continue;
        if (!u->model || !is_valid_psx_ptr(u->model, sizeof(*u->model)))
            continue;
        BtlUnitSnap *s = &dst->units[count++];
        s->unit = u;
        s->pos[0] = u->pos[0];
        s->pos[1] = u->pos[1];
        s->pos[2] = u->pos[2];
        s->flags = u->flags;
        s->koState = u->koState;
        s->shadowBone = u->shadowBone;
        s->shadowDirBone = u->shadowDirBone;
        capture_model(&s->body, u->model);
        capture_model(&s->weapon, u->weaponModel);
    }
    dst->unit_count = count;
    dst->valid = 1;
}

static const BtlUnitSnap *find_unit_snap(const BtlInterpSnap *snap, const BtlUnit *unit) {
    for (int i = 0; i < snap->unit_count; i++) {
        if (snap->units[i].unit == unit)
            return &snap->units[i];
    }
    return NULL;
}

static void apply_model_interp(const BtlModelSnap *m1, const BtlModelSnap *m2, float alpha, int snap_only) {
    if (!m1->model || m1->bone_count <= 0) return;
    MATRIX *bones = (MATRIX *)m1->model->bones;
    const int can_lerp = (!snap_only && m2 &&
                          m2->model == m1->model &&
                          m2->header == m1->header &&
                          m2->bone_count == m1->bone_count);
    if (!can_lerp) {
        for (int i = 0; i < m1->bone_count; i++) {
            bones[i] = m1->raw_bones[i];
        }
        return;
    }
    for (int i = 0; i < m1->bone_count; i++) {
        const BtlBoneSnap *b2 = &m2->bones[i];
        const BtlBoneSnap *b1 = &m1->bones[i];
        BtlQuat q = quat_slerp(b2->q, b1->q, alpha);
        float sx = lerp_f32(b2->sx, b1->sx, alpha);
        float sy = lerp_f32(b2->sy, b1->sy, alpha);
        float sz = lerp_f32(b2->sz, b1->sz, alpha);
        mat3_compose(q, sx, sy, sz, &bones[i]);
        bones[i].t[0] = lerp_s32(b2->tx, b1->tx, alpha);
        bones[i].t[1] = lerp_s32(b2->ty, b1->ty, alpha);
        bones[i].t[2] = lerp_s32(b2->tz, b1->tz, alpha);
    }
}

static void restore_model(const BtlModelSnap *m1) {
    if (!m1->model) return;
    m1->model->flags = m1->orig_flags;
    m1->model->prims = m1->orig_prims;
    MATRIX *bones = (MATRIX *)m1->model->bones;
    for (int i = 0; i < m1->bone_count; i++) {
        bones[i] = m1->raw_bones[i];
    }
}

static u8 *draw_model_meshes(BtlModel *model, u8 *prim) {
    if (!model || !model->header) return prim;
    model->prims = 0;
    o0b_btl_updateModelVisibility(model);
    model->flags &= ~BTL_MODEL_DRAWN;
    const u32 meshCount = model->header->meshCount;
    for (u32 m = 0; m < meshCount; m++) {
        if (!(model->hiddenMeshes & (1u << m))) {
            o0b_btl_projectMesh(model, (u8)m);
            prim = o0b_btl_drawMesh(model, (u8)m, prim);
            model->flags |= BTL_MODEL_DRAWN;
        }
    }
    return prim;
}

void gl_battle_interp_set_enabled(int on) {
    int next = on ? 1 : 0;
    if (btl_interp_on != next) {
        btl_interp_on = next;
        gl_battle_interp_reset();
    }
}

int gl_battle_interp_enabled(void) {
    return btl_interp_on;
}

void gl_battle_interp_reset(void) {
    snap_t2.valid = 0;
    snap_t1.valid = 0;
    snap_t0.valid = 0;
    cycle_active = 0;
    cycle_sub = 0;
    in_subframe = 0;
    subframe_redrawn = 0;
    gl_scene_clear_battle_interp_cam();
}

int gl_battle_interp_in_subframe(void) {
    return in_subframe;
}

int gl_battle_interp_subframe_redrawn(void) {
    return subframe_redrawn;
}

void gl_battle_interp_on_vsync_begin(unsigned int frames) {
    if (!battle_interp_context_ready()) {
        gl_battle_interp_reset();
        return;
    }
    /* VBlank 3 is btlui_waitFrame()'s final VSync(0) with frameReady == 1;
     * do not advance the 3-tick snapshot ring. */
    if (g_btluiState.frameReady != 0) {
        cycle_sub = 3;
        return;
    }

    snap_t2 = snap_t1;
    snap_t1 = snap_t0;
    capture_snapshot(&snap_t0);
    cycle_active = (frames == 3 && snap_t2.valid && snap_t1.valid) ? 1 : 0;
    cycle_sub = 0;
}

void gl_battle_interp_render_subframe(int fast_forward) {
    const int sub = cycle_sub;
    cycle_sub++;
    subframe_redrawn = 0;

    if (!btl_interp_on || fast_forward) return;
    if (!cycle_active || sub < 0 || sub > 2) return;
    if (!gl_backend_is_active()) return;
    if (!battle_interp_context_ready()) return;
    if (!snap_t2.valid || !snap_t1.valid) return;

    /* Skip sub-frame re-render during active spell/summon/slash VFX or fades. */
    if (snap_t2.fx_active || snap_t1.fx_active || btlfx_is_active()) return;
    {
        int f_sub = 0, f_hid = 0;
        uint8_t f_r = 0, f_g = 0, f_b = 0;
        if (gl_scene_current_fade(&f_sub, &f_r, &f_g, &f_b, &f_hid) || f_hid)
            return;
    }

    GameData *gd = g_gameState->gameData;
    Battle *battle = gd->ctx.battle;
    Battle11C0 *work = battle->work;
    const u8 orig_drawBuf = gd->drawBuf & 1u;
    const u8 idle = orig_drawBuf ^ 1u;

    /* Compute interpolated camera with hard-cut snap threshold. */
    const float alpha = (float)(sub + 1) * 0.25f;
    float qdot = snap_t2.cam_q.w * snap_t1.cam_q.w +
                 snap_t2.cam_q.x * snap_t1.cam_q.x +
                 snap_t2.cam_q.y * snap_t1.cam_q.y +
                 snap_t2.cam_q.z * snap_t1.cam_q.z;
    if (qdot < 0.0f) qdot = -qdot;
    const int cam_cut = (fabs_f32(snap_t1.cam_eye[0] - snap_t2.cam_eye[0]) > 1200.0f ||
                         fabs_f32(snap_t1.cam_eye[1] - snap_t2.cam_eye[1]) > 1200.0f ||
                         fabs_f32(snap_t1.cam_eye[2] - snap_t2.cam_eye[2]) > 1200.0f ||
                         qdot < 0.965f ||
                         iabs32(snap_t1.proj_dist - snap_t2.proj_dist) > BTL_INTERP_CAM_SNAP_PROJ);

    MATRIX interp_view;
    const s32 interp_proj = cam_cut ? snap_t1.proj_dist : lerp_s32(snap_t2.proj_dist, snap_t1.proj_dist, alpha);
    const MATRIX *view0 = &snap_t2.view_mat;
    const MATRIX *view1 = &snap_t1.view_mat;
    const int same_view = __builtin_memcmp(view0->m, view1->m, sizeof(view1->m)) == 0 &&
                          __builtin_memcmp(view0->t, view1->t, sizeof(view1->t)) == 0;
    /* Rebuilding an unchanged fixed-point view can shift projected pixels between subframes and VBlank 3. */
    if (cam_cut || same_view) {
        interp_view = *view1;
    } else {
        BtlQuat iq = quat_slerp(snap_t2.cam_q, snap_t1.cam_q, alpha);
        float ieye[3] = {
            lerp_f32(snap_t2.cam_eye[0], snap_t1.cam_eye[0], alpha),
            lerp_f32(snap_t2.cam_eye[1], snap_t1.cam_eye[1], alpha),
            lerp_f32(snap_t2.cam_eye[2], snap_t1.cam_eye[2], alpha)
        };
        float r[3][3];
        quat_to_mat3(iq, r);
        mat3_compose(iq, 1.0f, 1.0f, 1.0f, &interp_view);
        /* view.t = -R * eye */
        interp_view.t[0] = round_f32(-(r[0][0] * ieye[0] + r[0][1] * ieye[1] + r[0][2] * ieye[2]));
        interp_view.t[1] = round_f32(-(r[1][0] * ieye[0] + r[1][1] * ieye[1] + r[1][2] * ieye[2]));
        interp_view.t[2] = round_f32(-(r[2][0] * ieye[0] + r[2][1] * ieye[1] + r[2][2] * ieye[2]));
    }

    /* Save all globals mutated during scene submission. */
    const MATRIX saved_view = gd->viewMatrix;
    const s32 saved_proj = gd->projDist;
    const s32 saved_bg_frame = g_btlbgFrame;
    const s32 saved_bg_paused = g_btlbgScrollPaused;
    const s32 saved_bg_texanim = g_btlbgTexAnimCount;
    const s32 saved_bg_sky = g_btlbgSkyAngle;
    const Unk801051F0 saved_banner = g_btlBanner;
    const BtlPopupRing saved_popups = battle->popups;
    const u32 *const saved_gpu_packet = psx_gpu_packet;
    Gp0Saved saved_gp0;
    gp0_save(&saved_gp0);

    int draw_x, draw_y, draw_w, draw_h;
    psx_gpu_draw_area(&draw_x, &draw_y, &draw_w, &draw_h);
    DRAWENV restore_env = g_gameState->drawEnv[idle];
    restore_env.clip = (RECT){draw_x, draw_y, draw_w, draw_h};
    restore_env.isbg = 0;

    /* Apply interpolated camera and unit poses. */
    gd->viewMatrix = interp_view;
    gd->projDist = (s16)interp_proj;
    SetGeomScreen(gd->projDist);

    for (int i = 0; i < snap_t1.unit_count; i++) {
        const BtlUnitSnap *u1 = &snap_t1.units[i];
        const BtlUnitSnap *u2 = find_unit_snap(&snap_t2, u1->unit);
        const int unit_snap_only = (!u2 ||
                                    iabs32((u1->pos[0] >> 16) - (u2->pos[0] >> 16)) > BTL_INTERP_UNIT_SNAP_POS ||
                                    iabs32((u1->pos[1] >> 16) - (u2->pos[1] >> 16)) > BTL_INTERP_UNIT_SNAP_POS ||
                                    iabs32((u1->pos[2] >> 16) - (u2->pos[2] >> 16)) > BTL_INTERP_UNIT_SNAP_POS);
        if (unit_snap_only) {
            u1->unit->pos[0] = u1->pos[0];
            u1->unit->pos[1] = u1->pos[1];
            u1->unit->pos[2] = u1->pos[2];
        } else {
            u1->unit->pos[0] = lerp_s32(u2->pos[0], u1->pos[0], alpha);
            u1->unit->pos[1] = lerp_s32(u2->pos[1], u1->pos[1], alpha);
            u1->unit->pos[2] = lerp_s32(u2->pos[2], u1->pos[2], alpha);
        }
        apply_model_interp(&u1->body, u2 ? &u2->body : NULL, alpha, unit_snap_only);
        apply_model_interp(&u1->weapon, u2 ? &u2->weapon : NULL, alpha, unit_snap_only);
    }

    /* Build scene into the idle ordering table & primitive buffer, targeting
     * drawEnv[orig_drawBuf] (currently displayed on screen). */
    gd->drawBuf = idle;
    unsigned int *const saved_main_ot = psx_main_ot;
    const unsigned int saved_main_ot_n = psx_main_ot_n;
    const unsigned int saved_ot_slot = psx_ot_slot;
    const unsigned int saved_ot_gen = psx_ot_generation;
    ClearOTagR(gd->ot[idle] - OT_PAD, OT_LEN + 2 * OT_PAD);
    ClearOTagR((u32 *)work->ot[idle], BTL_BG_OT_LEN);
    ClearOTagR((u32 *)o0b_btl_getBannerOt(idle), 1);

    setlen(&g_btlFrameStartStp[idle].mainStp, PRIM_LEN(DR_STP));
    ((u32 *)&g_btlFrameStartStp[idle].mainStp)[1] = GPU_STP(0, 0);
    ((u32 *)&g_btlFrameStartStp[idle].mainStp)[2] = 0;
    addPrim(gd->ot[idle], &g_btlFrameStartStp[idle].mainStp);
    setlen(&g_btlFrameStartStp[idle].bgStp, PRIM_LEN(DR_STP));
    ((u32 *)&g_btlFrameStartStp[idle].bgStp)[1] = GPU_STP(0, 0);
    ((u32 *)&g_btlFrameStartStp[idle].bgStp)[2] = 0;
    addPrim((u32 *)work->ot[idle], &g_btlFrameStartStp[idle].bgStp);
    addPrim(gd->ot[idle], o0b_btl_getBannerOt(idle));

    u8 *prim = (u8 *)work->prims[idle];
    g_btlbgScrollPaused = 1;
    g_btlbgTexAnimCount = 0;

    float interp_view_f[16];
    mat_to_f4x4(&interp_view, interp_view_f);
    gl_scene_set_battle_interp_cam(interp_view_f, (int)interp_proj);
    in_subframe = 1;

    BtlUnit *active_unit = o0b_btlui_getActiveUnit();
    for (int i = 0; i < snap_t1.unit_count; i++) {
        const BtlUnitSnap *u1 = &snap_t1.units[i];
        prim = draw_model_meshes(u1->body.model, prim);
        if (u1->weapon.model) {
            prim = draw_model_meshes(u1->weapon.model, prim);
        }
        if ((u1->flags >> BTL_UNIT_SHADOW_BIT) & 1) {
            s32 shadowBones = (u1->shadowDirBone << 8) | u1->shadowBone;
            if (u1->flags & BTL_UNIT_PARTY) {
                prim = o0b_btl_drawShadow(work->shadows, BTL_UNIT_INDEX(u1->flags), 0, shadowBones, prim);
            } else if (u1->koState < BTL_KO_ENEMY_FADE) {
                prim = o0b_btl_drawShadow(work->shadows, BTL_UNIT_INDEX(u1->flags) + 9, 0, shadowBones, prim);
            }
        }
        if (active_unit == u1->unit && (battle->cmdFlags & BTL_CMDF_MARKERS) &&
            u1->body.model && !(u1->body.model->flags & BTL_MODEL_OFFSCREEN)) {
            o0b_btl_drawActiveMarker(gd, battle, u1->unit);
        }
    }

    prim = o0b_btlbg_draw(&gd->viewMatrix, work->bgData, (s32)prim,
                          gd->ot[idle], work->ot[idle]);
    battle->popups.scanUnit = 0;
    battle->popups.detectEnemy = NULL;
    prim = o0b_btl_drawPopups(prim);
    if (g_btlBanner.active != 0) {
        g_btlBanner.ot = (u32 *)o0b_btl_getBannerOt(idle);
        prim = o0b_btl_buildBanner(prim);
    }

    setlen(&g_btlFrameEndStp[idle].mainStp, PRIM_LEN(DR_STP));
    ((u32 *)&g_btlFrameEndStp[idle].mainStp)[1] = GPU_STP(1, 0);
    ((u32 *)&g_btlFrameEndStp[idle].mainStp)[2] = 0;
    addPrim(&gd->ot[idle][OT_LAST], &g_btlFrameEndStp[idle].mainStp);
    setlen(&g_btlFrameEndStp[idle].bgStp, PRIM_LEN(DR_STP));
    ((u32 *)&g_btlFrameEndStp[idle].bgStp)[1] = GPU_STP(1, 0);
    ((u32 *)&g_btlFrameEndStp[idle].bgStp)[2] = 0;
    addPrim(&((u32 *)work->ot[idle])[BTL_BG_OT_LEN - 1], &g_btlFrameEndStp[idle].bgStp);

    gl_backend_set_interp_subframe(1);
    DRAWENV subframe_env = g_gameState->drawEnv[orig_drawBuf];
    DrawOTagEnv(&((u32 *)work->ot[idle])[BTL_BG_OT_LEN - 1], &subframe_env);
    DrawOTag(&gd->ot[idle][OT_LAST]);
    gl_backend_flush();

    /* Restore the main OT identity for the normal btl_endFrame() draw. */
    psx_main_ot = saved_main_ot;
    psx_main_ot_n = saved_main_ot_n;
    psx_ot_slot = saved_ot_slot;
    psx_ot_generation = saved_ot_gen;

    gl_backend_set_interp_subframe(0);

    in_subframe = 0;

    /* Restore every mutated field verbatim. */
    for (int i = 0; i < snap_t1.unit_count; i++) {
        const BtlUnitSnap *u1 = &snap_t1.units[i];
        u1->unit->pos[0] = u1->pos[0];
        u1->unit->pos[1] = u1->pos[1];
        u1->unit->pos[2] = u1->pos[2];
        restore_model(&u1->body);
        restore_model(&u1->weapon);
    }
    battle->popups = saved_popups;
    g_btlBanner = saved_banner;
    g_btlbgFrame = saved_bg_frame;
    g_btlbgScrollPaused = saved_bg_paused;
    g_btlbgTexAnimCount = saved_bg_texanim;
    g_btlbgSkyAngle = saved_bg_sky;
    gd->viewMatrix = saved_view;
    gd->projDist = (s16)saved_proj;
    SetGeomScreen(gd->projDist);
    gd->drawBuf = orig_drawBuf;

    /* Restore PutDrawEnv's cached framebuffer without clearing it, then restore the live registers. */
    PutDrawEnv(&restore_env);
    gp0_restore(&saved_gp0);
    psx_gpu_packet = saved_gpu_packet;
    subframe_redrawn = 1;
}

void gl_battle_interp_post_present(void) {
    subframe_redrawn = 0;
    gl_scene_clear_battle_interp_cam();
}
