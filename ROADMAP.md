# Final Fantasy IX: Vivi's Dream Roadmap

## Completed Fixes

- [x] **SPU audio accuracy and queue stability** — Synced `SpuGetReverbModeType()` with the reverb setter. The SDL2 audio queue targets 80 ms, caps at 200 ms, and applies an 8 ms fade-in during recovery. SDL2 requests a 1024-sample buffer on WASAPI, and `F9` reports queue depth, underruns, and queue resets to stderr.
- [x] **Async mod-asset loading** — The background worker (`mod_worker.h` / `mod_worker.c`) moves asset I/O and decoding off the game thread. The 32-slot background and 256-slot texture LRU CPU caches, along with `.glb` pre-warming, address field-load hitches caused by synchronous asset loading.
- [x] **1× widescreen camera pans** — Fixed the midpoint wobble at 1× internal resolution.
- [x] **2× / 4× widescreen presentation** — Fixed the center-blit seam at both scales.
- [x] **Widescreen pause dimmer and full-screen fades** — Extended the quads across the widescreen area. Custom `.glb` models stay visible during field pause, with dimmer replay on model pixels tagged by stencil bit `0x02`.
- [x] **Memoria-style 1× fast-forward audio** — The independent 60 Hz audio clock drives the SPU and supplies AKAO with its own VBlank counter. Music and SFX play at 1× while holding `Tab` runs gameplay at 3×.
- [x] **Drawable-pixel notifications** — Hotkey and screenshot toasts cover `F2`–`F9`, `F12`, and the `Ctrl+F1` texture dump toggle.

## Completed Features

- [x] **OpenGL 3.3 Core GP0 backend** — Direct framebuffer rendering with 1× / 2× / 4× internal resolution, PS1 blending and mask behavior, HD texture overrides, and post-processing shaders.
- [x] **60+ FPS interpolation and ±8 px overscan** — Sub-frame camera motion and interpolated bone poses.
- [x] **Custom `.glb` characters** — Field and Battle model replacement with `ff9_bones` skinning, live lighting, normal maps, and emissive materials.
- [x] **Engine-level 16:9 Hor+** — Extended field wings, native widescreen battle arenas, and a wider World Map frustum.
- [x] **Field emissive masks and dynamic lights** — Additive emissive layers and dynamic point lights for custom and original character models.
- [x] **World Map dev warp** — Boot into Disc 1's Mist Continent with `--world-map`, or warp there in-game with `Ctrl+F12`.

## Planned / Up Next

### Phase 0: Stability

- [ ] Full four-disc playthrough (L)
- [ ] Input replay tests against SoftGPU (M)

### Phase 1: Quick Wins

- [ ] In-game Quick Menu (M)
- [ ] Persistent in-game settings extending `ff9_config.ini` (S)
- [ ] Vibration, in-game key rebinding, button icons, and FXAA/SMAA (S each)
- [x] Speed toggle with normal-tempo music (M) — Hold `Tab` for 3× gameplay with a decoupled 60 Hz audio clock that keeps music and SFX at 1×.
- [ ] Arbitrary and automatic scaling up to 4K, plus a supersampling preset (S–M)

### Phase 2: Modding Platform

- [ ] Mod folders with `mod.json`, load order, on/off toggles, conflict warnings, and asset-level overrides by game file ID (M–L)
- [ ] Inspector overlay showing field ID, model ID, animation, background layer, and texture hash, with warp to any field or battle (M)
- [ ] Hot reload for sidecars, models, textures, and audio (M)
- [ ] Example mod template for each asset type (S)

### Phase 3: FF9 Comfort

- [ ] Battle speed, swirl skip, no encounters, and autosave (S–M each)
- [ ] Optional cheats, easier minigames, and Tetra Master auto-discard (M)
- [ ] ★ Missables tracker (L)

### Phase 4: Time Control

- [ ] Save states (L)

### Phase 5: Visuals & Rendering QA

- [ ] Offline background upscaler (M–L)
- [ ] ★ Relit scene pack built on upscaled backgrounds (M, growing per area)
- [ ] Higher-precision vertices and perspective-correct textures (L)
- [ ] Mod tab and optional DuckStation texture pack support (M)
- [ ] **Native Steam/GOG asset importer tool** — Parse and convert user-supplied Steam/GOG FF9 backgrounds, textures, models, and animations into `ff9-win32`'s `./mods/` override format (L)
- [ ] **Moguri Mod asset importer tool** — Map and convert user-supplied Moguri Mod HD backgrounds, layer metadata, and texture overrides into `./mods/backgrounds/` and `./mods/textures/` (L)
- [ ] Verify World Map Hor+ skybox and horizon, fog, terrain pop-in, minimap and compass, and transitions
- [ ] Validate battle Vivi (`5415.glb` / `5415.json`) and field Vivi (`8.glb`)
- [ ] Fix the faint luminance outline at `x = 53` and `x = 373` during diagonal `FADE_WIPE` transitions in 16:9 Hor+

### Phase 6: Extended Modding & Audio

- [ ] Generic CD-DA / XA playback from `port/psx/cd.c` into `finish_sample()`
- [ ] Audio replacement by music or SFX ID with looping OGG files (M)
- [ ] Hades Workshop bridge that diffs an edited PSX disc image into the `FF9P` patch format (S)
- [ ] Editable game data as JSON for items, abilities, enemy stats, shops, and synthesis (L)
- [ ] Compare the Blender PS1 importer against `tools/extract_field_model.py` for battle and enemy models
- [ ] Lua script hooks, after the other modding work (L)

### Phase 7: Release

- [ ] Build from the player's own discs inside the launcher without WSL (L)
- [ ] Artifact checks that keep game data out of distributions
- [ ] Achievements and a RecompLauncher listing if it accepts decomp-based ports (M)
