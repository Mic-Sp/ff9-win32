/* Poll the mod index on the decode worker and debounce before publishing it. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio_replacement.h"
#include "gl_backend.h"
#include "gl_model.h"
#include "gl_present.h"
#include "mod_registry.h"
#include "mod_watch.h"
#include "mod_worker.h"
#include "psx_runtime.h"

enum { POLL_MS = 750, FALLBACK_POLL_MS = 3000 };

typedef struct {
    ModJob base;
    ModRegistryScan *scan;
    uint32_t generation;
    int force_scan;
    int check_loose;
    int unchanged;
} WatchJob;

typedef struct {
    int started;
    int ui_changed;
    int model_id;
    int field_id;
    unsigned char cameras[256];
    int root_seen;
} ChangeBatch;

static ModRegistryScan *previous;
static WatchJob *pending;
static uint32_t generation;
static uint32_t last_poll;
static uint32_t last_fallback_poll;
static int warned;
static HANDLE change_handle = INVALID_HANDLE_VALUE;
static int change_init_done;

static void watch_ensure_change_handle(void) {
    if (change_init_done)
        return;
    change_init_done = 1;
    change_handle = FindFirstChangeNotificationA(
        "./mods", TRUE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
}

static int watch_drain_change_handle(void) {
    if (change_handle == INVALID_HANDLE_VALUE)
        return 0;
    int signaled = 0;
    for (int i = 0; i < 16 && WaitForSingleObject(change_handle, 0) == WAIT_OBJECT_0; i++) {
        signaled = 1;
        if (!FindNextChangeNotification(change_handle)) {
            FindCloseChangeNotification(change_handle);
            change_handle = INVALID_HANDLE_VALUE;
            break;
        }
    }
    return signaled;
}

void mod_watch_report(const char *path, int ok) {
    if (ok) {
        char toast[MOD_REGISTRY_PATH_SIZE + 16];
        snprintf(toast, sizeof(toast), "Hot reloaded: %s", path);
        gl_present_toast(toast);
    } else {
        port_log("hot reload: could not load %s\n", path);
    }
}

static void apply_change(const char *path, void *ctx) {
    if (!_strnicmp(path, "audio/", 6) || !_strnicmp(path, "sounds/", 7)) {
        audio_replacement_reload(path);
        return;
    }
    ChangeBatch *batch = ctx;
    if (!batch->started) {
        gl_backend_prepare_mod_changes();
        gl_model_update_override_paths();
        batch->started = 1;
    }

    if (_strnicmp(path, "models/", 7) == 0) {
        const char *name = path + 7;
        char *end;
        unsigned long id = strtoul(name, &end, 10);
        if (end != name && id < 0xffff && (!_stricmp(end, ".glb") || !_stricmp(end, ".json")) &&
            batch->model_id != (int)id) {
            gl_model_reload_override((uint16_t)id, path);
            batch->model_id = (int)id;
        } else if (end != name && *end == '/') {
            gl_backend_reload_model_texture(path);
        }
    } else if (!_strnicmp(path, "battlemap/battlemodel/6/", 24) || !_strnicmp(path, "battlebg/", 9) ||
               !_strnicmp(path, "worldmap/", 9)) {
        gl_backend_reload_model_texture(path);
    } else if (_strnicmp(path, "backgrounds/", 12) == 0) {
        const char *file = strrchr(path, '/') + 1;
        const char *extension = strrchr(file, '.');
        if (_stricmp(file, "bg.json") && (!extension || _stricmp(extension, ".png")))
            return;
        const char *name = path + 12;
        char *end;
        unsigned long id = strtoul(name, &end, 10);
        if (end == name || *end != '/' || id > 0xffff)
            return;
        if (batch->field_id != (int)id) {
            batch->field_id = (int)id;
            batch->root_seen = 0;
            memset(batch->cameras, 0, sizeof(batch->cameras));
        }
        const char *dir = end + 1;
        if (!_strnicmp(dir, "cam_", 4)) {
            const char *number = dir + 4;
            unsigned long camera = strtoul(number, &end, 10);
            if (end != number && *end == '/' && camera <= 255 && !batch->root_seen && !batch->cameras[camera]) {
                batch->cameras[camera] = 1;
                gl_backend_reload_background((int)id, (int)camera, path);
            }
        } else if (!batch->root_seen) {
            batch->root_seen = 1;
            gl_backend_reload_background((int)id, -1, path);
        }
    } else if (_strnicmp(path, "textures/", 9) == 0) {
        gl_backend_reload_texture(path);
    } else if (!_strnicmp(path, "ui/", 3) && !batch->ui_changed) {
        gl_backend_reload_ui_sprites();
        mod_watch_report("UI sprites", 1);
        batch->ui_changed = 1;
    }
}

static void watch_run(ModJob *base) {
    WatchJob *job = (WatchJob *)base;
    if (!job->force_scan && !mod_registry_watch_dirty(job->check_loose)) {
        job->unchanged = 1;
        return;
    }
    job->scan = mod_registry_scan_for_watch();
}

static void watch_discard(ModJob *base) {
    WatchJob *job = (WatchJob *)base;
    if (pending == job)
        pending = NULL;
    mod_registry_discard_scan(job->scan);
    free(job);
}

static void watch_complete(ModJob *base) {
    WatchJob *job = (WatchJob *)base;
    if (job->generation == generation && !job->unchanged) {
        if (!job->scan && !warned) {
            port_log("hot reload: could not scan mods; check mod.json and mods_order.json\n");
            warned = 1;
        } else if (job->scan) {
            warned = 0;
        }
        if (mod_registry_scans_match(previous, job->scan)) {
            ChangeBatch batch = {.model_id = -1, .field_id = -1};
            if (mod_registry_publish_scan(job->scan, apply_change, &batch) && !batch.started)
                mod_watch_report("mod registry", 1);
            job->scan = NULL;
        }
        mod_registry_discard_scan(previous);
        previous = job->scan;
        job->scan = NULL;
    }
    watch_discard(base);
}

void mod_watch_tick(uint32_t now_ms, int watch_assets) {
    if (pending || now_ms - last_poll < POLL_MS)
        return;
    last_poll = now_ms;
    const int order_changed = mod_registry_order_changed();
    if (!watch_assets && !order_changed && !previous)
        return;
    if (watch_assets)
        watch_ensure_change_handle();
    const int fs_signaled = watch_assets ? watch_drain_change_handle() : 0;
    const int fallback_due = watch_assets && (change_handle == INVALID_HANDLE_VALUE ||
                             now_ms - last_fallback_poll >= FALLBACK_POLL_MS);
    if (!order_changed && !previous && !fs_signaled && !fallback_due)
        return;
    if (fallback_due)
        last_fallback_poll = now_ms;
    WatchJob *job = calloc(1, sizeof(*job));
    if (!job)
        return;
    job->base.run = watch_run;
    job->base.complete = watch_complete;
    job->base.discard = watch_discard;
    job->generation = generation;
    job->force_scan = order_changed || previous != NULL || fs_signaled;
    job->check_loose = watch_assets && (change_handle == INVALID_HANDLE_VALUE || fallback_due);
    pending = job;
    mod_worker_submit(&job->base, 0);
}

void mod_watch_reset(void) {
    generation++;
    mod_registry_discard_scan(previous);
    previous = NULL;
    warned = 0;
    last_fallback_poll = 0;
    watch_drain_change_handle();
}
