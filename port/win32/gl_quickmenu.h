#ifndef WIN32_GL_QUICKMENU_H
#define WIN32_GL_QUICKMENU_H

#include "bindings.h"
#include "gl_scene.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { GL_QUICKMENU_TEXTURE_LIMIT = 128 };

typedef struct {
    GlSceneInspection scene;
    uint8_t model_overrides[GL_SCENE_MAX_ENTITIES];
    int overrides_enabled, background_layers, emissives, point_lights;
    const uint64_t *texture_hashes;
    unsigned texture_count;
    const char *warp_status;
} GlQuickMenuInspection;

typedef struct {
    int graphics[FF9_HOTKEY_COUNT];
    int dumping_textures;
    int hot_reload;
    double queued_audio_ms;
    unsigned underruns, queue_resets;
    int pinned;
    const GlQuickMenuInspection *inspection;
} GlQuickMenuState;

enum {
    GL_QUICKMENU_PIN = FF9_HOTKEY_COUNT + 1,
    GL_QUICKMENU_WARP_FIELD,
    GL_QUICKMENU_WARP_BATTLE,
    GL_QUICKMENU_MOD_RELOAD,
    GL_QUICKMENU_MOD_TOGGLE,
    GL_QUICKMENU_MOD_UP,
    GL_QUICKMENU_MOD_DOWN,
    GL_QUICKMENU_MOD_WATCH
};

typedef struct {
    int action; /* FF9Hotkey, GL_QUICKMENU_* action, or FF9_HOTKEY_COUNT for no change. */
    int value;
} GlQuickMenuCommand;

int gl_quickmenu_open(SDL_Window *window);
void gl_quickmenu_close(void);
void gl_quickmenu_release_input(void);
void gl_quickmenu_process_event(const SDL_Event *event);
GlQuickMenuCommand gl_quickmenu_draw(const GlQuickMenuState *state, const FF9Bindings *bindings, int hud_only);

#ifdef __cplusplus
}
#endif

#endif
