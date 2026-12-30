#ifndef WIN32_GL_QUICKMENU_H
#define WIN32_GL_QUICKMENU_H

#include "bindings.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int graphics[FF9_HOTKEY_COUNT];
    int dumping_textures;
    double queued_audio_ms;
    unsigned underruns, queue_resets;
    int scene_mode, field_id;
} GlQuickMenuState;

typedef struct {
    enum FF9Hotkey action; /* FF9_HOTKEY_COUNT if no control changed. */
    int value;
} GlQuickMenuCommand;

int gl_quickmenu_open(SDL_Window *window);
void gl_quickmenu_close(void);
void gl_quickmenu_process_event(const SDL_Event *event);
GlQuickMenuCommand gl_quickmenu_draw(const GlQuickMenuState *state, const FF9Bindings *bindings);

#ifdef __cplusplus
}
#endif

#endif
