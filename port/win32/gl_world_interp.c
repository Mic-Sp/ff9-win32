/* Opt-in 60 FPS sub-frame interpolation for World Map (mode == 3, VSync(3)).
 *
 * Phase alignment:
 *   wm_frameMain() computes logic tick T and builds OT[drawBuf] (not yet drawn).
 *   wm_endFrame() then calls VSync(3), which triggers plat_vsync_begin(3) once
 *   followed by 3 VBlank waits (sub_idx = 0, 1, 2). At that moment dispEnv
 *   already displays shown = drawBuf ^ 1 (containing tick T-1, alpha = 0/3),
 *   and OT[shown] + g_worldPrimBuffers[shown] are idle.
 *     - sub_idx == 0: present tick T-1 as-is (alpha = 0/3).
 *     - sub_idx == 1: render interpolated scene (alpha = 1/3) into shown.
 *     - sub_idx == 2: render interpolated scene (alpha = 2/3) into shown.
 *   After VSync(3) returns, wm_endFrame() naturally submits OT[drawBuf]
 *   (tick T, alpha = 3/3) and flips drawBuf.
 *
 * All mutated camera/actor/buffer fields are saved before sub-frame rendering
 * and restored immediately afterward so 20 Hz game logic stays bit-identical. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "psyq_port.h"
#include "ovl_0c.h"
#pragma GCC diagnostic pop

#include <stdint.h>

#include "gl_backend.h"
#include "gl_scene.h"
#include "gl_world_interp.h"
#include "gp0.h"

/* Overlay 0x0C functions linked with the o0c_ namespace prefix. */
extern void o0c_wm_clearOT(void);
extern void o0c_wm_lookAt(MATRIX *out, SVECTOR *eye, SVECTOR *target, VECTOR *up);
extern void o0c_wm_updateDraw(void);
extern void port_world_faces_reset_buf(int buf);
extern int psx_load_image_skip;

enum {
    WM_INTERP_MAX_ACTORS = 32,
    WM_INTERP_CAM_SNAP_THRESH = 4096,
    WM_INTERP_ACT_SNAP_THRESH = 2048,
};

typedef struct {
    EvtObject *obj;
    s32 vx, vy, vz;
    s16 rotX, rotY, rotZ;
} WmActorSnap;

typedef struct {
    int valid;
    s32 eye[3];
    s32 target[3];
    u16 yaw;
    s16 roll;
    int actor_count;
    WmActorSnap actors[WM_INTERP_MAX_ACTORS];
} WmInterpSnap;

static int wm_interp_on = 0; /* default OFF */
static WmInterpSnap snap_prev;
static WmInterpSnap snap_curr;

static inline s32 iabs32(s32 v) {
    return v < 0 ? -v : v;
}

static inline s32 round_f32(float v) {
    return (v >= 0.0f) ? (s32)(v + 0.5f) : (s32)(v - 0.5f);
}

static inline s32 lerp_s32(s32 a, s32 b, float alpha) {
    return a + round_f32((float)(b - a) * alpha);
}

static inline u16 lerp_angle12_u16(int a, int b, float alpha) {
    int diff = (b - a) & 0xFFF;
    if (diff >= 0x800) diff -= 0x1000;
    return (u16)((a + round_f32((float)diff * alpha)) & 0xFFF);
}

static inline s16 lerp_angle12_s16(int a, int b, float alpha) {
    int diff = (b - a) & 0xFFF;
    if (diff >= 0x800) diff -= 0x1000;
    int v = (a + round_f32((float)diff * alpha)) & 0xFFF;
    if (v >= 0x800) v -= 0x1000;
    return (s16)v;
}

static int world_interp_context_ready(void) {
    if (!g_gameState || !g_gameState->gameData) return 0;
    if (g_gameState->mode != GS_MODE_WORLD) return 0;
    if (g_gameState->flags & (GS_RESET | GS_WM_LEAVE | GS_WM_NEW_MAP)) return 0;

    GameData *gd = g_gameState->gameData;
    if (gd->flags & (GD_PAUSED | GD_MENU_OPEN | GD_NO_FLIP)) return 0;
    if ((gd->flags & GD_HIDE_ALL) == GD_HIDE_ALL) return 0;

    WorldMap *wm = gd->ctx.world;
    if (!wm) return 0;
    if (!(wm->flags & WM_MAP_NO_TRANSITION)) return 0;
    if (wm->flags & (WM_MAP_LOADING | WM_MAP_NAVI_SCREEN)) return 0;

    if (g_worldState != WM_STATE_RUNNING) return 0;
    if (g_worldNaviMode == WM_NAVI_FULL) return 0;
    if (!g_worldCamera || !g_worldViewMatrix || !g_worldBufIndex) return 0;
    return 1;
}

static void capture_snapshot(WmInterpSnap *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->eye[0] = g_worldCameraEye[0];
    dst->eye[1] = g_worldCameraEye[1];
    dst->eye[2] = g_worldCameraEye[2];
    dst->target[0] = g_worldCameraTarget[0];
    dst->target[1] = g_worldCameraTarget[1];
    dst->target[2] = g_worldCameraTarget[2];
    dst->yaw = g_worldCamera->yaw & 0xFFF;
    dst->roll = g_worldCameraRoll;

    int count = 0;
    for (EvtListNode *node = evt_getObjectList();
         node != NULL && count < WM_INTERP_MAX_ACTORS;
         node = node->next) {
        EvtObject *act = node->obj;
        if (!act) continue;
        if (act->kind != EVT_KIND_ACTOR || act->state != EVT_STATE_RUNNING ||
            !(act->flags & EVT_OBJ_ENABLED))
            continue;
        WmActorSnap *s = &dst->actors[count++];
        s->obj = act;
        s->vx = act->pos.vx;
        s->vy = act->pos.vy;
        s->vz = act->pos.vz;
        s->rotX = act->pos.rotX;
        s->rotY = act->pos.rotY;
        s->rotZ = act->rotZ;
    }
    dst->actor_count = count;
    dst->valid = 1;
}

static const WmActorSnap *find_actor_snap(const WmInterpSnap *snap, const EvtObject *obj) {
    for (int i = 0; i < snap->actor_count; i++) {
        if (snap->actors[i].obj == obj)
            return &snap->actors[i];
    }
    return NULL;
}

void gl_world_interp_set_enabled(int on) {
    int next = on ? 1 : 0;
    if (wm_interp_on != next) {
        wm_interp_on = next;
        gl_world_interp_reset();
    }
}

int gl_world_interp_enabled(void) {
    return wm_interp_on;
}

int gl_world_is_battle_swirl(void) {
    if (!g_gameState || !g_gameState->gameData) return 0;
    if (g_gameState->mode != GS_MODE_WORLD) return 0;
    WorldMap *wm = g_gameState->gameData->ctx.world;
    if (!wm) return 0;
    return !(wm->flags & WM_MAP_NO_TRANSITION);
}

void gl_world_interp_reset(void) {
    snap_prev.valid = 0;
    snap_curr.valid = 0;
}

void gl_world_interp_on_vsync_begin(unsigned int frames) {
    if (frames != 3 || !world_interp_context_ready()) {
        gl_world_interp_reset();
        return;
    }

    WmInterpSnap next;
    capture_snapshot(&next);

    if (snap_curr.valid) {
        /* Snap cleanly on camera teleport or world-wrap discontinuity. */
        if (iabs32(next.eye[0] - snap_curr.eye[0]) > WM_INTERP_CAM_SNAP_THRESH ||
            iabs32(next.eye[1] - snap_curr.eye[1]) > WM_INTERP_CAM_SNAP_THRESH ||
            iabs32(next.eye[2] - snap_curr.eye[2]) > WM_INTERP_CAM_SNAP_THRESH ||
            iabs32(next.target[0] - snap_curr.target[0]) > WM_INTERP_CAM_SNAP_THRESH ||
            iabs32(next.target[1] - snap_curr.target[1]) > WM_INTERP_CAM_SNAP_THRESH ||
            iabs32(next.target[2] - snap_curr.target[2]) > WM_INTERP_CAM_SNAP_THRESH) {
            snap_prev = next;
        } else {
            snap_prev = snap_curr;
        }
    } else {
        snap_prev = next;
    }
    snap_curr = next;
}

void gl_world_interp_render_subframe(int sub_idx, int total_subs, int fast_forward) {
    if (!wm_interp_on || fast_forward) return;
    if (total_subs != 3 || sub_idx <= 0 || sub_idx >= total_subs) return;
    if (!gl_backend_is_active()) return;
    if (!snap_prev.valid || !snap_curr.valid) return;
    if (!world_interp_context_ready()) return;

    /* Skip sub-frame re-render while a dialog window or engine fade is active
     * (those are emitted during logic/fade passes, not wm_updateDraw). */
    if (g_msgFocus != NULL) return;
    {
        int f_sub = 0, f_hid = 0;
        uint8_t f_r = 0, f_g = 0, f_b = 0;
        if (gl_scene_current_fade(&f_sub, &f_r, &f_g, &f_b, &f_hid) || f_hid)
            return;
    }

    GameData *gd = g_gameState->gameData;
    const u8 orig_drawBuf = gd->drawBuf;
    const u8 shown = orig_drawBuf ^ 1;
    const u8 orig_bufIndex = *g_worldBufIndex;
    const s32 orig_primPtr = g_worldPrimPtr;

    /* Save camera state. */
    const s32 saved_eye[3] = { g_worldCameraEye[0], g_worldCameraEye[1], g_worldCameraEye[2] };
    const s32 saved_target[3] = { g_worldCameraTarget[0], g_worldCameraTarget[1], g_worldCameraTarget[2] };
    const u16 saved_yaw = g_worldCamera->yaw;
    const s16 saved_roll = g_worldCameraRoll;
    const SVECTOR saved_eyeRel = g_worldCameraEyeRel;
    const MATRIX saved_viewMat = *g_worldViewMatrix;
    const s32 saved_camDir[3] = { g_worldCameraDir[0], g_worldCameraDir[1], g_worldCameraDir[2] };

    const float alpha = (float)sub_idx / (float)total_subs;

    /* Apply interpolated camera transform. */
    g_worldCameraEye[0] = lerp_s32(snap_prev.eye[0], snap_curr.eye[0], alpha);
    g_worldCameraEye[1] = lerp_s32(snap_prev.eye[1], snap_curr.eye[1], alpha);
    g_worldCameraEye[2] = lerp_s32(snap_prev.eye[2], snap_curr.eye[2], alpha);
    g_worldCameraTarget[0] = lerp_s32(snap_prev.target[0], snap_curr.target[0], alpha);
    g_worldCameraTarget[1] = lerp_s32(snap_prev.target[1], snap_curr.target[1], alpha);
    g_worldCameraTarget[2] = lerp_s32(snap_prev.target[2], snap_curr.target[2], alpha);
    g_worldCamera->yaw = lerp_angle12_u16(snap_prev.yaw, snap_curr.yaw, alpha);
    g_worldCameraRoll = lerp_angle12_s16(snap_prev.roll, snap_curr.roll, alpha);

    /* Recompute view matrix & camera direction (matches wm_updateCamera). */
    g_worldCameraEyeRel.vx = (s16)(g_worldCameraEye[0] - g_worldCameraTarget[0]);
    g_worldCameraEyeRel.vy = (s16)(g_worldCameraEye[1] - g_worldCameraTarget[1]);
    g_worldCameraEyeRel.vz = (s16)(g_worldCameraEye[2] - g_worldCameraTarget[2]);
    {
        SVECTOR rot;
        MATRIX rotMat;
        VECTOR upVec;
        memset(&rot, 0, sizeof(rot));
        rot.vz = g_worldCameraRoll;
        rot.vy = (s16)g_worldCamera->yaw;
        math_rotMatrixXYZ(&rot, &rotMat);
        rotMat.t[0] = 0;
        rotMat.t[1] = 0;
        rotMat.t[2] = 0;
        ApplyMatrixLV(&rotMat, &g_worldCameraUp, &upVec);
        o0c_wm_lookAt(g_worldViewMatrix, &g_worldCameraEyeRel, &g_worldCameraLookAt, &upVec);

        g_worldCameraDir[1] = 0;
        g_worldCameraDir[0] = g_worldCameraTarget[0] - g_worldCameraEye[0];
        g_worldCameraDir[2] = g_worldCameraTarget[2] - g_worldCameraEye[2];
        if (g_worldCameraDir[0] > 0xFFFF) g_worldCameraDir[0] -= WM_MAP_SIZE_X;
        if (g_worldCameraDir[2] > 0xFFFF) g_worldCameraDir[2] -= WM_MAP_SIZE_Z;
        if (g_worldCameraDir[0] < -0xFFFF) g_worldCameraDir[0] += WM_MAP_SIZE_X;
        if (g_worldCameraDir[2] < -0xFFFF) g_worldCameraDir[2] += WM_MAP_SIZE_Z;
        s32 angle = ratan2(g_worldCameraDir[2], g_worldCameraDir[0]);
        g_worldCameraDir[0] = math_cos(angle);
        g_worldCameraDir[2] = math_sin(angle);
        VectorNormal((VECTOR *)g_worldCameraDir, (VECTOR *)g_worldCameraDir);
    }

    /* Apply interpolated actor transforms (saving exact current values). */
    for (int i = 0; i < snap_curr.actor_count; i++) {
        const WmActorSnap *c = &snap_curr.actors[i];
        const WmActorSnap *p = find_actor_snap(&snap_prev, c->obj);
        if (!p) continue;
        if (iabs32(c->vx - p->vx) > WM_INTERP_ACT_SNAP_THRESH ||
            iabs32(c->vy - p->vy) > WM_INTERP_ACT_SNAP_THRESH ||
            iabs32(c->vz - p->vz) > WM_INTERP_ACT_SNAP_THRESH)
            continue;
        EvtObject *act = c->obj;
        act->pos.vx = lerp_s32(p->vx, c->vx, alpha);
        act->pos.vy = lerp_s32(p->vy, c->vy, alpha);
        act->pos.vz = lerp_s32(p->vz, c->vz, alpha);
        act->pos.rotX = lerp_angle12_s16(p->rotX, c->rotX, alpha);
        act->pos.rotY = (s16)lerp_angle12_u16(p->rotY, c->rotY, alpha);
        act->rotZ = lerp_angle12_s16(p->rotZ, c->rotZ, alpha);
    }

    /* Render into the idle 'shown' buffer (currently displayed by dispEnv). */
    unsigned int *const saved_main_ot = psx_main_ot;
    const unsigned int saved_main_ot_n = psx_main_ot_n;
    const unsigned int saved_ot_slot = psx_ot_slot;
    const unsigned int saved_ot_gen = psx_ot_generation;
    gd->drawBuf = shown;
    *g_worldBufIndex = shown;
    g_worldPrimPtr = g_worldPrimBuffers[shown];
    o0c_wm_clearOT();
    port_world_faces_reset_buf(shown);

    gl_backend_set_interp_subframe(1);
    const int saved_load_image_skip = psx_load_image_skip;
    psx_load_image_skip = 1;
    o0c_wm_updateDraw();
    psx_load_image_skip = saved_load_image_skip;
    DrawOTagEnv(gd->ot[shown] + OT_LAST, &g_gameState->drawEnv[shown]);
    gl_backend_flush();
    port_world_faces_reset_buf(shown);
    psx_main_ot = saved_main_ot;
    psx_main_ot_n = saved_main_ot_n;
    psx_ot_slot = saved_ot_slot;
    psx_ot_generation = saved_ot_gen;
    gl_backend_set_interp_subframe(0);

    /* Restore all actor, camera, and buffer state verbatim. */
    for (int i = 0; i < snap_curr.actor_count; i++) {
        const WmActorSnap *c = &snap_curr.actors[i];
        EvtObject *act = c->obj;
        act->pos.vx = c->vx;
        act->pos.vy = c->vy;
        act->pos.vz = c->vz;
        act->pos.rotX = c->rotX;
        act->pos.rotY = c->rotY;
        act->rotZ = c->rotZ;
    }
    g_worldCameraEye[0] = saved_eye[0];
    g_worldCameraEye[1] = saved_eye[1];
    g_worldCameraEye[2] = saved_eye[2];
    g_worldCameraTarget[0] = saved_target[0];
    g_worldCameraTarget[1] = saved_target[1];
    g_worldCameraTarget[2] = saved_target[2];
    g_worldCamera->yaw = saved_yaw;
    g_worldCameraRoll = saved_roll;
    g_worldCameraEyeRel = saved_eyeRel;
    *g_worldViewMatrix = saved_viewMat;
    g_worldCameraDir[0] = saved_camDir[0];
    g_worldCameraDir[1] = saved_camDir[1];
    g_worldCameraDir[2] = saved_camDir[2];
    g_worldPrimPtr = orig_primPtr;
    *g_worldBufIndex = orig_bufIndex;
    gd->drawBuf = orig_drawBuf;
}
