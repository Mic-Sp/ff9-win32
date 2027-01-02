/* Single-screen Windows frontend. The game thread owns SDL and queues mixed PCM. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include "bindings.h"
#include "controller_config.h"
#include "disc_setup.h"
#include "gl_backend.h"
#include "gl_model.h"
#include "gl_present.h"
#include "gl_quickmenu.h"
#include "mod_registry.h"
#include "mod_watch.h"
#include "audio_replacement.h"
#include "gl_scene.h"
#include "gl_world_interp.h"
#include "gl_battle_interp.h"
#include "gl_field_interp.h"
#include "gp0.h"
#include "launcher_config.h"
#include "movie_fv.h"
#include "platform.h"
#include "psx_display.h"
#include "psx_mem.h"
#include "psx_runtime.h"
#include "psx_spu.h"
#include "psx_wide.h"
#include "tex_hash.h"

void psx_softgpu_enable(int on);
extern const Gp0Backend psx_softgpu;
int port_movie_recent(void);
void port_world_wide(int on);
void port_world_wide_margin(int margin);
extern unsigned short *psx_vram;
extern unsigned char *g_gameState; /* GameState *; mode is u8 at offset 8 */

static const char *data_dir = "disks/us";
static char pack_path[512];
static char config_path[MAX_PATH], config_dir[MAX_PATH];
static SDL_Window *window;
static unsigned int fv_tex_seq;
static SDL_GameController *controller;
static int pad_index = FF9_PAD_AUTO;
static int pad_deadzone = FF9_DEADZONE_DEFAULT;
static int pad_stick_dpad = 1;
static SDL_AudioDeviceID audio;
static int focused, playing;
static unsigned audio_underruns, audio_queue_resets;
static unsigned audio_ramp_done;
static int audio_playing_gameplay;
static FF9Bindings input_bindings;
static Uint8 hotkey_consumed[SDL_NUM_SCANCODES];
static int ff_trigger_held;
static int ff_toggle, ff_hold;
static int wide_toggle = 1;
static int gl_backend_ready, gl_backend_on, gl_backend_cli, dump_textures_cli, dump_bg_cli;
static int quick_menu_open, quick_menu_pinned;
void psx_cd_mod_reload(void);

static int hot_reload;
static GlQuickMenuCommand quick_menu_command = {FF9_HOTKEY_COUNT, 0};
static const char *quick_menu_warp_status;
static uint32_t inspector_texture_since;
static uint64_t inspector_textures[GL_QUICKMENU_TEXTURE_LIMIT];
static unsigned inspector_texture_count;
static int inspector_mode = -1, inspector_scene_id = -1;
static int widescreen_cli = -1;
static int cli_scenario_kind; /* 0=none, 1=field, 2=battle, 3=world */
static int cli_scenario_id;
static int cli_scenario_disc = 1;
static int cli_world_has_pos, cli_world_x, cli_world_y;
static int cli_no_movie, cli_scale, cli_authentic, cli_no_overrides, cli_no_models;
static int cli_show_fps;
static int config_interp = -1, config_lights = -1, config_shader = -1;
static int config_hd_ui_enabled = 1;
static void toggle_ps1_authentic_preset(void);
static unsigned blocked;

static PVOID crash_handler;
static DWORD code_start, code_size, image_base, image_size;

/* The CRT itself may have faulted. Use unbuffered Win32 writes and no stdio locks. */
static void crash_write(HANDLE file, const char *text, DWORD len) {
    DWORD written;
    if (file != INVALID_HANDLE_VALUE) WriteFile(file, text, len, &written, NULL);
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, len, &written, NULL);
}

static void crash_hex(char *out, DWORD value) {
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 8; i++)
        out[i + 2] = "0123456789ABCDEF"[(value >> (28 - 4 * i)) & 15];
}

static void crash_value(HANDLE file, const char *label, DWORD value) {
    char line[64];
    DWORD n = 0;
    while (*label && n < sizeof line - 12) line[n++] = *label++;
    crash_hex(line + n, value);
    n += 10;
    line[n++] = '\r';
    line[n++] = '\n';
    crash_write(file, line, n);
}

static void crash_dump_stack(HANDLE file, DWORD esp) {
    for (DWORD i = 0; i < 32; i++) {
        DWORD address = esp + i * sizeof(DWORD);
        if (address < esp) break;

        DWORD word;
        if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(ULONG_PTR)address,
                               &word, sizeof word, NULL)) {
            crash_value(file, "Unreadable stack address=", address);
            continue;
        }

        char label[] = "Stack[0x00000000] (code candidate)=";
        crash_hex(label + sizeof "Stack[" - 1, address);
        /* Include the full image range when identifying possible return addresses. */
        if (word - image_base >= image_size) {
            label[sizeof "Stack[0x00000000]" - 1] = '=';
            label[sizeof "Stack[0x00000000]"] = '\0';
        }
        crash_value(file, label, word);
    }
}

static LONG WINAPI crash_veh(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record = info->ExceptionRecord;
    const CONTEXT *ctx = info->ContextRecord;
    switch (record->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static volatile LONG reporting;
    if (InterlockedExchange(&reporting, 1)) return EXCEPTION_CONTINUE_SEARCH;
    HANDLE file = CreateFileA("./win32_crash.log", GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    crash_value(file, "Exception=", record->ExceptionCode);
    if (record->NumberParameters >= 2) {
        crash_value(file, "Access (0=read 1=write 8=execute)=", record->ExceptionInformation[0]);
        crash_value(file, "Target=", record->ExceptionInformation[1]);
    }
    crash_value(file, "EIP=", ctx->Eip);
    crash_value(file, "ESP=", ctx->Esp);
    crash_value(file, "EBP=", ctx->Ebp);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)record->ExceptionInformation[1], &mbi, sizeof mbi)) {
            crash_value(file, "VirtualQuery BaseAddress=", (DWORD)(ULONG_PTR)mbi.BaseAddress);
            crash_value(file, "VirtualQuery RegionSize=", (DWORD)mbi.RegionSize);
            crash_value(file, "VirtualQuery State=", mbi.State);
            crash_value(file, "VirtualQuery Protect=", mbi.Protect);
            crash_value(file, "VirtualQuery Type=", mbi.Type);
        } else {
            crash_value(file, "VirtualQuery failed. GetLastError=", GetLastError());
        }
    }
    crash_dump_stack(file, ctx->Esp);
    if (file != INVALID_HANDLE_VALUE) FlushFileBuffers(file);

    void *frames[16];
    WORD count = CaptureStackBackTrace(0, 16, frames, NULL);
    for (WORD i = 0; i < count; i++) crash_value(file, "Frame=", (DWORD)(ULONG_PTR)frames[i]);
    if (count <= 1) {
        /* Scan at most 1 KiB. ESP may be invalid, so never dereference it directly. */
        unsigned found = 0;
        for (DWORD off = 0; off < 1024 && found < 16; off += sizeof(DWORD)) {
            DWORD word;
            if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(ULONG_PTR)(ctx->Esp + off),
                                   &word, sizeof word, NULL)) break;
            if (word - code_start < code_size) {
                crash_value(file, "Stack candidate=", word);
                found++;
            }
        }
        crash_value(file, "Stack candidate count=", found);
    }
    if (file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(file);
        CloseHandle(file);
    }
    TerminateProcess(GetCurrentProcess(), 5);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_crash_handler(void) {
    /* Reinsert at the front after SDL startup without leaving a gap in coverage. */
    PVOID handler = AddVectoredExceptionHandler(1, crash_veh);
    if (!handler) {
        if (!crash_handler) port_fatal("Cannot register Windows crash handler");
        return;
    }
    if (crash_handler) RemoveVectoredExceptionHandler(crash_handler);
    crash_handler = handler;
}

static void win32_startup(void) {
    static int initialized;
    if (initialized) return;


    _fmode = _O_BINARY;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    ULONG guarantee = 32768;
    SetThreadStackGuarantee(&guarantee);
    const BYTE *base = (const BYTE *)GetModuleHandleA(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    image_base = (DWORD)(ULONG_PTR)base;
    image_size = nt->OptionalHeader.SizeOfImage;
    code_start = image_base + nt->OptionalHeader.BaseOfCode;
    code_size = nt->OptionalHeader.SizeOfCode;
    install_crash_handler();

    void *ram = VirtualAlloc(psx_ram, PSX_RAM_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD alloc_error = ram ? ERROR_SUCCESS : GetLastError();
    fprintf(stderr, "VirtualAlloc psx_ram=%p PSX_RAM_SIZE=0x%lX ram=%p\n",
            (void *)psx_ram, (unsigned long)PSX_RAM_SIZE, ram);
    if (ram != psx_ram)
        port_fatal("cannot map PS1 RAM at %p (Windows error %lu)", (void *)psx_ram, alloc_error);

    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(psx_ram, &mbi, sizeof mbi))
        port_fatal("VirtualQuery failed for PS1 RAM (Windows error %lu)", GetLastError());
    if (mbi.BaseAddress != psx_ram || mbi.AllocationBase != ram || mbi.RegionSize < PSX_RAM_SIZE ||
        mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE)
        port_fatal("Invalid PS1 RAM mapping at %p size=0x%lX state=0x%lX protect=0x%lX",
                   mbi.BaseAddress, (unsigned long)mbi.RegionSize, mbi.State, mbi.Protect);
    fprintf(stderr, "PS1 RAM verified at %p (0x%lX bytes committed, read/write)\n",
            ram, (unsigned long)mbi.RegionSize);
    initialized = 1;
}

__attribute__((constructor(101))) static void win32_constructor(void) {
    win32_startup();
}

const char *plat_save_dir(void) { return "./saves"; }
void plat_mkdir(const char *path) { _mkdir(path); }
const char *plat_data_dir(void) { return data_dir; }
const char *plat_disc_pack(void) { return pack_path; }
void plat_vlog(const char *fmt, va_list ap) { vfprintf(stderr, fmt, ap); }
void plat_halt(void) { exit(2); }

/* PsyQ uses BSD source-first argument order and allows overlapping ranges. */
void bcopy(void *src, void *dst, int size) { memmove(dst, src, (size_t)size); }

/* psxrel.c uses the directory of this pack first, even with raw CD images. */
static void locate_pack(void) {
    DWORD len = GetModuleFileNameA(NULL, pack_path, sizeof pack_path);
    if (!len || len >= sizeof pack_path) port_fatal("cannot locate executable");
    for (char *p = pack_path; *p; p++)
        if (*p == '\\') *p = '/';
    char *slash = strrchr(pack_path, '/');
    if (!slash || slash - pack_path + sizeof "/psxrel.bin" > sizeof pack_path)
        port_fatal("invalid or oversized executable path");
    strcpy(slash, "/discs.bin");
}

static void sync_world_wide_margin(void) {
    const int mode = g_gameState ? g_gameState[8] : 0;
    if (mode != 3) return;
    const int gl_wide = gl_backend_on && gl_backend_widescreen() && !port_movie_recent();
    const int on = !gl_wide && wide_toggle && !port_movie_recent();
    if (gl_wide) port_world_wide_margin(53);
    else port_world_wide(on);
}

static void set_gl_backend(int enable) {
    if (!gl_backend_ready) return;
    if (enable) {
        gl_backend_set_active(1);
        gp0_backend = gl_backend_get();
        psx_wide_wrap();
        gl_backend_on = 1;
    } else {
        gl_backend_flush();
        gl_backend_set_active(0);
        psx_softgpu_enable(1);
        gl_backend_on = 0;
    }
    sync_world_wide_margin();
    port_log("GL backend %s\n", gl_backend_on ? "on (direct FBO)" : "off (softgpu)");
}

static void shutdown_sdl(void) {
    audio_replacement_stop();
    movie_fv_stop();
    gl_quickmenu_close();
    if (gl_backend_on) {
        gl_backend_set_active(0);
        psx_softgpu_enable(1);
        gl_backend_on = 0;
    }
    if (audio) SDL_CloseAudioDevice(audio);
    if (controller) SDL_GameControllerClose(controller);
    gl_backend_shutdown();
    gl_present_shutdown();
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
}

static void open_controller(int index) {
    if (!SDL_IsGameController(index)) return;
    controller = SDL_GameControllerOpen(index);
    if (controller) {
        const char *name = SDL_GameControllerName(controller);
        port_log("controller: %s (SDL index %d)\n", name ? name : "Game controller", index);
    }
}

static void find_controller(void) {
    if (pad_index != FF9_PAD_AUTO) {
        if (pad_index < SDL_NumJoysticks()) open_controller(pad_index);
        return;
    }
    const int count = SDL_NumJoysticks();
    for (int i = 0; i < count && !controller; i++)
        open_controller(i);
}

enum {
    RATE = 44100,
    FRAME_BYTES = 2 * sizeof(short),
    AUDIO_TARGET_BYTES = 80 * RATE / 1000 * FRAME_BYTES,
    MAX_QUEUE_BYTES = 200 * RATE / 1000 * FRAME_BYTES,
    AUDIO_RAMP_FRAMES = 8 * RATE / 1000,
    FF_SCALE = 3
};

static int fast_forward_active(void) {
    return focused && (ff_toggle || ff_hold) && !port_movie_recent();
}

int port_wide_wanted(void) {
    const int mode = g_gameState ? g_gameState[8] : 0; /* 1 field, 2 battle, 3 world */
    const int gl_wide = gl_backend_on && gl_backend_widescreen() && !port_movie_recent();
    const int on = !gl_wide && wide_toggle && !port_movie_recent();
    sync_world_wide_margin();
    return on && (mode == 2 || mode == 3);
}

static void set_interpolation(int on, int model_on) {
    gl_world_interp_set_enabled(on);
    gl_battle_interp_set_enabled(on);
    gl_field_interp_set_enabled(on);
    gl_model_set_interp(model_on);
}

void plat_video_init(void) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = SDL_CreateWindow("FF9", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              960, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window) port_fatal("SDL window: %s", SDL_GetError());
    if (!gl_present_init(window))
        port_fatal("OpenGL 3.3 Core init failed");
    gl_backend_ready = gl_backend_init(&psx_softgpu);
    if (gl_backend_ready && dump_textures_cli)
        gl_backend_set_dump_textures(1);
    if (gl_backend_ready && dump_bg_cli)
        gl_backend_set_dump_bg_auto(1);
    if (gl_backend_ready && cli_scale)
        gl_backend_set_scale(cli_scale);
    if (gl_backend_ready && widescreen_cli > 0)
        gl_backend_set_widescreen(1);
    if (config_interp >= 0)
        set_interpolation(config_interp, config_interp);
    if (gl_backend_ready && config_lights >= 0)
        gl_backend_set_bg_emissive(config_lights);
    if (gl_backend_ready && config_shader >= 0)
        gl_backend_set_shader_mode(config_shader);
    if (gl_backend_ready && cli_no_overrides)
        gl_backend_set_overrides_enabled(0);
    if (gl_backend_ready && cli_no_models)
        gl_model_set_enabled(0);
    gl_backend_set_hd_ui_enabled(config_hd_ui_enabled);
    if (gl_backend_ready && gl_backend_cli)
        set_gl_backend(1);
    if (gl_backend_ready && cli_authentic)
        toggle_ps1_authentic_preset();
    if (gl_backend_ready && cli_scenario_kind == 1)
        gl_backend_prewarm_field(cli_scenario_id);
    if (cli_show_fps) {
        gl_present_set_fps_overlay(1);
        port_log("hud: fps overlay ON (startup)\n");
    }
    focused = !!(SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0) {
        find_controller();
        if (!controller && pad_index != FF9_PAD_AUTO)
            port_log("controller: selected SDL index %d is unavailable\n", pad_index);
    } else {
        port_log("Controller unavailable: %s\n", SDL_GetError());
    }

    SDL_AudioSpec spec = {.freq = RATE, .format = AUDIO_S16SYS, .channels = 2, .samples = 1024};
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
        audio = SDL_OpenAudioDevice(NULL, 0, &spec, NULL, 0);
    if (!audio) port_log("Audio unavailable: %s\n", SDL_GetError());
}

static int audio_in_gameplay(void) {
    if (!g_gameState || gl_scene_current_mode() == 0)
        return 0;

    /* GameState.gameData at 0x1C points to a block beginning with GameData.flags. */
    const unsigned char *game_data;
    memcpy(&game_data, g_gameState + 0x1c, sizeof(game_data));
    if (!game_data)
        return 0;
    Uint32 flags;
    memcpy(&flags, game_data, sizeof(flags));
    if (flags & 0x100u) /* GD_PAUSED */
        return 0;

    int hidden;
    gl_scene_current_fade(NULL, NULL, NULL, NULL, &hidden);
    return !hidden;
}

static void audio_rebuffer(void) {
    SDL_PauseAudioDevice(audio, 1);
    playing = 0;
    audio_playing_gameplay = 0;
    audio_ramp_done = 0;
}

void plat_audio_samples(const short *samples, unsigned frames) {
    if (!audio || !frames) return;

    const unsigned max_frames = MAX_QUEUE_BYTES / FRAME_BYTES;
    if (frames > max_frames) {
        samples += (size_t)(frames - max_frames) * 2;
        frames = max_frames;
    }
    const Uint32 bytes = frames * FRAME_BYTES;
    const Uint32 queued = SDL_GetQueuedAudioSize(audio);
    if (queued > MAX_QUEUE_BYTES - bytes) {
        /* SDL clears the whole queue. Refill the usual prebuffer before resuming. */
        audio_rebuffer();
        SDL_ClearQueuedAudio(audio);
        audio_queue_resets++;
    } else if (!queued && playing) {
        if (audio_playing_gameplay && audio_in_gameplay())
            audio_underruns++;
        audio_rebuffer();
    }

    /* Fade the front of the prebuffer across SPU submissions. The queued PCM
     * begins at silence even if the first submission is only a few frames. */
    const unsigned fade_frames = SDL_min(frames, AUDIO_RAMP_FRAMES - audio_ramp_done);
    short fade_in[AUDIO_RAMP_FRAMES * 2];
    for (unsigned i = 0; i < fade_frames; i++) {
        const int gain = (int)(audio_ramp_done + i);
        fade_in[i * 2] = (short)((int)samples[i * 2] * gain / (AUDIO_RAMP_FRAMES - 1));
        fade_in[i * 2 + 1] = (short)((int)samples[i * 2 + 1] * gain / (AUDIO_RAMP_FRAMES - 1));
    }
    audio_ramp_done += fade_frames;
    if ((fade_frames && SDL_QueueAudio(audio, fade_in, fade_frames * FRAME_BYTES) < 0) ||
        (frames > fade_frames &&
         SDL_QueueAudio(audio, samples + fade_frames * 2, (frames - fade_frames) * FRAME_BYTES) < 0)) {
        port_log("Audio queue failed: %s\n", SDL_GetError());
        SDL_CloseAudioDevice(audio);
        audio = 0;
    } else if (!playing && SDL_GetQueuedAudioSize(audio) >= AUDIO_TARGET_BYTES) {
        SDL_PauseAudioDevice(audio, 0);
        playing = 1;
    }
}

/* An 80 ms cushion absorbs short stalls. Correct device clock skew by at most 2%. */
static double audio_pacing_scale(void) {
    if (!audio || !playing) return 1.0;
    const double error = (double)SDL_GetQueuedAudioSize(audio) / AUDIO_TARGET_BYTES - 1.0;
    return 1.0 + SDL_clamp(error * 0.04, -0.02, 0.02);
}

static double audio_deadline;

static void service_audio(double now, double hz) {
    if (!audio_deadline) audio_deadline = now;
    /* Recover up to seven slices after a stall (including the due slice).
     * That burst plus a paused prebuffer fits within the queue cap. */
    if (now - audio_deadline > hz / 10.0) audio_deadline = now - hz / 10.0;
    while (now >= audio_deadline) {
        const double period = hz / 60.0 * audio_pacing_scale();
        psx_audio_frame();
        audio_deadline += period;
    }
}

void plat_audio_update(void) {
    service_audio((double)SDL_GetPerformanceCounter(), (double)SDL_GetPerformanceFrequency());
}

static unsigned read_buttons(void) {
    const Uint8 *keys = SDL_GetKeyboardState(NULL);
    unsigned bits = 0;
    for (int i = 0; i < FF9_INPUT_COUNT; ++i) {
        const SDL_Scancode key = input_bindings.keyboard[i];
        const int key_held = key != SDL_SCANCODE_UNKNOWN && keys[key] && !hotkey_consumed[key];
        if (key_held || ff9_gamepad_pressed(controller, input_bindings.gamepad[i]))
            bits |= ff9_input_defaults[i].mask;
    }
    if (controller) {
        if (pad_stick_dpad) {
            const int x = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX);
            const int y = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY);
            const int deadzone = SDL_JOYSTICK_AXIS_MAX * pad_deadzone / 100;
            if (y < -deadzone) bits |= 0x0010;
            if (x > deadzone) bits |= 0x0020;
            if (y > deadzone) bits |= 0x0040;
            if (x < -deadzone) bits |= 0x0080;
        }
    }
    return bits;
}

unsigned int plat_pad_buttons(int port) {
    if (port || !focused || quick_menu_open) return 0;
    unsigned bits = read_buttons();
    blocked &= bits;
    return bits & ~blocked;
}

static void write_mat16_json(FILE *fp, const float m[16]) {
    fprintf(fp, "[");
    for (int i = 0; i < 16; i++)
        fprintf(fp, "%s%.6g", i ? ", " : "", (double)m[i]);
    fprintf(fp, "]");
}

void plat_write_bone_dump(const GlSceneFrame *fr) {
    if (!fr) return;
    _mkdir("./mods");
    _mkdir("./mods/models");
    const char *path = "./mods/models/bone_dump.json";
    FILE *fp = fopen(path, "wb");
    int to_stdout = 0;
    if (!fp) {
        fp = stdout;
        to_stdout = 1;
    }

    fprintf(fp, "{\n");
    fprintf(fp, "  \"mode\": %u,\n", (unsigned)fr->cam.mode);
    fprintf(fp, "  \"scene_id\": %u,\n", (unsigned)fr->cam.scene_id);
    fprintf(fp, "  \"proj_dist\": %u,\n", (unsigned)fr->cam.proj_dist);
    fprintf(fp, "  \"entities\": [\n");

    for (uint32_t i = 0; i < fr->entity_count; i++) {
        const GlEntityPose *e = &fr->entities[i];
        const float rtx = (e->bone_pos_count > 0) ? e->bone_pos[0][0] : 0.0f;
        const float rty = (e->bone_pos_count > 0) ? e->bone_pos[0][1] : 0.0f;
        const float rtz = (e->bone_pos_count > 0) ? e->bone_pos[0][2] : 0.0f;

        fprintf(fp, "    {\n");
        fprintf(fp, "      \"model_id\": %u,\n", (unsigned)e->model_id);
        fprintf(fp, "      \"anim_id\": %u,\n", (unsigned)e->anim_id);
        fprintf(fp, "      \"anim_frame\": %u,\n", (unsigned)e->anim_frame);
        fprintf(fp, "      \"bone_count\": %u,\n", (unsigned)e->bone_count);
        fprintf(fp, "      \"world_mat\": ");
        write_mat16_json(fp, e->world_mat);
        fprintf(fp, ",\n      \"bones\": [\n");

        for (uint8_t j = 0; j < e->bone_pos_count; j++) {
            const float tx = e->bone_pos[j][0];
            const float ty = e->bone_pos[j][1];
            const float tz = e->bone_pos[j][2];
            fprintf(fp, "        { \"idx\": %u, \"pos\": [%.6g, %.6g, %.6g], \"rel_pos\": [%.6g, %.6g, %.6g], \"mat\": ",
                    (unsigned)j,
                    (double)tx, (double)ty, (double)tz,
                    (double)(tx - rtx), (double)(ty - rty), (double)(tz - rtz));
            write_mat16_json(fp, e->bone_mats[j]);
            fprintf(fp, " }%s\n", (j + 1u < e->bone_pos_count) ? "," : "");
        }

        fprintf(fp, "      ]\n");
        fprintf(fp, "    }%s\n", (i + 1u < fr->entity_count) ? "," : "");
    }

    fprintf(fp, "  ]\n}\n");
    if (!to_stdout) {
        fclose(fp);
        port_log("gl_scene: dumped %u entities to %s\n", (unsigned)fr->entity_count, path);
    } else {
        fflush(fp);
        port_log("gl_scene: dumped %u entities to stdout (could not open %s)\n",
                 (unsigned)fr->entity_count, path);
    }
}

static void print_hotkeys(void) {
    port_log("Hotkeys:\n");
    for (int i = 0; i < FF9_HOTKEY_COUNT; ++i) {
        char name[128];
        ff9_hotkey_name(input_bindings.hotkeys[i], name, sizeof(name));
        port_log("  %-16s %s\n", name, ff9_hotkey_defaults[i].label);
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --setup DIR             Verify and install 4 NTSC-U disc images (.bin/.img) into <data>/raw/\n"
            "  --data DIR              Path to extracted FF9 data directory\n"
            "  --gl-backend            Start with OpenGL 3.3 Core backend enabled\n"
            "  --scale 1|2|4           Initial GL internal resolution scale\n"
            "  --authentic             Start in PS1 Authentic preset (1x, 4:3, nearest, no overrides/models/lights)\n"
            "  --widescreen            Start in GL 16:9 Hor+ widescreen\n"
            "  --aspect 16:9|4:3       Select initial GL aspect ratio\n"
            "  --no-overrides          Disable GL texture and background overrides at startup\n"
            "  --no-models             Disable GL .glb model replacements at startup\n"
            "  --fps                   Enable the F9 FPS overlay at startup\n"
            "  --pad-index N           Select SDL joystick index N (default: first available controller)\n"
            "  --deadzone N            Left-stick deadzone as a percent (%d..%d, default: %d)\n"
            "  --no-stick-dpad         Disable left-stick mirroring of the D-pad\n"
            "  --field ID              Boot directly into Field ID (0..32767)\n"
            "  --battle ID             Boot directly into Battle encounter ID (0..65535)\n"
            "  --world [X,Y]           Boot directly into World Map (optional X,Y coordinates)\n"
            "  --world-map             Alias for --world (default Mist Continent spawn)\n"
            "  --disc 1|2|3|4          Disc number for direct scenario boot (default: 1)\n"
            "  --no-movie              Automatically skip FMV movies\n"
            "  --dump-textures         Dump decoded PS1 textures to ./mods/textures/dump\n"
            "  --dump-bg               Auto-dump field background layers\n",
            prog, FF9_DEADZONE_MIN, FF9_DEADZONE_MAX, FF9_DEADZONE_DEFAULT);
    print_hotkeys();
}

static int parse_int_strict(const char *s, int min_v, int max_v, int *out) {
    if (!s || !*s || (*s == ' ' || *s == '\t'))
        return 0;
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0')
        return 0;
    if (v < (long)min_v || v > (long)max_v)
        return 0;
    *out = (int)v;
    return 1;
}

static int parse_world_coords(const char *s, int *out_x, int *out_y) {
    if (!s || !*s)
        return 0;
    const char *comma = strchr(s, ',');
    if (!comma || comma == s || comma[1] == '\0' || strchr(comma + 1, ',') != NULL)
        return 0;
    char xbuf[32];
    const size_t xlen = (size_t)(comma - s);
    if (xlen >= sizeof(xbuf))
        return 0;
    memcpy(xbuf, s, xlen);
    xbuf[xlen] = '\0';
    return parse_int_strict(xbuf, -1000000, 1000000, out_x) &&
           parse_int_strict(comma + 1, -1000000, 1000000, out_y);
}

static int arm_cli_scenario(void) {
    if (cli_scenario_kind == 0)
        return 1;
    char cfg_path[MAX_PATH];
    const int n = snprintf(cfg_path, sizeof(cfg_path), "%s/cli_scenario.cfg", plat_save_dir());
    if (n <= 0 || (size_t)n >= sizeof(cfg_path))
        return 0;
    FILE *f = fopen(cfg_path, "wb");
    if (!f)
        return 0;

    if (cli_scenario_kind == 1) {
        fprintf(f, "kind=field\ndisc=%d\nfield=%d\nparty=0,1,2,3\nlevel=10\nseed=1\n",
                cli_scenario_disc, cli_scenario_id);
        port_log("cli: booting directly into field %d (disc=%d)\n",
                 cli_scenario_id, cli_scenario_disc);
    } else if (cli_scenario_kind == 2) {
        fprintf(f, "kind=battle\ndisc=%d\nbattle=%d\nparty=0,1,2,3\nlevel=10\nseed=1\n",
                cli_scenario_disc, cli_scenario_id);
        port_log("cli: booting directly into battle %d (disc=%d)\n",
                 cli_scenario_id, cli_scenario_disc);
    } else if (cli_scenario_kind == 3) {
        fprintf(f, "kind=world\ndisc=%d\nworld=%d\nparty=0,1,2,3\nlevel=10\nseed=1\n",
                cli_scenario_disc, cli_scenario_id);
        if (cli_world_has_pos) {
            fprintf(f, "wmpos=%d,0,%d,0,0\n", cli_world_x, cli_world_y);
            port_log("cli: booting directly into world map (world=%d, disc=%d, pos=%d,%d)\n",
                     cli_scenario_id, cli_scenario_disc, cli_world_x, cli_world_y);
        } else {
            port_log("cli: booting directly into world map (world=%d, disc=%d)\n",
                     cli_scenario_id, cli_scenario_disc);
        }
    }
    fclose(f);
    port_scenario_load(cfg_path);
    remove(cfg_path);
    return 1;
}

typedef struct {
    int active;
    int scale;
    int widescreen;
    int legacy_wide;
    int shader_mode;
    int interp_60fps;
    int model_interp;
    int bg_emissive;
    int overrides;
    int models;
    int high_dpi_ui;
    int hd_ui_enabled;
} Ps1AuthenticPreset;

static Ps1AuthenticPreset ps1_authentic;

static char *read_launcher_config(void) {
    FILE *file = fopen(config_path, "rb");
    if (!file) return errno == ENOENT ? calloc(1, 1) : NULL;

    const long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    char *contents = NULL;
    if (size >= 0 && fseek(file, 0, SEEK_SET) == 0) {
        contents = malloc((size_t)size + 1);
        if (contents) {
            if (fread(contents, 1, (size_t)size, file) != (size_t)size ||
                memchr(contents, '\0', (size_t)size)) {
                free(contents);
                contents = NULL;
            } else {
                contents[size] = '\0';
            }
        }
    }
    fclose(file);
    return contents;
}

static int ini_name_matches(const char *start, const char *end, const char *name) {
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    return (size_t)(end - start) == strlen(name) && _strnicmp(start, name, end - start) == 0;
}

static void write_launcher_value(FILE *out, const char *contents, const char *key, int value) {
    const char *first_newline = strchr(contents, '\n');
    const char *newline = first_newline && (first_newline == contents || first_newline[-1] != '\r') ? "\n" : "\r\n";
    const char *line = contents;
    int in_launcher = 0, saw_launcher = 0, wrote_value = 0;
    while (*line) {
        const char *end = strchr(line, '\n');
        if (!end) end = line + strlen(line);
        const char *next = *end ? end + 1 : end;
        const char *start = line;
        while (start < end && (*start == ' ' || *start == '\t')) ++start;
        if (*start == '[') {
            if (in_launcher && !wrote_value) {
                fprintf(out, "%s=%d%s", key, value, newline);
                wrote_value = 1;
            }
            in_launcher = ini_name_matches(start, end, "[launcher]");
            saw_launcher |= in_launcher;
        }
        const char *equals = in_launcher ? memchr(start, '=', end - start) : NULL;
        if (equals && ini_name_matches(start, equals, key)) {
            const char *eol = *end && end > line && end[-1] == '\r' ? end - 1 : end;
            fprintf(out, "%s=%d", key, value);
            fwrite(eol, 1, next - eol, out);
            wrote_value = 1;
        } else {
            fwrite(line, 1, next - line, out);
        }
        line = next;
    }
    if (!wrote_value) {
        if (line != contents && line[-1] != '\n') fputs(newline, out);
        if (!saw_launcher) fprintf(out, "[launcher]%s", newline);
        fprintf(out, "%s=%d%s", key, value, newline);
    }
}

static void persist_launcher_value(const char *key, int value) {
    int saved = 0;
    HANDLE lock = *config_path ? ff9_lock_launcher_config() : NULL;
    if (lock) {
        char *contents = read_launcher_config();
        char temp[MAX_PATH];
        if (contents && GetTempFileNameA(config_dir, "cfg", 0, temp)) {
            FILE *out = fopen(temp, "wb");
            if (out) {
                write_launcher_value(out, contents, key, value);
                const int ok = !ferror(out);
                if (fclose(out) == 0 && ok)
                    saved = MoveFileExA(temp, config_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            }
            if (!saved) DeleteFileA(temp);
        }
        free(contents);
        ff9_unlock_launcher_config(lock);
    }
    if (!saved) port_log("Could not save %s to ff9_config.ini\n", key);
}

static void toggle_ps1_authentic_preset(void) {
    if (!ps1_authentic.active) {
        ps1_authentic.scale = gl_backend_scale();
        ps1_authentic.widescreen = gl_backend_widescreen();
        ps1_authentic.legacy_wide = wide_toggle;
        ps1_authentic.shader_mode = gl_backend_shader_mode();
        ps1_authentic.interp_60fps = gl_world_interp_enabled();
        ps1_authentic.model_interp = gl_model_interp_enabled();
        ps1_authentic.bg_emissive = gl_backend_bg_emissive();
        ps1_authentic.overrides = gl_backend_overrides_enabled();
        ps1_authentic.models = gl_model_enabled();
        ps1_authentic.high_dpi_ui = gl_present_high_dpi_ui();
        ps1_authentic.hd_ui_enabled = gl_backend_hd_ui_enabled();
        ps1_authentic.active = 1;

        gl_backend_set_scale(1);
        gl_backend_set_widescreen(0);
        wide_toggle = 0;
        sync_world_wide_margin();
        gl_backend_set_shader_mode(0);
        set_interpolation(0, 0);
        gl_backend_set_bg_emissive(0);
        gl_backend_set_overrides_enabled(0);
        gl_model_set_enabled(0);
        gl_present_set_high_dpi_ui(0);
        gl_backend_set_hd_ui_enabled(0);
        port_log("preset: PS1 Authentic ON (1x, 4:3, nearest, shader=0, interp=OFF, lights=OFF, overrides=OFF, models=OFF)%s\n",
                 gl_backend_on ? "" : " [inactive in softgpu]");
    } else {
        gl_backend_set_scale(ps1_authentic.scale);
        gl_backend_set_widescreen(ps1_authentic.widescreen);
        wide_toggle = ps1_authentic.legacy_wide;
        sync_world_wide_margin();
        gl_backend_set_shader_mode(ps1_authentic.shader_mode);
        set_interpolation(ps1_authentic.interp_60fps, ps1_authentic.model_interp);
        gl_backend_set_bg_emissive(ps1_authentic.bg_emissive);
        gl_backend_set_overrides_enabled(ps1_authentic.overrides);
        gl_model_set_enabled(ps1_authentic.models);
        gl_present_set_high_dpi_ui(ps1_authentic.high_dpi_ui);
        gl_backend_set_hd_ui_enabled(ps1_authentic.hd_ui_enabled);
        ps1_authentic.active = 0;
        port_log("preset: Enhanced (restored: %dx, %s, shader=%d, interp=%s, lights=%s, overrides=%s, models=%s)%s\n",
                 ps1_authentic.scale,
                 ps1_authentic.widescreen ? "16:9 Hor+" : "4:3",
                 ps1_authentic.shader_mode,
                 ps1_authentic.interp_60fps ? "ON" : "OFF",
                 ps1_authentic.bg_emissive ? "ON" : "OFF",
                 ps1_authentic.overrides ? "ON" : "OFF",
                 ps1_authentic.models ? "ON" : "OFF",
                 gl_backend_on ? "" : " [inactive in softgpu]");
    }
}

/* While Authentic is active, show and edit the Enhanced settings it will restore. */
static int graphics_value(enum FF9Hotkey action) {
    switch (action) {
    case KEY_SCALE: return ps1_authentic.active ? ps1_authentic.scale : gl_backend_scale();
    case KEY_ASPECT: return ps1_authentic.active ? ps1_authentic.widescreen : gl_backend_widescreen();
    case KEY_AUTHENTIC: return ps1_authentic.active;
    case KEY_INTERP: return ps1_authentic.active ? ps1_authentic.interp_60fps : gl_world_interp_enabled();
    case KEY_LIGHTS: return ps1_authentic.active ? ps1_authentic.bg_emissive : gl_backend_bg_emissive();
    case KEY_BACKEND: return gl_backend_on;
    case KEY_SHADER: return ps1_authentic.active ? ps1_authentic.shader_mode : gl_backend_shader_mode();
    case KEY_FPS: return gl_present_fps_overlay();
    default: return 0;
    }
}

static void draw_quick_menu(void) {
    GlQuickMenuState state = {0};
    GlQuickMenuInspection inspection = {0};
    PsxDisplayInfo d;
    psx_gpu_display_info(&d);
    const int has_display = !movie_fv_active() && d.w > 0 && d.h > 0 && !d.rgb24;
    const int dx = has_display ? d.x & 1023 : -1;
    const int dy = has_display ? d.y & 511 : -1;
    gl_scene_inspect(dx, dy, &inspection.scene);
    if (quick_menu_open && inspection.scene.frame) {
        const GlSceneFrame *frame = inspection.scene.frame;
        for (uint32_t i = 0; i < frame->entity_count; ++i) {
            const GlEntityPose *entity = &frame->entities[i];
            inspection.model_overrides[i] = !(entity->flags & GL_ENTITY_WEAPON) &&
                                           gl_model_override_loaded(entity->model_id);
        }
    }
    const int field = inspection.scene.mode == GL_SCENE_WARP_FIELD ? inspection.scene.id : -1;
    const GlBackgroundInspection bg = gl_backend_inspect_background(field, inspection.scene.field_camera_id, dx, dy);
    inspection.overrides_enabled = bg.overrides_enabled;
    inspection.background_layers = bg.layers;
    inspection.emissives = bg.emissives;
    inspection.point_lights = bg.point_lights;

    const uint32_t clock = gl_backend_texture_clock();
    const int scene_changed = inspector_mode != inspection.scene.mode || inspector_scene_id != inspection.scene.id;
    if (scene_changed || clock < inspector_texture_since)
        inspector_texture_count = 0;
    else if (clock != inspector_texture_since && has_display)
        inspector_texture_count = gl_backend_inspect_textures(inspector_texture_since, inspector_textures,
                                                             GL_QUICKMENU_TEXTURE_LIMIT);
    inspector_mode = inspection.scene.mode;
    inspector_scene_id = inspection.scene.id;
    inspector_texture_since = clock;
    inspection.texture_hashes = inspector_textures;
    inspection.texture_count = has_display ? inspector_texture_count : 0;
    if (scene_changed) quick_menu_warp_status = NULL;
    inspection.warp_status = quick_menu_warp_status;
    state.inspection = &inspection;
    state.pinned = quick_menu_pinned;
    if (quick_menu_open) {
        for (int action = KEY_SCALE; action <= KEY_FPS; ++action)
            state.graphics[action] = graphics_value((enum FF9Hotkey)action);
        state.dumping_textures = gl_backend_dump_textures();
        state.hot_reload = hot_reload;
        state.queued_audio_ms = audio ? SDL_GetQueuedAudioSize(audio) * 1000.0 / (RATE * FRAME_BYTES) : 0.0;
        state.underruns = audio_underruns;
        state.queue_resets = audio_queue_resets;
    }
    quick_menu_command = gl_quickmenu_draw(&state, &input_bindings, !quick_menu_open);
}

static void close_quick_menu(void) {
    if (!quick_menu_open && !quick_menu_pinned) return;
    gl_present_set_overlay(NULL);
    gl_quickmenu_close();
    if (quick_menu_open)
        blocked = read_buttons(); /* Require release of gameplay inputs held when the menu closes. */
    quick_menu_open = 0;
    quick_menu_pinned = 0;
}

static void show_pinned_inspector(void) {
    gl_quickmenu_release_input();
    blocked = read_buttons();
    quick_menu_open = 0;
}

static void toggle_quick_menu(void) {
    if (quick_menu_open) {
        if (quick_menu_pinned) show_pinned_inspector();
        else close_quick_menu();
        gl_present_toast(quick_menu_pinned ? "Inspector HUD Pinned" : "Quick Menu Closed");
    } else if (!gl_backend_on) {
        gl_present_toast("Quick Menu Needs OpenGL");
    } else if (quick_menu_pinned || gl_quickmenu_open(window)) {
        if (!quick_menu_pinned) {
            inspector_mode = -1;
            inspector_texture_since = gl_backend_texture_clock();
            quick_menu_warp_status = NULL;
        }
        quick_menu_open = 1;
        ff_hold = ff_toggle = 0;
        gl_present_set_overlay(draw_quick_menu);
        gl_present_toast("Quick Menu Open");
    } else {
        port_log("Could not initialize the OpenGL Quick Menu\n");
        gl_present_toast("Quick Menu Unavailable");
    }
}

static void set_graphics_value(enum FF9Hotkey action, int value) {
    const char *gl_note = gl_backend_on ? "" : " [inactive in SoftGPU]";
    switch (action) {
    case KEY_SCALE: {
        const int next = value;
        if (ps1_authentic.active) ps1_authentic.scale = next;
        else gl_backend_set_scale(next);
        persist_launcher_value("scale", next);
        char message[24];
        snprintf(message, sizeof(message), "Resolution: %dx", next);
        gl_present_toast(message);
        port_log("GL internal scale: %dx (%dx%d)%s\n", next, 1024 * next, 512 * next, gl_note);
        break;
    }
    case KEY_ASPECT: {
        const int wide = value;
        if (ps1_authentic.active) {
            ps1_authentic.widescreen = wide;
            ps1_authentic.legacy_wide = 0;
        } else {
            wide_toggle = 0;
            gl_backend_set_widescreen(wide);
            sync_world_wide_margin();
        }
        persist_launcher_value("widescreen", wide);
        gl_present_toast(wide ? "Widescreen: 16:9" : "Widescreen: 4:3");
        port_log("GL aspect: %s%s\n", wide ? "16:9 Hor+" : "4:3", gl_note);
        break;
    }
    case KEY_AUTHENTIC:
        if (value != ps1_authentic.active) toggle_ps1_authentic_preset();
        persist_launcher_value("authentic", ps1_authentic.active);
        gl_present_toast(ps1_authentic.active ? "PS1 Authentic: ON" : "PS1 Authentic: OFF");
        break;
    case KEY_INTERP: {
        const int on = value;
        if (ps1_authentic.active) {
            ps1_authentic.interp_60fps = on;
            ps1_authentic.model_interp = on;
        } else {
            set_interpolation(on, on);
        }
        persist_launcher_value("interpolation", on);
        gl_present_toast(on ? "60 FPS Interpolation: ON" : "60 FPS Interpolation: OFF");
        port_log("interp: 60fps %s%s\n", on ? "ON" : "OFF", gl_note);
        break;
    }
    case KEY_LIGHTS: {
        const int on = value;
        if (ps1_authentic.active) ps1_authentic.bg_emissive = on;
        else gl_backend_set_bg_emissive(on);
        persist_launcher_value("lights", on);
        gl_present_toast(on ? "Dynamic Lights: ON" : "Dynamic Lights: OFF");
        port_log("gl_bg: emissive + dynamic lights %s%s\n", on ? "ON" : "OFF", gl_note);
        break;
    }
    case KEY_BACKEND:
        if (gl_backend_ready) {
            if (!value) close_quick_menu();
            set_gl_backend(value);
            persist_launcher_value("opengl", gl_backend_on);
        }
        gl_present_toast(gl_backend_on ? "Renderer: OpenGL" : "Renderer: SoftGPU");
        break;
    case KEY_SHADER: {
        static const char *const names[] = {"off (vanilla)", "warm bloom + vignette", "cool mist + contrast"};
        const int next = value;
        if (ps1_authentic.active) ps1_authentic.shader_mode = next;
        else gl_backend_set_shader_mode(next);
        persist_launcher_value("shader", next);
        char message[32];
        snprintf(message, sizeof(message), "Shader: %s", names[next]);
        gl_present_toast(message);
        port_log("GL post-shader mode: %d (%s)%s\n", next, names[next], gl_note);
        break;
    }
    case KEY_FPS: {
        const int on = value;
        gl_present_set_fps_overlay(on);
        persist_launcher_value("show_fps", on);
        gl_present_toast(on ? "FPS Overlay: ON" : "FPS Overlay: OFF");
        port_log("hud: fps overlay %s\n", on ? "ON" : "OFF");
        break;
    }
    default:
        break;
    }
}

static void run_hotkey(enum FF9Hotkey action) {
    switch (action) {
    case KEY_HELP:
        print_hotkeys();
        break;
    case KEY_DUMP_TEXTURES: {
        gl_backend_set_dump_textures(!gl_backend_dump_textures());
        const int on = gl_backend_dump_textures();
        gl_present_toast(on ? "Texture Dump: ON" : "Texture Dump: OFF");
        port_log("Texture dump: %s%s\n", on ? "ON" : "OFF", gl_backend_on ? "" : " [inactive in SoftGPU]");
        break;
    }
    case KEY_OVERRIDES: {
        if (ps1_authentic.active)
            break;
        const int on = !gl_backend_overrides_enabled();
        gl_backend_set_overrides_enabled(on);
        gl_present_toast(on ? "Texture Overrides: ON" : "Texture Overrides: OFF");
        port_log("Texture overrides: %s\n", on ? "ON" : "OFF");
        break;
    }
    case KEY_CYCLE_PACK: {
        const ModPackProfile profile = mod_registry_cycle_pack();
        if (profile == MOD_PACK_COUNT) {
            gl_present_toast("Could Not Switch Asset Packs");
            port_log("asset pack: could not update mods/mods_order.json\n");
            break;
        }
        mod_watch_reset();
        audio_replacement_reload(NULL);
        psx_cd_mod_reload();
        gl_backend_refresh_mods();
        if (profile != MOD_PACK_NATIVE) {
            if (ps1_authentic.active)
                toggle_ps1_authentic_preset();
            gl_backend_set_overrides_enabled(1);
        }
        const char *name = mod_registry_pack_name(profile);
        gl_present_toast(name);
        port_log("asset pack: %s\n", name);
        break;
    }
    case KEY_SCALE: {
        const int cur = graphics_value(action);
        set_graphics_value(action, cur == 1 ? 2 : cur == 2 ? 4 : 1);
        break;
    }
    case KEY_SHADER:
        set_graphics_value(action, (graphics_value(action) + 1) % 3);
        break;
    case KEY_ASPECT:
    case KEY_AUTHENTIC:
    case KEY_INTERP:
    case KEY_LIGHTS:
    case KEY_BACKEND:
    case KEY_FPS:
        set_graphics_value(action, !graphics_value(action));
        break;
    case KEY_QUICK_MENU:
        toggle_quick_menu();
        break;
    case FF9_HOTKEY_COUNT:
        break;
    case KEY_FULLSCREEN:
    case KEY_FULLSCREEN_ALT: {
        const Uint32 mode = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP)
                            ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP;
        if (SDL_SetWindowFullscreen(window, mode) < 0)
            port_log("Fullscreen toggle failed: %s\n", SDL_GetError());
        break;
    }
    case KEY_SCREENSHOT:
        gl_present_request_screenshot();
        break;
    case KEY_WARP:
        gl_world_interp_reset();
        gl_battle_interp_reset();
        gl_field_interp_reset();
        if (gl_scene_request_world_map_warp()) {
            quick_menu_warp_status = "World Map warp queued.";
            port_log("dev_warp: entering world map (mode=3, world=9009)\n");
        } else {
            quick_menu_warp_status = "World Map warp is unavailable right now.";
            port_log("dev_warp: unavailable in current mode\n");
        }
        break;
    case KEY_FAST_FORWARD:
        ff_hold = 1;
        break;
    }
}

static void handle_hotkey(const SDL_Keysym *keysym) {
    const FF9Chord chord = {keysym->scancode, ff9_hotkey_modifiers(keysym->mod)};
    for (int i = 0; i < FF9_HOTKEY_COUNT; ++i) {
        if (ff9_same_hotkey(chord, input_bindings.hotkeys[i])) {
            if (quick_menu_open && i == KEY_FAST_FORWARD) return; /* Tab navigates the menu. */
            /* A shortcut takes precedence over gameplay until its key is released. */
            hotkey_consumed[chord.key] = 1;
            run_hotkey((enum FF9Hotkey)i);
            return;
        }
    }
}

static void events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) exit(0);
        if (e.type == SDL_KEYDOWN && !e.key.repeat && focused) {
            if (quick_menu_open && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
                hotkey_consumed[SDL_SCANCODE_ESCAPE] = 1;
                toggle_quick_menu();
            } else {
                handle_hotkey(&e.key.keysym);
            }
        }
        if ((quick_menu_open && (e.type != SDL_KEYDOWN || !hotkey_consumed[e.key.keysym.scancode])) ||
            (quick_menu_pinned && e.type == SDL_WINDOWEVENT))
            gl_quickmenu_process_event(&e);
        if (e.type == SDL_KEYUP) {
            hotkey_consumed[e.key.keysym.scancode] = 0;
            if (e.key.keysym.scancode == input_bindings.hotkeys[KEY_FAST_FORWARD].key) ff_hold = 0;
        }
        if (e.type == SDL_WINDOWEVENT) {
            if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                focused = 0;
                ff_toggle = 0;
                ff_hold = 0;
                memset(hotkey_consumed, 0, sizeof(hotkey_consumed));
            }
            if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                focused = 1;
                blocked = read_buttons(); /* require release of buttons held across focus changes */
            }
        }
        const int ff_button = input_bindings.gamepad[FF9_PAD_FAST_FORWARD];
        if (e.type == SDL_CONTROLLERBUTTONDOWN && !quick_menu_open && focused && controller &&
            e.cbutton.button == ff_button &&
            e.cbutton.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller))) {
            ff_toggle = !ff_toggle;
        }
        if (e.type == SDL_CONTROLLERAXISMOTION && controller &&
            e.caxis.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller))) {
            const int trigger = ff9_trigger_binding((SDL_GameControllerAxis)e.caxis.axis);
            if (trigger != FF9_PAD_UNBOUND && trigger == ff_button) {
                const int pressed = e.caxis.value > FF9_PAD_TRIGGER_THRESHOLD;
                if (!quick_menu_open && focused && pressed && !ff_trigger_held) ff_toggle = !ff_toggle;
                ff_trigger_held = pressed;
            }
        }
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && controller &&
            e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller))) {
            SDL_GameControllerClose(controller);
            controller = NULL;
            ff_trigger_held = 0;
            if (pad_index == FF9_PAD_AUTO) find_controller();
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED && !controller) {
            /* A removal can shift device indices. Wait for a new connection in
             * explicit mode instead of immediately taking the shifted device. */
            if (pad_index == FF9_PAD_AUTO) find_controller();
            else if (e.cdevice.which == pad_index) open_controller(pad_index);
        }
        if (e.type == SDL_AUDIODEVICEREMOVED && audio && !e.adevice.iscapture && e.adevice.which == audio) {
            SDL_CloseAudioDevice(audio);
            audio = 0;
        }
    }
    if (ff_hold && ff9_hotkey_modifiers(SDL_GetModState()) != input_bindings.hotkeys[KEY_FAST_FORWARD].modifiers)
        ff_hold = 0;
}

static void present(void) {
    static Uint32 *wrap_buf;
    static size_t wrap_cap;
    static uint32_t last_tex_log;
    gl_scene_on_present();
    const uint32_t now_ms = SDL_GetTicks();
    if (gl_backend_ready)
        mod_watch_tick(now_ms, hot_reload);
    if (now_ms - last_tex_log >= 5000u) {
        uint32_t hits = 0, misses = 0, entries = 0;
        tex_hash_stats(&hits, &misses, &entries);
        const uint32_t total = hits + misses;
        const double pct = total ? (100.0 * (double)hits / (double)total) : 0.0;
        port_log("tex_hash: entries=%u hits=%u misses=%u (%.1f%% hit)\n",
                 entries, hits, misses, pct);
        if (gl_backend_on) {
            uint32_t polys = 0, lines = 0, rects = 0, fills = 0, flushes = 0, fallback = 0;
            uint32_t tex_draws = 0, tex_hits = 0, tex_misses = 0;
            uint32_t sprite16 = 0, overrides = 0;
            gl_backend_stats(&polys, &lines, &rects, &fills, &flushes, &fallback);
            gl_backend_tex_stats(&tex_draws, &tex_hits, &tex_misses);
            gl_backend_m3_stats(&sprite16, &overrides);
            const uint32_t dumped = gl_backend_dumped_count();
            if (gl_backend_dump_textures() || dumped > 0) {
                port_log("gl_backend: scale=%dx shader=%d polys=%u lines=%u rects=%u fills=%u flushes=%u tex_draws=%u sprite16=%u overrides=%u dumped=%u gl_tex_hits=%u gl_tex_misses=%u fallback=%u\n",
                         gl_backend_scale(), gl_backend_shader_mode(), polys, lines, rects, fills, flushes, tex_draws, sprite16, overrides, dumped, tex_hits, tex_misses, fallback);
            } else {
                port_log("gl_backend: scale=%dx shader=%d polys=%u lines=%u rects=%u fills=%u flushes=%u tex_draws=%u sprite16=%u overrides=%u gl_tex_hits=%u gl_tex_misses=%u fallback=%u\n",
                         gl_backend_scale(), gl_backend_shader_mode(), polys, lines, rects, fills, flushes, tex_draws, sprite16, overrides, tex_hits, tex_misses, fallback);
            }
            {
                uint32_t bg_tiles = 0, bg_flushes = 0, wing_tiles = 0, wing_flushes = 0;
                int arr_used = 0, arr_cap = 0;
                gl_backend_batch_stats(&bg_tiles, &bg_flushes, &wing_tiles, &wing_flushes,
                                       &arr_used, &arr_cap);
                port_log("gl_batch: bg_tiles=%u bg_flushes=%u (%.1f/flush) wing_tiles=%u wing_flushes=%u (%.1f/flush) page_array=%d/%d\n",
                         bg_tiles, bg_flushes, bg_flushes ? ((double)bg_tiles / (double)bg_flushes) : 0.0,
                         wing_tiles, wing_flushes, wing_flushes ? ((double)wing_tiles / (double)wing_flushes) : 0.0,
                         arr_used, arr_cap);
            }
        }
        if (gl_scene_debug() || (gl_model_enabled() && gl_model_dir_exists()))
            gl_scene_log_summary();
        last_tex_log = now_ms;
    }
    if (movie_fv_active()) {
        const void *fv_pixels = NULL;
        int fw = 0, fh = 0;
        unsigned int seq = 0;
        if (movie_fv_lock_frame(&fv_pixels, &fw, &fh, &seq)) {
            if (seq != fv_tex_seq) {
                gl_present_rgba(window, fv_pixels, fw, fh, 640, 480);
                fv_tex_seq = seq;
            } else {
                gl_present_rgba(window, NULL, fw, fh, 640, 480);
            }
            movie_fv_unlock_frame();
            return;
        }
        gl_present_rgba(window, NULL, 0, 0, 640, 480);
        return;
    }
    fv_tex_seq = 0;
    PsxDisplayInfo d;
    psx_gpu_display_info(&d);
    if (gl_backend_on && !d.rgb24 && d.w > 0 && d.h > 0 &&
        (d.x & 1023) + d.w <= 1024 && (d.y & 511) + d.h <= 512) {
        const int s = gl_backend_scale();
        const int sx = d.x & 1023;
        const int sy = d.y & 511;
        gl_backend_flush();
        gl_backend_sync_display(sx, sy, d.w, d.h);
        gl_backend_draw_bg_overrides(sx, sy, d.w, d.h);
        unsigned int wide_tex = 0;
        int wide_tw = 0, wide_th = 0, target_w = 640, target_h = 480;
        float present_shift_x = 0.0f, present_shift_y = 0.0f;
        if (gl_backend_widescreen() &&
            gl_backend_present_wide(sx, sy, d.w, d.h,
                                    &wide_tex, &wide_tw, &wide_th,
                                    &target_w, &target_h,
                                    &present_shift_x, &present_shift_y)) {
            gl_present_vram_subrect(window, wide_tex,
                                    wide_tw, wide_th,
                                    0, 0, wide_tw, wide_th,
                                    target_w, target_h, s > 1 ? 1 : 0,
                                    gl_backend_shader_mode(), present_shift_x, present_shift_y);
            return;
        }
        if (gl_model_enabled())
            gl_backend_draw_scene_models(sx, sy, d.w, d.h);
        if (gl_scene_debug())
            gl_backend_draw_scene_debug(sx, sy, d.w, d.h);
        if (s == 1)
            gl_field_interp_subpixel_offset(&present_shift_x, &present_shift_y);
        gl_present_vram_subrect(window, gl_backend_fbo_tex(),
                                1024 * s, 512 * s,
                                sx * s, sy * s, d.w * s, d.h * s,
                                640, 480, s > 1 ? 1 : 0,
                                gl_backend_shader_mode(), present_shift_x, present_shift_y);
        return;
    }
    const int wide_k = psx_wide_shown(d.x, d.y, NULL);
    if (wide_k >= 0) {
        gl_present_vram(window, psx_wide_plane(wide_k), 1024, WIDE_W, WIDE_H, 0, 800, 480);
    } else if (d.w > 0 && d.h > 0) {
        if (!d.rgb24 && (d.x & 1023) + d.w <= 1024 && (d.y & 511) + d.h <= 512) {
            gl_present_vram(window, psx_vram + (d.y & 511) * 1024 + (d.x & 1023),
                            1024, d.w, d.h, 0, 640, 480);
        } else if (d.rgb24 && ((d.x & 1022) * 2 + d.w * 3) <= 2048 && (d.y & 511) + d.h <= 512) {
            gl_present_vram(window, psx_vram + (d.y & 511) * 1024 + (d.x & 1022),
                            1024, d.w, d.h, 1, 640, 480);
        } else {
            const size_t need = (size_t)d.w * (size_t)d.h;
            if (need > wrap_cap) {
                Uint32 *nb = (Uint32 *)realloc(wrap_buf, need * sizeof(Uint32));
                if (!nb) port_fatal("wrap buffer OOM");
                wrap_buf = nb;
                wrap_cap = need;
            }
            for (int y = 0; y < d.h; y++) {
                Uint32 *row = wrap_buf + (size_t)y * (size_t)d.w;
                const unsigned short *src = psx_vram + ((d.y + y) & 511) * 1024;
                for (int x = 0; x < d.w; x++) {
                    if (d.rgb24) {
                        row[x] = 0xff000000u | psx_display_rgb24(psx_vram, d.x, d.y + y, (unsigned)x);
                    } else {
                        unsigned c = src[(d.x + x) & 1023];
                        row[x] = 0xff000000u | ((c & 31) << 3) | ((c & 0x3e0) << 6) | ((c & 0x7c00) << 9);
                    }
                }
            }
            gl_present_rgba(window, wrap_buf, d.w, d.h, 640, 480);
        }
    } else {
        gl_present_vram(window, NULL, 0, 0, 0, 0, 640, 480);
    }
}

unsigned long long plat_time_us(void) {
    const Uint64 hz = SDL_GetPerformanceFrequency();
    const Uint64 ticks = SDL_GetPerformanceCounter();
    /* Split off whole seconds before scaling to avoid overflow on long uptimes. */
    return (ticks / hz) * 1000000ULL + (ticks % hz) * 1000000ULL / hz;
}

static int vsync_total_frames;
static int vsync_sub_frame;

void plat_vsync_begin(unsigned int frames) {
    vsync_total_frames = (int)frames;
    vsync_sub_frame = 0;
    gl_world_interp_on_vsync_begin(frames);
    gl_battle_interp_on_vsync_begin(frames);
    gl_field_interp_on_vsync_begin(frames);
}

void plat_before_vsync_callback(void) {
    gl_battle_interp_render_subframe(fast_forward_active());
}

void plat_wait_frame(void) {
    static double deadline;
    static double next_audio_log;
    static int ff_skip;
    static int previous_ff;
    events();
    if (cli_no_movie)
        port_movie_request_skip();
    gl_scene_tick_dev_warp();
    if (gl_backend_ready) {
        static int last_prewarm_field = -1;
        const int peek_fid = gl_scene_peek_field_id();
        if (peek_fid >= 0 && peek_fid != last_prewarm_field) {
            last_prewarm_field = peek_fid;
            gl_backend_prewarm_field(peek_fid);
        }
        gl_backend_pump_async(4);
    }
    const int ff = fast_forward_active();
    gl_backend_set_fast_forward(ff);
    gl_present_set_fast_forward(ff);
    const int mode = g_gameState ? g_gameState[8] : 0;
    /* With GL backend active, ot_skip_soft_fallback bypasses psx_softgpu on the
     * World Map (mode 3), so presenting every FF_SCALE (3) VBlanks outputs every
     * World Map logic frame smoothly at 60 presents/sec (3x logic speed). In
     * softgpu fallback mode, present every 2nd logic frame (30 presents/sec). */
    const int present_skip = (mode == 3 && !gl_backend_on) ? (FF_SCALE * 2) : FF_SCALE;
    if (!ff || ++ff_skip >= present_skip) {
        ff_skip = 0;
        if (!ff) {
            gl_world_interp_render_subframe(vsync_sub_frame, vsync_total_frames, ff);
            gl_field_interp_render_subframe(vsync_sub_frame, vsync_total_frames, ff);
        }
        present();
        gl_battle_interp_post_present();
        gl_field_interp_post_present();
        /* Apply UI changes after composition and any movie-frame lock have finished. */
        if (quick_menu_open && quick_menu_command.action != FF9_HOTKEY_COUNT) {
            const GlQuickMenuCommand command = quick_menu_command;
            quick_menu_command.action = FF9_HOTKEY_COUNT;
            if (command.action == GL_QUICKMENU_PIN) {
                quick_menu_pinned = command.value;
                if (quick_menu_pinned) {
                    show_pinned_inspector();
                    gl_present_toast("Inspector HUD Pinned");
                }
            } else if (command.action == GL_QUICKMENU_WARP_FIELD || command.action == GL_QUICKMENU_WARP_BATTLE) {
                const int target = command.action == GL_QUICKMENU_WARP_FIELD ? GL_SCENE_WARP_FIELD : GL_SCENE_WARP_BATTLE;
                quick_menu_warp_status = gl_scene_request_inspector_warp(target, command.value);
                if (!quick_menu_warp_status) {
                    gl_world_interp_reset();
                    gl_battle_interp_reset();
                    gl_field_interp_reset();
                    quick_menu_warp_status = "Warp queued.";
                }
            } else if (command.action == GL_QUICKMENU_MOD_WATCH) {
                hot_reload = command.value;
                mod_watch_reset();
                persist_launcher_value("hot_reload", hot_reload);
            } else if (command.action >= GL_QUICKMENU_MOD_RELOAD && command.action <= GL_QUICKMENU_MOD_DOWN) {
                int ok;
                if (command.action == GL_QUICKMENU_MOD_RELOAD)
                    ok = mod_registry_reload();
                else if (command.action == GL_QUICKMENU_MOD_TOGGLE)
                    ok = mod_registry_toggle(command.value);
                else
                    ok = mod_registry_move(command.value, command.action == GL_QUICKMENU_MOD_UP ? -1 : 1);
                if (ok) {
                    audio_replacement_reload(NULL);
                    psx_cd_mod_reload();
                    gl_backend_refresh_mods();
                    gl_present_toast("Mods updated");
                } else {
                    gl_present_toast("Could not update mods");
                }
            } else if (command.action >= KEY_SCALE && command.action <= KEY_FPS) {
                set_graphics_value((enum FF9Hotkey)command.action, command.value);
            } else {
                run_hotkey((enum FF9Hotkey)command.action);
            }
        }
    }
    vsync_sub_frame++;
    const double hz = (double)SDL_GetPerformanceFrequency();
    double now = (double)SDL_GetPerformanceCounter();
    /* Keep the normal gameplay catch-up window. Under fast-forward, discard
     * lag after a World Map load spike to avoid a burst of zero-sleep frames. */
    const double max_lag = ff ? (hz / 60.0) : (hz / 8.0);
    /* A speed change starts a new gameplay interval. Audio keeps its own phase. */
    if (!deadline || ff != previous_ff) deadline = now;
    else if (now - deadline > max_lag) deadline = ff ? now : (now - max_lag);
    previous_ff = ff;
    if (audio && playing)
        audio_playing_gameplay = audio_in_gameplay();
    const double scale = ff ? 1.0 : audio_pacing_scale();
    if (audio && gl_present_fps_overlay() && now >= next_audio_log) {
        const double queued_ms = (double)SDL_GetQueuedAudioSize(audio) * 1000.0 / (RATE * FRAME_BYTES);
        port_log("Audio: %.1f ms queued, %u underruns, %u queue resets%s\n",
                 queued_ms, audio_underruns, audio_queue_resets, ff ? " (fast-forward)" : "");
        audio_replacement_log();
        next_audio_log = now + hz;
    }
    deadline += hz * scale / (ff ? 60.0 * FF_SCALE : 60.0);
    for (;;) {
        service_audio(now, hz);
        now = (double)SDL_GetPerformanceCounter();
        if (now >= deadline) break;
        /* Service audio during the wait as well, including when it falls
         * between gameplay frames after a fast-forward transition. */
        const double ms = (SDL_min(deadline, audio_deadline) - now) * 1000.0 / hz;
        if (ms <= 0.0) continue;
        if (ff && ms < 2.0) Sleep(0);
        else SDL_Delay(ms > 1 ? (Uint32)ms : 1);
        now = (double)SDL_GetPerformanceCounter();
    }
}

static int launcher_number(const char *key, int fallback, int min, int max) {
    char value[32];
    const DWORD size = GetPrivateProfileStringA("launcher", key, "", value, sizeof(value), config_path);
    int parsed;
    return size < sizeof(value) - 1 && parse_int_strict(value, min, max, &parsed) ? parsed : fallback;
}

static void load_launcher_config(void) {
    const DWORD length = GetModuleFileNameA(NULL, config_dir, sizeof(config_dir));
    char *name = length && length < sizeof(config_dir) ? strrchr(config_dir, '\\') : NULL;
    static const char ini[] = "ff9_config.ini";
    if (!name || (size_t)(name + 1 - config_dir) + sizeof(ini) > sizeof(config_path)) {
        ff9_load_bindings(&input_bindings, NULL);
        return;
    }
    name[1] = '\0';
    snprintf(config_path, sizeof(config_path), "%s%s", config_dir, ini);
    ff9_load_bindings(&input_bindings, config_path);
    cli_scale = launcher_number("scale", 0, 1, 4);
    if (cli_scale == 3) cli_scale = 2;
    widescreen_cli = launcher_number("widescreen", -1, 0, 1);
    cli_authentic = launcher_number("authentic", 0, 0, 1);
    config_hd_ui_enabled = launcher_number("hd_ui_enabled", 1, 0, 1);
    config_interp = launcher_number("interpolation", -1, 0, 1);
    config_lights = launcher_number("lights", -1, 0, 1);
    gl_backend_cli = launcher_number("opengl", 0, 0, 1);
    config_shader = launcher_number("shader", -1, 0, 2);
    cli_show_fps = launcher_number("show_fps", 0, 0, 1);
    hot_reload = launcher_number("hot_reload", 0, 0, 1);
}

int main(int argc, char **argv) {
    win32_startup();
    load_launcher_config();
    const char *setup_src_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--setup")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing argument for --setup\n");
                print_usage(argv[0]);
                return 1;
            }
            setup_src_dir = argv[++i];
        } else if (!strcmp(argv[i], "--data")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing argument for --data\n");
                print_usage(argv[0]);
                return 1;
            }
            data_dir = argv[++i];
        } else if (!strcmp(argv[i], "--gl-backend")) {
            gl_backend_cli = 1;
        } else if (!strcmp(argv[i], "--dump-textures")) {
            dump_textures_cli = 1;
        } else if (!strcmp(argv[i], "--dump-bg")) {
            dump_bg_cli = 1;
        } else if (!strcmp(argv[i], "--widescreen")) {
            widescreen_cli = 1;
        } else if (!strcmp(argv[i], "--no-movie")) {
            cli_no_movie = 1;
        } else if (!strcmp(argv[i], "--authentic")) {
            cli_authentic = 1;
        } else if (!strcmp(argv[i], "--no-overrides")) {
            cli_no_overrides = 1;
        } else if (!strcmp(argv[i], "--no-models")) {
            cli_no_models = 1;
        } else if (!strcmp(argv[i], "--fps")) {
            cli_show_fps = 1;
        } else if (!strcmp(argv[i], "--pad-index")) {
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 0, INT_MAX, &pad_index)) {
                fprintf(stderr, "Invalid --pad-index value (expected a non-negative SDL joystick index)\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
        } else if (!strcmp(argv[i], "--deadzone")) {
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], FF9_DEADZONE_MIN, FF9_DEADZONE_MAX, &pad_deadzone)) {
                fprintf(stderr, "Invalid --deadzone value (expected %d..%d percent)\n",
                        FF9_DEADZONE_MIN, FF9_DEADZONE_MAX);
                print_usage(argv[0]);
                return 1;
            }
            i++;
        } else if (!strcmp(argv[i], "--no-stick-dpad")) {
            pad_stick_dpad = 0;
        } else if (!strcmp(argv[i], "--scale")) {
            int s = 0;
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 1, 4, &s) ||
                (s != 1 && s != 2 && s != 4)) {
                fprintf(stderr, "Invalid --scale value (expected 1, 2, or 4)\n");
                print_usage(argv[0]);
                return 1;
            }
            cli_scale = s;
            i++;
        } else if (!strcmp(argv[i], "--disc")) {
            int d = 0;
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 1, 4, &d)) {
                fprintf(stderr, "Invalid --disc value (expected 1..4)\n");
                print_usage(argv[0]);
                return 1;
            }
            cli_scenario_disc = d;
            i++;
        } else if (!strcmp(argv[i], "--field")) {
            int fid = 0;
            if (cli_scenario_kind != 0) {
                fprintf(stderr, "Only one of --field, --battle, or --world may be specified\n");
                print_usage(argv[0]);
                return 1;
            }
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 0, 32767, &fid)) {
                fprintf(stderr, "Invalid or missing --field ID (expected 0..32767)\n");
                print_usage(argv[0]);
                return 1;
            }
            cli_scenario_kind = 1;
            cli_scenario_id = fid;
            i++;
        } else if (!strcmp(argv[i], "--battle")) {
            int bid = 0;
            if (cli_scenario_kind != 0) {
                fprintf(stderr, "Only one of --field, --battle, or --world may be specified\n");
                print_usage(argv[0]);
                return 1;
            }
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 0, 65535, &bid)) {
                fprintf(stderr, "Invalid or missing --battle ID (expected 0..65535)\n");
                print_usage(argv[0]);
                return 1;
            }
            cli_scenario_kind = 2;
            cli_scenario_id = bid;
            i++;
        } else if (!strcmp(argv[i], "--world") || !strcmp(argv[i], "--world-map")) {
            const int allow_coords = !strcmp(argv[i], "--world");
            if (cli_scenario_kind != 0) {
                fprintf(stderr, "Only one of --field, --battle, or --world may be specified\n");
                print_usage(argv[0]);
                return 1;
            }
            cli_scenario_kind = 3;
            cli_scenario_id = 9009; /* Disc 1 Mist Continent default (0x2331) */
            cli_world_has_pos = 0;
            if (allow_coords && i + 1 < argc && argv[i + 1][0] != '\0' &&
                strncmp(argv[i + 1], "--", 2) != 0) {
                if (!parse_world_coords(argv[i + 1], &cli_world_x, &cli_world_y)) {
                    fprintf(stderr, "Invalid --world coordinates '%s' (expected X,Y)\n", argv[i + 1]);
                    print_usage(argv[0]);
                    return 1;
                }
                cli_world_has_pos = 1;
                i++;
            }
        } else if (!strcmp(argv[i], "--aspect")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing argument for --aspect (expected 16:9 or 4:3)\n");
                print_usage(argv[0]);
                return 1;
            }
            const char *asp = argv[++i];
            if (!strcmp(asp, "16:9")) widescreen_cli = 1;
            else if (!strcmp(asp, "4:3")) widescreen_cli = 0;
            else {
                fprintf(stderr, "Unsupported --aspect '%s' (expected 16:9 or 4:3)\n", asp);
                print_usage(argv[0]);
                return 1;
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }
    if (setup_src_dir) {
        return disc_setup_run(setup_src_dir, data_dir) ? 0 : 1;
    }
    if (widescreen_cli >= 0) wide_toggle = widescreen_cli;
    locate_pack();
    mod_registry_init();
    plat_mkdir(plat_save_dir());
    if (cli_scenario_kind != 0 && !arm_cli_scenario()) {
        port_log("cli: failed to arm direct scenario boot\n");
    }
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) < 0) port_fatal("SDL init: %s", SDL_GetError());
    install_crash_handler();
    atexit(shutdown_sdl);
    if (!audio_replacement_start()) port_log("Audio replacement worker unavailable\n");
    psx_softgpu_enable(1);
    psx_spu_set_rendering(1);
    psx_run_game();
    return 0;
}
