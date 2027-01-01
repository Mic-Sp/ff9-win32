#ifndef WIN32_BINDINGS_H
#define WIN32_BINDINGS_H

#if __has_include(<SDL2/SDL.h>)
#include <SDL2/SDL.h>
#else
#include <SDL.h>
#endif
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum FF9Input {
    FF9_UP, FF9_DOWN, FF9_LEFT, FF9_RIGHT, FF9_CROSS, FF9_CIRCLE, FF9_SQUARE,
    FF9_TRIANGLE, FF9_L1, FF9_R1, FF9_L2, FF9_R2, FF9_START, FF9_SELECT,
    FF9_INPUT_COUNT
};

enum FF9GamepadBinding {
    FF9_PAD_UNBOUND = SDL_CONTROLLER_BUTTON_INVALID,
    FF9_PAD_LEFT_TRIGGER = SDL_CONTROLLER_BUTTON_MAX,
    FF9_PAD_RIGHT_TRIGGER,
    FF9_PAD_TRIGGER_THRESHOLD = 16384,
    FF9_PAD_FAST_FORWARD = FF9_INPUT_COUNT,
    FF9_PAD_BINDING_COUNT
};

enum FF9Hotkey {
    KEY_HELP, KEY_SCALE, KEY_ASPECT, KEY_AUTHENTIC, KEY_INTERP, KEY_LIGHTS, KEY_BACKEND,
    KEY_SHADER, KEY_FPS, KEY_QUICK_MENU, KEY_FULLSCREEN, KEY_SCREENSHOT, KEY_WARP,
    KEY_FULLSCREEN_ALT, KEY_FAST_FORWARD, KEY_DUMP_TEXTURES, KEY_OVERRIDES, KEY_CYCLE_PACK, FF9_HOTKEY_COUNT
};

typedef struct {
    SDL_Scancode key;
    unsigned modifiers;
} FF9Chord;

typedef struct {
    SDL_Scancode keyboard[FF9_INPUT_COUNT];
    int gamepad[FF9_PAD_BINDING_COUNT];
    FF9Chord hotkeys[FF9_HOTKEY_COUNT];
} FF9Bindings;

typedef struct {
    const char *id;
    const char *label;
    unsigned mask;
    SDL_Scancode keyboard;
    int gamepad;
} FF9InputDefault;

typedef struct {
    const char *id;
    const char *label;
    FF9Chord chord;
} FF9HotkeyDefault;

extern const FF9InputDefault ff9_input_defaults[FF9_INPUT_COUNT];
extern const FF9HotkeyDefault ff9_hotkey_defaults[FF9_HOTKEY_COUNT];

void ff9_reset_keyboard(FF9Bindings *bindings);
void ff9_reset_gamepad(FF9Bindings *bindings);
void ff9_reset_hotkeys(FF9Bindings *bindings);
/* Starts from defaults. Missing or invalid entries retain their defaults. */
void ff9_load_bindings(FF9Bindings *bindings, const char *path);
int ff9_write_bindings(FILE *file, const FF9Bindings *bindings);

const char *ff9_keyboard_name(SDL_Scancode key);
const char *ff9_gamepad_name(int button);
void ff9_hotkey_name(FF9Chord chord, char *name, size_t size);
unsigned ff9_hotkey_modifiers(unsigned sdl_modifiers);
int ff9_same_hotkey(FF9Chord a, FF9Chord b);
int ff9_trigger_binding(SDL_GameControllerAxis axis);
int ff9_gamepad_pressed(SDL_GameController *controller, int binding);

#ifdef __cplusplus
}
#endif

#endif
