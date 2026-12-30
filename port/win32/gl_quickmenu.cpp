#include "gl_quickmenu.h"

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_sdl2.h"

namespace {
float font_density;

void shortcut_tooltip(const FF9Bindings &bindings, FF9Hotkey action) {
    char name[32];
    ff9_hotkey_name(bindings.hotkeys[action], name, sizeof(name));
    ImGui::SetItemTooltip("Keyboard shortcut: %s", name);
}

void graphics_tab(const GlQuickMenuState &state, const FF9Bindings &bindings, GlQuickMenuCommand &change) {
    auto combo = [&](FF9Hotkey action, const char *label, const char *items, int selected, const int *values) {
        ImGui::SetNextItemWidth(145.0f);
        if (ImGui::Combo(label, &selected, items)) change = {action, values ? values[selected] : selected};
        shortcut_tooltip(bindings, action);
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

void actions_tab(const GlQuickMenuState &state, const FF9Bindings &bindings, GlQuickMenuCommand &change) {
    auto button = [&](FF9Hotkey action, const char *label) {
        if (ImGui::Button(label, ImVec2(180.0f, 0.0f))) change = {action, 0};
        char name[32];
        ff9_hotkey_name(bindings.hotkeys[action], name, sizeof(name));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", name);
    };
    button(KEY_DUMP_TEXTURES, "Toggle Texture Dump");
    ImGui::SameLine();
    ImGui::TextUnformatted(state.dumping_textures ? "On" : "Off");
    button(KEY_SCREENSHOT, "Take Screenshot");
    button(KEY_FULLSCREEN, "Toggle Fullscreen");
    button(KEY_WARP, "Warp to World Map");
}

void status_bar(const GlQuickMenuState &state, float fps) {
    ImGui::Separator();
    ImGui::Text("%.0f FPS  |  Audio %.0f ms  |  %u underruns / %u resets",
                fps, state.queued_audio_ms, state.underruns, state.queue_resets);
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
    ImGui::StyleColorsDark();

    if (ImGui_ImplSDL2_InitForOpenGL(window, SDL_GL_GetCurrentContext()) && ImGui_ImplOpenGL3_Init("#version 330 core")) {
        ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual);
        font_density = 0.0f;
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
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) return change;

    const float density = SDL_max(1.0f, SDL_max(io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y));
    if (density != font_density) {
        ImGui_ImplOpenGL3_DestroyFontsTexture();
        io.Fonts->Clear();
        ImFontConfig font;
        font.RasterizerDensity = density;
        io.Fonts->AddFontDefault(&font);
        font_density = density;
    }
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(SDL_min(460.0f, io.DisplaySize.x), SDL_min(350.0f, io.DisplaySize.y)));
    bool open = true;
    if (ImGui::Begin("Quick Menu", &open, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar)) {
        const float footer_height = ImGui::GetTextLineHeightWithSpacing() * 2.0f + ImGui::GetStyle().ItemSpacing.y;
        if (ImGui::BeginChild("Tabs", ImVec2(0.0f, -footer_height)) && ImGui::BeginTabBar("Quick Menu Tabs")) {
            if (ImGui::BeginTabItem("Graphics")) {
                graphics_tab(*state, *bindings, change);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Actions")) {
                actions_tab(*state, *bindings, change);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::EndChild();
        status_bar(*state, io.Framerate);
    }
    ImGui::End();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return open ? change : GlQuickMenuCommand{KEY_QUICK_MENU, 0};
}
