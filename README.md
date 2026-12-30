# Final Fantasy IX: Vivi's Dream (`ff9-win32`)

*A native Windows PC port built from the PS1 NTSC-U matching decompilation — powered by the Black Waltz OpenGL 3.3 Core renderer.*

**Vivi's Dream** is a native Windows (`x86`, MinGW-w64) C/C++ port powered by the **Black Waltz** OpenGL 3.3 Core rendering layer and built directly on Michael Maurizi's matching NTSC-U PS1 decompilation (`maurizi/ff9-decomp`). It runs natively with direct OpenGL FBO rendering, internal resolution scaling (`1x`/`2x`/`4x`), true engine-level `16:9 Hor+` widescreen across Field, Battle, and World Map scenes, `60+ FPS` skeletal bone & camera interpolation, custom `.glb` 3D character model replacement (with normal & emissive maps), HD field background overrides, additive emissive background masks, and dynamic flickering candle/torch point lights.

## How is ff9-win32 different from Memoria Engine and PSXRecomp?

There are three very different community projects running Final Fantasy IX on PC right now—they aren't competing so much as solving different problems:

Memoria Engine (Albeoris/Memoria): A C# patch and modding framework that runs on top of the 2016 Steam/GOG Unity port (FF9_Launcher.exe / Assembly-CSharp.dll). It is the gold standard for playing the PC release today with QoL features, bugfixes, Moguri Mod, and a built-in mod manager—but it still inherits the 2016 Unity port's architecture underneath.

Final Fantasy IX Recompiled (alexbeavs-ps1-ports/final-fantasy-ix-recomp): A static binary recompilation built on PSXRecomp and recomp-ui. It takes your SLUS-01251 disc image and a retail SCPH-1001 BIOS dump and mechanically translates the original PS1 MIPS binary into native code. Great for a faithful, standalone PS1-style build, but it does not give you a clean, readable source engine for deep modern asset overhauls.

**Final Fantasy IX: Vivi's Dream (`ff9-win32`)** is a standalone native Win32 C/C++ port. Its **Black Waltz** OpenGL 3.3 Core layer runs on top of the clean, source-level game logic from Michael Maurizi's matching NTSC-U PS1 decompilation (`maurizi/ff9-decomp`). This integration supports a `.glb` asset pipeline, OT-synced HD background overrides, world-space field background dumping, bone-animation interpolation, and emissive maps directly inside the engine.

---

## Table of Contents

1. [Building](#building)
2. [Quick Start & Launch Examples](#quick-start--launch-examples)
3. [Startup Parameters (CLI Flags)](#startup-parameters-cli-flags)
4. [Hotkeys (`F1`–`F12` & Modifiers)](#hotkeys-f1f12--modifiers)
5. [Gameplay Controls (Keyboard & Gamepad)](#gameplay-controls-keyboard--gamepad)
6. [Modding & Asset Overrides](#modding--asset-overrides)
   - [Custom 3D Models (`.glb`)](#custom-3d-models-glb)
   - [Field Background Overrides, Emissive Masks & Point Lights](#field-background-overrides-emissive-masks--point-lights)
   - [HD Texture Overrides](#hd-texture-overrides)
   - [Disc Sector Patches (`FF9P`)](#disc-sector-patches-ff9p)
7. [Tools & Developer Utilities](#tools--developer-utilities)
8. [Useful Build & Debugging Commands](#useful-build--debugging-commands)
9. [Architecture Overview (`port/win32/`)](#architecture-overview-portwin32)
10. [Roadmap & Status](#roadmap--status)

---

## Building

### Prerequisites
- **Toolchain:** MinGW-w64 32-bit cross-compiler (`i686-w64-mingw32-gcc`, `i686-w64-mingw32-g++`, `objcopy`, `nm`, `addr2line`) on Linux/WSL2
- **Libraries:** `SDL2` (`i686-w64-mingw32`, configured via `SDL_DIR` in `mk/win32.mk`)
- **Python 3:** Standard library (plus `Pillow` for `tools/apply_bg_alpha.py`)
- **Game Data:** Legal PS1 NTSC-U disc images placed under `disks/us` (or passed via `--data`)

### Build Command
```bash
make -j12 win32
```

Outputs:
- `build/win32/ff9.exe` — Native Win32 executable
- `build/win32/ff9_launcher.exe` — Native Dear ImGui launcher
- `build/win32/SDL2.dll` — Bundled SDL2 runtime
- `build/win32/psxrel.bin` — PS1 overlay relocation table

---

## Quick Start & Launch Examples

Open `build/win32/ff9_launcher.exe` on Windows. Under **Disc Setup & Data**, select the folder
with your four NTSC-U `.bin` or `.img` dumps and choose **Verify and install discs**. By default,
the launcher creates `build\win32\data` and installs `raw/FF9 CD1.img` through `raw/FF9 CD4.img`
there. For an existing installation, select the folder that contains `raw` as **Game data**.

Choose **Enhanced** or **PS1 Authentic**, and use **Quick Launch / Dev** to start a specific
field, battle, or world map scenario. **Save settings** and **Play** write `ff9_config.ini` beside
`ff9.exe`. The launcher uses the existing SDL2 DLL and the game’s CLI. From a source checkout,
the launched game uses the repository’s `mods` and `saves` folders.

From Windows PowerShell (or CMD) in the repository root:

```powershell
# Standard 4:3 launch with OpenGL 3.3 Core backend
.\build\win32\ff9.exe --data .\build\win32\data --gl-backend

# Launch directly in 16:9 Hor+ widescreen (426px internal width)
.\build\win32\ff9.exe --data .\build\win32\data --gl-backend --widescreen

# Same using explicit --aspect
.\build\win32\ff9.exe --data .\build\win32\data --gl-backend --aspect 16:9

# Boot directly onto the Disc 1 Mist Continent World Map (skips intro/title)
.\build\win32\ff9.exe --data .\build\win32\data --gl-backend --widescreen --world-map

# Launch with automatic field background layer dumping enabled
.\build\win32\ff9.exe --data .\build\win32\data --gl-backend --dump-bg
```

---

## Startup Parameters (CLI Flags)

| Flag | Argument | Default | Description |
| --- | --- | --- | --- |
| `--data` | `<DIR>` | `disks/us` | Directory containing PS1 NTSC-U disc images (`FF9.IMG` / `.bin`). |
| `--gl-backend` | *(none)* | Off (softgpu) | Start directly with the OpenGL 3.3 Core FBO renderer active (can also be toggled at runtime with `F7`). |
| `--widescreen` | *(none)* | Off (`4:3`) | Start with engine-level `16:9 Hor+` widescreen (`426×dh`) enabled (toggle at runtime with `F3`). |
| `--aspect` | `16:9` \| `4:3` | `4:3` | Explicit aspect ratio selection (`16:9` enables GL widescreen; `4:3` keeps classic centered viewport). |
| `--dump-textures` | *(none)* | Off | Enable dumping decoded PS1 VRAM textures to `./mods/textures/dump/`. |
| `--dump-bg` | *(none)* | Off | Automatically dump field background layers + `bg.json` on entering each new field. |
| `--world-map` | *(none)* | Off | **Dev warp:** Boot straight into the Disc 1 Mist Continent World Map (`mode=3`, `worldId=9009`, level 10 party, isolated autosave). |

---

## Hotkeys (`F1`–`F12` & Modifiers)

All function hotkeys require window focus and trigger on key-down (no repeat).

| Hotkey | Action |
| --- | --- |
| **F1** | Print the hotkey reference in the console. |
| **Ctrl+F1** | Toggle OpenGL texture dumping. |
| **F2** | Cycle internal resolution through 1x, 2x, and 4x. |
| **F3** | Toggle the OpenGL aspect ratio between 4:3 and 16:9 Hor+. |
| **F4** | Toggle PS1 Authentic and restore the previous settings when disabled. |
| **F5** | Toggle 60 FPS interpolation for World Map, Battle, Field, and model bones. |
| **F6** | Toggle dynamic point lights and background emissive masks. |
| **F7** | Switch between OpenGL and SoftGPU. |
| **F8** | Cycle post-processing through Off, Warm bloom, and Cool mist. |
| **F9** | Toggle the FPS overlay (also prints queued audio ms, underruns, and queue resets once per second to stderr). |
| **F10** | Reserved. |
| **F11 / Alt+Enter** | Toggle borderless fullscreen. |
| **F12** | Save a PNG of the physical drawable to `./screenshots/`. |
| **Ctrl+F12** | Warp to the Disc 1 World Map. |
| **Tab** | Hold to fast-forward. |

Background dumping uses `--dump-bg`. Texture dumping can also be enabled at startup with `--dump-textures`.

---

## Gameplay Controls (Keyboard & Gamepad)

Both keyboard and SDL2 GameController (Xbox / PlayStation / XInput) work simultaneously.

| PS1 Button | Keyboard | Gamepad (SDL2) |
| --- | --- | --- |
| **D-Pad** | `Arrow Keys` | D-Pad / Left Analog Stick |
| **Cross (Confirm)** | `Z` | `A` (South) |
| **Circle (Cancel)** | `X` | `B` (East) |
| **Square** | `A` | `X` (West) |
| **Triangle (Menu)** | `S` | `Y` (North) |
| **L1 / R1** | `Q` / `W` | `LB` / `RB` |
| **L2 / R2** | `1` / `2` | Left Trigger / Right Trigger |
| **Start** | `Enter` | `Start` |
| **Select** | `Backspace` | `Back` / `Select` |

---

## Modding & Asset Overrides

All runtime mods are loaded automatically from `./mods/` relative to the working directory. No game disc files need to be modified.

### Custom 3D Models (`.glb`)
Place glTF 2.0 binary models in `./mods/models/<model_id>.glb` with an optional `./mods/models/<model_id>.json` sidecar.

- **Supported features:**
  - Static and skinned meshes (`JOINTS_0`, `WEIGHTS_0`, up to 64 bones)
  - `"anim_mode": "ff9_bones"` driving the custom rig directly from live FF9 bone transforms with `60+ FPS` SLERP/LERP interpolation (`F5`)
  - Tangent-space **normal mapping** (via `dFdx`/`dFdy` cotangent TBN)
  - Post-lighting unlit **emissive maps** (`emissiveTexture`, `emissiveFactor`, `KHR_materials_emissive_strength`)
  - Live scene directional + ambient lighting capture (including Battle `BtlBgHeader` arena lighting) plus optional sidecar overrides
  - Depth-tested against PS1 Ordering Table (OT) depth and stenciled cleanly during screen fades
- **Battle vs. Field model IDs:** Battle uses separate directory-10 model IDs (e.g., Vivi field `8` vs. battle `5415` / Trance `584`; Zidane battle `5414`/`285`; Steiner `655`; Garnet `281`/`283`/`288`/`287`).

### Field Background Overrides, Emissive Masks & Point Lights
Launch with `--dump-bg` to export `./mods/backgrounds/<field_id>/bg.json` and `layer_<N>.png` on entering each new field.

- **HD Layer Replacement:** Replace `layer_<N>.png` with an upscaled RGBA PNG (add `"override": true` if keeping original dimensions). Use `tools/apply_bg_alpha.py` to preserve exact PS1 tile cutout alpha.
- **Unlit Additive Emissive Masks:** Drop a sibling `layer_<N>_emissive.png` (or specify `"emissive": "custom.png"`) next to a layer to render an unlit additive (`GL_ONE, GL_ONE`) glow pass for candles, torches, lanterns, and signage across `4:3`, `±8px` overscan, and `16:9 Hor+` wings.
- **Dynamic Point Lights & Pixel Nudging:** Optional per-layer metadata fields in `bg.json`:
  - `"emissive_strength": 1.2` — Additive glow & light strength multiplier (default `1.0`, clamped `0.0–8.0`)
  - `"emissive_offset": [dx, dy]` — Sub-pixel/pixel nudge in PS1 1x logical pixels for both the emissive quad and its point-light center (default `[0.0, 0.0]`)
  - `"light_color": [r, g, b]` — RGB bounce light color (default `[1.0, 1.0, 1.0]`)
  - `"light_radius": 72` — Quadratic falloff radius in PS1 1x logical pixels (default `0.0` = disabled)
  - `"light_flicker": true` — Organic deterministic multi-sine candle flicker seeded by layer `"index"` (default `false`)

Point lights illuminate **both** custom `.glb` models (with normal-aware wrap lighting) and **vanilla PS1 3D field character polygons** (cleanly excluding background walls, UI rects, fades, and shadows), and can be A/B toggled live with **`F6`**.

Example `bg.json` layer entry:
```json
{
  "index": 32,
  "file": "layer_32.png",
  "ot_slot": 750,
  "semi": 1,
  "abr": 1,
  "origin_x": 77,
  "origin_y": -74,
  "width": 64,
  "height": 112,
  "tiles": 22,
  "emissive_strength": 1.2,
  "emissive_offset": [0, 0],
  "light_color": [1.0, 0.60, 0.22],
  "light_radius": 96,
  "light_flicker": true
}
```

### HD Texture Overrides
Launch with `--dump-textures` or press `Ctrl+F1` in-game to dump PS1 VRAM textures to `./mods/textures/dump/<hash>.png` as the OpenGL backend decodes them. Already-cached textures are dumped only if decoded again while dumping is enabled. Placing an upscaled PNG at `./mods/textures/<hash>.png` overrides it automatically on load.

### Disc Sector Patches (`FF9P`)
Place `./mods/disc<N>/patch.bin` (`FF9P` magic + run table of 2048-byte Mode 2 Form 1 sectors) to patch non-code disc assets at runtime without modifying the original disc images. Runs touching relocated overlays (dir 0), ISO PVD, or `FF9.IMG` headers are rejected safely.

---

## Tools & Developer Utilities

Located in `tools/`:

### 1. `tools/extract_field_model.py`
Extracts a PS1 FF9 field model directly from `FF9.IMG` into a rigged, textured `.glb` (with decoded TIM textures, bone hierarchy, `inverseBindMatrices`, and `JOINTS_0`/`WEIGHTS_0`). Zero external Python dependencies.
```bash
python3 tools/extract_field_model.py --help
```

### 2. `tools/patch_glb_rig.py`
Patches any custom `.glb` character model with local-space `inverseBindMatrices`, joint nodes, `JOINTS_0`, and `WEIGHTS_0` from a previously exported `mods/models/bone_dump.json` so `gl_model.c` can animate it via `"anim_mode": "ff9_bones"`. Zero external Python dependencies.
```bash
python3 tools/patch_glb_rig.py --help
```

### 3. `tools/apply_bg_alpha.py`
Copies the exact PS1 alpha cutout mask from an original dumped background layer onto an upscaled PNG override or emissive mask using nearest-neighbor scaling. Requires `Pillow`.
```bash
python3 tools/apply_bg_alpha.py \
  --orig mods/backgrounds/150/layer_16.png \
  --upscaled mods/backgrounds/150/layer_16_emissive.png
```

---

## Useful Build & Debugging Commands

```bash
# Clean incremental Win32 build
make -j12 win32

# Symbolicate a Win32 crash address from ff9.log / crash dump
i686-w64-mingw32-addr2line -e build/win32/ff9.exe -f -i 0x005EEA96

# Inspect exported/linked symbols in build/win32/ff9.exe
i686-w64-mingw32-nm build/win32/ff9.exe | grep -i gl_scene

# Disassemble a specific function
i686-w64-mingw32-objdump -d build/win32/ff9.exe | grep -A 40 "<gl_model_draw>"

# Check Win32 git status (without staging/committing)
git status -s port/win32/
```

---

## Architecture Overview (`port/win32/`)

`port/win32/` implements the **Black Waltz** platform and rendering layer on top of the `maurizi/ff9-decomp` core.

| File | Responsibility |
| --- | --- |
| `platform.c` | SDL2 window/input/audio loop, CLI flags, `F1`–`F12` hotkeys, crash handler, frame pacing, and dev warp hooks. |
| `gl_backend.c` / `.h` | OpenGL 3.3 Core GP0 rasterizer, `1024×512*scale` FBO, OT depth/stencil, `wide16_fbo` (`16:9 Hor+`) + `wide_planes[2]`, `model_bg_fbo` `±8px` overscan, BG layer dumper/overrides, additive emissive masks, and vanilla 3D point lights. |
| `gl_present.c` / `.h` | Final swapchain presentation, aspect-ratio letterboxing, half-texel UV clamping, and `F8` post-processing shaders. |
| `gl_model.c` / `.h` | Self-contained glTF 2.0 (`.glb`) loader & renderer, `GlFrameClock` `60+ FPS` SLERP/LERP bone interpolation, cotangent TBN normal mapping, unlit emissive maps, and dynamic BG point-light shading. |
| `gl_scene.c` / `.h` | Bridge into FF9 scene state (field/battle/world camera matrices, bone poses, live lighting, fade/wipe sync, bone dump support, and `Ctrl+F12` World Map handoff). |
| `tex_hash.c` / `.h` | Fast 64-bit hashing for PS1 VRAM texture pages & CLUTs backing `./mods/textures/` overrides and `--dump-textures` dumps. |
| `vram_dirty.c` / `.h` | Dirty-rectangle tracking for CPU↔FBO VRAM synchronization. |
| `cd_mods.c` | Runtime `./mods/disc<N>/patch.bin` (`FF9P`) sector override loader. |
| `movie_fv.c` | Hardware/OpenGL FMV video playback bridge. |
| `launcher/main.cpp` | Native Dear ImGui launcher (`ff9_launcher.exe`) for disc verification and installation, game settings, and quick launch. |

---

## Roadmap & Status

### Completed
- [x] **OpenGL 3.3 Core GP0 Backend:** Direct FBO rendering with `1x`/`2x`/`4x` internal resolution scaling (`F2`), PS1 blend modes/STP/mask bits, texture hashing & HD overrides (dump source textures with `--dump-textures`), and post-processing shaders (`F8`).
- [x] **`60+ FPS` Interpolation & `±8px` Overscan (`F5`):** Decoupled `GlFrameClock` SLERP/LERP bone interpolation with shimmer-free sub-frame camera panning.
- [x] **Custom `.glb` Character Pipeline:** Field and Battle `.glb` model replacement, `ff9_bones` skinning, live arena/field lighting, cotangent-TBN normal maps, and unlit `KHR_materials_emissive_strength` emissive maps.
- [x] **True Engine-Level `16:9 Hor+` Widescreen (`F3`):**
  - **Field (`mode == 1`):** `426×dh` `wide16_fbo`, room-bounds centering, `560×dh` extended `field_wp` wings (unclipped edge NPCs/characters), back-to-front OT sorting for wing candles/props, and synchronized fades/transitions.
  - **Battle (`mode == 2`):** Full `426×dh` native 3D arena + `.glb` Hor+ frustum with unstretched center HUD.
  - **World Map (`mode == 3`):** `port_world_wide_margin(53)` horizontal frustum expansion + double-buffered `426×dh` `wide_planes[2]` routing.
- [x] **Field Background Emissive Masks & Dynamic Point Lights (`F6`):** `<layer>_emissive.png` unlit additive pass, `"emissive_offset": [dx, dy]` nudging, and flickering `BgEmissiveMeta` point lights illuminating both `.glb` and vanilla PS1 3D field characters.
- [x] **World Map Dev Warp:** Boot-time (`--world-map`) and runtime (`Ctrl+F12`) warp directly onto the Disc 1 Mist Continent.
- [x] **SPU Audio Accuracy & Queue Stability:** Synced `SpuGetReverbModeType()` with the port's reverb setter, capped the SDL2 audio queue at 200 ms (rebuilding the 50 ms prebuffer on overflow without stalling `psx_spu_advance()`), and added `F9` stderr audio telemetry (excluding intentional `Tab` fast-forward drains from the underrun count).

### In Progress / Next Up
- [ ] **In-game visual QA pass on World Map `16:9 Hor+` (`mode == 3`):** Verify skybox/horizon, fog, terrain pop-in margins, minimap/compass anchoring, and transitions using `--world-map` / `Ctrl+F12`.
- [ ] **Custom `.glb` Battle Rig & Emissive/Normal Validation:** Finish verifying battle Vivi (`5415.glb` + `5415.json`) and field Vivi (`8.glb`) emissive eyes + normal maps across multi-camera fields.
- [ ] **Fade Wipe Edge Polish:** Eliminate the faint luminance crossover outline at `x = 53` / `x = 373` during diagonal `FADE_WIPE` transitions in `16:9 Hor+`.
- [ ] **Extended Modding Polish:** Hot-reload for `bg.json` / `.json` sidecars during live tweaking, optional shadow/specular enhancements for `.glb` models, and configurable keybindings.
- [ ] **1x Fast-Forward Audio (Memoria-style):** Decouple `akao_tick()` / `psx_spu_advance()` from accelerated `Tab` fast-forward frames so music stays at 1x tempo/pitch and SFX still fire normally.
- [ ] **Generic CD-DA / XA Audio Path:** Wire a bounded 44.1 kHz stereo PCM buffer from `port/psx/cd.c` into `finish_sample()` for non-AKAO CD audio compatibility.

### 5-Phase Polish Roadmap

1. **Legal Architecture & Automated Build Pipeline** — Document how users supply their own NTSC-U disc images and automate Win32 builds with checks that keep game data out of build artifacts.
2. **Core Accuracy & Differential Testing** — Compare the Win32 port against captured PS1 reference behavior using repeatable inputs and checkpoints across Field, Battle, and World Map scenes.
3. **Modern Rendering & High-Resolution Presentation** — Validate resolution scaling, widescreen framing, HD overrides, and lighting. Polish transitions and presentation across scenes.
4. **High Frame Rate (60 FPS) Interpolation & Audio Polish** — Refine bone and camera interpolation and check frame pacing and audio synchronization during gameplay and scene transitions.
5. **Launcher UI, Quick Menu & Quality of Life** — Refine disc setup and settings in the launcher, plan an in-game Quick Menu, and add configurable keybindings.
