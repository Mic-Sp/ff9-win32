#ifndef WIN32_MOD_REGISTRY_H
#define WIN32_MOD_REGISTRY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MOD_REGISTRY_PATH_SIZE = 260 };

typedef struct {
    char id[128], name[128], version[64], author[128], description[512];
    int enabled, priority;
} ModRegistryInfo;

typedef struct {
    char path[MOD_REGISTRY_PATH_SIZE];
    int provider_count;
} ModRegistryConflict;

/* Writes are serialized on the game thread. Init scans without saving user preferences. */
int mod_registry_init(void);
int mod_registry_reload(void);
int mod_registry_toggle(int idx);
int mod_registry_move(int idx, int direction);

typedef enum {
    MOD_PACK_NATIVE, MOD_PACK_STEAM, MOD_PACK_MOGURI_STEAM, MOD_PACK_MOGURI, MOD_PACK_COUNT
} ModPackProfile;

const char *mod_registry_pack_name(ModPackProfile profile);
int mod_registry_pack_available(ModPackProfile profile);
int mod_registry_set_pack(ModPackProfile profile);
/* Returns the selected profile, or MOD_PACK_COUNT on failure. */
ModPackProfile mod_registry_cycle_pack(void);

/* Thread-safe lookups return copies that remain valid after a reload. An invalid
 * mod index returns an info struct with an empty id. Paths are relative to the game cwd. */
int mod_registry_resolve(const char *rel_path, char *out, size_t out_size);
/* A portrait may reference a sheet through a sibling .rect. Both files must
 * come from the same provider. A standalone PNG leaves rect empty. */
int mod_registry_resolve_ui(const char *folder, const char *sprite,
                            char image[MOD_REGISTRY_PATH_SIZE], char rect[MOD_REGISTRY_PATH_SIZE]);
int mod_registry_get_count(void);
ModRegistryInfo mod_registry_get_info(int idx);
int mod_registry_get_conflict_count(void);
int mod_registry_get_conflict(int idx, ModRegistryConflict *out);
ModRegistryInfo mod_registry_get_conflict_provider(int idx, int provider);

/* Worker-built snapshots for the watcher. Publishing consumes the snapshot and
 * reports changed winning paths on the game thread, after the index is visible. */
typedef struct ModRegistryScan ModRegistryScan;
int mod_registry_order_changed(void);
int mod_registry_watch_dirty(int check_loose);
ModRegistryScan *mod_registry_scan_for_watch(void);
void mod_registry_discard_scan(ModRegistryScan *scan);
int mod_registry_scans_match(const ModRegistryScan *a, const ModRegistryScan *b);
int mod_registry_publish_scan(ModRegistryScan *scan, void (*changed)(const char *path, void *ctx), void *ctx);

/* Walk winning paths under a prefix, for renderer prewarming. Start cursor at 0.
 * Used on the game thread so the index stays stable for the duration of the walk. */
int mod_registry_next_path(const char *prefix, size_t *cursor, char out[MOD_REGISTRY_PATH_SIZE]);

#ifdef __cplusplus
}
#endif

#endif
