#include "bindings.h"

#include <ctype.h>
#include <string.h>

const FF9InputDefault ff9_input_defaults[FF9_INPUT_COUNT] = {
    {"up",       "D-pad Up",       0x0010, SDL_SCANCODE_UP,        SDL_CONTROLLER_BUTTON_DPAD_UP},
    {"down",     "D-pad Down",     0x0040, SDL_SCANCODE_DOWN,      SDL_CONTROLLER_BUTTON_DPAD_DOWN},
    {"left",     "D-pad Left",     0x0080, SDL_SCANCODE_LEFT,      SDL_CONTROLLER_BUTTON_DPAD_LEFT},
    {"right",    "D-pad Right",    0x0020, SDL_SCANCODE_RIGHT,     SDL_CONTROLLER_BUTTON_DPAD_RIGHT},
    {"cross",    "Cross / Confirm",0x4000, SDL_SCANCODE_Z,         SDL_CONTROLLER_BUTTON_A},
    {"circle",   "Circle / Cancel",0x2000, SDL_SCANCODE_X,         SDL_CONTROLLER_BUTTON_B},
    {"square",   "Square",         0x8000, SDL_SCANCODE_A,         SDL_CONTROLLER_BUTTON_X},
    {"triangle", "Triangle / Menu",0x1000, SDL_SCANCODE_S,         SDL_CONTROLLER_BUTTON_Y},
    {"l1",       "L1",             0x0400, SDL_SCANCODE_Q,         SDL_CONTROLLER_BUTTON_LEFTSHOULDER},
    {"r1",       "R1",             0x0800, SDL_SCANCODE_W,         SDL_CONTROLLER_BUTTON_RIGHTSHOULDER},
    {"l2",       "L2",             0x0100, SDL_SCANCODE_1,         FF9_PAD_LEFT_TRIGGER},
    {"r2",       "R2",             0x0200, SDL_SCANCODE_2,         FF9_PAD_RIGHT_TRIGGER},
    {"start",    "Start",          0x0008, SDL_SCANCODE_RETURN,    SDL_CONTROLLER_BUTTON_START},
    {"select",   "Select",         0x0001, SDL_SCANCODE_BACKSPACE, SDL_CONTROLLER_BUTTON_BACK}
};

const FF9HotkeyDefault ff9_hotkey_defaults[FF9_HOTKEY_COUNT] = {
    {"help",           "Print hotkey reference",          {SDL_SCANCODE_F1, 0}},
    {"scale",          "Cycle internal scale",            {SDL_SCANCODE_F2, 0}},
    {"aspect",         "Toggle aspect ratio",             {SDL_SCANCODE_F3, 0}},
    {"authentic",      "Toggle PS1 Authentic preset",     {SDL_SCANCODE_F4, 0}},
    {"interpolation",  "Toggle 60 FPS interpolation",      {SDL_SCANCODE_F5, 0}},
    {"lights",         "Toggle lights and emissive masks", {SDL_SCANCODE_F6, 0}},
    {"backend",        "Toggle OpenGL / SoftGPU",          {SDL_SCANCODE_F7, 0}},
    {"shader",         "Cycle post-process shader",        {SDL_SCANCODE_F8, 0}},
    {"fps",            "Toggle FPS overlay",               {SDL_SCANCODE_F9, 0}},
    {"quick_menu",     "Toggle Quick Menu",                {SDL_SCANCODE_F10, 0}},
    {"fullscreen",     "Toggle borderless fullscreen",     {SDL_SCANCODE_UNKNOWN, 0}},
    {"screenshot",     "Save PNG screenshot",              {SDL_SCANCODE_F12, 0}},
    {"warp",           "Warp to the World Map",            {SDL_SCANCODE_F12, KMOD_CTRL}},
    {"fullscreen_alt", "Toggle fullscreen (alternate)",    {SDL_SCANCODE_RETURN, KMOD_ALT}},
    {"fast_forward",   "Hold to fast-forward",              {SDL_SCANCODE_TAB, 0}},
    {"dump_textures",  "Toggle texture dumping",           {SDL_SCANCODE_F1, KMOD_CTRL}},
    {"overrides",      "Toggle texture overrides",         {SDL_SCANCODE_F11, 0}},
    {"cycle_pack",     "Cycle imported asset packs",        {SDL_SCANCODE_F11, KMOD_SHIFT}}
};

static const struct {
    const char *prefix;
    unsigned mask;
} modifiers[] = {
    {"Ctrl+", KMOD_CTRL}, {"Shift+", KMOD_SHIFT}, {"Alt+", KMOD_ALT}, {"Win+", KMOD_GUI}
};

void ff9_reset_keyboard(FF9Bindings *bindings) {
    for (int i = 0; i < FF9_INPUT_COUNT; ++i) bindings->keyboard[i] = ff9_input_defaults[i].keyboard;
}

void ff9_reset_gamepad(FF9Bindings *bindings) {
    for (int i = 0; i < FF9_INPUT_COUNT; ++i) bindings->gamepad[i] = ff9_input_defaults[i].gamepad;
    bindings->gamepad[FF9_PAD_FAST_FORWARD] = SDL_CONTROLLER_BUTTON_LEFTSTICK;
}

void ff9_reset_hotkeys(FF9Bindings *bindings) {
    for (int i = 0; i < FF9_HOTKEY_COUNT; ++i) bindings->hotkeys[i] = ff9_hotkey_defaults[i].chord;
}

const char *ff9_keyboard_name(SDL_Scancode key) {
    return key == SDL_SCANCODE_UNKNOWN ? "None" : SDL_GetScancodeName(key);
}

const char *ff9_gamepad_name(int button) {
    if (button == FF9_PAD_LEFT_TRIGGER) return "lefttrigger";
    if (button == FF9_PAD_RIGHT_TRIGGER) return "righttrigger";
    const char *name = SDL_GameControllerGetStringForButton((SDL_GameControllerButton)button);
    return name ? name : "None";
}

unsigned ff9_hotkey_modifiers(unsigned sdl_modifiers) {
    unsigned result = 0;
    for (size_t i = 0; i < SDL_arraysize(modifiers); ++i)
        if (sdl_modifiers & modifiers[i].mask) result |= modifiers[i].mask;
    return result;
}

int ff9_same_hotkey(FF9Chord a, FF9Chord b) {
    return a.key != SDL_SCANCODE_UNKNOWN && a.key == b.key && a.modifiers == b.modifiers;
}

void ff9_hotkey_name(FF9Chord chord, char *name, size_t size) {
    char prefix[32] = "";
    if (chord.key != SDL_SCANCODE_UNKNOWN) {
        for (size_t i = 0; i < SDL_arraysize(modifiers); ++i)
            if (chord.modifiers & modifiers[i].mask) strcat(prefix, modifiers[i].prefix);
    }
    snprintf(name, size, "%s%s", prefix,
             chord.key == SDL_SCANCODE_RETURN ? "Enter" : ff9_keyboard_name(chord.key));
}

int ff9_trigger_binding(SDL_GameControllerAxis axis) {
    if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) return FF9_PAD_LEFT_TRIGGER;
    if (axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) return FF9_PAD_RIGHT_TRIGGER;
    return FF9_PAD_UNBOUND;
}

int ff9_gamepad_pressed(SDL_GameController *controller, int binding) {
    if (!controller || binding == FF9_PAD_UNBOUND) return 0;
    if (binding == FF9_PAD_LEFT_TRIGGER)
        return SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > FF9_PAD_TRIGGER_THRESHOLD;
    if (binding == FF9_PAD_RIGHT_TRIGGER)
        return SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > FF9_PAD_TRIGGER_THRESHOLD;
    return SDL_GameControllerGetButton(controller, (SDL_GameControllerButton)binding) != 0;
}

static int parse_hotkey(const char *text, FF9Chord *chord) {
    FF9Chord value = {SDL_SCANCODE_UNKNOWN, 0};
    if (SDL_strcasecmp(text, "None") != 0) {
        for (;;) {
            size_t i = 0;
            for (; i < SDL_arraysize(modifiers); ++i) {
                const size_t length = strlen(modifiers[i].prefix);
                if (SDL_strncasecmp(text, modifiers[i].prefix, length) != 0) continue;
                if (value.modifiers & modifiers[i].mask) return 0;
                value.modifiers |= modifiers[i].mask;
                text += length;
                break;
            }
            if (i == SDL_arraysize(modifiers)) break;
        }
        value.key = SDL_strcasecmp(text, "Enter") == 0 ? SDL_SCANCODE_RETURN : SDL_GetScancodeFromName(text);
        if (value.key == SDL_SCANCODE_UNKNOWN) return 0;
    }
    *chord = value;
    return 1;
}

static char *trim(char *text) {
    while (isspace((unsigned char)*text)) ++text;
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return text;
}

static void read_gamepad(FF9Bindings *bindings, int index, const char *value) {
    if (SDL_strcasecmp(value, "lefttrigger") == 0) bindings->gamepad[index] = FF9_PAD_LEFT_TRIGGER;
    else if (SDL_strcasecmp(value, "righttrigger") == 0) bindings->gamepad[index] = FF9_PAD_RIGHT_TRIGGER;
    else if (SDL_strcasecmp(value, "None") == 0) bindings->gamepad[index] = FF9_PAD_UNBOUND;
    else {
        const SDL_GameControllerButton button = SDL_GameControllerGetButtonFromString(value);
        if (button != SDL_CONTROLLER_BUTTON_INVALID) bindings->gamepad[index] = button;
    }
}

void ff9_load_bindings(FF9Bindings *bindings, const char *path) {
    ff9_reset_keyboard(bindings);
    ff9_reset_gamepad(bindings);
    ff9_reset_hotkeys(bindings);
    FILE *file = path ? fopen(path, "rb") : NULL;
    if (!file) return;

    enum { OTHER, KEYBOARD, GAMEPAD, HOTKEYS } section = OTHER;
    int has_quick_menu_binding = 0;
    int has_pack_binding = 0;
    int has_overrides_binding = 0;
    char line[512];
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) {
            int ch;
            do { ch = fgetc(file); } while (ch != '\n' && ch != EOF);
            continue;
        }
        char *key = trim(line);
        if (!*key || *key == ';' || *key == '#') continue;
        if (*key == '[') {
            if (SDL_strcasecmp(key, "[keyboard]") == 0) section = KEYBOARD;
            else if (SDL_strcasecmp(key, "[gamepad]") == 0) section = GAMEPAD;
            else if (SDL_strcasecmp(key, "[hotkeys]") == 0) section = HOTKEYS;
            else section = OTHER;
            continue;
        }
        char *value = strchr(key, '=');
        if (section == OTHER || !value) continue;
        *value++ = '\0';
        key = trim(key);
        value = trim(value);
        if (section == HOTKEYS) {
            if (!has_quick_menu_binding && SDL_strcasecmp(key, "reserved") == 0)
                parse_hotkey(value, &bindings->hotkeys[KEY_QUICK_MENU]);
            for (int i = 0; i < FF9_HOTKEY_COUNT; ++i) {
                if (SDL_strcasecmp(key, ff9_hotkey_defaults[i].id) != 0) continue;
                if (parse_hotkey(value, &bindings->hotkeys[i])) {
                    if (i == KEY_QUICK_MENU) has_quick_menu_binding = 1;
                    if (i == KEY_CYCLE_PACK) has_pack_binding = 1;
                    if (i == KEY_OVERRIDES) has_overrides_binding = 1;
                }
                break;
            }
        } else {
            for (int i = 0; i < FF9_INPUT_COUNT; ++i) {
                if (SDL_strcasecmp(key, ff9_input_defaults[i].id) != 0) continue;
                if (section == GAMEPAD) read_gamepad(bindings, i, value);
                else {
                    const SDL_Scancode code = SDL_GetScancodeFromName(value);
                    if (code != SDL_SCANCODE_UNKNOWN || SDL_strcasecmp(value, "None") == 0)
                        bindings->keyboard[i] = code;
                }
                break;
            }
            if (section == GAMEPAD && SDL_strcasecmp(key, "fast_forward_toggle") == 0)
                read_gamepad(bindings, FF9_PAD_FAST_FORWARD, value);
        }
    }
    fclose(file);
    /* Shift the previous default fullscreen binding to the existing Alt+Enter shortcut. */
    const FF9Chord f11 = ff9_hotkey_defaults[KEY_OVERRIDES].chord;
    if (!has_pack_binding && ff9_same_hotkey(bindings->hotkeys[KEY_FULLSCREEN], f11) &&
        (!has_overrides_binding || bindings->hotkeys[KEY_OVERRIDES].key == SDL_SCANCODE_UNKNOWN)) {
        bindings->hotkeys[KEY_FULLSCREEN] = ff9_hotkey_defaults[KEY_FULLSCREEN].chord;
        bindings->hotkeys[KEY_OVERRIDES] = f11;
    }
}

int ff9_write_bindings(FILE *file, const FF9Bindings *bindings) {
    fputs("\r\n[keyboard]\r\n", file);
    for (int i = 0; i < FF9_INPUT_COUNT; ++i)
        fprintf(file, "%s=%s\r\n", ff9_input_defaults[i].id, ff9_keyboard_name(bindings->keyboard[i]));
    fputs("\r\n[gamepad]\r\n", file);
    for (int i = 0; i < FF9_INPUT_COUNT; ++i)
        fprintf(file, "%s=%s\r\n", ff9_input_defaults[i].id, ff9_gamepad_name(bindings->gamepad[i]));
    fprintf(file, "fast_forward_toggle=%s\r\n", ff9_gamepad_name(bindings->gamepad[FF9_PAD_FAST_FORWARD]));
    fputs("\r\n[hotkeys]\r\n", file);
    for (int i = 0; i < FF9_HOTKEY_COUNT; ++i) {
        char name[128];
        ff9_hotkey_name(bindings->hotkeys[i], name, sizeof(name));
        fprintf(file, "%s=%s\r\n", ff9_hotkey_defaults[i].id, name);
    }
    return !ferror(file);
}
