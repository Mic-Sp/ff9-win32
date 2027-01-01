/* Read-only camera and entity pose bridge for the Win32 OpenGL backend.
 * Provides strong overrides for port_native_field_mesh() and port_native_mesh()
 * returning 0 so original PS1 drawing proceeds unchanged while recording
 * per-buffer camera matrices, entity transforms, animation state, and bone
 * origins for debug overlay rendering and future 3D model injection. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#pragma GCC diagnostic ignored "-Wsign-compare"
/* Keep the PS1 declarations separate from the MinGW CRT declarations. */
#define sprintf psyq_decl_sprintf
#include "psyq_port.h"
#undef sprintf
#define printf port_psx_printf_declaration
#include "ovl_0b.h"
#undef printf
#pragma GCC diagnostic pop
#include <stdint.h>
#include <stdio.h>
#include "gte.h"
#include "native_mesh.h"
#include "model_texture.h"
#include "gl_scene.h"
#include "gl_model.h"
#include "gl_battle_interp.h"
#include "gl_field_interp.h"
#include "psx_runtime.h"

extern int gl_backend_is_active(void);
extern void *g_fieldBgData;
extern uint8_t g_fieldBgState[];
extern uint8_t g_fieldBgCtx[];

/* Guard shared field/battle model struct offsets (ovl_0a ModelObj / WmModel
 * vs ovl_0b BtlModel / BtlModelHeader) without including both headers. */
_Static_assert(__builtin_offsetof(BtlModel, header) == 0x08, "ModelObj.model offset");
_Static_assert(__builtin_offsetof(BtlModel, parent) == 0x1C, "ModelObj.parent offset");
_Static_assert(__builtin_offsetof(BtlModel, bones) == 0x20, "ModelObj.boneMatrices offset");
_Static_assert(__builtin_offsetof(BtlModel, matrix) == 0x24, "ModelObj.worldMatrix offset");
_Static_assert(__builtin_offsetof(BtlModel, sliceY) == 0x5A, "ModelObj.clipY offset");
_Static_assert(__builtin_offsetof(BtlModel, unk60) == 0x60, "ModelObj.mirrorSrc offset");
_Static_assert(__builtin_offsetof(BtlModelHeader, boneCount) == 0x02, "WmModel.boneCount offset");
_Static_assert(__builtin_offsetof(BtlModelHeader, meshCount) == 0x03, "WmModel.groupCount offset");
_Static_assert(sizeof(BtlBone) == sizeof(MATRIX), "BtlBone/MATRIX size");

static int scene_debug_on;
static uint32_t present_tick = 1;
static GlSceneFrame scene_buf[2];
static const void *scene_keys[2][GL_SCENE_MAX_ENTITIES];
static uint8_t scene_suppressed[2][GL_SCENE_MAX_ENTITIES];
static int last_captured_buf = -1;
static int logged_battle_id = -1;
static uint16_t logged_battle_models[16];
static uint32_t logged_battle_model_count;
static int btl_interp_cam_active;
static float btl_interp_view_mat[16];
static int btl_interp_proj_dist;
static GlSceneFrame btl_interp_frame_copy;
static GlSceneFrame scene_drawn[2];
static uint32_t scene_drawn_present_tick[2];
static uint8_t scene_buf_dirty[2];
static uint32_t committed_frame_seq = 0x40000000u;
static int fld_interp_frame_active;
static const void *fld_interp_keys[GL_SCENE_MAX_ENTITIES];
static uint8_t fld_interp_suppressed[GL_SCENE_MAX_ENTITIES];
static GlSceneFrame fld_interp_frame_copy;

static void matrix_to_float4x4(const MATRIX *src, float dst[16]) {
    const float inv_one = 1.0f / 4096.0f;
    dst[0]  = (float)src->m[0][0] * inv_one;
    dst[1]  = (float)src->m[1][0] * inv_one;
    dst[2]  = (float)src->m[2][0] * inv_one;
    dst[3]  = 0.0f;
    dst[4]  = (float)src->m[0][1] * inv_one;
    dst[5]  = (float)src->m[1][1] * inv_one;
    dst[6]  = (float)src->m[2][1] * inv_one;
    dst[7]  = 0.0f;
    dst[8]  = (float)src->m[0][2] * inv_one;
    dst[9]  = (float)src->m[1][2] * inv_one;
    dst[10] = (float)src->m[2][2] * inv_one;
    dst[11] = 0.0f;
    dst[12] = (float)src->t[0];
    dst[13] = (float)src->t[1];
    dst[14] = (float)src->t[2];
    dst[15] = 1.0f;
}

static float clamp_f(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Read-only mirror of ovl_0a.h FieldLightSet / FieldLight / FieldModelLight.
 * Offsets verified against decomp/include/ovl_0a.h without including both
 * ovl_0a.h and ovl_0b.h in the same translation unit. */
typedef struct {
    int8_t type;        /* 0=floor, 1=default ambient, 2=directional */
    uint8_t pad1;
    int8_t shadow_shade;
    int8_t shadow_size;
    uint32_t color;     /* packed R | G<<8 | B<<16 (0..31 range before *8) */
    int32_t floors;
} FlLightRec;

typedef struct {
    uint16_t model_id;  /* 0xFFFF = default base color */
    int8_t shadow_shade;
    int8_t shadow_size;
    uint32_t color;
} FlModelLightRec;

typedef struct {
    uint8_t pad0[6];
    uint8_t color_offset;
    uint8_t light_count;
    uint8_t pad8;
    uint8_t color_count;
    uint8_t padA[2];
    FlLightRec lights[1];
} FlLightSetRec;

static int is_valid_psx_ptr(const void *p, uint32_t size) {
    const uintptr_t addr = (uintptr_t)p;
    const uintptr_t base = (uintptr_t)psx_ram;
    const uintptr_t end = base + (uintptr_t)PSX_RAM_SIZE;
    if (!p || (addr & 3u) != 0u)
        return 0;
    if (addr < base || addr >= end)
        return 0;
    if ((uintptr_t)size > end - addr)
        return 0;
    return 1;
}

static void capture_field_lighting(GlSceneCamera *cam, const GameData *gd) {
    cam->ot_bias = 0;
    cam->has_ambient = 0;
    cam->has_dir_light = 0;
    cam->ambient_color[0] = cam->ambient_color[1] = cam->ambient_color[2] = 0.0f;
    cam->dir_light_color[0] = cam->dir_light_color[1] = cam->dir_light_color[2] = 0.0f;

    if (!gd || !is_valid_psx_ptr(gd->ctx.field, 0x10u))
        return;

    const uint8_t *field_ptr = (const uint8_t *)gd->ctx.field;
    const uint8_t *area_ptr = *(const uint8_t *const *)(field_ptr + 0x0C); /* FieldMap.area */
    if (!is_valid_psx_ptr(area_ptr, 0x18u))
        return;
    const uint8_t *scene_ptr = *(const uint8_t *const *)(area_ptr + 0x14); /* FieldMapObj.scene */
    if (!is_valid_psx_ptr(scene_ptr, 0x32u))
        return;
    cam->ot_bias = *(const int16_t *)(scene_ptr + 0x30); /* FieldScene.otBias */
    const FlLightSetRec *lt = *(const FlLightSetRec *const *)(scene_ptr + 0x1C); /* FieldScene.lights */
    if (!is_valid_psx_ptr(lt, 0x0Cu))
        return;

    if (lt->color_count == 0 || lt->color_count > 128u || lt->light_count > 64u)
        return;

    const uint32_t lights_bytes = 0x0Cu + (uint32_t)lt->light_count * (uint32_t)sizeof(FlLightRec);
    if (!is_valid_psx_ptr(lt, lights_bytes))
        return;

    const FlModelLightRec *ml = (const FlModelLightRec *)&lt->lights[lt->color_offset];
    const uint32_t colors_bytes = (uint32_t)lt->color_count * (uint32_t)sizeof(FlModelLightRec);
    if (!is_valid_psx_ptr(ml, colors_bytes))
        return;

    /* Default base model color (modelId == 0xFFFF). */
    uint32_t base_col = 0;
    for (int i = (int)lt->color_count - 1; i >= 0; i--) {
        if (ml[i].model_id == 0xFFFFu) {
            base_col = ml[i].color;
            break;
        }
    }

    int found_amb = 0, found_dir = 0;
    uint32_t amb_col = 0, dir_col = 0;
    for (int i = (int)lt->light_count - 1; i >= 0; i--) {
        const FlLightRec *l = &lt->lights[i];
        if (l->type == 1) {
            amb_col = l->color;
            found_amb = 1;
        } else if (l->type == 2) {
            dir_col = l->color;
            found_dir = 1;
        }
    }

    if (found_amb || base_col != 0) {
        int ri = (int)(((base_col & 0xFFu) + (amb_col & 0xFFu)) * 8u);
        int gi = (int)((((base_col >> 8) & 0xFFu) + ((amb_col >> 8) & 0xFFu)) * 8u);
        int bi = (int)((((base_col >> 16) & 0xFFu) + ((amb_col >> 16) & 0xFFu)) * 8u);
        if (ri > 255) ri = 255;
        if (gi > 255) gi = 255;
        if (bi > 255) bi = 255;
        /* PS1 modulates vertex color with 0x80 = 1.0 (up to ~2.0x overbright).
         * Keep 78% as ambient so shadow faces stay faithful to vanilla PS1
         * brightness and saturation instead of crushing dark fabrics. */
        const float r = (float)ri / 128.0f;
        const float g = (float)gi / 128.0f;
        const float b = (float)bi / 128.0f;
        cam->ambient_color[0] = clamp_f(r * 0.78f, 0.25f, 1.50f);
        cam->ambient_color[1] = clamp_f(g * 0.78f, 0.25f, 1.50f);
        cam->ambient_color[2] = clamp_f(b * 0.78f, 0.25f, 1.50f);
        cam->has_ambient = 1;
    }

    if (found_dir) {
        int ri = (int)(((base_col & 0xFFu) + (dir_col & 0xFFu)) * 8u);
        int gi = (int)((((base_col >> 8) & 0xFFu) + ((dir_col >> 8) & 0xFFu)) * 8u);
        int bi = (int)((((base_col >> 16) & 0xFFu) + ((dir_col >> 16) & 0xFFu)) * 8u);
        if (ri > 255) ri = 255;
        if (gi > 255) gi = 255;
        if (bi > 255) bi = 255;
        const float r = (float)ri / 128.0f;
        const float g = (float)gi / 128.0f;
        const float b = (float)bi / 128.0f;
        cam->dir_light_color[0] = clamp_f(r * 0.45f, 0.15f, 1.00f);
        cam->dir_light_color[1] = clamp_f(g * 0.45f, 0.15f, 1.00f);
        cam->dir_light_color[2] = clamp_f(b * 0.45f, 0.15f, 1.00f);
        cam->has_dir_light = 1;
    }
}

static void capture_battle_lighting(GlSceneCamera *cam) {
    cam->ot_bias = 8;
    cam->has_ambient = 0;
    cam->has_dir_light = 0;
    cam->ambient_color[0] = cam->ambient_color[1] = cam->ambient_color[2] = 0.0f;
    cam->dir_light_color[0] = cam->dir_light_color[1] = cam->dir_light_color[2] = 0.0f;

    const BtlBgHeader *bg = g_btlbgHeader;
    if (!is_valid_psx_ptr(bg, (uint32_t)sizeof(BtlBgHeader)))
        return;

    /* Battle arena light uses PS1 0x80 = 1.0 modulation (btl_applyBgLight). */
    const float r = (float)bg->lightR / 128.0f;
    const float g = (float)bg->lightG / 128.0f;
    const float b = (float)bg->lightB / 128.0f;
    cam->ambient_color[0] = clamp_f(r * 0.78f, 0.25f, 1.50f);
    cam->ambient_color[1] = clamp_f(g * 0.78f, 0.25f, 1.50f);
    cam->ambient_color[2] = clamp_f(b * 0.78f, 0.25f, 1.50f);
    cam->has_ambient = 1;

    cam->dir_light_color[0] = clamp_f(r * 0.45f, 0.15f, 1.00f);
    cam->dir_light_color[1] = clamp_f(g * 0.45f, 0.15f, 1.00f);
    cam->dir_light_color[2] = clamp_f(b * 0.45f, 0.15f, 1.00f);
    cam->has_dir_light = 1;
}

static void capture_camera(GlSceneCamera *cam, uint8_t mode, uint16_t scene_id,
                           int draw_x, int draw_y, const GameData *gd) {
    cam->mode = mode;
    cam->scene_id = scene_id;
    cam->proj_dist = gd->projDist;
    cam->ofx = (int16_t)((int32_t)psx_gte.c[24] >> 16);
    cam->ofy = (int16_t)((int32_t)psx_gte.c[25] >> 16);
    cam->draw_x = (int16_t)draw_x;
    cam->draw_y = (int16_t)draw_y;
    if (mode == GS_MODE_FIELD) {
        capture_field_lighting(cam, gd);
    } else if (mode == GS_MODE_BATTLE) {
        capture_battle_lighting(cam);
    } else {
        cam->ot_bias = 0;
        cam->has_ambient = 0;
        cam->has_dir_light = 0;
        cam->ambient_color[0] = cam->ambient_color[1] = cam->ambient_color[2] = 0.0f;
        cam->dir_light_color[0] = cam->dir_light_color[1] = cam->dir_light_color[2] = 0.0f;
    }
    matrix_to_float4x4(&gd->viewMatrix, cam->view_mat);
}

static void snapshot_bones(GlEntityPose *pose, const BtlModel *mdl) {
    const uint8_t bone_count = is_valid_psx_ptr(mdl->header, (uint32_t)sizeof(BtlModelHeader))
        ? mdl->header->boneCount : 0;
    pose->bone_count = bone_count;
    pose->bones_raw = mdl->bones;
    pose->bone_pos_count = 0;

    if (bone_count == 0)
        return;

    const uint8_t n = (bone_count > GL_SCENE_MAX_BONES) ? GL_SCENE_MAX_BONES : bone_count;
    if (!is_valid_psx_ptr(mdl->bones, (uint32_t)n * (uint32_t)sizeof(MATRIX)))
        return;

    const MATRIX *bones = (const MATRIX *)mdl->bones;
    for (uint8_t k = 0; k < n; k++) {
        matrix_to_float4x4(&bones[k], pose->bone_mats[k]);
        pose->bone_pos[k][0] = pose->bone_mats[k][12];
        pose->bone_pos[k][1] = pose->bone_mats[k][13];
        pose->bone_pos[k][2] = pose->bone_mats[k][14];
    }
    pose->bone_pos_count = n;
}

static GlSceneFrame *begin_frame_capture(int buf, uint8_t mode, uint16_t scene_id,
                                         int draw_x, int draw_y, const GameData *gd) {
    GlSceneFrame *fr = &scene_buf[buf];
    if (fr->capture_tick != present_tick) {
        __builtin_memset(fr, 0, sizeof(*fr));
        __builtin_memset(scene_keys[buf], 0, sizeof(scene_keys[buf]));
        __builtin_memset(scene_suppressed[buf], 0, sizeof(scene_suppressed[buf]));
        fr->capture_tick = present_tick;
        fr->valid = 1;
        last_captured_buf = buf;
        capture_camera(&fr->cam, mode, scene_id, draw_x, draw_y, gd);
    }
    return fr;
}

static int find_key_index_in(const void *const *keys, const GlSceneFrame *fr, const void *key) {
    for (uint32_t i = 0; i < fr->entity_count; i++) {
        if (keys[i] == key)
            return (int)i;
    }
    return -1;
}

static int find_key_index(int buf, const GlSceneFrame *fr, const void *key) {
    return find_key_index_in(scene_keys[buf], fr, key);
}

static const ModelSlot *find_field_slot(const GameData *gd, const void *mdl_ptr) {
    if (gd->chrModels) {
        for (int i = 0; i < CHR_COUNT; i++) {
            if ((const void *)gd->chrModels[i].model == mdl_ptr)
                return &gd->chrModels[i];
        }
    }
    if (gd->npcModels && gd->npcCount > 0) {
        for (int i = 0; i < (int)gd->npcCount; i++) {
            if ((const void *)gd->npcModels[i].model == mdl_ptr)
                return &gd->npcModels[i];
        }
    }
    return NULL;
}

static int record_field_mesh(GlSceneFrame *fr, const void **keys, uint8_t *suppressed,
                             const NativeFieldMesh *m, const GameData *gd) {
    const int existing = find_key_index_in(keys, fr, m->model);
    if (existing >= 0)
        return (int)suppressed[existing];
    if (fr->entity_count >= GL_SCENE_MAX_ENTITIES)
        return 0;

    const BtlModel *mdl = (const BtlModel *)m->model;
    const ModelSlot *slot = find_field_slot(gd, m->model);
    if (!slot && m->mirror && mdl->unk60)
        slot = find_field_slot(gd, mdl->unk60);

    const uint32_t idx = fr->entity_count;
    GlEntityPose *pose = &fr->entities[idx];
    __builtin_memset(pose, 0, sizeof(*pose));

    pose->model_id = slot ? (uint16_t)(slot->modelId & 0xFFFF) : 0xFFFFu;
    if (slot && slot->actor) {
        const EvtObject *actor = (const EvtObject *)slot->actor;
        pose->anim_id = actor->anim;
        pose->anim_frame = actor->animFrame;
    } else {
        pose->anim_id = 0xFFFFu;
        pose->anim_frame = 0;
    }

    uint8_t flags = 0;
    if (mdl->parent != NULL) flags |= GL_ENTITY_WEAPON;
    if (m->mirror) flags |= GL_ENTITY_MIRROR;
    if (m->clip_y) flags |= GL_ENTITY_CLIP_Y;
    pose->flags = flags;
    pose->clip_y = mdl->sliceY;

    matrix_to_float4x4(&mdl->matrix, pose->world_mat);
    snapshot_bones(pose, mdl);

    keys[idx] = m->model;
    const int suppress = gl_backend_is_active() && gl_model_enabled() &&
                         !(pose->flags & GL_ENTITY_WEAPON) &&
                         gl_model_has(pose->model_id);
    suppressed[idx] = suppress ? 1u : 0u;
    fr->entity_count = idx + 1;
    return suppress ? 1 : 0;
}

static void tag_field_textures(const NativeFieldMesh *m, const GameData *gd) {
    if (!gl_backend_is_active())
        return;
    const BtlModel *mdl = m->model;
    const ModelSlot *slot = find_field_slot(gd, mdl);
    if (!slot && m->mirror && mdl->unk60)
        slot = find_field_slot(gd, mdl->unk60);
    if (!slot)
        return;
    const uint8_t *src = *(const uint8_t *const *)(m->group + 0x1c);
    const uint8_t *packet = m->packets;
    static const uint8_t src_size[] = {24, 20, 32, 24};
    static const uint8_t pkt_size[] = {40, 32, 52, 40};
    static const uint8_t slot_offset[] = {0x13, 6, 0x1d, 0x16};
    for (int type = 0; type < 4; type++) {
        unsigned count = *(const uint16_t *)(m->group + 2 + type * 2);
        for (unsigned i = 0; i < count; i++) {
            port_model_texture_packet(packet, (uint16_t)slot->modelId, src[slot_offset[type]],
                                      slot->model->texAnims);
            packet += pkt_size[type];
            src += src_size[type];
        }
    }
}

int port_battle_texture_model_id(const void *model) {
    if (!gl_backend_is_active() || !g_gameState || !g_gameState->gameData ||
        g_gameState->mode != GS_MODE_BATTLE)
        return -1;
    const Battle *bt = g_gameState->gameData->ctx.battle;
    if (!is_valid_psx_ptr(bt, sizeof(*bt)))
        return -1;
    for (int i = 0; i < 8; i++) {
        const BtlUnit *unit = &bt->units[i];
        if (unit->model == model)
            return unit->modelId;
        if (unit->weaponModel == model && is_valid_psx_ptr(unit->weapon, sizeof(WeaponEntry)))
            return ((const WeaponEntry *)unit->weapon)->modelId;
    }
    return -1;
}

int port_native_field_mesh(const NativeFieldMesh *m) {
    if (!m || !m->model || !g_gameState || !g_gameState->gameData)
        return 0;

    const GameData *gd = g_gameState->gameData;
    tag_field_textures(m, gd);
    if (gl_field_interp_in_subframe()) {
        if (!fld_interp_frame_copy.valid)
            return 0;
        return record_field_mesh(&fld_interp_frame_copy, fld_interp_keys,
                                 fld_interp_suppressed, m, gd);
    }

    const int buf = (int)(gd->drawBuf & 1u);
    GlSceneFrame *fr = begin_frame_capture(buf, g_gameState->mode, gd->fieldId,
                                           m->draw_x, m->draw_y, gd);
    scene_buf_dirty[buf] = 1;
    return record_field_mesh(fr, scene_keys[buf], scene_suppressed[buf], m, gd);
}

static int model_matches_src(const BtlModel *bm, const unsigned char *src) {
    if (!is_valid_psx_ptr(bm, (uint32_t)sizeof(BtlModel)))
        return 0;
    const BtlModelHeader *hdr = bm->header;
    if (!is_valid_psx_ptr(hdr, (uint32_t)sizeof(BtlModelHeader)))
        return 0;
    const uint32_t count = hdr->meshCount;
    if (count == 0 || count > 64u)
        return 0;
    if (!is_valid_psx_ptr(hdr->meshes, count * (uint32_t)sizeof(hdr->meshes[0])))
        return 0;
    for (uint32_t g = 0; g < count; g++) {
        if ((const unsigned char *)hdr->meshes[g].prims == src)
            return 1;
    }
    return 0;
}

int port_native_mesh(const NativeMesh *m) {
    if (!m || !m->src || !g_gameState || !g_gameState->gameData)
        return 0;
    if (g_gameState->mode != GS_MODE_BATTLE)
        return 0;

    const GameData *gd = g_gameState->gameData;
    const Battle *bt = gd->ctx.battle;
    if (!is_valid_psx_ptr(bt, (uint32_t)sizeof(Battle)))
        return 0;

    if (gl_battle_interp_in_subframe()) {
        for (int i = 0; i < 8; i++) {
            const BtlUnit *u = &bt->units[i];
            if (model_matches_src(u->model, m->src)) {
                return (gl_model_enabled() && gl_model_has(u->modelId)) ? 1 : 0;
            }
            if (model_matches_src(u->weaponModel, m->src)) {
                return 0;
            }
        }
        return 0;
    }

    const int buf = (int)(gd->drawBuf & 1u);
    GlSceneFrame *fr = begin_frame_capture(buf, g_gameState->mode, gd->battleId,
                                           m->draw_x, m->draw_y, gd);

    if (fr->entity_count >= GL_SCENE_MAX_ENTITIES)
        return 0;

    const BtlUnit *matched_unit = NULL;
    const BtlModel *matched_mdl = NULL;
    int is_weapon = 0;
    for (int i = 0; i < 8; i++) {
        const BtlUnit *u = &bt->units[i];
        if (model_matches_src(u->model, m->src)) {
            matched_unit = u;
            matched_mdl = u->model;
            is_weapon = 0;
            break;
        }
        if (model_matches_src(u->weaponModel, m->src)) {
            matched_unit = u;
            matched_mdl = u->weaponModel;
            is_weapon = 1;
            break;
        }
    }

    if (!matched_unit || !matched_mdl)
        return 0;

    const int existing = find_key_index(buf, fr, matched_mdl);
    if (existing >= 0)
        return (int)scene_suppressed[buf][existing];
    if (fr->entity_count >= GL_SCENE_MAX_ENTITIES)
        return 0;

    const uint32_t idx = fr->entity_count;
    GlEntityPose *pose = &fr->entities[idx];
    __builtin_memset(pose, 0, sizeof(*pose));

    pose->model_id = matched_unit->modelId;
    pose->anim_id = 0xFFFFu;
    if (!is_weapon && matched_unit->motions && matched_mdl->motion) {
        const int max_m = (matched_unit->flags & BTL_UNIT_PARTY) ? 0x22 : 6;
        if (is_valid_psx_ptr(matched_unit->motions, (uint32_t)max_m * (uint32_t)sizeof(s32))) {
            const s32 cur_motion = (s32)matched_mdl->motion;
            for (int mi = 0; mi < max_m; mi++) {
                if (matched_unit->motions[mi] == cur_motion) {
                    pose->anim_id = (uint16_t)mi;
                    break;
                }
            }
        }
    }
    pose->anim_frame = (!is_weapon && is_valid_psx_ptr(matched_unit->obj, (uint32_t)sizeof(BtlUnitA0)))
        ? matched_unit->obj->frame : 0;
    pose->flags = is_weapon ? GL_ENTITY_WEAPON : 0;
    pose->clip_y = matched_mdl->sliceY;

    matrix_to_float4x4(&matched_mdl->matrix, pose->world_mat);
    snapshot_bones(pose, matched_mdl);

    scene_keys[buf][idx] = matched_mdl;
    const int has_custom = !(pose->flags & GL_ENTITY_WEAPON) && gl_model_has(pose->model_id);
    const int suppress = gl_backend_is_active() && gl_model_enabled() && has_custom;
    scene_suppressed[buf][idx] = suppress ? 1u : 0u;
    fr->entity_count = idx + 1;

    if (!is_weapon) {
        if (logged_battle_id != (int)gd->battleId) {
            logged_battle_id = (int)gd->battleId;
            logged_battle_model_count = 0;
        }
        int seen = 0;
        for (uint32_t li = 0; li < logged_battle_model_count; li++) {
            if (logged_battle_models[li] == pose->model_id) {
                seen = 1;
                break;
            }
        }
        if (!seen && logged_battle_model_count < 16u) {
            logged_battle_models[logged_battle_model_count++] = pose->model_id;
            port_log("gl_scene: battle=%u %s model_id=%u bones=%u custom=%s\n",
                     (unsigned)gd->battleId,
                     (matched_unit->flags & BTL_UNIT_PARTY) ? "party" : "enemy",
                     (unsigned)pose->model_id,
                     (unsigned)pose->bone_count,
                     has_custom ? "yes" : "no");
        }
    }
    return suppress ? 1 : 0;
}

void gl_scene_set_debug(int on) {
    scene_debug_on = on ? 1 : 0;
}

int gl_scene_debug(void) {
    return scene_debug_on;
}

void gl_scene_on_present(void) {
    present_tick++;
}

static int is_field_paused(void) {
    if (!g_gameState || !is_valid_psx_ptr(g_gameState->gameData, (uint32_t)sizeof(GameData)))
        return 0;
    if (g_gameState->mode != GS_MODE_FIELD)
        return 0;
    if (g_gameState->flags & (GS_RESET | GS_FLD_LEAVE | GS_FLD_NEW_AREA | GS_FLD_NEW_FIELD | GS_RELOAD_FILE_TABLES))
        return 0;
    return (g_gameState->gameData->flags & GD_PAUSED) ? 1 : 0;
}

const GlSceneFrame *gl_scene_find_frame(int draw_x, int draw_y) {
    if (!g_gameState)
        return NULL;

    const uint8_t cur_mode = g_gameState->mode;
    const int paused_field = is_field_paused();
    const uint16_t cur_field_id = paused_field ? g_gameState->gameData->fieldId : 0u;
    if (fld_interp_frame_active && fld_interp_frame_copy.valid &&
        cur_mode == GS_MODE_FIELD &&
        fld_interp_frame_copy.cam.mode == GS_MODE_FIELD &&
        fld_interp_frame_copy.cam.draw_x == draw_x &&
        fld_interp_frame_copy.cam.draw_y == draw_y) {
        return &fld_interp_frame_copy;
    }

    if (gl_field_interp_enabled() && cur_mode == GS_MODE_FIELD) {
        const GlSceneFrame *drawn_best = NULL;
        uint32_t drawn_best_tick = 0;
        for (int i = 0; i < 2; i++) {
            const GlSceneFrame *fr = &scene_drawn[i];
            if (!fr->valid)
                continue;
            if (fr->cam.mode != GS_MODE_FIELD)
                continue;
            if (fr->cam.draw_x != draw_x || fr->cam.draw_y != draw_y)
                continue;
            if (paused_field) {
                /* Retain the paused field's committed model list instead of expiring after 12 VBlanks. */
                if (fr->cam.scene_id != cur_field_id)
                    continue;
            } else if ((present_tick - scene_drawn_present_tick[i]) > 12u) {
                continue;
            }
            if (!drawn_best || (int32_t)(scene_drawn_present_tick[i] - drawn_best_tick) > 0) {
                drawn_best = fr;
                drawn_best_tick = scene_drawn_present_tick[i];
            }
        }
        if (drawn_best)
            return drawn_best;
    }

    const GlSceneFrame *best = NULL;
    for (int i = 0; i < 2; i++) {
        const GlSceneFrame *fr = &scene_buf[i];
        if (!fr->valid)
            continue;
        if (fr->cam.mode != cur_mode)
            continue;
        if (fr->cam.draw_x != draw_x || fr->cam.draw_y != draw_y)
            continue;
        if (paused_field) {
            if (fr->cam.scene_id != cur_field_id)
                continue;
        } else if ((present_tick - fr->capture_tick) > 12u) {
            continue;
        }
        if (!best || (int32_t)(fr->capture_tick - best->capture_tick) > 0)
            best = fr;
    }
    if (best && btl_interp_cam_active && best->cam.mode == GS_MODE_BATTLE) {
        btl_interp_frame_copy = *best;
        for (int i = 0; i < 16; i++)
            btl_interp_frame_copy.cam.view_mat[i] = btl_interp_view_mat[i];
        btl_interp_frame_copy.cam.proj_dist = (uint16_t)btl_interp_proj_dist;
        return &btl_interp_frame_copy;
    }
    return best;
}

void gl_scene_set_battle_interp_cam(const float view_mat[16], int proj_dist) {
    if (!view_mat) {
        btl_interp_cam_active = 0;
        return;
    }
    for (int i = 0; i < 16; i++)
        btl_interp_view_mat[i] = view_mat[i];
    btl_interp_proj_dist = proj_dist;
    btl_interp_cam_active = 1;
}

void gl_scene_clear_battle_interp_cam(void) {
    btl_interp_cam_active = 0;
}

void gl_scene_on_ot_commit(int draw_x, int draw_y) {
    if (!g_gameState || g_gameState->mode != GS_MODE_FIELD)
        return;
    for (int i = 0; i < 2; i++) {
        if (scene_buf[i].valid &&
            scene_buf[i].cam.mode == GS_MODE_FIELD &&
            scene_buf[i].cam.draw_x == draw_x &&
            scene_buf[i].cam.draw_y == draw_y) {
            if (scene_buf_dirty[i]) {
                scene_drawn[i] = scene_buf[i];
                scene_drawn[i].capture_tick = ++committed_frame_seq;
                scene_drawn_present_tick[i] = present_tick;
                scene_buf_dirty[i] = 0;
            } else {
                scene_drawn[i].valid = 0;
            }
            return;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (scene_drawn[i].valid &&
            scene_drawn[i].cam.mode == GS_MODE_FIELD &&
            scene_drawn[i].cam.draw_x == draw_x &&
            scene_drawn[i].cam.draw_y == draw_y) {
            scene_drawn[i].valid = 0;
        }
    }
}

void gl_scene_begin_field_interp_frame(int draw_x, int draw_y) {
    fld_interp_frame_active = 0;
    __builtin_memset(&fld_interp_frame_copy, 0, sizeof(fld_interp_frame_copy));
    __builtin_memset(fld_interp_keys, 0, sizeof(fld_interp_keys));
    __builtin_memset(fld_interp_suppressed, 0, sizeof(fld_interp_suppressed));
    if (!g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return;
    fld_interp_frame_copy.valid = 1;
    fld_interp_frame_copy.capture_tick = ++committed_frame_seq;
    capture_camera(&fld_interp_frame_copy.cam, GS_MODE_FIELD,
                   g_gameState->gameData->fieldId, draw_x, draw_y,
                   g_gameState->gameData);
}

void gl_scene_finish_field_interp_frame(void) {
    fld_interp_frame_active = fld_interp_frame_copy.valid ? 1 : 0;
}

void gl_scene_clear_field_interp_frame(void) {
    fld_interp_frame_active = 0;
    fld_interp_frame_copy.valid = 0;
}

extern void plat_write_bone_dump(const GlSceneFrame *fr);

const GlSceneFrame *gl_scene_last_frame(void) {
    if (last_captured_buf < 0 || last_captured_buf >= 2)
        return NULL;
    const GlSceneFrame *fr = &scene_buf[last_captured_buf];
    if (!fr->valid || (present_tick - fr->capture_tick) > 12u)
        return NULL;
    return fr;
}

void gl_scene_log_summary(void) {
    const GlSceneFrame *fr = gl_scene_last_frame();
    if (!fr) {
        port_log("gl_scene: no active scene\n");
        return;
    }

    port_log("gl_scene: mode=%u scene=%u H=%u ofx=%d ofy=%d otBias=%d entities=%u models=%u",
             (unsigned)fr->cam.mode, (unsigned)fr->cam.scene_id,
             (unsigned)fr->cam.proj_dist, (int)fr->cam.ofx, (int)fr->cam.ofy,
             (int)fr->cam.ot_bias,
             (unsigned)fr->entity_count, (unsigned)gl_model_loaded_count());

    const uint32_t show = (fr->entity_count > 8u) ? 8u : fr->entity_count;
    for (uint32_t i = 0; i < show; i++) {
        const GlEntityPose *e = &fr->entities[i];
        port_log(" [m=%u a=%u f=%u b=%u]",
                 (unsigned)e->model_id, (unsigned)e->anim_id,
                 (unsigned)e->anim_frame, (unsigned)e->bone_count);
    }
    port_log("\n");
}

void gl_scene_dump_bones(void) {
    const GlSceneFrame *fr = gl_scene_last_frame();
    if (!fr || fr->entity_count == 0) {
        port_log("gl_scene: no active scene to dump\n");
        return;
    }
    plat_write_bone_dump(fr);
}

int gl_scene_current_mode(void) {
    return g_gameState ? (int)g_gameState->mode : 0;
}

int gl_scene_current_field_id(void) {
    if (!g_gameState || !g_gameState->gameData)
        return -1;
    if (g_gameState->mode != GS_MODE_FIELD)
        return -1;
    return (int)g_gameState->gameData->fieldId;
}

void gl_scene_inspect(int draw_x, int draw_y, GlSceneInspection *out) {
    *out = (GlSceneInspection){.mode = gl_scene_current_mode(), .id = -1, .field_camera_id = -1};
    if (!g_gameState || !is_valid_psx_ptr(g_gameState->gameData, sizeof(GameData)))
        return;
    const GameData *gd = g_gameState->gameData;
    switch (out->mode) {
    case GS_MODE_FIELD:
        out->id = gd->fieldId;
        out->field_camera_id = gl_scene_current_bg_camera_id();
        break;
    case GS_MODE_BATTLE:
        out->id = gd->battleId;
        break;
    case GS_MODE_WORLD:
        out->id = gd->worldId;
        break;
    default:
        return;
    }
    if (draw_x < 0 || draw_y < 0)
        return;
    const GlSceneFrame *frame = gl_scene_find_frame(draw_x, draw_y);
    if (frame && frame->cam.mode == out->mode && frame->cam.scene_id == out->id) {
        out->frame = frame;
        out->camera = frame->cam;
    } else {
        out->camera.proj_dist = gd->projDist;
        out->camera.ofx = (int16_t)((int32_t)psx_gte.c[24] >> 16);
        out->camera.ofy = (int16_t)((int32_t)psx_gte.c[25] >> 16);
        matrix_to_float4x4(&gd->viewMatrix, out->camera.view_mat);
    }
    out->has_camera = out->camera.proj_dist > 0;
}

int gl_scene_peek_field_id(void) {
    if (!g_gameState || !is_valid_psx_ptr(g_gameState->gameData, (uint32_t)sizeof(GameData)))
        return -1;
    const uint16_t fid = g_gameState->gameData->fieldId;
    return (fid > 0 && fid < 32768u) ? (int)fid : -1;
}

int gl_scene_current_field_offset(int *out_ofx, int *out_ofy) {
    if (!g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return 0;
    const GlSceneFrame *fr = gl_scene_last_frame();
    if (fr && fr->cam.mode == GS_MODE_FIELD) {
        if (out_ofx) *out_ofx = (int)fr->cam.ofx;
        if (out_ofy) *out_ofy = (int)fr->cam.ofy;
        return 1;
    }
    if (out_ofx) *out_ofx = (int)((int16_t)((int32_t)psx_gte.c[24] >> 16));
    if (out_ofy) *out_ofy = (int)((int16_t)((int32_t)psx_gte.c[25] >> 16));
    return 1;
}

int gl_scene_field_offset_for_buffer(int draw_x, int draw_y, int *out_ofx, int *out_ofy) {
    if (!g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return 0;
    const GlSceneFrame *fr = gl_scene_find_frame(draw_x, draw_y);
    if (fr && fr->cam.mode == GS_MODE_FIELD) {
        if (out_ofx) *out_ofx = (int)fr->cam.ofx;
        if (out_ofy) *out_ofy = (int)fr->cam.ofy;
        return 1;
    }
    return gl_scene_current_field_offset(out_ofx, out_ofy);
}

int gl_scene_current_bg_camera_id(void) {
    if (!g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return -1;
    return (int)g_fieldBgState[0x75]; /* FieldBgState.cameraId */
}

void gl_scene_bg_override_dir(char dir[64], int field_id, int camera_id) {
    if (camera_id > 0)
        snprintf(dir, 64, "backgrounds/%d/cam_%d", field_id, camera_id);
    else
        snprintf(dir, 64, "backgrounds/%d", field_id);
}

int gl_scene_live_bg_offset(int *out_ofx, int *out_ofy) {
    if (!g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return 0;

    const uint8_t *bg = (const uint8_t *)g_fieldBgData;
    if (is_valid_psx_ptr(bg, 0x34u)) {
        const int32_t cam_ofs = *(const int32_t *)(bg + 0x18);
        const uint8_t cam_id = g_fieldBgState[0x75]; /* FieldBgState.cameraId */
        if (cam_ofs >= 0x34) {
            const uint8_t *cam = bg + cam_ofs + (uint32_t)cam_id * 0x34u;
            if (is_valid_psx_ptr(cam, 0x34u)) {
                const int pos_x = (int)*(const int16_t *)(bg + 0x24);
                const int pos_y = (int)*(const int16_t *)(bg + 0x26);
                const int screen_x = (int)*(const int16_t *)(bg + 0x30);
                const int screen_y = (int)*(const int16_t *)(bg + 0x32);
                const int center_x = (int)*(const int16_t *)(cam + 0x20);
                const int center_y = (int)*(const int16_t *)(cam + 0x22);
                const int cam_w = (int)*(const int16_t *)(cam + 0x24);
                const int cam_h = (int)*(const int16_t *)(cam + 0x26);
                if (out_ofx) *out_ofx = center_x + (cam_w >> 1) - pos_x + screen_x;
                if (out_ofy) *out_ofy = center_y + (cam_h >> 1) - pos_y + screen_y;
                return 1;
            }
        }
    }

    return gl_scene_current_field_offset(out_ofx, out_ofy);
}

/* FieldBgCtx, BgFile and BgOverlay offsets match the PS1 layouts in ovl_0a.h.
 * Read at the OT walk, after fldbg_draw has advanced animation and scroll. */
int gl_scene_snapshot_bg(const uint32_t *ot, GlBgOverlayFrame *out) {
    out->count = 0;
    out->packet_count = 0;
    out->camera = gl_scene_current_bg_camera_id();
    if (out->camera < 0)
        return 0;

    const uint8_t *bg = *(const uint8_t *const *)(g_fieldBgCtx + 0x10);
    if (bg != g_fieldBgData || !is_valid_psx_ptr(bg, 0x34u))
        return 0;
    int count = *(const uint16_t *)(bg + 6);
    int offset = *(const int32_t *)(bg + 0x10);
    if (count <= 0 || count > GL_BG_MAX_OVERLAYS || offset < 0x34 ||
        !is_valid_psx_ptr(bg + offset, count * 0x38u))
        return 0;

    int buffer;
    for (buffer = 0; buffer < 2; buffer++) {
        uintptr_t first = *(const uintptr_t *)(g_fieldBgCtx + 8 + buffer * 4);
        if ((uintptr_t)ot - first < 4096u * sizeof(*ot))
            break;
    }
    if (buffer == 2)
        return 0;

    out->data = bg;
    out->count = count;
    out->base_depth = *(const uint16_t *)(bg + 0x1e);
    out->screen_x = *(const int16_t *)(bg + 0x30);
    out->screen_y = *(const int16_t *)(bg + 0x32);
    const int scroll_x = *(const int16_t *)(g_fieldBgState + 4);
    const int scroll_y = *(const int16_t *)(g_fieldBgState + 6);
    for (int i = 0; i < count; i++) {
        const uint8_t *ovl = bg + offset + i * 0x38;
        const uint32_t flags_depth = *(const uint32_t *)ovl;
        const unsigned viewport = ovl[0x25] >> 1;
        GlBgOverlayState *state = &out->overlays[i];
        *state = (GlBgOverlayState){
            .flags = (uint8_t)flags_depth,
            .camera = ovl[0x24],
            .x = (int16_t)(*(const int16_t *)(ovl + 0x0c) + out->screen_x),
            .y = (int16_t)(*(const int16_t *)(ovl + 0x0e) + out->screen_y),
            .width = *(const uint16_t *)(ovl + 4),
            .height = *(const uint16_t *)(ovl + 6),
            .depth = (int16_t)(out->base_depth + ((flags_depth >> 8) & 0xfff)),
            .scroll_x = *(const int16_t *)(ovl + 0x1c),
            .scroll_y = *(const int16_t *)(ovl + 0x1e),
            .frac_x = *(const uint8_t *)(ovl + 0x20),
            .frac_y = *(const uint8_t *)(ovl + 0x22),
            .tile_count = *(const uint16_t *)(ovl + 0x26)
        };
        if (viewport < 4) {
            state->viewport_x = *(const int16_t *)(g_fieldBgState + 0xa8 + 4 * viewport);
            state->viewport_y = *(const int16_t *)(g_fieldBgState + 0xaa + 4 * viewport);
            state->viewport_w = *(const int16_t *)(g_fieldBgState + 0xb8 + 4 * viewport);
            state->viewport_h = *(const int16_t *)(g_fieldBgState + 0xba + 4 * viewport);
            if (!(state->flags & GL_BG_SCREEN)) {
                state->viewport_x = (int16_t)(state->viewport_x + SCREEN_W / 2 - scroll_x);
                state->viewport_y = (int16_t)(state->viewport_y + SCREEN_H / 2 - scroll_y);
            }
        }

        const uint8_t *sprites = *(const uint8_t *const *)(ovl + 0x30);
        if (state->tile_count && is_valid_psx_ptr(sprites, state->tile_count * 48u)) {
            sprites += buffer * state->tile_count * 24u;
            state->packets = (uintptr_t)sprites;
            /* The draw function never writes RGB. The actual SPRT_16 command
             * captures setOverlayColor, toggleOverlayColor and the two-buffer
             * sprite-color setter, including toggle-off's caller-supplied RGB. */
            state->r = sprites[12];
            state->g = sprites[13];
            state->b = sprites[14];
            state->raw = (sprites[15] & 1) ||
                         (state->r == 128 && state->g == 128 && state->b == 128);
            out->packet_overlays[out->packet_count++] = (uint8_t)i;
        }
    }
    return 1;
}

int gl_scene_bg_packet_overlay(const GlBgOverlayFrame *frame, const void *packet) {
    const uintptr_t addr = (uintptr_t)packet;
    int lo = 0, hi = frame->packet_count;
    /* fldbg_initOverlays allocates both arrays for each overlay in order. */
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        int overlay = frame->packet_overlays[mid];
        const GlBgOverlayState *state = &frame->overlays[overlay];
        if (addr < state->packets)
            hi = mid;
        else if (addr - state->packets >= state->tile_count * 24u)
            lo = mid + 1;
        else
            return (addr - state->packets) % 24u == 0 ? overlay : -1;
    }
    return -1;
}

int gl_scene_iter_field_bg_tiles(GlBgTileCb cb, void *userdata, int cur_ofx, int cur_ofy,
                                 const GlBgOverlayFrame *frame) {
    if (!cb || !g_gameState || !g_gameState->gameData || g_gameState->mode != GS_MODE_FIELD)
        return 0;

    const uint8_t *bg = (const uint8_t *)g_fieldBgData;
    if (!is_valid_psx_ptr(bg, 0x34u))
        return 0;

    const uint16_t ovl_count = *(const uint16_t *)(bg + 0x06);
    const int32_t ovl_ofs = *(const int32_t *)(bg + 0x10);
    const uint16_t base_depth = *(const uint16_t *)(bg + 0x1E);
    const int screen_x = (int)*(const int16_t *)(bg + 0x30);
    const int screen_y = (int)*(const int16_t *)(bg + 0x32);
    if (ovl_count == 0 || ovl_count > 256)
        return 0;

    const uint8_t *ovls = bg + ovl_ofs;
    if (!is_valid_psx_ptr(ovls, (uint32_t)ovl_count * 0x38u))
        return 0;

    const uint8_t cam_id = g_fieldBgState[0x75]; /* FieldBgState.cameraId */
    if (frame && (frame->data != bg || frame->count != ovl_count))
        return 0;
    const int camera = frame ? frame->camera : cam_id;

    const uint8_t *ovl_rgb = *(const uint8_t *const *)(g_fieldBgCtx + 0x1C); /* FieldBgCtx.overlayRgb */
    if (!is_valid_psx_ptr(ovl_rgb, (uint32_t)ovl_count * 3u))
        ovl_rgb = NULL;

    int total_tiles = 0;
    for (uint16_t j = 0; j < ovl_count; j++) {
        const uint8_t *ovl = ovls + (uint32_t)j * 0x38u;
        const uint32_t word0 = *(const uint32_t *)(ovl + 0x00);
        const GlBgOverlayState *state = frame ? &frame->overlays[j] : NULL;
        const uint32_t flags = state ? state->flags : word0 & 0xFFu;
        const uint32_t ovl_depth = (word0 >> 8) & 0xFFFu;
        if (!(flags & 0x02u)) /* FLDBG_OVL_VISIBLE */
            continue;
        if (ovl[0x24] != camera)
            continue;
        /* Native special-placement sprites are already in the center FBO.
         * The border iterator handles normal tiles and buffered parallax. */
        if (flags & (GL_BG_SCREEN | GL_BG_LOOP | GL_BG_SKEW_LOOP |
                     (frame ? 0 : GL_BG_PARALLAX)))
            continue;

        const int ovl_x = (int)*(const int16_t *)(ovl + 0x0C);
        const int ovl_y = (int)*(const int16_t *)(ovl + 0x0E);
        const uint16_t tile_count = *(const uint16_t *)(ovl + 0x26);
        const int32_t pos_ofs = *(const int32_t *)(ovl + 0x28);
        const int32_t tile_ofs = *(const int32_t *)(ovl + 0x2C);
        if (tile_count == 0 || tile_count > 4096)
            continue;

        const uint8_t *pos_arr = bg + pos_ofs;
        const uint8_t *tile_arr = bg + tile_ofs;
        if (!is_valid_psx_ptr(pos_arr, (uint32_t)tile_count * 4u) ||
            !is_valid_psx_ptr(tile_arr, (uint32_t)tile_count * 8u))
            continue;

        const int ox = state ? state->x : ovl_x + screen_x;
        const int oy = state ? state->y : ovl_y + screen_y;
        const int z_base = state ? state->depth : (int)base_depth + (int)ovl_depth;

        for (uint16_t i = 0; i < tile_count; i++) {
            const uint32_t pw = *(const uint32_t *)(pos_arr + (uint32_t)i * 4u);
            const uint32_t pad = pw & 0xFFFu;
            const int py = (int)((pw >> 12) & 0x3FFu);
            const int px = (int)((pw >> 22) & 0x3FFu);
            const int otz = z_base + (int)pad;
            if (otz < 8 || otz >= 0xFF9)
                continue;

            const uint32_t w0 = *(const uint32_t *)(tile_arr + (uint32_t)i * 8u);
            const uint32_t w1 = *(const uint32_t *)(tile_arr + (uint32_t)i * 8u + 4u);
            GlBgTile t;
            t.overlay = j;
            t.wx = (ox + px) - cur_ofx;
            t.wy = (oy + py) - cur_ofy;
            t.ot_slot = (uint32_t)otz;
            t.clut_y = (int)(w0 & 0x1FFu);
            t.clut_x = (int)(((w0 >> 9) & 0x3Fu) << 4);
            t.ty = (int)(((w0 >> 15) & 1u) << 8);
            t.tx = (int)(((w0 >> 16) & 0xFu) << 6);
            t.depth = (((w0 >> 20) & 3u) == 0u) ? 0 : 1;
            t.abr = (int)((w0 >> 22) & 3u);
            t.v = (int)((w0 >> 24) & 0xFFu);
            t.u = (int)(w1 & 0xFFu);
            t.semi = (int)((w1 >> 28) & 1u);
            t.raw = state ? state->raw : 0;
            const uint8_t *rgb = ovl_rgb ? ovl_rgb + j * 3 : NULL;
            t.r = state ? state->r : rgb ? rgb[0] : 128;
            t.g = state ? state->g : rgb ? rgb[1] : 128;
            t.b = state ? state->b : rgb ? rgb[2] : 128;
            cb(&t, userdata);
            total_tiles++;
        }
    }
    return total_tiles;
}

int gl_scene_current_fade(int *out_subtract, uint8_t *out_r, uint8_t *out_g, uint8_t *out_b, int *out_hidden) {
    if (out_subtract) *out_subtract = 0;
    if (out_r) *out_r = 0;
    if (out_g) *out_g = 0;
    if (out_b) *out_b = 0;
    if (out_hidden) *out_hidden = 0;

    int hidden = 0;
    if (g_gameState) {
        if (g_gameState->flags & (GS_FLD_LEAVE | GS_FLD_NEW_AREA | GS_FLD_NEW_FIELD)) {
            hidden = 1;
        }
        if (g_gameState->gameData) {
            if (g_gameState->gameData->flags & GD_HIDE_BG) {
                hidden = 1;
            }
            if (g_gameState->mode == GS_MODE_FIELD) {
                const uint32_t *fmap = (const uint32_t *)g_gameState->gameData->ctx.field;
                if (is_valid_psx_ptr(fmap, 4u) && (*fmap & (0x40u | 0x400u))) {
                    hidden = 1;
                }
            }
        }
    }
    if (out_hidden) *out_hidden = hidden;

    if (!g_fade.active && !g_fade.covered)
        return 0;

    uint8_t r, g, b;
    if (!g_fade.active && g_fade.covered) {
        r = g_fade.endR;
        g = g_fade.endG;
        b = g_fade.endB;
    } else if (g_fade.type == FADE_WIPE && g_fade.frames > 0) {
        float t = (float)g_fade.frame / (float)g_fade.frames;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        int ir = (int)((float)g_fade.startColor.b[0] + t * ((float)g_fade.endR - (float)g_fade.startColor.b[0]) + 0.5f);
        int ig = (int)((float)g_fade.startColor.b[1] + t * ((float)g_fade.endG - (float)g_fade.startColor.b[1]) + 0.5f);
        int ib = (int)((float)g_fade.startColor.b[2] + t * ((float)g_fade.endB - (float)g_fade.startColor.b[2]) + 0.5f);
        if (ir < 0) ir = 0; else if (ir > 255) ir = 255;
        if (ig < 0) ig = 0; else if (ig > 255) ig = 255;
        if (ib < 0) ib = 0; else if (ib > 255) ib = 255;
        r = (uint8_t)ir;
        g = (uint8_t)ig;
        b = (uint8_t)ib;
    } else {
        r = g_fade.color.b[0];
        g = g_fade.color.b[1];
        b = g_fade.color.b[2];
    }

    if (out_subtract) *out_subtract = g_fade.subtract ? 1 : 0;
    if (out_r) *out_r = r;
    if (out_g) *out_g = g;
    if (out_b) *out_b = b;
    return 1;
}

extern int32_t o14_g_movieState;
extern uint8_t g_titleMenu[]; /* TitleMenu; cursor is u8 at offset 3 */
extern void o14_opening_initNewGame(void);
extern void o14_opening_resetMusicSlots(void);
extern void o14_scene_set(int32_t scene);
extern s32 chr_resetToLevel(s32, s32, u8);
extern void port_movie_request_skip(void);

typedef struct {
    int sector, sectors;
} WarpExtent;

typedef struct {
    uint16_t id, area;
    WarpExtent files[2];
} WarpField;

static struct {
    int mode, id;
    WarpField field;
    WarpExtent battle[2];
} dev_warp;

/* Direct sector reads leave the game's CD command queue and scratch memory alone.
 * Validate against the current FF9.IMG directories before requesting a reset. */
static int warp_find_file(int directory, int id, FileIdEntry *file, WarpExtent *extent) {
    const DirInfo *dirs = g_gameState->dirs;
    const DirInfo *dir = &dirs[directory];
    enum { ENTRIES_PER_SECTOR = 2048 / sizeof(FileIdEntry) };
    if (dir->type != 2 || dir->count <= 0 || dir->tableSector <= 0 ||
        dir->tableSector >= dirs[directory + 1].tableSector ||
        dir->count / ENTRIES_PER_SECTOR >= dirs[directory + 1].tableSector - dir->tableSector ||
        dirs[directory + 1].tableSector > dirs[0].firstSector)
        return 0;
    FileIdEntry entries[ENTRIES_PER_SECTOR];
    /* Match opening_findSceneSectors, which searches from the end. */
    int loaded_sector = -1;
    for (int index = id >= 0 ? dir->count - 1 : 0; index >= 0; --index) {
        const int sector = index / ENTRIES_PER_SECTOR;
        if (sector != loaded_sector) {
            psx_cd_read_data(g_gameState->imgSector + dir->tableSector + sector, entries, 1);
            loaded_sector = sector;
        }
        const int slot = index % ENTRIES_PER_SECTOR;
        const FileIdEntry match = entries[slot];
        if (id >= 0 && match.id != id) continue;
        if (slot + 1 == ENTRIES_PER_SECTOR)
            psx_cd_read_data(g_gameState->imgSector + dir->tableSector + sector + 1, entries, 1);
        const int end = entries[(slot + 1) % ENTRIES_PER_SECTOR].sector;
        if (match.sector < dir->firstSector || end <= match.sector || end > dirs[directory + 1].firstSector)
            return 0;
        *file = match;
        *extent = (WarpExtent){match.sector, end - match.sector};
        return 1;
    }
    return 0;
}

static int warp_find_field(int id, WarpField *field) {
    FileIdEntry area, map;
    if (!warp_find_file(4, id, &map, &field->files[1]) ||
        !warp_find_file(2, map.idHigh, &area, &field->files[0]))
        return 0;
    field->id = map.id;
    field->area = map.idHigh;
    return 1;
}

static uint32_t warp_read_le(const uint8_t *data, unsigned bytes) {
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= (uint32_t)data[i] << (8u * i);
    return value;
}

static int warp_find_battle(int id, WarpExtent files[2]) {
    FileIdEntry battle;
    if (!warp_find_file(5, id, &battle, &files[0]))
        return 0;

    /* Read only the battle bundle header, as the scenario bootstrap does.
     * The 0x14 DB item holds the background dependency for this encounter. */
    uint8_t data[5 * 2048];
    const unsigned sectors = files[0].sectors < 5 ? (unsigned)files[0].sectors : 5u;
    const unsigned size = sectors * 2048u;
    psx_cd_read_data(g_gameState->imgSector + files[0].sector, data, sectors);
    if (data[0] != 0xDBu) return 0;
    for (unsigned i = 0; i < data[1]; ++i) {
        const unsigned entry = 4u + 4u * i;
        const uint32_t value = warp_read_le(data + entry, 4);
        if (((value >> 24) & 0x7Fu) != 0x14u) continue;
        const unsigned block = entry + (value & 0xFFFFFFu);
        if (block > size - 4u) return 0;
        const unsigned count = data[block + 1];
        const unsigned offsets = (block + 4u + 2u * count + 3u) & ~3u;
        if (offsets > size || count > (size - offsets) / 4u) return 0;
        for (unsigned j = 0; j < count; ++j) {
            if (warp_read_le(data + block + 4u + 2u * j, 2) != 0u) continue;
            const unsigned offset = offsets + 4u * j;
            const unsigned table = offset + (warp_read_le(data + offset, 4) & 0xFFFFFFu);
            if (table > size - 4u) return 0;
            const unsigned deps = warp_read_le(data + table + 2u, 2);
            if (deps > (size - table - 4u) / 16u) return 0;
            for (unsigned k = 0; k < deps; ++k) {
                const uint8_t *dep = data + table + 4u + 16u * k;
                if ((warp_read_le(dep, 4) & 0xFF0000u) != 0x0C0000u) continue;
                const uint32_t start = warp_read_le(dep + 4, 4);
                const uint32_t length = warp_read_le(dep + 8, 4);
                if (!start || !length || start < (unsigned)g_gameState->dirs[6].firstSector ||
                    start >= (unsigned)g_gameState->dirs[7].firstSector ||
                    length > (unsigned)g_gameState->dirs[7].firstSector - start || files[1].sectors)
                    return 0;
                files[1] = (WarpExtent){start, length};
            }
            return files[1].sectors > 0;
        }
    }
    return 0;
}

const char *gl_scene_request_inspector_warp(int mode, int id) {
    if (dev_warp.mode) return "A warp is already queued.";
    if (!g_gameState || !is_valid_psx_ptr(g_gameState->gameData, sizeof(GameData)) ||
        g_gameState->imgSector < 0 || g_gameState->mode > GS_MODE_WORLD || (g_gameState->flags & GS_RESET))
        return "Warping is unavailable during this scene transition.";
    if (mode == GS_MODE_FIELD && id >= 0 && id <= 32767) {
        if (!warp_find_field(id, &dev_warp.field))
            return "That field is unavailable on the current disc.";
    } else if (mode == GS_MODE_BATTLE && id >= 0 && id <= 65535) {
        dev_warp.battle[1] = (WarpExtent){0};
        if (!warp_find_battle(id, dev_warp.battle))
            return "That battle or its background is unavailable on the current disc.";
        if (!warp_find_field(g_gameState->gameData->fieldId, &dev_warp.field) &&
            !warp_find_field(70, &dev_warp.field) && !warp_find_field(-1, &dev_warp.field))
            return "No valid return field is available on the current disc.";
    } else {
        return "Enter a valid field or battle ID.";
    }
    dev_warp.id = id;
    dev_warp.mode = mode;
    if (g_gameState->mode != GS_MODE_OPENING)
        g_gameState->flags |= GS_RESET;
    return NULL;
}

int gl_scene_request_world_map_warp(void) {
    if (!g_gameState || dev_warp.mode)
        return 0;
    const uint8_t m = g_gameState->mode;
    if (m == GS_MODE_FIELD || m == GS_MODE_BATTLE || m == GS_MODE_WORLD) {
        dev_warp.mode = GS_MODE_WORLD;
        g_gameState->flags |= GS_RESET;
        return 1;
    }
    if (m == GS_MODE_OPENING) {
        dev_warp.mode = GS_MODE_WORLD;
        return 1;
    }
    return 0;
}

void gl_scene_tick_dev_warp(void) {
    if (!dev_warp.mode)
        return;
    if (!g_gameState || !g_gameState->gameData ||
        g_gameState->mode != GS_MODE_OPENING ||
        (g_gameState->flags & GS_RESET)) {
        return;
    }

    /* Skip the opening movie cleanly into MOVIE_ST_TITLE (4). */
    if (o14_g_movieState == 1 || o14_g_movieState == 2) {
        port_movie_request_skip();
        return;
    }
    if (o14_g_movieState != 4)
        return;

    const int mode = dev_warp.mode;
    dev_warp.mode = 0;

    /* Match port_scenario_bootstrap() cleanly without calling
     * port_scenario_load() / psx_cd_select_disc():
     * - Stop title music & reset music slots so opening_exit() does not set
     *   GD_MUSIC_LEFT_PLAYING (which otherwise stalls wm_musicPlay/wm_readChunks).
     * - Clear opening_movieInit()'s full-black fade and any menu/hide flags.
     * - Force g_titleMenu.cursor = 0 (TITLE_NEW_GAME) so opening_titleLeave()
     *   does not call menu_open(MENU_SAVE, 1) (which sets GD_MENU_OPEN/GD_HIDE_ALL). */
    akao_stopMusicNow();
    akao_stopAllSe();
    o14_opening_resetMusicSlots();
    fade_clear();
    g_titleMenu[3] = 0; /* TITLE_NEW_GAME */

    o14_opening_initNewGame();
    GameData *d = g_gameState->gameData;
    d->flags &= ~(GD_MENU_OPEN | GD_HIDE_ALL | GD_PAUSED |
                  GD_HIDE_BG | GD_HIDE_MODELS | GD_HIDE_SPRITES);
    d->soundLoadState = SND_LOAD_IDLE;
    g_evtSavedState.mode = 0;

    for (int i = 0; i < 4; i++) {
        party_setMember(i, i);
        Character *c = &d->characters[i];
        c->info.b.kind = chr_calcAppearance(c->info.b.id, (c->classFlags >> 4) & 1, c->equip);
        chr_resetToLevel(i, 10, 1);
    }
    rand_init(1);
    g_gameState->mode = (uint8_t)mode;
    g_gameState->prevMode = GS_MODE_FIELD;
    if (mode == GS_MODE_WORLD) {
        d->fieldId = 70;
        d->worldId = 9009;    /* 0x2331: Disc 1 Mist Continent */
        d->worldAreaId = 68;  /* 0x44 */
    } else {
        d->fieldId = dev_warp.field.id;
        d->fieldAreaId = dev_warp.field.area;
        for (int i = 0; i < 2; ++i) {
            const WarpExtent destination = mode == GS_MODE_FIELD ? dev_warp.field.files[i] : dev_warp.battle[i];
            d->sceneSector[i] = destination.sector;
            d->sceneSectors[i] = destination.sectors;
            d->returnSector[i] = dev_warp.field.files[i].sector;
            d->returnSectors[i] = dev_warp.field.files[i].sectors;
        }
        if (mode == GS_MODE_BATTLE)
            d->battleId = (uint16_t)dev_warp.id;
        port_log("dev_warp: entering %s %d (return field %u)\n",
                 mode == GS_MODE_FIELD ? "field" : "battle", dev_warp.id, (unsigned)d->fieldId);
    }

    /* SCENE_END (5): exits opening_movieThenTitle() with 1 (bypassing
     * opening_startLeave), so opening_main() runs file_loadDirTables() +
     * opening_findSceneSectors() and hands off cleanly to wm_entry(). */
    o14_scene_set(5);
}
