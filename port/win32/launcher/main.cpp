/* Native front end for the Win32 port. The game remains a separate process. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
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
#include <deque>
#include <vector>

#include "../controller_config.h"
#include "../mod_registry.h"
#include "../../../tools/ff9_asset_importer.h"
#include "../disc_setup.h"
#include "imgui.h"
#include "backends/imgui_impl_opengl2.h"
#include "backends/imgui_impl_sdl2.h"

// The launcher target has one application translation unit. Compile the same
// binding implementation that the game target picks up as a standalone C file.
#include "../bindings.c"

// The mod registry shares the game's logging API.
extern "C" void port_log(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
}

namespace {

enum Scenario { Title, Field, Battle, World };

struct Settings {
    std::string source;
    std::string data;
    int authentic = 0;
    int hd_ui_enabled = 1;
    int scale = 2;
    int wide = 1;
    int opengl = 1;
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
    int pad_index = FF9_PAD_AUTO;
    int deadzone = FF9_DEADZONE_DEFAULT;
    int stick_dpad = 1;
    std::string steam_dir;
    int import_moguri = 0;
    int import_bgs = 1;
    int import_audio = 1;
    int import_models = 1;
    int import_battlebg = 1;
    int import_worldmap = 1;
    int import_ui = 1;
    int import_moguri_overlay = -1;
    int import_auto_enable = 1;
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

bool directory_present(const std::string &path) {
    const DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::string select_game_root(const std::string &exe_dir) {
    // A build/win32 launcher shares the checkout's mods and saves with the CLI.
    const std::string root = absolute_path(exe_dir + "\\..\\..");
    if (root.empty()) return exe_dir;
    if (file_present(root + "\\port\\win32\\platform.c")) return root;

    if (directory_present(exe_dir + "\\mods") &&
        (disc_image_present(exe_dir + "\\disks\\us", 1) || disc_image_present(exe_dir + "\\data", 1)))
        return exe_dir;

    if (directory_present(root + "\\mods") && disc_image_present(root + "\\disks\\us", 1))
        return root;
    return exe_dir;
}

std::string select_game_data(const std::string &exe_dir, const std::string &cwd,
                             const std::string &saved_data) {
    if (!saved_data.empty()) {
        const bool rooted = saved_data[0] == '\\' || saved_data[0] == '/' ||
                            (saved_data.size() > 1 && saved_data[1] == ':');
        const std::string path = rooted ? saved_data : cwd + "\\" + saved_data;
        const std::string full = absolute_path(path);
        if (!rooted && cwd != exe_dir && !directory_present(full)) {
            const std::string beside_exe = absolute_path(exe_dir + "\\" + saved_data);
            if (directory_present(beside_exe)) return beside_exe;
        }
        return full.empty() ? path : full;
    }

    for (const auto &candidate : {exe_dir + "\\data", cwd + "\\data"}) {
        if (disc_image_present(candidate, 1) && disc_image_present(candidate, 2) &&
            disc_image_present(candidate, 3) && disc_image_present(candidate, 4))
            return candidate;
    }
    return cwd + "\\disks\\us";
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
    s.hd_ui_enabled = number("hd_ui_enabled", s.hd_ui_enabled, 0, 1);
    s.scale = number("scale", s.scale, 1, 4);
    if (s.scale == 3) s.scale = 2;
    s.wide = number("widescreen", s.wide, 0, 1);
    s.opengl = number("opengl", s.opengl, 0, 1);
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
    s.pad_index = number("pad_index", s.pad_index, FF9_PAD_AUTO, INT_MAX);
    s.deadzone = number("deadzone", s.deadzone, FF9_DEADZONE_MIN, FF9_DEADZONE_MAX);
    s.stick_dpad = number("stick_dpad", s.stick_dpad, 0, 1);
    s.steam_dir = read("steam_dir", "");
    s.import_moguri = number("import_moguri", s.import_moguri, 0, 1);
    s.import_bgs = number("import_bgs", s.import_bgs, 0, 1);
    s.import_audio = number("import_audio", s.import_audio, 0, 1);
    s.import_models = number("import_models", s.import_models, 0, 1);
    s.import_battlebg = number("import_battlebg", s.import_battlebg, 0, 1);
    s.import_worldmap = number("import_worldmap", s.import_worldmap, 0, 1);
    s.import_ui = number("import_ui", s.import_ui, 0, 1);
    s.import_moguri_overlay = number("import_moguri_overlay", s.import_moguri_overlay, -1, 1);
    s.import_auto_enable = number("import_auto_enable", s.import_auto_enable, 0, 1);
    return s;
}

bool save_settings(const std::string &dir, const std::string &ini, const Settings &s) {
    char temp[MAX_PATH];
    if (!GetTempFileNameA(dir.c_str(), "cfg", 0, temp)) return false;
    FILE *file = std::fopen(temp, "wb");
    bool ok = false;
    if (file) {
        ok = std::fprintf(file,
            "[launcher]\r\nsource=%s\r\ndata_dir=%s\r\nauthentic=%d\r\nscale=%d\r\nwidescreen=%d\r\n"
            "opengl=%d\r\noverrides=%d\r\nmodels=%d\r\nhd_ui_enabled=%d\r\nscenario=%d\r\nfield=%d\r\nbattle=%d\r\n"
            "disc=%d\r\nworld_pos=%d\r\nworld_x=%d\r\nworld_y=%d\r\nno_movie=%d\r\n"
            "show_fps=%d\r\npad_index=%d\r\ndeadzone=%d\r\nstick_dpad=%d\r\n"
            "steam_dir=%s\r\nimport_moguri=%d\r\nimport_bgs=%d\r\nimport_audio=%d\r\n"
            "import_models=%d\r\nimport_battlebg=%d\r\nimport_worldmap=%d\r\nimport_ui=%d\r\n"
            "import_moguri_overlay=%d\r\nimport_auto_enable=%d\r\n",
            s.source.c_str(), s.data.c_str(), s.authentic, s.scale, s.wide, s.opengl,
            s.overrides, s.models, s.hd_ui_enabled, s.scenario, s.field, s.battle, s.disc, s.world_pos,
            s.world_x, s.world_y, s.no_movie, s.show_fps, s.pad_index, s.deadzone, s.stick_dpad,
            s.steam_dir.c_str(), s.import_moguri, s.import_bgs, s.import_audio,
            s.import_models, s.import_battlebg, s.import_worldmap, s.import_ui,
            s.import_moguri_overlay, s.import_auto_enable) >= 0;
        if (ok) ok = ff9_write_bindings(file, &s.bindings) != 0;
        ok = std::fclose(file) == 0 && ok;
    }
    if (ok && MoveFileExA(temp, ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileA(temp);
    return false;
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
    command += (s.opengl && s.wide) ? " --aspect 16:9" : " --aspect 4:3";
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
    checkbox("Texture and background overrides", overrides);
    checkbox(".glb model replacements", models);
    ImGui::EndDisabled();
    if (!locked) {
        s.overrides = overrides;
        s.models = models;
    }
    if (inline_fps) ImGui::SameLine();
    checkbox("Show FPS overlay", s.show_fps);
    int ui_style = locked ? 0 : s.hd_ui_enabled;
    ImGui::BeginDisabled(locked);
    ImGui::SetNextItemWidth(180);
    if (ImGui::Combo("UI Sprite Style", &ui_style, "Original PS1 1x UI\0HD UI Sprites\0"))
        s.hd_ui_enabled = ui_style;
    ImGui::EndDisabled();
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

struct LauncherWorkingDirGuard {
    char prev[MAX_PATH] = {};
    bool changed = false;
    explicit LauncherWorkingDirGuard(const std::string &cwd) {
        if (!cwd.empty() && GetCurrentDirectoryA(sizeof(prev), prev))
            changed = SetCurrentDirectoryA(cwd.c_str()) != 0;
    }
    ~LauncherWorkingDirGuard() {
        if (changed) SetCurrentDirectoryA(prev);
    }
};

struct ImportSnapshot {
    FF9ImportProgress progress = {};
    std::deque<std::string> logs;
    bool running = false;
    bool done = false;
    bool success = false;
};

struct ImportJob {
    std::string streaming_dir;
    std::string ps1_data_dir;
    std::string out_mod_dir;
    std::string mod_id;
    std::string filter;
    int is_moguri = 0;
    int import_bgs = 1;
    int import_audio = 1;
    int import_models = 1;
    int import_battlebg = 1;
    int import_worldmap = 1;
    int import_ui = 1;
    int moguri_overlay_only = 0;
    int auto_enable = 1;
    volatile int cancel_requested = 0;
    SDL_mutex *mutex = nullptr;
    SDL_Thread *thread = nullptr;
    ImportSnapshot snapshot;
};

void importer_progress_cb(void *user, const FF9ImportProgress *prog, const char *log_line) {
    auto &job = *static_cast<ImportJob *>(user);
    SDL_LockMutex(job.mutex);
    if (prog) job.snapshot.progress = *prog;
    if (log_line && *log_line) {
        job.snapshot.logs.emplace_back(log_line);
        while (job.snapshot.logs.size() > 250)
            job.snapshot.logs.pop_front();
    }
    SDL_UnlockMutex(job.mutex);
}

int run_importer_thread(void *user) {
    auto &job = *static_cast<ImportJob *>(user);
    FF9ImportOptions opts = {};
    opts.streaming_assets_dir = job.streaming_dir.c_str();
    opts.ps1_data_dir         = job.ps1_data_dir.c_str();
    opts.out_mod_dir          = job.out_mod_dir.c_str();
    opts.mod_id               = job.mod_id.c_str();
    opts.filter_substr        = job.filter.c_str();
    opts.is_moguri            = job.is_moguri;
    opts.import_backgrounds   = job.import_bgs;
    opts.import_audio         = job.import_audio;
    opts.import_models        = job.import_models;
    opts.import_battlebg      = job.import_battlebg;
    opts.import_worldmap      = job.import_worldmap;
    opts.import_ui            = job.import_ui;
    opts.moguri_overlay_only  = job.moguri_overlay_only;
    opts.loose_layers         = 0;
    opts.camera               = -1;
    opts.cancel_requested     = &job.cancel_requested;

    FF9ImportProgress final_stats = {};
    int ok = ff9_importer_run(&opts, importer_progress_cb, &job, &final_stats);
    SDL_LockMutex(job.mutex);
    job.snapshot.progress = final_stats;
    job.snapshot.success = (ok != 0);
    job.snapshot.running = false;
    job.snapshot.done = true;
    SDL_UnlockMutex(job.mutex);
    return 0;
}

void ensure_imported_mod_enabled(const std::string &cwd, const std::string &mod_id,
                                 bool also_enable_steam) {
    LauncherWorkingDirGuard guard(cwd);
    mod_registry_reload();
    const int count = mod_registry_get_count();
    for (int i = 0; i < count; ++i) {
        ModRegistryInfo info = mod_registry_get_info(i);
        const bool want = (mod_id == info.id) ||
                          (also_enable_steam && std::string("steam_imported") == info.id);
        if (want && !info.enabled) mod_registry_toggle(i);
    }
}

void mods_tab_panel(const std::string &cwd, bool busy, std::string &message) {
    ImGui::SeparatorText("Installed Mods");
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Refresh Mods")) {
        LauncherWorkingDirGuard guard(cwd);
        mod_registry_reload();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Mods load from %s\\mods in priority and load-order sequence.", utf8(cwd).c_str());
    ImGui::PopStyleColor();

    for (int i = 0; i < MOD_PACK_COUNT; ++i) {
        const auto profile = static_cast<ModPackProfile>(i);
        if (i > 0) ImGui::SameLine();
        ImGui::BeginDisabled(busy || !mod_registry_pack_available(profile));
        if (ImGui::Button(mod_registry_pack_name(profile))) {
            LauncherWorkingDirGuard guard(cwd);
            message = mod_registry_set_pack(profile)
                ? std::string(mod_registry_pack_name(profile)) + " selected."
                : "Could not update the asset pack selection.";
        }
        ImGui::EndDisabled();
    }

    const int count = mod_registry_get_count();
    const int conflicts = mod_registry_get_conflict_count();
    if (conflicts > 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f));
        ImGui::Text("%d asset path conflict(s) detected across enabled mods (higher priority wins).", conflicts);
        ImGui::PopStyleColor();
    }

    if (count <= 0) {
        ImGui::Spacing();
        ImGui::TextWrapped("No mods found in %s\\mods yet. Use the Asset Importer tab to import HD backgrounds and audio from Steam or Moguri Mod.",
                           utf8(cwd).c_str());
        return;
    }

    if (ImGui::BeginChild("mods_table_scroll", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        if (ImGui::BeginTable("mods_list", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
            ImGui::TableSetupColumn("Enabled", ImGuiTableColumnFlags_WidthFixed, 66);
            ImGui::TableSetupColumn("Mod Name", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 170);
            ImGui::TableSetupColumn("Priority", ImGuiTableColumnFlags_WidthFixed, 68);
            ImGui::TableSetupColumn("Order", ImGuiTableColumnFlags_WidthFixed, 92);
            ImGui::TableHeadersRow();

            for (int i = 0; i < count; ++i) {
                ModRegistryInfo info = mod_registry_get_info(i);
                if (!info.id[0]) continue;
                ImGui::PushID(i);
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                bool en = info.enabled != 0;
                ImGui::BeginDisabled(busy);
                if (ImGui::Checkbox("##mod_en", &en)) {
                    LauncherWorkingDirGuard guard(cwd);
                    mod_registry_toggle(i);
                }
                ImGui::EndDisabled();

                ImGui::TableSetColumnIndex(1);
                ImGui::TextWrapped("%s", info.name[0] ? info.name : info.id);
                if (info.description[0]) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    ImGui::TextWrapped("%s", info.description);
                    ImGui::PopStyleColor();
                }

                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(info.id);

                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%d", info.priority);

                ImGui::TableSetColumnIndex(4);
                ImGui::BeginDisabled(busy || i == 0);
                if (ImGui::SmallButton("Up")) {
                    LauncherWorkingDirGuard guard(cwd);
                    mod_registry_move(i, -1);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(busy || i + 1 >= count);
                if (ImGui::SmallButton("Down")) {
                    LauncherWorkingDirGuard guard(cwd);
                    mod_registry_move(i, 1);
                }
                ImGui::EndDisabled();

                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
}

void asset_importer_panel(SDL_Window *window, const std::string &cwd, Settings &s,
                          FF9DetectedInstall &detected, ImportJob &job, const ImportSnapshot &snap,
                          char filter_buf[128], bool other_busy, std::string &message) {
    const bool importing = job.thread != nullptr;
    const ImGuiStyle &style = ImGui::GetStyle();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = ImGui::GetContentRegionAvail().y;
    const float left_w = (avail_w - style.ItemSpacing.x) * 0.48f;

    if (ImGui::BeginChild("importer_config", ImVec2(left_w, avail_h), ImGuiChildFlags_Borders)) {
        ImGui::SeparatorText("Steam Installation Directory");
        ImGui::BeginDisabled(importing || other_busy);

        bool dir_changed = folder_row("Steam or FF9 Folder",
                                      L"Select your Steam folder or FINAL FANTASY IX installation folder",
                                      window, s.steam_dir, message);
        if (ImGui::Button("Auto-Detect Steam")) {
            FF9DetectedInstall auto_det = {};
            if (ff9_importer_autodetect_steam(&auto_det)) {
                detected = auto_det;
                s.steam_dir = auto_det.game_dir;
                if (detected.has_moguri) s.import_moguri = 1;
                message = "Detected Final Fantasy IX installation.";
            } else {
                message = "Could not auto-detect Steam Final Fantasy IX. Use Browse to pick your folder.";
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Re-Scan Folder") || dir_changed) {
            const std::string utf8_dir = utf8(s.steam_dir);
            if (ff9_importer_detect_install(utf8_dir.c_str(), &detected)) {
                if (!detected.has_moguri) s.import_moguri = 0;
                message.clear();
            } else if (!s.steam_dir.empty()) {
                message = "No p0data*.bin archives found under that folder.";
            }
        }

        ImGui::Spacing();
        if (detected.valid) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.90f, 0.55f, 1.0f));
            ImGui::TextWrapped("Detected Install: %s (%u archives)",
                               detected.game_dir, detected.steam_bundle_count);
            ImGui::PopStyleColor();
            if (detected.has_moguri) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.82f, 1.0f, 1.0f));
                ImGui::TextWrapped("Moguri Mod 4x assets available (%s)", detected.moguri_streaming_dir);
                ImGui::PopStyleColor();
            }
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("Select your main Steam folder (e.g. C:\\Program Files (x86)\\Steam) or your FINAL FANTASY IX game directory.");
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Asset Source & Categories");
        ImGui::BeginDisabled(!detected.has_moguri);
        ImGui::RadioButton("Steam / GOG HD (2x)", &s.import_moguri, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Moguri Mod (4x)", &s.import_moguri, 1);
        ImGui::EndDisabled();
        if (!detected.has_moguri) s.import_moguri = 0;

        checkbox("Field Backgrounds (HD Layered Atlases)", s.import_bgs);
        checkbox("Music & Audio (Looping OGG)", s.import_audio);
        checkbox("3D Models & Weapons (512px Sheets)", s.import_models);
        checkbox("Battle Arenas (HD Stage Pages)", s.import_battlebg);
        checkbox("World Map (Terrain Atlas & Animated Water)", s.import_worldmap);
        checkbox("UI Portraits & Icons", s.import_ui);
        int overlay_only = 0;
        if (s.import_moguri) {
            const DWORD steam_pack = GetFileAttributesA((cwd + "\\mods\\steam_imported").c_str());
            const int default_overlay = steam_pack != INVALID_FILE_ATTRIBUTES && (steam_pack & FILE_ATTRIBUTE_DIRECTORY);
            overlay_only = s.import_moguri_overlay < 0 ? default_overlay : s.import_moguri_overlay;
            const int previous_overlay = overlay_only;
            checkbox("Overlay Mode (Layer Over Base Steam HD)", overlay_only);
            if (overlay_only) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("Missing base Steam categories are backfilled automatically into mods/steam_imported.");
                ImGui::PopStyleColor();
            }
            if (overlay_only != previous_overlay) s.import_moguri_overlay = overlay_only;
        }
        checkbox("Enable Imported Mod Automatically", s.import_auto_enable);

        if (ImGui::CollapsingHeader("Advanced Filter")) {
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##import_filter", "Optional substring (e.g. fbg_n01_alxt_map026 or music049)",
                                     filter_buf, 128);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("Leave blank to import all selected assets.");
            ImGui::PopStyleColor();
        }

        const char *target_mod_id = s.import_moguri ? "moguri_imported" : "steam_imported";
        const std::string target_dir = cwd + "\\mods\\" + target_mod_id;
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("Target folder: %s", utf8(target_dir).c_str());
        ImGui::PopStyleColor();

        ImGui::Spacing();
        const bool nothing_selected = !s.import_bgs && !s.import_audio &&
                                      !s.import_models && !s.import_battlebg && !s.import_worldmap && !s.import_ui;
        ImGui::BeginDisabled(!detected.valid || nothing_selected || !job.mutex);
        if (ImGui::Button("Start Import", ImVec2(140, 32))) {
            job.is_moguri = (detected.has_moguri && s.import_moguri) ? 1 : 0;
            job.streaming_dir = (job.is_moguri && detected.moguri_streaming_dir[0])
                ? detected.moguri_streaming_dir : detected.streaming_dir;
            job.mod_id = job.is_moguri ? "moguri_imported" : "steam_imported";
            job.out_mod_dir = utf8(cwd) + "/mods/" + job.mod_id;
            job.ps1_data_dir = utf8(s.data);
            job.filter = filter_buf;
            job.import_bgs = s.import_bgs;
            job.import_audio = s.import_audio;
            job.import_models = s.import_models;
            job.import_battlebg = s.import_battlebg;
            job.import_worldmap = s.import_worldmap;
            job.import_ui = s.import_ui;
            job.moguri_overlay_only = overlay_only;
            job.auto_enable = s.import_auto_enable;
            job.cancel_requested = 0;

            SDL_LockMutex(job.mutex);
            job.snapshot = {};
            job.snapshot.running = true;
            SDL_UnlockMutex(job.mutex);

            job.thread = SDL_CreateThread(run_importer_thread, "FF9 asset importer", &job);
            if (!job.thread) {
                job.snapshot.running = false;
                message = std::string("Could not start asset importer thread. ") + SDL_GetError();
            } else {
                message = "Asset import started.";
            }
        }
        ImGui::EndDisabled();

        ImGui::EndDisabled(); /* importing || other_busy */

        if (importing) {
            ImGui::SameLine();
            if (ImGui::Button("Cancel Import", ImVec2(130, 32))) {
                job.cancel_requested = 1;
                message = "Cancelling import...";
            }
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();
    if (ImGui::BeginChild("importer_status", ImVec2(0, avail_h), ImGuiChildFlags_Borders)) {
        ImGui::SeparatorText("Import Progress");

        const auto &p = snap.progress;
        float bundle_frac = p.bundle_count ? static_cast<float>(p.bundle_index) / static_cast<float>(p.bundle_count) : 0.0f;
        if (snap.done && snap.success) bundle_frac = 1.0f;
        char bundle_overlay[128];
        std::snprintf(bundle_overlay, sizeof(bundle_overlay),
                      p.bundle_count ? "Archive %u / %u (%s)" : "Idle",
                      p.bundle_index, p.bundle_count, p.current_bundle[0] ? p.current_bundle : "-");
        ImGui::ProgressBar(bundle_frac, ImVec2(-1, 0), bundle_overlay);

        float obj_frac = p.object_count ? static_cast<float>(p.object_index) / static_cast<float>(p.object_count) : 0.0f;
        if (snap.done && snap.success) obj_frac = 1.0f;
        char obj_overlay[160];
        std::snprintf(obj_overlay, sizeof(obj_overlay),
                      p.object_count ? "Object %u / %u  %s" : "Waiting...",
                      p.object_index, p.object_count, p.current_item);
        ImGui::ProgressBar(obj_frac, ImVec2(-1, 0), obj_overlay);

        ImGui::Spacing();
        ImGui::Text("Field Cameras Sliced: %u   |   OGG Tracks: %u   |   Textures: %u   |   Failed: %u",
                    p.fields_ok, p.ogg_ok, p.tex_ok, p.fields_failed);

        ImGui::Spacing();
        ImGui::SeparatorText("Activity Log");
        if (ImGui::BeginChild("importer_log_box", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
            for (const auto &line : snap.logs)
                ImGui::TextUnformatted(line.c_str());
            if (snap.running && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 24.0f)
                ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
}

void show_launcher(SDL_Window *window, const std::string &dir) {
    const std::string ini = dir + "\\ff9_config.ini";
    const std::string exe = dir + "\\ff9.exe";
    const std::string cwd = select_game_root(dir);

    Settings s = read_settings(ini);
    s.data = select_game_data(dir, cwd, s.data);
    s.source = absolute_path(s.source);
    if (!s.steam_dir.empty()) s.steam_dir = absolute_path(s.steam_dir);
    {
        LauncherWorkingDirGuard guard(cwd);
        mod_registry_init();
    }
    FF9DetectedInstall detected_steam = {};
    if (!s.steam_dir.empty()) {
        const std::string u8 = utf8(s.steam_dir);
        ff9_importer_detect_install(u8.c_str(), &detected_steam);
    } else if (ff9_importer_autodetect_steam(&detected_steam)) {
        s.steam_dir = detected_steam.game_dir;
        if (detected_steam.has_moguri) s.import_moguri = 1;
    }

    RuntimeFiles files = check_runtime(dir, exe, s.data);
    ControllerList controllers = enumerate_controllers();
    BindingEditor bindings_editor;
    SetupJob setup;
    setup.mutex = SDL_CreateMutex();
    ImportJob importer;
    importer.mutex = SDL_CreateMutex();
    char import_filter_buf[128] = {};
    std::string message;
    if (!setup.mutex) message = "Could not initialize disc setup.";
    else if (!importer.mutex) message = "Could not initialize asset importer.";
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
                else if (importer.thread) message = "Asset import is still running. Cancel or wait for it to finish.";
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
        ImportSnapshot import_snap;
        if (importer.mutex) {
            SDL_LockMutex(importer.mutex);
            import_snap = importer.snapshot;
            SDL_UnlockMutex(importer.mutex);
            if (importer.thread && import_snap.done) {
                SDL_WaitThread(importer.thread, nullptr);
                importer.thread = nullptr;
                if (import_snap.progress.cancelled) {
                    message = "Asset import cancelled.";
                } else if (import_snap.success) {
                    if (importer.auto_enable) {
                        const bool enable_steam = importer.is_moguri && importer.moguri_overlay_only;
                        ensure_imported_mod_enabled(cwd, importer.mod_id, enable_steam);
                        s.overrides = 1;
                    } else {
                        LauncherWorkingDirGuard guard(cwd);
                        mod_registry_reload();
                    }
                    save_settings(dir, ini, s);
                    message = "Imported HD assets into mods\\" + importer.mod_id + ".";
                } else {
                    LauncherWorkingDirGuard guard(cwd);
                    mod_registry_reload();
                    message = "Import finished with warnings or errors. Check the activity log.";
                }
            }
        }
        if (game && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(game, &code);
            CloseHandle(game);
            game = nullptr;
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

        const ImVec2 available = ImGui::GetContentRegionAvail();
        const ImVec2 spacing = ImGui::GetStyle().ItemSpacing;
        constexpr float footer_height = 70.0f;
        const float body_height = available.y - footer_height - spacing.y;

        if (ImGui::BeginChild("launcher_body", ImVec2(0, body_height), 0,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            if (ImGui::BeginTabBar("launcher_main_tabs")) {
                if (ImGui::BeginTabItem("Game & Controls")) {
                    const ImVec2 tab_avail = ImGui::GetContentRegionAvail();
                    const float pane_height = tab_avail.y;
                    const float left_width = (tab_avail.x - spacing.x) * 0.47f;

                    if (ImGui::BeginChild("game_settings", ImVec2(left_width, pane_height), ImGuiChildFlags_Borders)) {
                        ImGui::SeparatorText("Disc Setup & Data");
                        ImGui::BeginDisabled(setup.thread != nullptr || importer.thread != nullptr || game != nullptr);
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
                    if (ImGui::BeginChild("input_settings", ImVec2(0, pane_height), ImGuiChildFlags_Borders)) {
                        controller_config(s, controllers);
                        ImGui::Spacing();
                        controls_and_keybindings(s, controllers, bindings_editor);
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Mods")) {
                    bindings_editor.cancel();
                    if ( ImGui::BeginChild("mods_tab_child", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
                        mods_tab_panel(cwd, setup.thread != nullptr || importer.thread != nullptr, message);
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Asset Importer")) {
                    bindings_editor.cancel();
                    asset_importer_panel(window, cwd, s, detected_steam, importer, import_snap,
                                         import_filter_buf, setup.thread != nullptr || game != nullptr, message);
                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();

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
                message = save_settings(dir, ini, s) ? "Settings saved." : "Could not write ff9_config.ini beside ff9.exe.";
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(setup.thread != nullptr || importer.thread != nullptr || game != nullptr || !files.ready());
            if (ImGui::Button("Play", ImVec2(play_width, 32))) {
                files = check_runtime(dir, exe, s.data);
                if (!files.ready()) message = "The game files have changed. Check the disc and data paths.";
                else {
                    const bool saved = save_settings(dir, ini, s);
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
    if (importer.thread) {
        importer.cancel_requested = 1;
        SDL_WaitThread(importer.thread, nullptr);
    }
    if (importer.mutex) SDL_DestroyMutex(importer.mutex);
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
