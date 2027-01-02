/* tools/ff9_asset_importer.h
 *
 * Embeddable C library API for the FF9 Win32 Native Asset Importer (Steam / GOG / Moguri Mod).
 * Compiled standalone as ff9_asset_importer.exe (without FF9_IMPORTER_LIBRARY) or linked
 * directly into ff9_launcher.exe (with FF9_IMPORTER_LIBRARY defined).
 */
#ifndef FF9_ASSET_IMPORTER_H
#define FF9_ASSET_IMPORTER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *streaming_assets_dir; /* UTF-8 path to StreamingAssets containing p0data*.bin */
    const char *out_mod_dir;          /* UTF-8 target folder, e.g. "<cwd>/mods/steam_imported" */
    const char *mod_id;               /* "steam_imported" or "moguri_imported" */
    const char *filter_substr;        /* Optional room/asset filter (NULL or "" = import all) */
    int is_moguri;                    /* 0 = Steam/GOG (2x), 1 = Moguri Mod (4x) */
    int import_backgrounds;           /* 1 = slice p0data11..19 field background atlases + .bgs */
    int import_audio;                 /* 1 = unwrap AKB2 audio tracks to .ogg + .loop.json */
    int import_textures;              /* Legacy all-textures default when no category flag is set */
    int loose_layers;                 /* 0 = packed per-camera atlases (default), 1 = loose layer PNGs */
    int camera;                       /* -1 = all cameras, 0..255 = single camera */
    volatile int *cancel_requested;   /* Non-zero aborts cleanly between objects/bundles */
    int import_models;                /* Model and weapon textures */
    int import_battlebg;              /* Battle arena textures */
    int import_worldmap;              /* World terrain, effects and actor textures */
    int import_ui;                    /* UI portraits, cursor and icons */
    int moguri_overlay_only;         /* With is_moguri, use only the dedicated Moguri source */
    int no_steam_backfill;           /* 1 = skip auto-backfilling missing mods/steam_imported categories */
    const char *ps1_data_dir;         /* Optional UTF-8 game data directory containing raw/FF9 CD1.img */
} FF9ImportOptions;

typedef struct {
    uint32_t bundle_index;
    uint32_t bundle_count;
    uint32_t object_index;
    uint32_t object_count;
    char current_bundle[64];
    char current_item[128];
    uint32_t fields_ok;
    uint32_t fields_failed;
    uint32_t ogg_ok;
    uint32_t tex_ok;
    uint32_t bgs_ok;
    uint32_t bytes_ok;
    int cancelled;
} FF9ImportProgress;

typedef struct {
    int valid;
    char game_dir[512];
    char streaming_dir[512];
    char moguri_streaming_dir[512];
    int has_moguri;
    uint32_t steam_bundle_count;
    uint32_t moguri_bundle_count;
} FF9DetectedInstall;

typedef void (*FF9ImportProgressFn)(void *user, const FF9ImportProgress *prog, const char *log_line);

/* Auto-detect Steam installation root from the Windows Registry and probe for FF9.
 * Returns 1 if a valid FF9 installation with p0data*.bin was found. */
int ff9_importer_autodetect_steam(FF9DetectedInstall *out);

/* Inspect a user-selected directory (Steam root, steamapps, FINAL FANTASY IX root,
 * or StreamingAssets directly) and populate resolved StreamingAssets & Moguri paths.
 * Returns 1 if valid p0data*.bin archives were found. */
int ff9_importer_detect_install(const char *selected_utf8_dir, FF9DetectedInstall *out);

/* Run the asset import job synchronously on the caller's worker thread.
 * Returns 1 on success (0 failures and not cancelled), 0 otherwise. */
int ff9_importer_run(const FF9ImportOptions *opts, FF9ImportProgressFn cb, void *user,
                     FF9ImportProgress *out_final);

/* Scan an existing mod folder and regenerate its .ff9_manifest file.
 * Returns 1 on success, 0 on error. */
int ff9_importer_refresh_manifest(const char *mod_dir_utf8);

/* Extract and initialize-check TBUDGoStd-Bold from the local Steam resources.assets.
 * Returns a buffer owned by the caller (free with free()), or NULL on failure. */
uint8_t *ff9_importer_extract_hd_font(const wchar_t *resources_path, size_t *font_size);

#ifdef __cplusplus
}
#endif

#endif /* FF9_ASSET_IMPORTER_H */
