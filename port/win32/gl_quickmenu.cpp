#include "gl_quickmenu.h"
#include "mod_registry.h"

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_sdl2.h"

#include <algorithm>
#include <cfloat>
#include <climits>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {
float applied_scale;
float applied_font_size;
float applied_font_density;

struct TextureListSnapshot {
    uint64_t hashes[GL_QUICKMENU_TEXTURE_LIMIT];
    unsigned count;
    double next_refresh;
    bool frozen;
};

TextureListSnapshot texture_list;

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

void mod_conflicts(int count, int provider_limit) {
    for (int i = 0; i < count; ++i) {
        ModRegistryConflict conflict;
        if (!mod_registry_get_conflict(i, &conflict)) continue;
        ImGui::TextWrapped("%s", conflict.path);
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

void mods_tab(bool hot_reload, GlQuickMenuCommand &change) {
    if (ImGui::Checkbox("Hot Reload", &hot_reload))
        change = {GL_QUICKMENU_MOD_WATCH, hot_reload};
    ImGui::SetItemTooltip("Watch model, background, and texture overrides for changes.");
    if (ImGui::Button("Reload Mods"))
        change = {GL_QUICKMENU_MOD_RELOAD, 0};

    const int conflicts = mod_registry_get_conflict_count();
    if (conflicts > 0) {
        ImGui::SameLine();
        char label[48];
        SDL_snprintf(label, sizeof(label), "%d %s##conflicts", conflicts, conflicts == 1 ? "conflict" : "conflicts");
        if (ImGui::SmallButton(label))
            ImGui::OpenPopup("Override conflicts");
        if (ImGui::BeginItemTooltip()) {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 27.0f);
            mod_conflicts(std::min(conflicts, 4), 4);
            ImGui::TextDisabled("Click to see all conflicts.");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        if (ImGui::BeginPopup("Override conflicts")) {
            const float width = std::min(ImGui::GetMainViewport()->WorkSize.x * 0.7f, ImGui::GetFontSize() * 32.0f);
            if (ImGui::BeginChild("Conflict list", ImVec2(width, ImGui::GetTextLineHeightWithSpacing() * 12.0f)))
                mod_conflicts(conflicts, INT_MAX);
            ImGui::EndChild();
            ImGui::EndPopup();
        }
    }

    const int count = mod_registry_get_count();
    if (count == 0) {
        ImGui::TextWrapped("No mod.json folders found. Legacy flat ./mods/ overrides remain active.");
        return;
    }

    for (int i = 0; i < count; ++i) {
        const ModRegistryInfo mod = mod_registry_get_info(i);
        ImGui::PushID(mod.id);
        bool enabled = mod.enabled != 0;
        if (ImGui::Checkbox("##enabled", &enabled))
            change = {GL_QUICKMENU_MOD_TOGGLE, i};
        ImGui::SetItemTooltip("%s %s", enabled ? "Disable" : "Enable", mod.name);
        ImGui::SameLine();
        ImGui::BeginDisabled(i == 0);
        if (ImGui::SmallButton("Up"))
            change = {GL_QUICKMENU_MOD_UP, i};
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(i == count - 1);
        if (ImGui::SmallButton("Down"))
            change = {GL_QUICKMENU_MOD_DOWN, i};
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextWrapped("%s (priority %d)", mod.name, mod.priority);
        if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted(mod.id);
            if (mod.version[0]) ImGui::Text("Version %s", mod.version);
            if (mod.author[0]) ImGui::Text("By %s", mod.author);
            if (mod.description[0]) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 27.0f);
                ImGui::TextUnformatted(mod.description);
                ImGui::PopTextWrapPos();
            }
            ImGui::EndTooltip();
        }
        ImGui::PopID();
    }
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

const char *scene_name(int mode) {
    switch (mode) {
    case 0: return "Title";
    case 1: return "Field";
    case 2: return "Battle";
    case 3: return "World Map";
    case 4: return "Ending";
    case 7: return "Game Over";
    case 8: return "Battle Results";
    case 9: return "Tetra Master";
    default: return "Unknown";
    }
}

void scene_label(const GlSceneInspection &scene) {
    if (scene.id >= 0) ImGui::Text("%s  |  ID %d", scene_name(scene.mode), scene.id);
    else ImGui::TextUnformatted(scene_name(scene.mode));
}

int parse_warp_id(const char *text, int maximum) {
    if (!*text) return -1;
    int id = 0;
    for (const char *ch = text; *ch; ++ch) {
        if (*ch < '0' || *ch > '9') return -1;
        id = 10 * id + (*ch - '0');
        if (id > maximum) return -1;
    }
    return id;
}

void warp_controls(const GlQuickMenuInspection &inspection, GlQuickMenuCommand &change, float scale) {
    static char field[16], battle[16];
    auto warp = [&](int action, const char *hint, const char *label, char (&text)[16], int maximum) {
        ImGui::PushID(action);
        ImGui::SetNextItemWidth(92.0f * scale);
        const bool enter = ImGui::InputTextWithHint("##id", hint, text, sizeof(text),
                                                   ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue |
                                                   ImGuiInputTextFlags_AutoSelectAll);
        const int id = parse_warp_id(text, maximum);
        ImGui::SameLine();
        ImGui::BeginDisabled(id < 0);
        if ((ImGui::Button(label) || enter) && id >= 0) change = {action, id};
        ImGui::EndDisabled();
        if (*text && id < 0) ImGui::Text("Enter an ID from 0 to %d.", maximum);
        ImGui::PopID();
    };
    warp(GL_QUICKMENU_WARP_FIELD, "Field ID", "Warp to Field", field, 32767);
    warp(GL_QUICKMENU_WARP_BATTLE, "Battle ID", "Warp to Battle", battle, 65535);
    if (ImGui::Button("Warp to World Map")) change = {KEY_WARP, 0};
    ImGui::TextWrapped("Warps start a fresh session using the current disc. Save your progress first.");
    if (inspection.warp_status) ImGui::TextWrapped("%s", inspection.warp_status);
}

void inspector_models(const GlQuickMenuInspection &inspection) {
    const GlSceneFrame *frame = inspection.scene.frame;
    if (!frame || !frame->entity_count) {
        ImGui::TextDisabled("No model poses captured for this frame.");
        return;
    }
    if (ImGui::BeginTable("Model Poses", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("Model ID");
        ImGui::TableSetupColumn("Animation");
        ImGui::TableSetupColumn("Frame");
        ImGui::TableSetupColumn("GLB Override");
        ImGui::TableHeadersRow();
        for (uint32_t i = 0; i < frame->entity_count; ++i) {
            const GlEntityPose &entity = frame->entities[i];
            const bool weapon = (entity.flags & GL_ENTITY_WEAPON) != 0;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (entity.model_id == UINT16_MAX) ImGui::TextDisabled("-");
            else if (weapon) ImGui::Text("%u (weapon)", (unsigned)entity.model_id);
            else ImGui::Text("%u", (unsigned)entity.model_id);
            ImGui::TableNextColumn();
            if (entity.anim_id != UINT16_MAX) ImGui::Text("%u", (unsigned)entity.anim_id);
            else ImGui::TextDisabled("-");
            ImGui::TableNextColumn();
            if (!weapon) ImGui::Text("%u", (unsigned)entity.anim_frame);
            else ImGui::TextDisabled("-");
            ImGui::TableNextColumn();
            if (inspection.model_overrides[i]) ImGui::Text("%u.glb", (unsigned)entity.model_id);
            else ImGui::TextDisabled("-");
        }
        ImGui::EndTable();
    }
}

void refresh_texture_list(const GlQuickMenuInspection &inspection) {
    const double now = ImGui::GetTime();
    if (texture_list.frozen || now < texture_list.next_refresh) return;

    texture_list.count = SDL_min(inspection.texture_count, (unsigned)GL_QUICKMENU_TEXTURE_LIMIT);
    if (texture_list.count)
        std::copy_n(inspection.texture_hashes, texture_list.count, texture_list.hashes);
    std::sort(texture_list.hashes, texture_list.hashes + texture_list.count);
    texture_list.next_refresh = now + 1.0 / 3.0;
}

void inspector_textures(const GlQuickMenuInspection &inspection) {
    const ImGuiStyle &style = ImGui::GetStyle();
    const float freeze_width = ImGui::CalcTextSize("Freeze List").x + ImGui::GetFrameHeight() + style.ItemInnerSpacing.x;
    bool expanded = false;
    if (ImGui::BeginTable("##texture_controls", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("##section", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##freeze", ImGuiTableColumnFlags_WidthFixed, freeze_width);
        ImGui::TableNextColumn();
        expanded = ImGui::CollapsingHeader("Recent Texture Hashes", ImGuiTreeNodeFlags_DefaultOpen);
        ImGui::TableNextColumn();
        ImGui::Checkbox("Freeze List", &texture_list.frozen);
        ImGui::EndTable();
    }
    if (!expanded) return;

    // Hold the visible rows through a click so the release targets the same hash.
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        refresh_texture_list(inspection);

    if (!texture_list.count) {
        ImGui::TextDisabled("No recent texture lookups in this scene.");
        return;
    }
    float digit_width = 0.0f;
    constexpr char digits[] = "0123456789abcdef";
    for (const char *digit = digits; *digit; ++digit)
        digit_width = SDL_max(digit_width, ImGui::CalcTextSize(digit, digit + 1).x);
    const float copy_width = ImGui::CalcTextSize("Copy").x + 2.0f * style.FramePadding.x;
    const float row_height = ImGui::GetTextLineHeight() + 2.0f * style.CellPadding.y;
    const unsigned rows = SDL_min(texture_list.count, 6u);
    const ImGuiTableFlags flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_NoKeepColumnsVisible | ImGuiTableFlags_NoSavedSettings;
    if (ImGui::BeginTable("##tex_hashes", 2, flags, ImVec2(0.0f, rows * row_height))) {
        ImGui::TableSetupColumn("##hash", ImGuiTableColumnFlags_WidthFixed, digit_width * 16.0f);
        ImGui::TableSetupColumn("##copy", ImGuiTableColumnFlags_WidthFixed, copy_width);
        for (unsigned i = 0; i < texture_list.count; ++i) {
            char hash[17];
            SDL_snprintf(hash, sizeof(hash), "%016llx", (unsigned long long)texture_list.hashes[i]);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(hash);
            ImGui::TableNextColumn();
            ImGui::PushID(hash);
            if (ImGui::SmallButton("Copy")) ImGui::SetClipboardText(hash);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void inspector_tab(const GlQuickMenuState &state, GlQuickMenuCommand &change, float scale) {
    bool pin = state.pinned != 0;
    if (ImGui::Checkbox("Pin Compact HUD (Allow Input)", &pin)) change = {GL_QUICKMENU_PIN, pin};
    ImGui::SetItemTooltip("Show a corner readout while gameplay inputs pass through.");
    const GlQuickMenuInspection &inspection = *state.inspection;
    const GlSceneInspection &scene = inspection.scene;
    if (ImGui::CollapsingHeader("Scene", ImGuiTreeNodeFlags_DefaultOpen)) {
        scene_label(scene);
        if (scene.has_camera) {
            const GlSceneCamera &cam = scene.camera;
            ImGui::Text("View Translation: %.0f, %.0f, %.0f", cam.view_mat[12], cam.view_mat[13], cam.view_mat[14]);
            ImGui::Text("Screen Offset: %d, %d  |  Projection: %u", (int)cam.ofx, (int)cam.ofy, (unsigned)cam.proj_dist);
        }
        if (scene.field_camera_id >= 0) ImGui::Text("Background Camera: %d", scene.field_camera_id);
    }
    if (ImGui::CollapsingHeader("Quick Warp", ImGuiTreeNodeFlags_DefaultOpen))
        warp_controls(inspection, change, scale);
    if (ImGui::CollapsingHeader("Models", ImGuiTreeNodeFlags_DefaultOpen))
        inspector_models(inspection);
    if (ImGui::CollapsingHeader("Background Layers", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (scene.mode != GL_SCENE_WARP_FIELD)
            ImGui::TextDisabled("Field backgrounds are unavailable in this scene.");
        else {
            ImGui::Text("Overrides: %s  |  Loaded Layers: %d", inspection.overrides_enabled ? "On" : "Off",
                        inspection.background_layers);
            ImGui::Text("Active Emissives: %d  |  Point Lights: %d", inspection.emissives, inspection.point_lights);
        }
    }
    inspector_textures(inspection);
}

void inspector_hud(const GlQuickMenuInspection &inspection, float scale) {
    refresh_texture_list(inspection);
    const ImGuiViewport *view = ImGui::GetMainViewport();
    const float margin = SDL_min(12.0f * scale, view->WorkSize.x * 0.05f);
    const float width = SDL_min(280.0f * scale, view->WorkSize.x - 2.0f * margin);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, FLT_MAX));
    ImGui::SetNextWindowPos(ImVec2(view->WorkPos.x + margin, view->WorkPos.y + view->WorkSize.y - margin),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.82f);
    if (ImGui::Begin("Inspector HUD", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                              ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                              ImGuiWindowFlags_AlwaysAutoResize)) {
        scene_label(inspection.scene);
        const GlSceneFrame *frame = inspection.scene.frame;
        if (frame && frame->entity_count) {
            unsigned shown = 0;
            for (uint32_t i = 0; i < frame->entity_count && shown < 4; ++i) {
                const uint16_t id = frame->entities[i].model_id;
                if (id == UINT16_MAX) continue;
                if (shown++ == 0) ImGui::TextUnformatted("Models");
                ImGui::SameLine();
                ImGui::Text("%u", (unsigned)id);
            }
        }
        ImGui::Text("Texture Hashes (%u)", texture_list.count);
        // Reserve the same space even when fewer than three hashes are available.
        for (unsigned i = 0; i < 3; ++i) {
            if (i < texture_list.count)
                ImGui::Text("%016llx", (unsigned long long)texture_list.hashes[i]);
            else
                ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight()));
        }
    }
    ImGui::End();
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
    const GlSceneInspection &scene = state.inspection->scene;
    if (scene.id >= 0) ImGui::Text("Scene: %s (ID %d)", scene_name(scene.mode), scene.id);
    else ImGui::Text("Scene: %s", scene_name(scene.mode));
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
        texture_list = {};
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

void gl_quickmenu_release_input(void) {
    ImGuiIO &io = ImGui::GetIO();
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
    ImGui::SetWindowFocus(nullptr);
    SDL_CaptureMouse(SDL_FALSE);
}

GlQuickMenuCommand gl_quickmenu_draw(const GlQuickMenuState *state, const FF9Bindings *bindings, int hud_only) {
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

    if (hud_only) {
        inspector_hud(*state->inspection, ui_scale);
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        return change;
    }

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
            const ImGuiTabItemFlags inspector_flags = state->pinned && ImGui::IsWindowAppearing()
                ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
            if (ImGui::BeginTabItem("Inspector", nullptr, inspector_flags)) {
                inspector_tab(*state, change, ui_scale);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Mods")) {
                mods_tab(state->hot_reload != 0, change);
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
