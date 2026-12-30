#include "gl_quickmenu.h"

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_sdl2.h"

#include <climits>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {
float applied_scale;
float applied_font_size;
float applied_font_density;

#ifdef _WIN32
bool load_system_font(ImFontAtlas &atlas, ImFontConfig config) {
    constexpr wchar_t suffix[] = L"\\Fonts\\segoeui.ttf";
    wchar_t path[MAX_PATH + SDL_arraysize(suffix)];
    const UINT length = GetWindowsDirectoryW(path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    SDL_memcpy(path + length, suffix, sizeof(suffix));

    char *utf8_path = SDL_iconv_wchar_utf8(path);
    if (!utf8_path) return false;
    size_t size = 0;
    void *data = SDL_LoadFile(utf8_path, &size);
    SDL_free(utf8_path);
    if (!data) return false;

    const bool usable = size > 100 && size <= INT_MAX;
    if (usable) {
        config.FontDataOwnedByAtlas = false;
        atlas.AddFontFromMemoryTTF(data, static_cast<int>(size), config.SizePixels, &config);
    }
    SDL_free(data);
    return usable && atlas.Build();
}
#endif

void update_scale(ImGuiIO &io, float scale, float font_pixels) {
    if (scale != applied_scale) {
        ImGuiStyle style;
        style.WindowPadding = ImVec2(16.0f, 12.0f);
        style.FramePadding = ImVec2(8.0f, 5.0f);
        style.ItemSpacing = ImVec2(8.0f, 7.0f);
        style.ScaleAllSizes(scale);
        ImGui::GetStyle() = style;
        applied_scale = scale;
    }

    // ImGui measures layout in window units and renders to the physical drawable.
    const float font_size = SDL_max(1.0f, SDL_roundf(font_pixels / io.DisplayFramebufferScale.y));
    const float density = font_pixels / font_size;
    if (font_size == applied_font_size && density == applied_font_density) return;

    ImGui_ImplOpenGL3_DestroyFontsTexture();
    io.Fonts->Clear();
    ImFontConfig config;
    config.SizePixels = font_size;
    config.RasterizerDensity = density;
#ifdef _WIN32
    if (!load_system_font(*io.Fonts, config)) {
        io.Fonts->Clear();
        io.Fonts->AddFontDefault(&config);
    }
#else
    io.Fonts->AddFontDefault(&config);
#endif
    applied_font_size = font_size;
    applied_font_density = density;
}

void shortcut_tooltip(const FF9Bindings &bindings, FF9Hotkey action) {
    char name[32];
    ff9_hotkey_name(bindings.hotkeys[action], name, sizeof(name));
    ImGui::SetItemTooltip("Keyboard shortcut: %s", name);
}

void graphics_tab(const GlQuickMenuState &state, const FF9Bindings &bindings, GlQuickMenuCommand &change,
                  float ui_scale) {
    auto combo = [&](FF9Hotkey action, const char *label, const char *items, int selected, const int *values) {
        const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
        const float label_width = ImGui::CalcTextSize(label).x + spacing;
        const float available = ImGui::GetContentRegionAvail().x;
        const bool stacked = available < label_width + 115.0f * ui_scale;

        ImGui::PushID(action);
        if (stacked) ImGui::TextUnformatted(label);
        ImGui::SetNextItemWidth(SDL_min(stacked ? available : available - label_width, 175.0f * ui_scale));
        if (ImGui::Combo("##value", &selected, items)) change = {action, values ? values[selected] : selected};
        shortcut_tooltip(bindings, action);
        if (!stacked) {
            ImGui::SameLine(0.0f, spacing);
            ImGui::TextUnformatted(label);
        }
        ImGui::PopID();
    };
    auto toggle = [&](FF9Hotkey action, const char *label) {
        bool on = state.graphics[action] != 0;
        if (ImGui::Checkbox(label, &on)) change = {action, on};
        shortcut_tooltip(bindings, action);
    };

    const int scale = state.graphics[KEY_SCALE];
    static constexpr int scales[] = {1, 2, 4};
    combo(KEY_SCALE, "Internal Resolution", "1x\0" "2x\0" "4x\0",
          scale == 4 ? 2 : scale == 2 ? 1 : 0, scales);
    combo(KEY_ASPECT, "Aspect Ratio", "4:3\0" "16:9 Hor+\0", state.graphics[KEY_ASPECT], nullptr);
    toggle(KEY_AUTHENTIC, "PS1 Authentic Mode");
    if (state.graphics[KEY_AUTHENTIC])
        ImGui::TextWrapped("Graphics changes to resolution, aspect ratio, interpolation, lights, and shader apply when Authentic Mode is off.");
    toggle(KEY_INTERP, "60 FPS Interpolation");
    toggle(KEY_LIGHTS, "Dynamic Lights & Emissives");
    combo(KEY_SHADER, "Post-Processing Shader", "Off\0Warm bloom\0Cool mist\0", state.graphics[KEY_SHADER], nullptr);
    toggle(KEY_FPS, "FPS Overlay");
    combo(KEY_BACKEND, "Renderer Backend", "SoftGPU\0OpenGL\0", state.graphics[KEY_BACKEND], nullptr);
    if (bindings.hotkeys[KEY_BACKEND].key != SDL_SCANCODE_UNKNOWN) {
        char backend_key[32];
        ff9_hotkey_name(bindings.hotkeys[KEY_BACKEND], backend_key, sizeof(backend_key));
        ImGui::TextWrapped("SoftGPU closes the Quick Menu. Use %s to return to OpenGL.", backend_key);
    } else {
        ImGui::TextWrapped("SoftGPU closes the Quick Menu. Select OpenGL in the launcher to use it again.");
    }
}

void actions_tab(const GlQuickMenuState &state, const FF9Bindings &bindings, GlQuickMenuCommand &change,
                 float ui_scale) {
    auto button = [&](FF9Hotkey action, const char *label) {
        char name[32];
        ff9_hotkey_name(bindings.hotkeys[action], name, sizeof(name));
        char details[48];
        SDL_snprintf(details, sizeof(details), "%s%s", name,
                     action == KEY_DUMP_TEXTURES ? (state.dumping_textures ? "  On" : "  Off") : "");
        const float available = ImGui::GetContentRegionAvail().x;
        const float width = SDL_min(195.0f * ui_scale, available);
        if (ImGui::Button(label, ImVec2(width, 0.0f))) change = {action, 0};
        if (width + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(details).x <= available)
            ImGui::SameLine();
        ImGui::TextDisabled("%s", details);
    };
    button(KEY_DUMP_TEXTURES, "Toggle Texture Dump");
    button(KEY_SCREENSHOT, "Take Screenshot");
    button(KEY_FULLSCREEN, "Toggle Fullscreen");
    button(KEY_WARP, "Warp to World Map");
}

void status_bar(const GlQuickMenuState &state, float fps) {
    ImGui::Separator();
    char timing[96], counters[64];
    SDL_snprintf(timing, sizeof(timing), "%.0f FPS  |  Audio %.0f ms", fps, state.queued_audio_ms);
    SDL_snprintf(counters, sizeof(counters), "%u underruns / %u resets", state.underruns, state.queue_resets);
    const float status_width = ImGui::CalcTextSize(timing).x + ImGui::CalcTextSize("  |  ").x +
                               ImGui::CalcTextSize(counters).x;
    if (status_width <= ImGui::GetContentRegionAvail().x)
        ImGui::Text("%s  |  %s", timing, counters);
    else {
        ImGui::TextWrapped("%s", timing);
        ImGui::TextWrapped("%s", counters);
    }
    if (state.field_id >= 0)
        ImGui::Text("Scene: Field (fieldId %d)", state.field_id);
    else {
        switch (state.scene_mode) {
        case 0: ImGui::TextUnformatted("Scene: Title"); break;
        case 1: ImGui::TextUnformatted("Scene: Field"); break;
        case 2: ImGui::TextUnformatted("Scene: Battle"); break;
        case 3: ImGui::TextUnformatted("Scene: World Map"); break;
        default: ImGui::Text("Scene Mode: %d", state.scene_mode); break;
        }
    }
}
} // namespace

int gl_quickmenu_open(SDL_Window *window) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    if (ImGui_ImplSDL2_InitForOpenGL(window, SDL_GL_GetCurrentContext()) && ImGui_ImplOpenGL3_Init("#version 330 core")) {
        ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual);
        applied_scale = applied_font_size = applied_font_density = 0.0f;
        return 1;
    }
    gl_quickmenu_close();
    return 0;
}

void gl_quickmenu_close(void) {
    if (!ImGui::GetCurrentContext()) return;
    ImGuiIO &io = ImGui::GetIO();
    if (io.BackendRendererUserData) ImGui_ImplOpenGL3_Shutdown();
    if (io.BackendPlatformUserData) {
        SDL_CaptureMouse(SDL_FALSE);
        ImGui_ImplSDL2_Shutdown();
    }
    ImGui::DestroyContext();
}

void gl_quickmenu_process_event(const SDL_Event *event) {
    ImGui_ImplSDL2_ProcessEvent(event);
}

GlQuickMenuCommand gl_quickmenu_draw(const GlQuickMenuState *state, const FF9Bindings *bindings) {
    GlQuickMenuCommand change = {FF9_HOTKEY_COUNT, 0};
    ImGui_ImplSDL2_NewFrame();
    ImGuiIO &io = ImGui::GetIO();
    const float framebuffer_scale = io.DisplayFramebufferScale.y;
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f || framebuffer_scale <= 0.0f) return change;

    const float drawable_scale = SDL_clamp(io.DisplaySize.y * framebuffer_scale / 720.0f, 1.0f, 2.0f);
    const float ui_scale = drawable_scale / framebuffer_scale;
    update_scale(io, ui_scale, SDL_roundf(15.0f * drawable_scale));
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float margin = SDL_min(12.0f * ui_scale, SDL_min(viewport->WorkSize.x, viewport->WorkSize.y) * 0.05f);
    const float width = SDL_min(520.0f * ui_scale, viewport->WorkSize.x - 2.0f * margin);
    const float max_height = viewport->WorkSize.y - 2.0f * margin;
    // A stable wrapping width lets the height auto-fit independently on each tab.
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, max_height));
    bool open = true;
    if (ImGui::Begin("Quick Menu", &open, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::BeginTabBar("Quick Menu Tabs")) {
            if (ImGui::BeginTabItem("Graphics")) {
                graphics_tab(*state, *bindings, change, ui_scale);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Actions")) {
                actions_tab(*state, *bindings, change, ui_scale);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        status_bar(*state, io.Framerate);
    }
    ImGui::End();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return open ? change : GlQuickMenuCommand{KEY_QUICK_MENU, 0};
}
