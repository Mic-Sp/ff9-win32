/* Native front end for the Win32 port. The game remains a separate process. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <GL/gl.h>
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_syswm.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "../controller_config.h"
#include "../disc_setup.h"
#include "../launcher_config.h"
#include "../mod_registry.h"
#include "imgui.h"
#include "backends/imgui_impl_opengl2.h"
#include "backends/imgui_impl_sdl2.h"

// The launcher target has one application translation unit. Compile the same
// binding implementation that the game target picks up as a standalone C file.
#include "../bindings.c"

// The shared mod registry uses the port logger.
extern "C" void port_log(const char *format, ...) {
    std::va_list args;
    va_start(args, format);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO, format, args);
    va_end(args);
}

namespace {

enum Scenario { Title, Field, Battle, World };

struct Settings {
    std::string source;
    std::string data;
    int authentic = 0;
    int scale = 2;
    int wide = 1;
    int opengl = 1;
    int interpolation = 0;
    int lights = 1;
    int shader = 0;
    int overrides = 1;
    int models = 1;
    int scenario = Title;
    int field = 0;
    int battle = 0;
    int disc = 1;
    int world_pos = 0;
    int world_x = 0;
    int world_y = 0;
    int no_movie = 0;
    int show_fps = 0;
    int hot_reload = 0;
    int pad_index = FF9_PAD_AUTO;
    int deadzone = FF9_DEADZONE_DEFAULT;
    int stick_dpad = 1;
    FF9Bindings bindings = {};
};

bool file_present(const std::string &path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    return GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &info) &&
           !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (info.nFileSizeLow || info.nFileSizeHigh);
}

std::string utf8(const std::string &ansi) {
    if (ansi.empty()) return {};
    int len = MultiByteToWideChar(CP_ACP, 0, ansi.data(), ansi.size(), nullptr, 0);
    if (!len) return ansi;
    std::wstring wide(len, L'\0');
    MultiByteToWideChar(CP_ACP, 0, ansi.data(), ansi.size(), wide.data(), len);
    len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide.size(), nullptr, 0, nullptr, nullptr);
    if (!len) return ansi;
    std::string result(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide.size(), result.data(), len, nullptr, nullptr);
    return result;
}

std::string windows_error(const char *action, DWORD code) {
    return std::string(action) + " (Windows error " + std::to_string(code) + ").";
}

std::string absolute_path(const std::string &path) {
    if (path.empty()) return {};
    char full[MAX_PATH];
    DWORD len = GetFullPathNameA(path.c_str(), sizeof(full), full, nullptr);
    return len && len < sizeof(full) ? full : "";
}

bool disc_image_present(const std::string &dir, int disc) {
    return !dir.empty() && file_present(dir + "\\raw\\FF9 CD" + std::to_string(disc) + ".img");
}

std::string select_game_data(const std::string &exe_dir, const std::string &saved_data) {
    const std::string saved = absolute_path(saved_data);
    if (disc_image_present(saved, 1)) return saved;

    const std::string local = exe_dir + "\\data";
    const std::string dev = absolute_path(exe_dir + "\\..\\..\\decomp\\disks\\us");
    for (const auto &candidate : {local, dev}) {
        if (disc_image_present(candidate, 1) && disc_image_present(candidate, 2) &&
            disc_image_present(candidate, 3) && disc_image_present(candidate, 4))
            return candidate;
    }
    return local;
}

Settings read_settings(const std::string &ini) {
    std::ifstream file(ini);
    std::unordered_map<std::string, std::string> values;
    std::string line;
    bool in_launcher = false;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[') {
            in_launcher = line == "[launcher]";
            continue;
        }
        const auto equals = line.find('=');
        if (in_launcher && equals != std::string::npos && line.size() - equals - 1 < MAX_PATH)
            values[line.substr(0, equals)] = line.substr(equals + 1);
    }
    auto read = [&](const char *key, const char *fallback) {
        const auto it = values.find(key);
        return it == values.end() ? std::string(fallback) : it->second;
    };
    auto number = [&](const char *key, int fallback, int min, int max) {
        std::string value = read(key, "");
        char *end;
        errno = 0;
        long n = std::strtol(value.c_str(), &end, 10);
        return errno != ERANGE && end != value.c_str() && !*end && n >= min && n <= max
            ? static_cast<int>(n) : fallback;
    };

    Settings s;
    ff9_load_bindings(&s.bindings, ini.c_str());
    s.source = read("source", "");
    const std::string legacy_data = read("data", "");
    s.data = read("data_dir", legacy_data.c_str());
    s.authentic = number("authentic", s.authentic, 0, 1);
    s.scale = number("scale", s.scale, 1, 4);
    if (s.scale == 3) s.scale = 2;
    s.wide = number("widescreen", s.wide, 0, 1);
    s.opengl = number("opengl", s.opengl, 0, 1);
    s.interpolation = number("interpolation", s.interpolation, 0, 1);
    s.lights = number("lights", s.lights, 0, 1);
    s.shader = number("shader", s.shader, 0, 2);
    s.overrides = number("overrides", s.overrides, 0, 1);
    s.models = number("models", s.models, 0, 1);
    s.scenario = number("scenario", s.scenario, Title, World);
    s.field = number("field", s.field, 0, 32767);
    s.battle = number("battle", s.battle, 0, 65535);
    s.disc = number("disc", s.disc, 1, 4);
    s.world_pos = number("world_pos", s.world_pos, 0, 1);
    s.world_x = number("world_x", s.world_x, -1000000, 1000000);
    s.world_y = number("world_y", s.world_y, -1000000, 1000000);
    s.no_movie = number("no_movie", s.no_movie, 0, 1);
    s.show_fps = number("show_fps", s.show_fps, 0, 1);
    s.hot_reload = number("hot_reload", s.hot_reload, 0, 1);
    s.pad_index = number("pad_index", s.pad_index, FF9_PAD_AUTO, INT_MAX);
    s.deadzone = number("deadzone", s.deadzone, FF9_DEADZONE_MIN, FF9_DEADZONE_MAX);
    s.stick_dpad = number("stick_dpad", s.stick_dpad, 0, 1);
    return s;
}

void refresh_hotkey_settings(Settings &s, Settings &baseline, const Settings &disk) {
    int Settings::* const fields[] = {
        &Settings::scale, &Settings::wide, &Settings::authentic, &Settings::interpolation,
        &Settings::lights, &Settings::opengl, &Settings::shader, &Settings::show_fps, &Settings::hot_reload
    };
    for (auto field : fields) {
        if (s.*field == baseline.*field) s.*field = disk.*field;
        baseline.*field = disk.*field;
    }
}

bool write_settings(const std::string &dir, const std::string &ini, const Settings &s) {
    char temp[MAX_PATH];
    if (!GetTempFileNameA(dir.c_str(), "cfg", 0, temp)) return false;
    FILE *file = std::fopen(temp, "wb");
    bool ok = false;
    if (file) {
        ok = std::fprintf(file,
            "[launcher]\r\nsource=%s\r\ndata_dir=%s\r\nauthentic=%d\r\nscale=%d\r\nwidescreen=%d\r\n"
            "opengl=%d\r\ninterpolation=%d\r\nlights=%d\r\nshader=%d\r\n"
            "overrides=%d\r\nmodels=%d\r\nscenario=%d\r\nfield=%d\r\nbattle=%d\r\n"
            "disc=%d\r\nworld_pos=%d\r\nworld_x=%d\r\nworld_y=%d\r\nno_movie=%d\r\n"
            "show_fps=%d\r\nhot_reload=%d\r\npad_index=%d\r\ndeadzone=%d\r\nstick_dpad=%d\r\n",
            s.source.c_str(), s.data.c_str(), s.authentic, s.scale, s.wide, s.opengl,
            s.interpolation, s.lights, s.shader,
            s.overrides, s.models, s.scenario, s.field, s.battle, s.disc, s.world_pos,
            s.world_x, s.world_y, s.no_movie, s.show_fps, s.hot_reload, s.pad_index, s.deadzone, s.stick_dpad) >= 0;
        if (ok) ok = ff9_write_bindings(file, &s.bindings) != 0;
        ok = std::fclose(file) == 0 && ok;
    }
    if (ok && MoveFileExA(temp, ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileA(temp);
    return false;
}

bool save_settings(const std::string &dir, const std::string &ini, Settings &s, Settings &baseline) {
    HANDLE lock = ff9_lock_launcher_config();
    if (!lock) return false;
    refresh_hotkey_settings(s, baseline, read_settings(ini));
    const bool saved = write_settings(dir, ini, s);
    if (saved) baseline = s;
    ff9_unlock_launcher_config(lock);
    return saved;
}

bool browse_folder(SDL_Window *window, const wchar_t *title, std::string &path, std::string &message) {
    IFileOpenDialog *dialog = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dialog));
    if (FAILED(hr)) {
        message = windows_error("Could not open the folder picker", hr);
        return false;
    }

    HWND owner = nullptr;
    SDL_SysWMinfo wm = {};
    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(window, &wm)) owner = wm.info.win.window;
    hr = dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST);
    if (SUCCEEDED(hr)) hr = dialog->SetTitle(title);
    if (SUCCEEDED(hr)) hr = dialog->Show(owner);

    IShellItem *item = nullptr;
    if (SUCCEEDED(hr)) hr = dialog->GetResult(&item);
    PWSTR selected = nullptr;
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &selected);
    if (selected) {
        // The existing game CLI and disc I/O use Win32 ANSI paths.
        char ansi[MAX_PATH];
        BOOL substituted = FALSE;
        bool system_utf8 = GetACP() == CP_UTF8;
        int len = WideCharToMultiByte(CP_ACP, system_utf8 ? 0 : WC_NO_BEST_FIT_CHARS,
                                      selected, -1, ansi, sizeof(ansi), nullptr,
                                      system_utf8 ? nullptr : &substituted);
        if (len && !substituted) path = ansi;
        else message = "Choose a shorter folder path using characters supported by this Windows system.";
        CoTaskMemFree(selected);
        if (!len || substituted) hr = E_INVALIDARG;
    } else if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        message = windows_error("Could not select the folder", hr);
    }
    if (item) item->Release();
    dialog->Release();
    return SUCCEEDED(hr);
}

// CreateProcess uses CRT command-line quoting, including trailing backslashes.
std::string quote_argument(const std::string &arg) {
    std::string quoted = "\"";
    size_t slashes = 0;
    for (char ch : arg) {
        if (ch == '\\') {
            ++slashes;
            continue;
        }
        quoted.append(ch == '"' ? slashes * 2 + 1 : slashes, '\\');
        slashes = 0;
        quoted += ch;
    }
    quoted.append(slashes * 2, '\\');
    return quoted + '"';
}

HANDLE launch_game(const std::string &exe, const std::string &cwd, const Settings &s,
                   std::string &message) {
    std::string command = quote_argument(exe) + " --data " + quote_argument(s.data);
    if (s.opengl) command += " --gl-backend";
    command += " --scale " + std::to_string(s.scale);
    command += s.wide ? " --aspect 16:9" : " --aspect 4:3";
    if (!s.overrides) command += " --no-overrides";
    if (!s.models) command += " --no-models";
    if (s.authentic) command += " --authentic";
    if (s.no_movie) command += " --no-movie";
    if (s.show_fps) command += " --fps";
    if (s.pad_index != FF9_PAD_AUTO) command += " --pad-index " + std::to_string(s.pad_index);
    command += " --deadzone " + std::to_string(s.deadzone);
    if (!s.stick_dpad) command += " --no-stick-dpad";

    if (s.scenario != Title) command += " --disc " + std::to_string(s.disc);
    if (s.scenario == Field) command += " --field " + std::to_string(s.field);
    if (s.scenario == Battle) command += " --battle " + std::to_string(s.battle);
    if (s.scenario == World) {
        command += " --world";
        if (s.world_pos) command += " " + std::to_string(s.world_x) + "," + std::to_string(s.world_y);
    }

    STARTUPINFOA startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};
    if (!CreateProcessA(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, cwd.c_str(), &startup, &process)) {
        message = windows_error("Could not start ff9.exe", GetLastError());
        return nullptr;
    }
    CloseHandle(process.hThread);
    return process.hProcess;
}

struct SetupSnapshot {
    std::array<DiscSetupStatus, 4> disc = {};
    int current_disc = 0;
    int percent = 0;
    std::string message;
    bool success = false;
    bool done = false;
};

struct SetupJob {
    std::string source;
    std::string data;
    SDL_mutex *mutex = nullptr;
    SDL_Thread *thread = nullptr;
    SetupSnapshot status;
};

void setup_progress(void *user, int disc, DiscSetupStatus status, int percent, const char *message) {
    auto &job = *static_cast<SetupJob *>(user);
    SDL_LockMutex(job.mutex);
    if (disc) job.status.disc[disc - 1] = status;
    if (status == DISC_SETUP_INSTALLING) job.status.current_disc = disc;
    else if (status == DISC_SETUP_READY && job.status.current_disc == disc) job.status.current_disc = 0;
    job.status.percent = percent;
    if (*message) job.status.message = utf8(message);
    SDL_UnlockMutex(job.mutex);
}

int run_setup(void *user) {
    auto &job = *static_cast<SetupJob *>(user);
    bool ok = disc_setup_run_with_progress(job.source.c_str(), job.data.c_str(), setup_progress, &job);
    SDL_LockMutex(job.mutex);
    job.status.success = ok;
    job.status.done = true;
    SDL_UnlockMutex(job.mutex);
    return 0;
}

struct RuntimeFiles {
    std::array<bool, 4> discs = {};
    bool game = false;
    bool relocs = false;

    bool ready() const {
        return game && relocs && discs[0] && discs[1] && discs[2] && discs[3];
    }
};

RuntimeFiles check_runtime(const std::string &dir, const std::string &exe, const std::string &data) {
    RuntimeFiles files;
    files.game = file_present(exe);
    files.relocs = file_present(dir + "\\psxrel.bin") || file_present(data + "\\psxrel.bin");
    for (int d = 0; d < 4; ++d)
        files.discs[d] = disc_image_present(data, d + 1);
    return files;
}

const char *source_status(DiscSetupStatus status) {
    switch (status) {
        case DISC_SETUP_FOUND: return "Identified";
        case DISC_SETUP_MISSING: return "Missing";
        case DISC_SETUP_INVALID: return "Check setup result";
        case DISC_SETUP_INSTALLING: return "Copying";
        case DISC_SETUP_READY: return "Ready";
        default: return "Pending";
    }
}

void checkbox(const char *label, int &flag) {
    bool enabled = flag != 0;
    if (ImGui::Checkbox(label, &enabled)) flag = enabled;
}

void number_input(const char *label, int &value, int min, int max) {
    ImGui::InputInt(label, &value, 0);
    if (value < min) value = min;
    if (value > max) value = max;
}

void graphics(Settings &s) {
    ImGui::SeparatorText("Graphics");
    ImGui::RadioButton("Enhanced", &s.authentic, 0);
    ImGui::SameLine();
    ImGui::RadioButton("PS1 Authentic", &s.authentic, 1);
    ImGui::SetNextItemWidth(180);
    ImGui::Combo("Backend", &s.opengl, "SoftGPU\0OpenGL\0");

    bool locked = s.authentic || !s.opengl;
    int scale = locked ? 0 : s.scale == 4 ? 2 : s.scale - 1;
    int wide = locked ? 0 : s.wide;
    int overrides = locked ? 0 : s.overrides;
    int models = locked ? 0 : s.models;
    int interpolation = locked ? 0 : s.interpolation;
    int lights = locked ? 0 : s.lights;
    int shader = locked ? 0 : s.shader;
    const ImGuiStyle &style = ImGui::GetStyle();
    const float checkbox_pair_width = ImGui::CalcTextSize(".glb model replacements").x +
                                      ImGui::CalcTextSize("Show FPS overlay").x +
                                      2 * (ImGui::GetFrameHeight() + style.ItemInnerSpacing.x) +
                                      style.ItemSpacing.x;
    const bool inline_fps = ImGui::GetContentRegionAvail().x >= checkbox_pair_width;
    ImGui::BeginDisabled(locked);
    ImGui::SetNextItemWidth(180);
    if (ImGui::Combo("Internal scale", &scale, "1x\0" "2x\0" "4x\0")) s.scale = 1 << scale;
    ImGui::SetNextItemWidth(180);
    if (ImGui::Combo("Aspect", &wide, "4:3\0" "16:9 Hor+\0")) s.wide = wide;
    checkbox("60 FPS interpolation", interpolation);
    checkbox("Dynamic lights", lights);
    ImGui::SetNextItemWidth(180);
    ImGui::Combo("Post-processing", &shader, "Off\0Warm bloom\0Cool mist\0");
    checkbox("Texture and background overrides", overrides);
    checkbox(".glb model replacements", models);
    ImGui::EndDisabled();
    if (!locked) {
        s.interpolation = interpolation;
        s.lights = lights;
        s.shader = shader;
        s.overrides = overrides;
        s.models = models;
    }
    if (inline_fps) ImGui::SameLine();
    checkbox("Show FPS overlay", s.show_fps);
}

struct ControllerDevice {
    int index;
    std::string name;
};

struct ControllerList {
    std::vector<ControllerDevice> devices;
    std::string error;
};

ControllerList enumerate_controllers() {
    ControllerList list;
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER) && SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) < 0) {
        list.error = SDL_GetError();
        return list;
    }
    const int count = SDL_NumJoysticks();
    if (count < 0) {
        list.error = SDL_GetError();
        return list;
    }
    for (int i = 0; i < count; ++i) {
        if (!SDL_IsGameController(i)) continue;
        const char *name = SDL_GameControllerNameForIndex(i);
        list.devices.push_back({i, name ? name : "Game controller"});
    }
    return list;
}

const ControllerDevice *selected_controller(const ControllerList &list, int index) {
    for (const auto &device : list.devices) {
        if (index == FF9_PAD_AUTO || index == device.index) return &device;
    }
    return nullptr;
}

void controller_config(Settings &s, ControllerList &list) {
    if (!ImGui::CollapsingHeader("Controller Config", ImGuiTreeNodeFlags_DefaultOpen)) return;
    std::string selection = "Auto";
    if (s.pad_index != FF9_PAD_AUTO) {
        const ControllerDevice *active = selected_controller(list, s.pad_index);
        selection = "[" + std::to_string(s.pad_index) + "] ";
        selection += active ? active->name : "Unavailable";
    }
    ImGui::TextUnformatted("Active controller");
    const ImGuiStyle &style = ImGui::GetStyle();
    const float refresh_width = ImGui::CalcTextSize("Refresh").x + style.FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - refresh_width - style.ItemSpacing.x);
    if (ImGui::BeginCombo("##active_controller", selection.c_str())) {
        if (ImGui::Selectable("Auto", s.pad_index == FF9_PAD_AUTO)) s.pad_index = FF9_PAD_AUTO;
        for (const auto &device : list.devices) {
            ImGui::PushID(device.index);
            const std::string label = "[" + std::to_string(device.index) + "] " + device.name;
            if (ImGui::Selectable(label.c_str(), s.pad_index == device.index)) s.pad_index = device.index;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh##controllers", ImVec2(refresh_width, 0))) list = enumerate_controllers();
    const ControllerDevice *active = selected_controller(list, s.pad_index);
    if (!list.error.empty())
        ImGui::TextWrapped("Controller detection unavailable. %s", list.error.c_str());
    else if (active)
        ImGui::TextWrapped("Connected: %s (SDL index %d)", active->name.c_str(), active->index);
    else if (s.pad_index == FF9_PAD_AUTO)
        ImGui::TextUnformatted("No SDL game controller connected.");
    else
        ImGui::TextWrapped("Controller at SDL index %d is disconnected or unavailable.", s.pad_index);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("SDL indices can change when controllers are connected or disconnected.");
    ImGui::PopStyleColor();

    checkbox("Use left stick as D-pad", s.stick_dpad);
    ImGui::BeginDisabled(!s.stick_dpad);
    ImGui::SetNextItemWidth(180);
    ImGui::SliderInt("Left-stick deadzone", &s.deadzone, FF9_DEADZONE_MIN, FF9_DEADZONE_MAX,
                     "%d%%", ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();
}

enum class BindingGroup { Inactive, Keyboard, Gamepad, Hotkeys };

struct BindingEditor {
    BindingGroup capture = BindingGroup::Inactive;
    BindingGroup tab = BindingGroup::Inactive;
    int action = 0;
    SDL_GameController *controller = nullptr;
    SDL_JoystickID instance = -1;
    bool trigger_held[2] = {};
    std::string notice;

    void cancel() {
        if (controller) SDL_GameControllerClose(controller);
        controller = nullptr;
        instance = -1;
        capture = BindingGroup::Inactive;
    }

    void begin(BindingGroup group, int index, const Settings &s, const ControllerList &list) {
        cancel();
        notice.clear();
        capture = group;
        action = index;
        if (group != BindingGroup::Gamepad) return;

        const ControllerDevice *active = selected_controller(list, s.pad_index);
        if (active) controller = SDL_GameControllerOpen(active->index);
        if (controller) {
            instance = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
            trigger_held[0] = ff9_gamepad_pressed(controller, FF9_PAD_LEFT_TRIGGER);
            trigger_held[1] = ff9_gamepad_pressed(controller, FF9_PAD_RIGHT_TRIGGER);
        } else {
            notice = "No active controller available. Connect one and select the action again to bind it.";
        }
    }
};

const char *binding_label(BindingGroup group, int index) {
    if (group == BindingGroup::Hotkeys) return ff9_hotkey_defaults[index].label;
    if (group == BindingGroup::Gamepad && index == FF9_PAD_FAST_FORWARD) return "Toggle fast-forward";
    return ff9_input_defaults[index].label;
}

int binding_conflict(const FF9Bindings &bindings, BindingGroup group, int index) {
    if (group == BindingGroup::Keyboard) {
        const auto key = bindings.keyboard[index];
        for (int i = 0; key != SDL_SCANCODE_UNKNOWN && i < FF9_INPUT_COUNT; ++i)
            if (i != index && bindings.keyboard[i] == key) return i;
    } else if (group == BindingGroup::Gamepad) {
        const int button = bindings.gamepad[index];
        for (int i = 0; button != FF9_PAD_UNBOUND && i < FF9_PAD_BINDING_COUNT; ++i)
            if (i != index && bindings.gamepad[i] == button) return i;
    } else if (group == BindingGroup::Hotkeys) {
        for (int i = 0; i < FF9_HOTKEY_COUNT; ++i)
            if (i != index && ff9_same_hotkey(bindings.hotkeys[i], bindings.hotkeys[index])) return i;
    }
    return -1;
}

const char *overriding_hotkey(const FF9Bindings &bindings, SDL_Scancode key) {
    if (key == SDL_SCANCODE_UNKNOWN) return nullptr;
    for (int i = 0; i < FF9_HOTKEY_COUNT; ++i)
        if (bindings.hotkeys[i].key == key && !bindings.hotkeys[i].modifiers)
            return ff9_hotkey_defaults[i].label;
    return nullptr;
}

void finish_binding(BindingEditor &editor, FF9Bindings &bindings, FF9Chord key, int button) {
    FF9Bindings updated = bindings;
    const auto group = editor.capture;
    const int index = editor.action;
    if (group == BindingGroup::Keyboard) updated.keyboard[index] = key.key;
    else if (group == BindingGroup::Gamepad) updated.gamepad[index] = button;
    else updated.hotkeys[index] = key;

    const int conflict = binding_conflict(updated, group, index);
    if (conflict >= 0) {
        editor.notice = std::string("Already assigned to ") + binding_label(group, conflict) +
                        ". Clear that binding or press a different input.";
        return;
    }
    bindings = updated;
    editor.cancel();
    editor.notice.clear();
}

bool capture_binding_event(BindingEditor &editor, FF9Bindings &bindings, const SDL_Event &event) {
    if (editor.capture == BindingGroup::Inactive) return false;
    if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
        editor.cancel();
        editor.notice.clear();
        return false;
    }
    if (event.type == SDL_CONTROLLERDEVICEREMOVED && event.cdevice.which == editor.instance) {
        editor.cancel();
        editor.notice = "Controller disconnected. Select the action again after reconnecting.";
        return false;
    }
    if (event.type == SDL_KEYDOWN) {
        if (event.key.repeat) return true;
        const SDL_Scancode key = event.key.keysym.scancode;
        if (key == SDL_SCANCODE_ESCAPE) {
            editor.cancel();
            editor.notice.clear();
        } else if (key == SDL_SCANCODE_BACKSPACE || key == SDL_SCANCODE_DELETE) {
            finish_binding(editor, bindings, {SDL_SCANCODE_UNKNOWN, 0}, FF9_PAD_UNBOUND);
        } else if (key != SDL_SCANCODE_UNKNOWN && *SDL_GetScancodeName(key)) {
            if (editor.capture == BindingGroup::Keyboard)
                finish_binding(editor, bindings, {key, 0}, FF9_PAD_UNBOUND);
            else if (editor.capture == BindingGroup::Hotkeys &&
                     (key < SDL_SCANCODE_LCTRL || key > SDL_SCANCODE_RGUI))
                finish_binding(editor, bindings, {key, ff9_hotkey_modifiers(event.key.keysym.mod)}, FF9_PAD_UNBOUND);
        }
        return true;
    }
    if (editor.capture == BindingGroup::Gamepad && editor.controller) {
        if (event.type == SDL_CONTROLLERBUTTONDOWN && event.cbutton.which == editor.instance &&
            event.cbutton.button < SDL_CONTROLLER_BUTTON_MAX) {
            finish_binding(editor, bindings, {SDL_SCANCODE_UNKNOWN, 0}, event.cbutton.button);
            return true;
        }
        if (event.type == SDL_CONTROLLERAXISMOTION && event.caxis.which == editor.instance) {
            const int trigger = ff9_trigger_binding(static_cast<SDL_GameControllerAxis>(event.caxis.axis));
            if (trigger != FF9_PAD_UNBOUND) {
                bool &held = editor.trigger_held[trigger == FF9_PAD_RIGHT_TRIGGER];
                if (event.caxis.value <= FF9_PAD_TRIGGER_THRESHOLD) held = false;
                else if (!held) {
                    held = true;
                    finish_binding(editor, bindings, {SDL_SCANCODE_UNKNOWN, 0}, trigger);
                }
                return true;
            }
        }
    }
    return false;
}

void binding_tab(const char *label, BindingGroup group, Settings &s, const ControllerList &list,
                 BindingEditor &editor, int count) {
    if (!ImGui::BeginTabItem(label)) return;
    if (editor.tab != group) {
        editor.cancel();
        editor.notice.clear();
        editor.tab = group;
    }
    if (ImGui::Button("Reset defaults")) {
        if (group == BindingGroup::Keyboard) ff9_reset_keyboard(&s.bindings);
        else if (group == BindingGroup::Gamepad) ff9_reset_gamepad(&s.bindings);
        else ff9_reset_hotkeys(&s.bindings);
        editor.cancel();
        editor.notice.clear();
    }
    if (editor.capture == group)
        ImGui::TextWrapped("%s  Esc cancels. Backspace or Delete clears.",
                           group == BindingGroup::Gamepad ? "Press a button or squeeze a trigger." : "Press a key.");
    if (!editor.notice.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.24f, 1.0f));
        ImGui::TextWrapped("%s", editor.notice.c_str());
        ImGui::PopStyleColor();
    }

    const float rows_height = std::max(176.0f, ImGui::GetContentRegionAvail().y);
    if (ImGui::BeginChild("bindings", ImVec2(0, rows_height), ImGuiChildFlags_Borders)) {
        if (ImGui::BeginTable("actions", 2, ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Binding", ImGuiTableColumnFlags_WidthFixed, 128);
            for (int i = 0; i < count; ++i) {
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextWrapped("%s", binding_label(group, i));
                const int conflict = binding_conflict(s.bindings, group, i);
                if (conflict >= 0) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.24f, 1.0f));
                    ImGui::TextWrapped("Also assigned to %s", binding_label(group, conflict));
                    ImGui::PopStyleColor();
                }
                if (group == BindingGroup::Keyboard) {
                    const char *hotkey = overriding_hotkey(s.bindings, s.bindings.keyboard[i]);
                    if (hotkey) {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                        ImGui::TextWrapped("Used by hotkey: %s", hotkey);
                        ImGui::PopStyleColor();
                    }
                }
                ImGui::TableSetColumnIndex(1);
                char hotkey[128];
                const char *binding;
                if (editor.capture == group && editor.action == i) binding = "Press input...";
                else if (group == BindingGroup::Keyboard) binding = ff9_keyboard_name(s.bindings.keyboard[i]);
                else if (group == BindingGroup::Gamepad) binding = ff9_gamepad_name(s.bindings.gamepad[i]);
                else {
                    ff9_hotkey_name(s.bindings.hotkeys[i], hotkey, sizeof(hotkey));
                    binding = hotkey;
                }
                const std::string button = std::string(binding) + "###binding";
                const float available = ImGui::GetContentRegionAvail().x;
                const float label_width = ImGui::CalcTextSize(binding).x + ImGui::GetStyle().FramePadding.x * 2;
                const float width = std::min(available, std::max(68.0f, label_width));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + available - width);
                if (ImGui::Button(button.c_str(), ImVec2(width, 0))) editor.begin(group, i, s, list);
                if (label_width > available) ImGui::SetItemTooltip("%s", binding);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::EndTabItem();
}

void controls_and_keybindings(Settings &s, const ControllerList &list, BindingEditor &editor) {
    if (!ImGui::CollapsingHeader("Controls & Keybindings", ImGuiTreeNodeFlags_DefaultOpen)) {
        editor.cancel();
        editor.notice.clear();
        editor.tab = BindingGroup::Inactive;
        return;
    }
    if (ImGui::BeginTabBar("bindings_tabs")) {
        binding_tab("Keyboard", BindingGroup::Keyboard, s, list, editor, FF9_INPUT_COUNT);
        binding_tab("Gamepad", BindingGroup::Gamepad, s, list, editor, FF9_PAD_BINDING_COUNT);
        binding_tab("Hotkeys", BindingGroup::Hotkeys, s, list, editor, FF9_HOTKEY_COUNT);
        ImGui::EndTabBar();
    }
}

void quick_launch(Settings &s) {
    if (!ImGui::CollapsingHeader("Quick Launch / Dev", s.scenario != Title || s.no_movie
                                ? ImGuiTreeNodeFlags_DefaultOpen : 0)) return;
    ImGui::SetNextItemWidth(180);
    ImGui::Combo("Start at", &s.scenario, "Title screen\0Field\0Battle\0World map\0");
    if (s.scenario != Title) {
        int disc = s.disc - 1;
        ImGui::SetNextItemWidth(180);
        if (ImGui::Combo("Disc", &disc, "Disc 1\0Disc 2\0Disc 3\0Disc 4\0")) s.disc = disc + 1;
    }
    ImGui::SetNextItemWidth(180);
    if (s.scenario == Field) number_input("Field ID", s.field, 0, 32767);
    if (s.scenario == Battle) number_input("Battle ID", s.battle, 0, 65535);
    if (s.scenario == World) {
        checkbox("Set world coordinates", s.world_pos);
        if (s.world_pos) {
            ImGui::SetNextItemWidth(120);
            number_input("X", s.world_x, -1000000, 1000000);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            number_input("Y", s.world_y, -1000000, 1000000);
        }
    }
    checkbox("Skip movies", s.no_movie);
}

void disc_table(const RuntimeFiles &files, const SetupSnapshot &status, bool setup_started) {
    if (!ImGui::BeginTable("discs", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        return;
    ImGui::TableSetupColumn("NTSC-U", ImGuiTableColumnFlags_WidthFixed, 66);
    ImGui::TableSetupColumn("Installed", ImGuiTableColumnFlags_WidthFixed, 95);
    ImGui::TableSetupColumn("Setup", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableHeadersRow();
    for (int d = 0; d < 4; ++d) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::Text("Disc %d", d + 1);
        ImGui::TableSetColumnIndex(1);
        bool ready = files.discs[d] || status.disc[d] == DISC_SETUP_READY;
        ImGui::TextUnformatted(ready ? "Present" : "Missing");
        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(setup_started ? source_status(status.disc[d]) : "-");
    }
    ImGui::EndTable();
}

bool folder_row(const char *label, const wchar_t *title, SDL_Window *window,
                std::string &path, std::string &message) {
    ImGui::PushID(label);
    bool changed = ImGui::Button("Browse...") && browse_folder(window, title, path, message);
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::TextUnformatted(label);
    ImGui::TextWrapped("%s", path.empty() ? "Choose a folder" : utf8(path).c_str());
    ImGui::EndGroup();
    ImGui::PopID();
    return changed;
}

void open_mods_folder(const std::string &path, std::string &notice) {
    if (!CreateDirectoryA(path.c_str(), nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS) {
            notice = windows_error("Could not create the mods folder", error);
            return;
        }
        const DWORD attrs = GetFileAttributesA(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            notice = "The mods path is unavailable or is not a folder.";
            return;
        }
    }
    if (reinterpret_cast<INT_PTR>(ShellExecuteA(nullptr, "open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        notice = "Could not open the mods folder in Explorer.";
    else
        notice.clear();
}

void show_mod_conflicts(int count, int provider_limit) {
    for (int i = 0; i < count; ++i) {
        ModRegistryConflict conflict;
        if (!mod_registry_get_conflict(i, &conflict)) continue;
        ImGui::TextWrapped("%s", utf8(conflict.path).c_str());
        ImGui::Indent();
        const int providers = std::min(conflict.provider_count, provider_limit);
        for (int j = 0; j < providers; ++j) {
            const ModRegistryInfo mod = mod_registry_get_conflict_provider(i, j);
            ImGui::TextWrapped("%s%s", mod.id, j == 0 ? " (wins)" : "");
        }
        if (providers < conflict.provider_count)
            ImGui::TextDisabled("+%d more", conflict.provider_count - providers);
        ImGui::Unindent();
    }
}

void mods_panel(float height, const std::string &folder, bool root_ready, bool game_running,
                bool &mods_ready, std::string &notice) {
    if (ImGui::BeginChild("mod_settings", ImVec2(0, height), ImGuiChildFlags_Borders)) {
        ImGui::BeginDisabled(!root_ready);
        if (ImGui::Button("Refresh Mods")) {
            mods_ready = mod_registry_init();
            notice = mods_ready ? "" : "Could not scan the mods folder.";
        }
        ImGui::SameLine();
        if (ImGui::Button("Open Mods Folder")) open_mods_folder(folder, notice);
        ImGui::EndDisabled();

        const int conflicts = mods_ready ? mod_registry_get_conflict_count() : 0;
        if (conflicts > 0) {
            ImGui::SameLine();
            const std::string badge = std::to_string(conflicts) + (conflicts == 1 ? " Conflict" : " Conflicts");
            if (ImGui::Button(badge.c_str())) ImGui::OpenPopup("Override Conflicts");
            if (ImGui::BeginItemTooltip()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
                show_mod_conflicts(std::min(conflicts, 4), 4);
                ImGui::TextDisabled("Click to see all conflicts.");
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            if (ImGui::BeginPopup("Override Conflicts")) {
                const float width = ImGui::GetFontSize() * 40.0f;
                const float rows = ImGui::GetTextLineHeightWithSpacing() * 12.0f;
                if (ImGui::BeginChild("conflict_list", ImVec2(width, rows)))
                    show_mod_conflicts(conflicts, INT_MAX);
                ImGui::EndChild();
                ImGui::EndPopup();
            }
        }

        if (!notice.empty()) ImGui::TextWrapped("%s", notice.c_str());
        if (game_running) ImGui::TextDisabled("You can edit mods here after the game exits.");

        const int count = mods_ready ? mod_registry_get_count() : 0;
        if (mods_ready && count == 0)
            ImGui::TextWrapped("No mod.json folders found. Legacy flat ./mods/ overrides remain active.");

        int edit = -1, direction = 0;
        if (count && ImGui::BeginTable("mod_folders", 4, ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Enabled", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Mod", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Priority", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Load Order", ImGuiTableColumnFlags_WidthFixed, 110);
            ImGui::TableHeadersRow();
            for (int i = 0; i < count; ++i) {
                const ModRegistryInfo mod = mod_registry_get_info(i);
                ImGui::PushID(mod.id);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                bool enabled = mod.enabled != 0;
                ImGui::BeginDisabled(game_running);
                if (ImGui::Checkbox("##enabled", &enabled)) {
                    edit = i;
                    direction = 0;
                }
                ImGui::SetItemTooltip("%s %s", enabled ? "Disable" : "Enable", mod.name);
                ImGui::EndDisabled();

                ImGui::TableSetColumnIndex(1);
                ImGui::TextWrapped("%s", mod.name);
                if (ImGui::BeginItemTooltip()) {
                    ImGui::TextUnformatted(mod.id);
                    if (mod.version[0]) ImGui::Text("Version %s", mod.version);
                    if (mod.author[0]) ImGui::Text("By %s", mod.author);
                    if (mod.description[0]) {
                        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
                        ImGui::TextUnformatted(mod.description);
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndTooltip();
                }

                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d", mod.priority);
                ImGui::TableSetColumnIndex(3);
                ImGui::BeginDisabled(game_running || i == 0);
                if (ImGui::SmallButton("Up")) {
                    edit = i;
                    direction = -1;
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(game_running || i == count - 1);
                if (ImGui::SmallButton("Down")) {
                    edit = i;
                    direction = 1;
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (edit >= 0) {
            const bool saved = direction ? mod_registry_move(edit, direction) : mod_registry_toggle(edit);
            notice = saved ? "" : "Could not save mod preferences to mods_order.json.";
        }
    }
    ImGui::EndChild();
}

void show_launcher(SDL_Window *window, const std::string &dir) {
    const std::string ini = dir + "\\ff9_config.ini";
    const std::string exe = dir + "\\ff9.exe";
    // Source-tree runs use the same saves/ and mods/ as the documented CLI.
    std::string cwd = absolute_path(dir + "\\..\\..");
    if (!file_present(cwd + "\\port\\win32\\platform.c")) cwd = dir;

    Settings s = read_settings(ini);
    Settings baseline = s;
    s.data = select_game_data(dir, s.data);
    s.source = absolute_path(s.source);
    // Resolve the existing settings paths first. The registry then uses the game's working directory.
    const std::string mods_folder = cwd + "\\mods";
    std::string mod_notice;
    const bool mod_root_ready = SetCurrentDirectoryA(cwd.c_str()) != FALSE;
    if (!mod_root_ready)
        mod_notice = windows_error("Could not open the game working directory", GetLastError());
    bool mods_ready = mod_root_ready && mod_registry_init();
    if (mod_root_ready && !mods_ready) mod_notice = "Could not scan the mods folder.";

    RuntimeFiles files = check_runtime(dir, exe, s.data);
    ControllerList controllers = enumerate_controllers();
    BindingEditor bindings_editor;
    SetupJob setup;
    setup.mutex = SDL_CreateMutex();
    std::string message;
    if (!setup.mutex) message = "Could not initialize disc setup.";
    HANDLE game = nullptr;
    bool setup_started = false;
    bool open = true;

    while (open) {
        SDL_Event event;
        bool controllers_changed = false;
        while (SDL_PollEvent(&event)) {
            if (!capture_binding_event(bindings_editor, s.bindings, event))
                ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_JOYDEVICEADDED || event.type == SDL_JOYDEVICEREMOVED ||
                event.type == SDL_CONTROLLERDEVICEREMAPPED)
                controllers_changed = true;
            if (event.type == SDL_QUIT) {
                if (setup.thread) message = "Disc setup is still running. Close the launcher when it finishes.";
                else open = false;
            }
        }
        if (controllers_changed) controllers = enumerate_controllers();
        SetupSnapshot status;
        if (setup_started) {
            SDL_LockMutex(setup.mutex);
            status = setup.status;
            SDL_UnlockMutex(setup.mutex);
            if (setup.thread && status.done) {
                SDL_WaitThread(setup.thread, nullptr);
                setup.thread = nullptr;
                files = check_runtime(dir, exe, s.data);
                message = status.success ? "" : "Setup failed. Review the disc status and try again.";
            }
        }
        if (game && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(game, &code);
            CloseHandle(game);
            game = nullptr;
            refresh_hotkey_settings(s, baseline, read_settings(ini));
            if (mod_root_ready) {
                mods_ready = mod_registry_init();
                mod_notice = mods_ready ? "" : "Could not refresh mods after the game exited.";
            }
            message = code ? "ff9.exe exited with code " + std::to_string(code) + "." : "";
        }

        ImGui_ImplOpenGL2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->Pos);
        ImGui::SetNextWindowSize(ImGui::GetMainViewport()->Size);
        ImGui::Begin("FF9 Launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                          ImGuiWindowFlags_NoScrollWithMouse);

        const ImVec2 spacing = ImGui::GetStyle().ItemSpacing;
        constexpr float footer_height = 70.0f;
        auto pane_height = [&] { return ImGui::GetContentRegionAvail().y - footer_height - spacing.y; };

        if (ImGui::BeginTabBar("launcher_tabs")) {
            if (ImGui::BeginTabItem("Settings")) {
                const float height = pane_height();
                const float left_width = (ImGui::GetContentRegionAvail().x - spacing.x) * 0.47f;
                if (ImGui::BeginChild("game_settings", ImVec2(left_width, height), ImGuiChildFlags_Borders)) {
                    ImGui::SeparatorText("Disc Setup & Data");
                    ImGui::BeginDisabled(setup.thread != nullptr || game != nullptr);
                    bool changed = folder_row("Disc dumps", L"Choose the folder containing the NTSC-U disc dumps",
                                              window, s.source, message);
                    changed |= folder_row("Game data", L"Choose the FF9 game data folder", window, s.data, message);
                    if (changed) {
                        setup_started = false;
                        status = {};
                        files = check_runtime(dir, exe, s.data);
                        message.clear();
                    }

                    ImGui::BeginDisabled(s.source.empty() || !setup.mutex);
                    if (ImGui::Button("Verify and install discs")) {
                        setup.source = s.source;
                        setup.data = s.data;
                        setup.status = {};
                        setup.status.message = "Starting disc setup...";
                        status = setup.status;
                        setup.thread = SDL_CreateThread(run_setup, "FF9 disc setup", &setup);
                        setup_started = setup.thread != nullptr;
                        message = setup_started ? "" : std::string("Could not start disc setup. ") + SDL_GetError();
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (ImGui::Button("Refresh files")) files = check_runtime(dir, exe, s.data);
                    ImGui::SetItemTooltip("Refresh installed disc status");
                    ImGui::EndDisabled();
                    disc_table(files, status, setup_started);
                    if (setup.thread) {
                        float fraction = 0;
                        for (auto disc : status.disc)
                            if (disc == DISC_SETUP_READY) fraction += 0.25f;
                        if (status.current_disc) fraction += status.percent / 400.0f;
                        ImGui::ProgressBar(fraction, ImVec2(-1, 0));
                    }
                    ImGui::Spacing();
                    graphics(s);
                    ImGui::Spacing();
                    quick_launch(s);
                }
                ImGui::EndChild();

                ImGui::SameLine();
                if (ImGui::BeginChild("input_settings", ImVec2(0, height), ImGuiChildFlags_Borders)) {
                    controller_config(s, controllers);
                    ImGui::Spacing();
                    controls_and_keybindings(s, controllers, bindings_editor);
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Mods")) {
                bindings_editor.cancel();
                bindings_editor.notice.clear();
                mods_panel(pane_height(), mods_folder, mod_root_ready, game != nullptr, mods_ready, mod_notice);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        if (ImGui::BeginChild("launch_actions", ImVec2(0, footer_height), ImGuiChildFlags_Borders,
                             ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            constexpr float save_width = 126.0f;
            constexpr float play_width = 104.0f;
            const float status_width = ImGui::GetContentRegionAvail().x - save_width - play_width - spacing.x * 2;
            if (ImGui::BeginChild("launch_status", ImVec2(status_width, 0))) {
                if (!message.empty()) ImGui::TextWrapped("%s", message.c_str());
                if (!files.relocs)
                    ImGui::TextWrapped("psxrel.bin is required beside ff9.exe or in the game data folder.");
                if (!files.game) ImGui::TextWrapped("Place ff9.exe beside this launcher.");
                if (setup_started && !status.message.empty()) ImGui::TextWrapped("%s", status.message.c_str());
            }
            ImGui::EndChild();

            ImGui::SameLine();
            if (ImGui::Button("Save settings", ImVec2(save_width, 32))) {
                message = save_settings(dir, ini, s, baseline) ? "Settings saved." : "Could not write ff9_config.ini beside ff9.exe.";
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(setup.thread != nullptr || game != nullptr || !files.ready());
            if (ImGui::Button("Play", ImVec2(play_width, 32))) {
                files = check_runtime(dir, exe, s.data);
                if (!files.ready()) message = "The game files have changed. Check the disc and data paths.";
                else {
                    const bool saved = save_settings(dir, ini, s, baseline);
                    game = launch_game(exe, cwd, s, message);
                    if (game) message = saved ? "Game running." : "Game running. Could not save ff9_config.ini.";
                }
            }
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
        ImGui::End();

        ImGui::Render();
        int width, height;
        SDL_GL_GetDrawableSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.09f, 0.11f, 0.15f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
        SDL_Delay(8);
    }

    bindings_editor.cancel();
    if (game) CloseHandle(game);
    if (setup.mutex) SDL_DestroyMutex(setup.mutex);
}

} // namespace

int main() {
    SDL_SetMainReady();
    char module[MAX_PATH];
    DWORD length = GetModuleFileNameA(nullptr, module, sizeof(module));
    if (!length || length >= sizeof(module)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FF9 Launcher", "Cannot locate ff9_launcher.exe.", nullptr);
        return 1;
    }
    std::string dir(module, length);
    const auto slash = dir.find_last_of('\\');
    if (slash == std::string::npos) return 1;
    dir.resize(slash);
    if (dir.back() == ':') dir += '\\';

    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SDL_Window *window = nullptr;
    SDL_GLContext gl = nullptr;
    if (SDL_Init(SDL_INIT_VIDEO) == 0) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        window = SDL_CreateWindow("FF9 Launcher", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  1024, 680, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (window) gl = SDL_GL_CreateContext(window);
    }
    if (!gl) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FF9 Launcher", SDL_GetError(), window);
    } else {
        SDL_SetWindowMinimumSize(window, 820, 540);
        SDL_GL_SetSwapInterval(1);
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ImGui::StyleColorsDark();
        ImGuiStyle &style = ImGui::GetStyle();
        style.WindowPadding = ImVec2(14, 12);
        style.ItemSpacing = ImVec2(12, 9);
        style.FramePadding = ImVec2(9, 6);
        style.FrameRounding = 4;
        style.Colors[ImGuiCol_WindowBg] = ImVec4(0.09f, 0.11f, 0.15f, 1);
        style.Colors[ImGuiCol_ChildBg] = ImVec4(0.12f, 0.14f, 0.18f, 1);
        style.Colors[ImGuiCol_Button] = ImVec4(0.16f, 0.31f, 0.45f, 1);

        bool platform_ready = ImGui_ImplSDL2_InitForOpenGL(window, gl);
        bool renderer_ready = platform_ready && ImGui_ImplOpenGL2_Init();
        if (renderer_ready) {
            show_launcher(window, dir);
            ImGui_ImplOpenGL2_Shutdown();
        } else {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FF9 Launcher",
                                     "Could not initialize the Dear ImGui backends.", window);
        }
        if (platform_ready) ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        SDL_GL_DeleteContext(gl);
        if (!renderer_ready) gl = nullptr;
    }
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
    if (SUCCEEDED(com)) CoUninitialize();
    return gl ? 0 : 1;
}
