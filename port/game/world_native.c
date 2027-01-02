/* World map blocks and backdrop drawn natively (config/overrides.txt): wm_drawBlock and wm_drawBackdrop (ovl_0c
 * w_memoryman.c) as the game wrote them, except that after the vertex pass the renderer may take the faces (gx_hybrid.c
 * port_native_world_block) instead of the face routine writing them as PS1 packets. */
#include "psyq_port.h"
#include "ovl_0c.h"
#include "native_mesh.h"
#include "model_texture.h"
#include "port_hw.h"
#include "gp0.h"
#include <stddef.h>

extern unsigned short *psx_vram;
extern int psx_load_image_skip;
extern int psx_gpu_walking(void);
s32 o0c_wm_lerp(s32 from, s32 to, s32 t);
void o0c_wm_depthCueClut(u16 *src, u16 *dst, s32 cue, s16 *backColor);
void o0c_wm_setActorFog(EvtObject *act, s32 depth);

#ifdef _WIN32
int port_world_texture_dataset(void) {
    return g_worldDataSet == WM_DATASET_DISC4 ? 2 : 1;
}

int port_world_texture_palette_frame(int animation) {
    return g_worldClutAnimFrame[animation];
}
#endif

void o0c_wm_blockVertsFog(void *o);
void o0c_wm_blockVertsNear(void *o);
void o0c_wm_blockVertsFar(void *o);
s32 o0c_wm_blockFacesFog(void *o, s32 pkt, s32 ot);
s32 o0c_wm_blockFacesNear(void *o, s32 pkt, s32 ot);
s32 o0c_wm_blockFacesFar(void *o, s32 pkt, s32 ot);
void o0c_wm_drawBlock(u8 *arg0, s32 arg1, s32 arg2);
void o0c_wm_backdropVerts(s32 arg0);
s32 o0c_wm_backdropFaces(s32 o, s32 pkt, s32 ot);
void o0c_wm_drawBackdrop(s32 arg0, s32 arg1);

extern u32 g_worldVtxFogColors[]; /* per-vertex fog colours */
extern u32 g_worldVtxLitColors[]; /* per-vertex lit colours */
extern u16 g_worldVtxDepth[]; /* per-vertex depths (SZ, u32, for the world blocks) */

/* Without the hybrid renderer (PC, the DS's software paths) every block writes its packets. */
__attribute__((weak)) int port_native_world_block(const NativeWorldBlock *b) { (void)b; return 0; }
/* the faces a block wrote (render.c: the terrain's stereo depth, smooth across the blocks' seams) */
__attribute__((weak)) void port_terrain_packets(const void *lo, const void *hi) { (void)lo; (void)hi; }

PORT_OVERLAY_CODE(0c) void o0c_wm_drawBlock(u8 *arg0, s32 arg1, s32 arg2) {
    s32 t = g_worldOt[*g_worldBufIndex];
    (void)arg1;
    g_worldCurTexArea = &g_worldTexAreas[arg0[1]];
    int variant = g_worldFog != 0 ? WORLD_FACES_FOG : arg2 == 0 ? WORLD_FACES_NEAR : WORLD_FACES_FAR;
    if (variant == WORLD_FACES_FOG) o0c_wm_blockVertsFog(arg0);
    else if (variant == WORLD_FACES_NEAR) o0c_wm_blockVertsNear(arg0);
    else o0c_wm_blockVertsFar(arg0);
    NativeWorldBlock n;
    n.block = arg0;
    n.sxy = (const unsigned int *)SCRATCHPAD;
    n.sz = (const unsigned int *)g_worldVtxDepth;
    n.lit = (const unsigned int *)g_worldVtxLitColors;
    n.fog = (const unsigned int *)g_worldVtxFogColors;
    n.alt = (const unsigned int *)g_worldCurTexArea;
    n.fog_params = (const unsigned int *)g_worldFogParams;
    n.variant = variant;
    n.draw_x = g_gameState->drawEnv[g_gameState->gameData->drawBuf].clip.x;
    n.draw_y = g_gameState->drawEnv[g_gameState->gameData->drawBuf].clip.y;
    if (port_native_world_block(&n)) return;
    s32 lo = g_worldPrimPtr;
    if (variant == WORLD_FACES_FOG) g_worldPrimPtr = o0c_wm_blockFacesFog(arg0, g_worldPrimPtr, t);
    else if (variant == WORLD_FACES_NEAR) g_worldPrimPtr = o0c_wm_blockFacesNear(arg0, g_worldPrimPtr, t);
    else g_worldPrimPtr = o0c_wm_blockFacesFar(arg0, g_worldPrimPtr, t);
    port_terrain_packets((const void *)lo, (const void *)g_worldPrimPtr);
}

/* wm_drawBackdrop (w_memoryman.c), the sky and horizon mesh: the same, with the backdrop's face routine. */
PORT_OVERLAY_CODE(0c) void o0c_wm_drawBackdrop(s32 arg0, s32 arg1) {
    s32 ot = g_worldOt[*g_worldBufIndex];
    (void)arg1;
    o0c_wm_backdropVerts(arg0);
    NativeWorldBlock n;
    n.block = (const unsigned char *)arg0;
    n.sxy = (const unsigned int *)SCRATCHPAD;
    n.sz = (const unsigned int *)g_worldVtxDepth;
    n.lit = (const unsigned int *)g_worldVtxLitColors;
    n.fog = (const unsigned int *)g_worldVtxFogColors;
    n.alt = NULL;
    n.fog_params = (const unsigned int *)&g_worldBackdropFog;
    n.variant = WORLD_BACKDROP;
    n.draw_x = g_gameState->drawEnv[g_gameState->gameData->drawBuf].clip.x;
    n.draw_y = g_gameState->drawEnv[g_gameState->gameData->drawBuf].clip.y;
    if (port_native_world_block(&n)) return;
    g_worldPrimPtr = o0c_wm_backdropFaces(arg0, g_worldPrimPtr, ot);
}

/* Override wm_setActorFog (ovl_0c w_movement.c) to skip redundant 16x1 CLUT LoadImage uploads
 * during interpolated subframes (psx_load_image_skip) and when VRAM already holds identical bytes. */
PORT_OVERLAY_CODE(0c) void o0c_wm_setActorFog(EvtObject *act, s32 depth) {
    s16 col[3];
    s32 t;
    s32 cue;
    s32 fogOff;
    s32 fogBase;
    s32 i;
    s32 id;
    WmPalAnim *palAnim;
    RECT *rect;

    id = act->modelId;
    palAnim = g_gameState->gameData->ctx.world->obj->palAnims;
    t = -act->pos.vy;
    t -= 0xC1F;
    t <<= 12;
    t /= 2176;
    if (t > ONE) {
        t = ONE;
    }
    if (t < 0) {
        t = 0;
    }
    fogOff = o0c_wm_lerp(g_worldWeatherData.work[0].fog[1].fogOffset, g_worldWeatherData.work[0].fog[0].fogOffset, t);
    col[0] = o0c_wm_lerp(g_worldWeatherData.work[0].fog[1].color[0], g_worldWeatherData.work[0].fog[0].color[0], t);
    col[1] = o0c_wm_lerp(g_worldWeatherData.work[0].fog[1].color[1], g_worldWeatherData.work[0].fog[0].color[1], t);
    col[2] = o0c_wm_lerp(g_worldWeatherData.work[0].fog[1].color[2], g_worldWeatherData.work[0].fog[0].color[2], t);
    SetFarColor((u8)col[0], (u8)col[1], (u8)col[2]);
    if (psx_load_image_skip) {
        return;
    }
    cue = (depth * 8 + (fogBase = fogOff - 0x8000)) >> 2;
    if (cue < 0) {
        cue = 0;
    }
    if (cue >= ONE) {
        cue = 0xFFF;
    }
    for (i = 0; i < g_gameState->gameData->ctx.world->obj->palAnimCount; i++, palAnim++) {
        if (palAnim->modelId == id) {
            u16 *work = palAnim->workPal[*g_worldBufIndex];
            if (cue < 0) {
                cue = 0;
            }
            if (cue > ONE) {
                cue = ONE;
            }
            o0c_wm_depthCueClut(palAnim->srcPal, work, cue, g_worldWeatherData.work[0].fxBackColor);
            const int cx = (int)palAnim->clutX & 1023;
            const int cy = (int)palAnim->clutY & 511;
            if (psx_vram && !gp0_state.check_mask && !gp0_state.set_mask &&
                !psx_gpu_walking() && cx + 16 <= 1024 &&
                __builtin_memcmp(psx_vram + (size_t)cy * 1024u + (size_t)cx, work, 16 * sizeof(u16)) == 0) {
                continue;
            }
            rect = (RECT *)g_worldPrimPtr;
            rect->x = palAnim->clutX;
            rect->y = palAnim->clutY;
            rect->w = 16;
            rect->h = 1;
            LoadImage(rect, (u32 *)work);
        }
    }
}
