/* Index of Win32 runtime overrides and the user's mod order. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include "mod_json.h"
#include "mod_registry.h"
#include "psx_runtime.h"

#define MOD_ROOT "./mods"
#define ORDER_PATH MOD_ROOT "/mods_order.json"
#define MANIFEST_NAME ".ff9_manifest"

typedef struct {
    ModRegistryInfo info;
    char folder[MOD_REGISTRY_PATH_SIZE];
    int order;
    int has_manifest;
    FILETIME modjson_mtime;
    FILETIME manifest_mtime;
    DWORD manifest_size_hi, manifest_size_lo;
} ModFolder;

typedef struct {
    char path[MOD_REGISTRY_PATH_SIZE];
    int owner; /* index into Registry.mods, or mod_count for the flat fallback */
    FILETIME mtime;
    DWORD size_hi, size_lo;
} OverrideFile;

typedef struct {
    size_t first;
    int providers;
} Conflict;

typedef struct ModRegistryScan {
    ModFolder *mods;
    int mod_count;
    size_t mod_capacity;
    OverrideFile *files;
    size_t file_count, file_capacity;
    Conflict *conflicts;
    int conflict_count;
    size_t conflict_capacity;
    FILETIME order_mtime;
    int order_exists;
} Registry;

static SRWLOCK registry_lock = SRWLOCK_INIT;
static Registry registry;

static int read_order_stamp(Registry *r, const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (GetFileAttributesExA(path, GetFileExInfoStandard, &data)) {
        r->order_exists = 1;
        r->order_mtime = data.ftLastWriteTime;
        return 1;
    }
    DWORD err = GetLastError();
    r->order_exists = 0;
    r->order_mtime = (FILETIME){0};
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
}

static int same_order_stamp(const Registry *a, const Registry *b) {
    return a->order_exists == b->order_exists &&
           CompareFileTime(&a->order_mtime, &b->order_mtime) == 0;
}

static int order_stamp_current(const Registry *r) {
    Registry stamp = {0};
    return read_order_stamp(&stamp, ORDER_PATH) && same_order_stamp(r, &stamp);
}

int mod_registry_order_changed(void) {
    return !order_stamp_current(&registry);
}

static void registry_free(Registry *r) {
    free(r->mods);
    free(r->files);
    free(r->conflicts);
}

static void *grow_array(void *entries, size_t *capacity, size_t count, size_t item_size) {
    if (count < *capacity)
        return entries;
    size_t next = *capacity ? *capacity * 2 : 16;
    if (next > SIZE_MAX / item_size)
        return NULL;
    void *grown = realloc(entries, next * item_size);
    if (grown)
        *capacity = next;
    return grown;
}

static JVal *read_json(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    JVal *root = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        if (size > 0 && size <= 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
            char *buf = malloc((size_t)size + 1);
            if (buf && fread(buf, 1, (size_t)size, f) == (size_t)size) {
                buf[size] = '\0';
                const char *begin = buf;
                if (size >= 3 && memcmp(buf, "\xef\xbb\xbf", 3) == 0)
                    begin += 3;
                JParser parser = {begin, buf + size, 0};
                root = j_parse_value(&parser);
                j_skip_ws(&parser);
                if (parser.p != parser.end) {
                    jval_free(root);
                    root = NULL;
                }
            }
            free(buf);
        }
    }
    fclose(f);
    return root;
}

static int read_priority(const JVal *obj, int fallback) {
    const JVal *v = j_get(obj, "priority");
    if (v && v->type == J_NUM && v->u.num >= INT_MIN && v->u.num <= INT_MAX &&
        v->u.num == (int)v->u.num)
        return (int)v->u.num;
    return fallback;
}

static int find_mod(const Registry *r, const char *id) {
    for (int i = 0; i < r->mod_count; i++)
        if (_stricmp(r->mods[i].info.id, id) == 0)
            return i;
    return -1;
}

static void apply_order(ModFolder *mod, const JVal *order) {
    for (int i = 0; j_at(order, i); i++) {
        const JVal *entry = j_at(order, i);
        const char *id = j_str(j_get(entry, "id"));
        if (id && _stricmp(id, mod->info.id) == 0) {
            mod->info.enabled = j_bool(j_get(entry, "enabled"), mod->info.enabled);
            mod->info.priority = read_priority(entry, mod->info.priority);
            mod->order = i;
            return;
        }
    }
}

static int known_folder(const char *folder) {
    int found = 0;
    AcquireSRWLockShared(&registry_lock);
    for (int i = 0; i < registry.mod_count && !found; i++)
        found = _stricmp(registry.mods[i].folder, folder) == 0;
    ReleaseSRWLockShared(&registry_lock);
    return found;
}

static int scan_manifest(Registry *r, const char *folder, const JVal *order, int watching) {
    char path[MOD_REGISTRY_PATH_SIZE];
    int n = snprintf(path, sizeof(path), MOD_ROOT "/%s/mod.json", folder);
    if (n < 0 || (size_t)n >= sizeof(path))
        return 1;
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 1;

    JVal *root = read_json(path);
    const char *id = j_str(j_get(root, "id"));
    ModFolder mod = {0};
    if (!id || !*id || strlen(id) >= sizeof(mod.info.id)) {
        if (!watching)
            port_log("mod_registry: warning: ignoring %s (invalid or missing id)\n", path);
        jval_free(root);
        return !watching || !known_folder(folder);
    }
    const char *name = j_str(j_get(root, "name"));
    const char *version = j_str(j_get(root, "version"));
    const char *author = j_str(j_get(root, "author"));
    const char *description = j_str(j_get(root, "description"));
    strcpy(mod.info.id, id);
    snprintf(mod.info.name, sizeof(mod.info.name), "%s", name && *name ? name : id);
    snprintf(mod.info.version, sizeof(mod.info.version), "%s", version ? version : "");
    snprintf(mod.info.author, sizeof(mod.info.author), "%s", author ? author : "");
    snprintf(mod.info.description, sizeof(mod.info.description), "%s", description ? description : "");
    mod.info.enabled = j_bool(j_get(root, "enabled"), 1);
    mod.info.priority = read_priority(root, 0);
    strcpy(mod.folder, folder);
    mod.order = INT_MAX;
    mod.modjson_mtime = data.ftLastWriteTime;
    apply_order(&mod, order);
    jval_free(root);

    int duplicate = find_mod(r, mod.info.id);
    if (duplicate >= 0) {
        ModFolder *previous = &r->mods[duplicate];
        if (strcmp(mod.folder, previous->folder) < 0) {
            if (!watching) port_log("mod_registry: warning: duplicate id %s, ignoring folder %s\n",
                     mod.info.id, previous->folder);
            *previous = mod;
        } else {
            if (!watching) port_log("mod_registry: warning: duplicate id %s, ignoring folder %s\n",
                     mod.info.id, mod.folder);
        }
        return 1;
    }
    ModFolder *mods = grow_array(r->mods, &r->mod_capacity, r->mod_count, sizeof(*mods));
    if (!mods)
        return 0;
    r->mods = mods;
    r->mods[r->mod_count++] = mod;
    return 1;
}

static int by_priority(const void *a, const void *b) {
    const ModFolder *left = a, *right = b;
    if (left->info.priority != right->info.priority)
        return left->info.priority > right->info.priority ? -1 : 1;
    if (left->order != right->order)
        return left->order < right->order ? -1 : 1;
    return _stricmp(left->info.id, right->info.id);
}

static int scan_mods(Registry *r, const JVal *order, int watching) {
    WIN32_FIND_DATAA item;
    HANDLE dir = FindFirstFileA(MOD_ROOT "/*", &item);
    if (dir == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    int ok = 1;
    do {
        if ((item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            item.cFileName[0] != '_' && item.cFileName[0] != '.')
            ok = scan_manifest(r, item.cFileName, order, watching);
    } while (ok && FindNextFileA(dir, &item));
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(dir);
    if (r->mod_count > 1)
        qsort(r->mods, r->mod_count, sizeof(*r->mods), by_priority);
    return ok;
}

static int full_path(const Registry *r, int owner, const char *rel, char *out, size_t size) {
    int n = owner == r->mod_count
        ? snprintf(out, size, MOD_ROOT "/%s", rel)
        : snprintf(out, size, MOD_ROOT "/%s/%s", r->mods[owner].folder, rel);
    return n >= 0 && (size_t)n < size;
}

static int index_file(Registry *r, int owner, const char *rel, const WIN32_FIND_DATAA *item) {
    OverrideFile *files = grow_array(r->files, &r->file_capacity, r->file_count, sizeof(*files));
    if (!files)
        return 0;
    r->files = files;
    OverrideFile *file = &r->files[r->file_count++];
    strcpy(file->path, rel);
    file->owner = owner;
    file->mtime = item->ftLastWriteTime;
    file->size_hi = item->nFileSizeHigh;
    file->size_lo = item->nFileSizeLow;
    return 1;
}

/* The model and texture scans stay shallow so dumps stay out of the index. */
static int is_audio_asset(const char *path) {
    const size_t n = strlen(path);
    return (n >= 4 && !_stricmp(path + n - 4, ".ogg"))
        || (n >= 10 && !_stricmp(path + n - 10, ".loop.json"));
}

enum IndexDepth { INDEX_SHALLOW, INDEX_RECURSIVE, INDEX_AUDIO, INDEX_PNG_TREE, INDEX_UI };

static int index_asset(enum IndexDepth depth, const char *path) {
    if (depth == INDEX_AUDIO)
        return is_audio_asset(path);
    if (depth == INDEX_PNG_TREE || depth == INDEX_UI) {
        const char *ext = strrchr(path, '.');
        return ext && (!_stricmp(ext, ".png") ||
                       (depth == INDEX_UI && (!_stricmp(ext, ".rect") || !_stricmp(ext, ".tsv"))));
    }
    return 1;
}

static int index_directory(Registry *r, int owner, const char *rel, const char *pattern, enum IndexDepth recursive) {
    char search[MOD_REGISTRY_PATH_SIZE], spec[MOD_REGISTRY_PATH_SIZE];
    int n = snprintf(spec, sizeof(spec), "%s/%s", rel, pattern);
    if (n < 0 || (size_t)n >= sizeof(spec) || !full_path(r, owner, spec, search, sizeof(search)))
        return 1;
    WIN32_FIND_DATAA item;
    HANDLE dir = FindFirstFileA(search, &item);
    if (dir == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY;
    }
    int ok = 1;
    do {
        if (!strcmp(item.cFileName, ".") || !strcmp(item.cFileName, ".."))
            continue;
        char child[MOD_REGISTRY_PATH_SIZE], path[MOD_REGISTRY_PATH_SIZE];
        n = snprintf(child, sizeof(child), "%s/%s", rel, item.cFileName);
        if (n < 0 || (size_t)n >= sizeof(child) || !full_path(r, owner, child, path, sizeof(path)))
            continue;
        if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (recursive && !(item.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                ok = index_directory(r, owner, child, "*", recursive);
        } else if (index_asset(recursive, child)) {
            ok = index_file(r, owner, child, &item);
        }
    } while (ok && FindNextFileA(dir, &item));
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(dir);
    return ok;
}

static int by_path(const void *a, const void *b) {
    const OverrideFile *left = a, *right = b;
    int path = _stricmp(left->path, right->path);
    if (path)
        return path;
    if (left->owner != right->owner)
        return left->owner < right->owner ? -1 : 1;
    return strcmp(left->path, right->path);
}

static int env_flag_enabled(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

static int normalize_path(const char *input, char out[MOD_REGISTRY_PATH_SIZE]);

static int index_from_manifest(Registry *r, int owner, const char *manifest_path,
                               const WIN32_FILE_ATTRIBUTE_DATA *mdata) {
    if (mdata->nFileSizeHigh != 0 || mdata->nFileSizeLow > 64u * 1024u * 1024u)
        return 0;
    FILE *f = fopen(manifest_path, "rb");
    if (!f)
        return 0;
    size_t size = (size_t)mdata->nFileSizeLow;
    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(f);
        return 0;
    }
    size_t got = size ? fread(buf, 1, size, f) : 0;
    fclose(f);
    if (got != size) {
        free(buf);
        return 0;
    }
    buf[size] = '\0';

    size_t start_count = r->file_count;
    int ok = 1;
    char *p = buf;
    if (size >= 3 && memcmp(p, "\xef\xbb\xbf", 3) == 0)
        p += 3;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol)
            *eol = '\0';
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t'))
            p[--len] = '\0';
        if (len > 0 && p[0] != '#') {
            WIN32_FIND_DATAA item;
            memset(&item, 0, sizeof(item));
            const char *rel = p;
            char *tab1 = strchr(p, '\t');
            char *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
            if (tab1 && tab2) {
                char *end1 = NULL, *end2 = NULL;
                unsigned long long mtime64 = strtoull(p, &end1, 16);
                unsigned long long size64 = strtoull(tab1 + 1, &end2, 16);
                if (end1 != tab1 || end2 != tab2) {
                    ok = 0;
                    break;
                }
                item.ftLastWriteTime.dwHighDateTime = (DWORD)(mtime64 >> 32);
                item.ftLastWriteTime.dwLowDateTime = (DWORD)(mtime64 & 0xFFFFFFFFu);
                item.nFileSizeHigh = (DWORD)(size64 >> 32);
                item.nFileSizeLow = (DWORD)(size64 & 0xFFFFFFFFu);
                rel = tab2 + 1;
            } else {
                item.ftLastWriteTime = mdata->ftLastWriteTime;
            }
            char norm[MOD_REGISTRY_PATH_SIZE];
            if (!normalize_path(rel, norm) || !index_file(r, owner, norm, &item)) {
                ok = 0;
                break;
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    free(buf);
    if (!ok) {
        r->file_count = start_count;
        return 0;
    }
    r->mods[owner].has_manifest = 1;
    r->mods[owner].manifest_mtime = mdata->ftLastWriteTime;
    r->mods[owner].manifest_size_hi = mdata->nFileSizeHigh;
    r->mods[owner].manifest_size_lo = mdata->nFileSizeLow;
    return 1;
}

static int index_overrides(Registry *r) {
    const int force_scan = env_flag_enabled("FF9_MOD_FORCE_SCAN");
    for (int i = 0; i <= r->mod_count; i++) {
        if (i < r->mod_count && !r->mods[i].info.enabled)
            continue;
        if (i < r->mod_count) {
            r->mods[i].has_manifest = 0;
            if (!force_scan) {
                char mpath[MOD_REGISTRY_PATH_SIZE];
                int n = snprintf(mpath, sizeof(mpath), MOD_ROOT "/%s/" MANIFEST_NAME, r->mods[i].folder);
                WIN32_FILE_ATTRIBUTE_DATA mdata;
                if (n > 0 && (size_t)n < sizeof(mpath) &&
                    GetFileAttributesExA(mpath, GetFileExInfoStandard, &mdata) &&
                    !(mdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    CompareFileTime(&mdata.ftLastWriteTime, &r->mods[i].modjson_mtime) >= 0 &&
                    index_from_manifest(r, i, mpath, &mdata))
                    continue;
            }
        }
        if (!index_directory(r, i, "models", "*.glb", INDEX_SHALLOW) ||
            !index_directory(r, i, "models", "*.json", INDEX_SHALLOW) ||
            !index_directory(r, i, "models", "*", INDEX_PNG_TREE) ||
            !index_directory(r, i, "battlemap/battlemodel/6", "*", INDEX_PNG_TREE) ||
            !index_directory(r, i, "battlebg", "*", INDEX_PNG_TREE) ||
            !index_directory(r, i, "worldmap", "*", INDEX_PNG_TREE) ||
            !index_directory(r, i, "ui", "*", INDEX_UI) ||
            !index_directory(r, i, "textures", "*.png", INDEX_SHALLOW) ||
            !index_directory(r, i, "backgrounds", "*", INDEX_RECURSIVE) ||
            !index_directory(r, i, "audio", "*", INDEX_AUDIO) ||
            !index_directory(r, i, "sounds", "*", INDEX_AUDIO))
            return 0;
        for (int disc = 1; disc <= 4; disc++) {
            char rel[16];
            snprintf(rel, sizeof(rel), "disc%d", disc);
            if (!index_directory(r, i, rel, "patch.bin", INDEX_SHALLOW))
                return 0;
        }
    }
    if (r->file_count > 1)
        qsort(r->files, r->file_count, sizeof(*r->files), by_path);

    /* Collapse case variants within one provider before counting collisions. */
    size_t kept = 0;
    for (size_t i = 0; i < r->file_count; i++) {
        if (kept && r->files[i].owner == r->files[kept - 1].owner &&
            _stricmp(r->files[i].path, r->files[kept - 1].path) == 0)
            continue;
        r->files[kept++] = r->files[i];
    }
    r->file_count = kept;
    for (size_t first = 0, end; first < kept; first = end) {
        for (end = first + 1; end < kept && _stricmp(r->files[first].path, r->files[end].path) == 0; end++) {}
        int providers = (int)(end - first) - (r->files[end - 1].owner == r->mod_count);
        if (providers < 2)
            continue;
        Conflict *conflicts = grow_array(r->conflicts, &r->conflict_capacity,
                                         r->conflict_count, sizeof(*conflicts));
        if (!conflicts)
            return 0;
        r->conflicts = conflicts;
        r->conflicts[r->conflict_count++] = (Conflict){first, providers};
    }
    return 1;
}

static void write_id(FILE *f, const char *id) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (*p < 0x20)
            fprintf(f, "\\u%04x", (unsigned)*p);
        else {
            if (*p == '"' || *p == '\\')
                fputc('\\', f);
            fputc(*p, f);
        }
    }
    fputc('"', f);
}

static void write_order_entry(FILE *f, int *count, const char *id, int enabled, int priority) {
    fputs((*count)++ ? ",\n  {\"id\": " : "\n  {\"id\": ", f);
    write_id(f, id);
    fprintf(f, ", \"enabled\": %s, \"priority\": %d}", enabled ? "true" : "false", priority);
}

static int save_order(Registry *r, const JVal *previous) {
    if (r->mod_count == 0 && !j_at(previous, 0)) {
        DWORD attrs = GetFileAttributesA(MOD_ROOT);
        if (attrs == INVALID_FILE_ATTRIBUTES)
            return 1;
    }
    char temp[MAX_PATH];
    if (!GetTempFileNameA(MOD_ROOT, "ord", 0, temp))
        return 0;
    FILE *f = fopen(temp, "wb");
    int ok = 0;
    if (f) {
        fputc('[', f);
        int count = 0;
        for (int i = 0; i < r->mod_count; i++) {
            const ModRegistryInfo *info = &r->mods[i].info;
            write_order_entry(f, &count, info->id, info->enabled, info->priority);
        }
        for (size_t i = 0; j_at(previous, i); i++) {
            const JVal *entry = j_at(previous, i);
            const char *id = j_str(j_get(entry, "id"));
            if (id && *id && find_mod(r, id) < 0)
                write_order_entry(f, &count, id, j_bool(j_get(entry, "enabled"), 1), read_priority(entry, 0));
        }
        fputs(count ? "\n]\n" : "]\n", f);
        ok = !ferror(f);
        if (fclose(f) != 0)
            ok = 0;
    }
    if (ok && order_stamp_current(r) && read_order_stamp(r, temp) &&
        MoveFileExA(temp, ORDER_PATH, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return 1;
    DeleteFileA(temp);
    return 0;
}

static Registry publish_registry(Registry next) {
    AcquireSRWLockExclusive(&registry_lock);
    Registry old = registry;
    registry = next;
    ReleaseSRWLockExclusive(&registry_lock);
    return old;
}

static size_t next_winner(const Registry *r, size_t i);

static void log_conflicts(const Registry *r) {
    const int verbose = env_flag_enabled("FF9_MOD_VERBOSE");
    size_t unique_assets = 0;
    for (size_t i = 0; i < r->file_count; i = next_winner(r, i))
        unique_assets++;
    int enabled_mods = 0;
    for (int i = 0; i < r->mod_count; i++)
        if (r->mods[i].info.enabled)
            enabled_mods++;
    int layered = 0, ties = 0;
    for (int i = 0; i < r->conflict_count; i++) {
        Conflict conflict = r->conflicts[i];
        const OverrideFile *file = &r->files[conflict.first];
        const int winner_prio = r->mods[file[0].owner].info.priority;
        const int is_tie = conflict.providers > 1 &&
                           r->mods[file[1].owner].info.priority == winner_prio;
        if (is_tie)
            ties++;
        else
            layered++;
        if (is_tie || verbose) {
            port_log("mod_registry: %s: %s provided by %d enabled mods, winner: %s\n",
                     is_tie ? "warning (equal-priority tie)" : "override",
                     file->path, conflict.providers, r->mods[file->owner].info.id);
            for (int j = 1; j < conflict.providers; j++)
                port_log("mod_registry:   overridden mod: %s\n", r->mods[file[j].owner].info.id);
        }
    }
    port_log("mod_registry: indexed %lu assets across %d enabled mods (%d layered overrides, %d equal-priority ties)\n",
             (unsigned long)unique_assets, enabled_mods, layered, ties);
}

static int update_registry(int save, int idx, int direction) {
    Registry next = {0};
    if (!read_order_stamp(&next, ORDER_PATH))
        return 0;
    JVal *order = read_json(ORDER_PATH);
    int ok;
    if (idx < 0) {
        ok = scan_mods(&next, order, 0);
    } else {
        int count = registry.mod_count;
        int adjacent = idx + direction;
        ok = idx < count && adjacent >= 0 && adjacent < count;
        if (ok) {
            next.mods = malloc(count * sizeof(*next.mods));
            ok = next.mods != NULL;
        }
        if (ok) {
            next.mod_count = count;
            memcpy(next.mods, registry.mods, count * sizeof(*next.mods));
            if (direction) {
                /* Keep the priority values at their display positions. The saved
                 * array keeps their new order when two values are equal. */
                ModFolder moved = next.mods[idx];
                int priority = next.mods[adjacent].info.priority;
                next.mods[idx] = next.mods[adjacent];
                next.mods[idx].info.priority = moved.info.priority;
                next.mods[adjacent] = moved;
                next.mods[adjacent].info.priority = priority;
            } else {
                next.mods[idx].info.enabled = !next.mods[idx].info.enabled;
            }
        }
    }

    ok = ok && index_overrides(&next);
    if (!ok)
        port_log("mod_registry: could not index " MOD_ROOT "\n");
    if (ok && save && !save_order(&next, order)) {
        port_log("mod_registry: could not save " ORDER_PATH "\n");
        ok = 0;
    }
    jval_free(order);
    if (!ok) {
        registry_free(&next);
        return 0;
    }

    Registry old = publish_registry(next);
    registry_free(&old);
    log_conflicts(&next);
    return 1;
}

int mod_registry_init(void) {
    return update_registry(0, -1, 0);
}

int mod_registry_reload(void) {
    return update_registry(1, -1, 0);
}

int mod_registry_toggle(int idx) {
    return idx >= 0 && update_registry(1, idx, 0);
}

int mod_registry_move(int idx, int direction) {
    return idx >= 0 && idx < INT_MAX && (direction == -1 || direction == 1) &&
           update_registry(1, idx, direction);
}

static const char *const pack_names[] = {
    "Native PS1", "Steam HD", "Moguri + Steam HD", "Moguri Only"
};

const char *mod_registry_pack_name(ModPackProfile profile) {
    return (unsigned)profile < MOD_PACK_COUNT ? pack_names[profile] : "";
}

static int pack_available(ModPackProfile profile, int steam, int moguri) {
    switch (profile) {
    case MOD_PACK_NATIVE: return 1;
    case MOD_PACK_STEAM: return steam >= 0;
    case MOD_PACK_MOGURI_STEAM: return steam >= 0 && moguri >= 0;
    case MOD_PACK_MOGURI: return moguri >= 0;
    default: return 0;
    }
}

int mod_registry_pack_available(ModPackProfile profile) {
    return pack_available(profile, find_mod(&registry, "steam_imported"),
                          find_mod(&registry, "moguri_imported"));
}

static ModPackProfile select_pack(ModPackProfile profile) {
    Registry next = {0};
    if (!read_order_stamp(&next, ORDER_PATH))
        return MOD_PACK_COUNT;
    JVal *order = read_json(ORDER_PATH);
    int ok = (!next.order_exists || (order && order->type == J_ARR)) && scan_mods(&next, order, 1);
    if (ok) {
        const int steam = find_mod(&next, "steam_imported");
        const int moguri = find_mod(&next, "moguri_imported");
        if (profile == MOD_PACK_COUNT) {
            const int steam_on = steam >= 0 && next.mods[steam].info.enabled;
            const int moguri_on = moguri >= 0 && next.mods[moguri].info.enabled;
            profile = moguri_on ? (steam_on ? MOD_PACK_MOGURI_STEAM : MOD_PACK_MOGURI)
                                : (steam_on ? MOD_PACK_STEAM : MOD_PACK_NATIVE);
            do {
                profile = (profile + 1) % MOD_PACK_COUNT;
            } while (!pack_available(profile, steam, moguri));
        }
        ok = pack_available(profile, steam, moguri);
        if (ok) {
            if (steam >= 0)
                next.mods[steam].info.enabled = profile == MOD_PACK_STEAM || profile == MOD_PACK_MOGURI_STEAM;
            if (moguri >= 0)
                next.mods[moguri].info.enabled = profile == MOD_PACK_MOGURI || profile == MOD_PACK_MOGURI_STEAM;
            if (profile == MOD_PACK_MOGURI_STEAM && next.mods[moguri].info.priority <= next.mods[steam].info.priority) {
                if (next.mods[steam].info.priority == INT_MAX)
                    next.mods[steam].info.priority--;
                next.mods[moguri].info.priority = next.mods[steam].info.priority + 1;
                qsort(next.mods, next.mod_count, sizeof(*next.mods), by_priority);
            }
            ok = index_overrides(&next) && save_order(&next, order);
        }
    }
    jval_free(order);
    if (!ok) {
        registry_free(&next);
        return MOD_PACK_COUNT;
    }
    Registry old = publish_registry(next);
    registry_free(&old);
    return profile;
}

int mod_registry_set_pack(ModPackProfile profile) {
    return (unsigned)profile < MOD_PACK_COUNT && select_pack(profile) != MOD_PACK_COUNT;
}

ModPackProfile mod_registry_cycle_pack(void) {
    return select_pack(MOD_PACK_COUNT);
}

static int normalize_path(const char *input, char out[MOD_REGISTRY_PATH_SIZE]) {
    if (*input == '/' || *input == '\\')
        return 0;
    size_t used = 0;
    while (*input) {
        size_t len = strcspn(input, "/\\");
        if (memchr(input, ':', len) || (len == 2 && input[0] == '.' && input[1] == '.'))
            return 0;
        if (len != 1 || *input != '.') {
            if (used + len + 1 >= MOD_REGISTRY_PATH_SIZE)
                return 0;
            if (used)
                out[used++] = '/';
            memcpy(out + used, input, len);
            used += len;
        }
        input += len;
        while (*input == '/' || *input == '\\')
            input++;
    }
    out[used] = '\0';
    return used != 0;
}

static size_t lower_bound(const Registry *r, const char *path) {
    size_t lo = 0, hi = r->file_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (_stricmp(r->files[mid].path, path) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

int mod_registry_resolve(const char *rel_path, char *out, size_t size) {
    char rel[MOD_REGISTRY_PATH_SIZE];
    if (!rel_path || !out || !size || !normalize_path(rel_path, rel))
        return 0;
    AcquireSRWLockShared(&registry_lock);
    size_t pos = lower_bound(&registry, rel);
    int found = pos < registry.file_count && _stricmp(registry.files[pos].path, rel) == 0 &&
                full_path(&registry, registry.files[pos].owner, registry.files[pos].path, out, size);
    ReleaseSRWLockShared(&registry_lock);
    return found;
}

int mod_registry_resolve_ui(const char *folder, const char *sprite,
                            char image[MOD_REGISTRY_PATH_SIZE], char rect[MOD_REGISTRY_PATH_SIZE]) {
    char png[MOD_REGISTRY_PATH_SIZE], sidecar[MOD_REGISTRY_PATH_SIZE];
    const char *sheet = "ui/portraits/face_atlas.png";
    snprintf(png, sizeof(png), "ui/%s/%s.png", folder, sprite);
    snprintf(sidecar, sizeof(sidecar), "ui/%s/%s.rect", folder, sprite);
    rect[0] = 0;

    AcquireSRWLockShared(&registry_lock);
    const Registry *r = &registry;
    size_t i = lower_bound(r, png);
    const OverrideFile *direct = i < r->file_count && !_stricmp(r->files[i].path, png) ? &r->files[i] : NULL;
    int found = 0;
    if (!_stricmp(folder, "portraits")) {
        size_t s = lower_bound(r, sheet);
        for (size_t j = lower_bound(r, sidecar); j < r->file_count && !_stricmp(r->files[j].path, sidecar); j++) {
            const OverrideFile *candidate = &r->files[j];
            if (direct && candidate->owner > direct->owner)
                break;
            while (s < r->file_count && !_stricmp(r->files[s].path, sheet) && r->files[s].owner < candidate->owner)
                s++;
            if (s < r->file_count && !_stricmp(r->files[s].path, sheet) && r->files[s].owner == candidate->owner) {
                found = full_path(r, candidate->owner, r->files[s].path, image, MOD_REGISTRY_PATH_SIZE) &&
                        full_path(r, candidate->owner, candidate->path, rect, MOD_REGISTRY_PATH_SIZE);
                break;
            }
        }
    }
    if (!found) {
        rect[0] = 0;
        found = direct && full_path(r, direct->owner, direct->path, image, MOD_REGISTRY_PATH_SIZE);
    }
    ReleaseSRWLockShared(&registry_lock);
    return found;
}

int mod_registry_next_path(const char *prefix, size_t *cursor, char out[MOD_REGISTRY_PATH_SIZE]) {
    AcquireSRWLockShared(&registry_lock);
    size_t pos = *cursor ? *cursor : lower_bound(&registry, prefix);
    int found = pos < registry.file_count && _strnicmp(registry.files[pos].path, prefix, strlen(prefix)) == 0;
    if (found) {
        strcpy(out, registry.files[pos].path);
        do {
            pos++;
        } while (pos < registry.file_count && _stricmp(registry.files[pos].path, out) == 0);
        *cursor = pos;
    }
    ReleaseSRWLockShared(&registry_lock);
    return found;
}

int mod_registry_get_count(void) {
    AcquireSRWLockShared(&registry_lock);
    int count = registry.mod_count;
    ReleaseSRWLockShared(&registry_lock);
    return count;
}

ModRegistryInfo mod_registry_get_info(int idx) {
    ModRegistryInfo info = {0};
    AcquireSRWLockShared(&registry_lock);
    if (idx >= 0 && idx < registry.mod_count)
        info = registry.mods[idx].info;
    ReleaseSRWLockShared(&registry_lock);
    return info;
}

int mod_registry_get_conflict_count(void) {
    AcquireSRWLockShared(&registry_lock);
    int count = registry.conflict_count;
    ReleaseSRWLockShared(&registry_lock);
    return count;
}

int mod_registry_get_conflict(int idx, ModRegistryConflict *out) {
    AcquireSRWLockShared(&registry_lock);
    int found = idx >= 0 && idx < registry.conflict_count;
    if (found) {
        Conflict c = registry.conflicts[idx];
        strcpy(out->path, registry.files[c.first].path);
        out->provider_count = c.providers;
    }
    ReleaseSRWLockShared(&registry_lock);
    return found;
}

ModRegistryInfo mod_registry_get_conflict_provider(int idx, int provider) {
    ModRegistryInfo info = {0};
    AcquireSRWLockShared(&registry_lock);
    if (idx >= 0 && idx < registry.conflict_count && provider >= 0 &&
        provider < registry.conflicts[idx].providers) {
        size_t pos = registry.conflicts[idx].first + provider;
        info = registry.mods[registry.files[pos].owner].info;
    }
    ReleaseSRWLockShared(&registry_lock);
    return info;
}


/* Fast pre-check for the watch worker: checks mods_order.json and top-level
 * mod.json / .ff9_manifest stamps without walking large manifest-backed trees. */
int mod_registry_watch_dirty(int check_loose) {
    typedef struct {
        char folder[MOD_REGISTRY_PATH_SIZE];
        int enabled;
        int has_manifest;
        FILETIME modjson_mtime;
        FILETIME manifest_mtime;
        DWORD manifest_size_hi, manifest_size_lo;
    } WatchModSnap;

    int mod_count = 0;
    int order_exists = 0;
    FILETIME order_mtime = {0};
    WatchModSnap *snaps = NULL;

    AcquireSRWLockShared(&registry_lock);
    order_exists = registry.order_exists;
    order_mtime = registry.order_mtime;
    mod_count = registry.mod_count;
    if (mod_count > 0) {
        snaps = malloc((size_t)mod_count * sizeof(*snaps));
        if (snaps) {
            for (int i = 0; i < mod_count; i++) {
                strcpy(snaps[i].folder, registry.mods[i].folder);
                snaps[i].enabled = registry.mods[i].info.enabled;
                snaps[i].has_manifest = registry.mods[i].has_manifest;
                snaps[i].modjson_mtime = registry.mods[i].modjson_mtime;
                snaps[i].manifest_mtime = registry.mods[i].manifest_mtime;
                snaps[i].manifest_size_hi = registry.mods[i].manifest_size_hi;
                snaps[i].manifest_size_lo = registry.mods[i].manifest_size_lo;
            }
        }
    }
    ReleaseSRWLockShared(&registry_lock);

    if (mod_count > 0 && !snaps)
        return 1;

    Registry order_cur = {0};
    if (!read_order_stamp(&order_cur, ORDER_PATH) ||
        order_cur.order_exists != order_exists ||
        CompareFileTime(&order_cur.order_mtime, &order_mtime) != 0) {
        free(snaps);
        return 1;
    }

    int dirty = 0;
    int seen_mods = 0;
    int has_enabled_loose = 0;
    WIN32_FIND_DATAA item;
    HANDLE dir = FindFirstFileA(MOD_ROOT "/*", &item);
    if (dir == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        dirty = !(err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) || mod_count != 0;
    } else {
        do {
            if (!(item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                item.cFileName[0] == '_' || item.cFileName[0] == '.')
                continue;
            char path[MOD_REGISTRY_PATH_SIZE];
            int n = snprintf(path, sizeof(path), MOD_ROOT "/%s/mod.json", item.cFileName);
            WIN32_FILE_ATTRIBUTE_DATA data;
            if (n < 0 || (size_t)n >= sizeof(path) ||
                !GetFileAttributesExA(path, GetFileExInfoStandard, &data) ||
                (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            seen_mods++;
            int match = -1;
            for (int i = 0; i < mod_count; i++) {
                if (_stricmp(snaps[i].folder, item.cFileName) == 0) {
                    match = i;
                    break;
                }
            }
            if (match < 0 || CompareFileTime(&data.ftLastWriteTime, &snaps[match].modjson_mtime) != 0) {
                dirty = 1;
                break;
            }
            if (snaps[match].enabled) {
                char mpath[MOD_REGISTRY_PATH_SIZE];
                int mn = snprintf(mpath, sizeof(mpath), MOD_ROOT "/%s/" MANIFEST_NAME, item.cFileName);
                WIN32_FILE_ATTRIBUTE_DATA mdata;
                int has_m = mn > 0 && (size_t)mn < sizeof(mpath) &&
                            GetFileAttributesExA(mpath, GetFileExInfoStandard, &mdata) &&
                            !(mdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                            CompareFileTime(&mdata.ftLastWriteTime, &data.ftLastWriteTime) >= 0;
                if (snaps[match].has_manifest) {
                    if (!has_m ||
                        CompareFileTime(&mdata.ftLastWriteTime, &snaps[match].manifest_mtime) != 0 ||
                        mdata.nFileSizeHigh != snaps[match].manifest_size_hi ||
                        mdata.nFileSizeLow != snaps[match].manifest_size_lo) {
                        dirty = 1;
                        break;
                    }
                } else {
                    if (has_m) {
                        dirty = 1;
                        break;
                    }
                    has_enabled_loose = 1;
                }
            }
        } while (FindNextFileA(dir, &item));
        FindClose(dir);
        if (!dirty && seen_mods != mod_count)
            dirty = 1;
    }

    free(snaps);
    return dirty || (check_loose && has_enabled_loose);
}

/* Watch scans reuse the indexer's directory enumeration to collect stamps in
 * bulk. They never save preferences and never publish from the worker thread. */
ModRegistryScan *mod_registry_scan_for_watch(void) {
    Registry *scan = calloc(1, sizeof(*scan));
    if (!scan)
        return NULL;
    int ok = read_order_stamp(scan, ORDER_PATH);
    JVal *order = ok && scan->order_exists ? read_json(ORDER_PATH) : NULL;
    ok = ok && (!scan->order_exists || (order && order->type == J_ARR)) &&
         scan_mods(scan, order, 1) && index_overrides(scan) && order_stamp_current(scan);
    jval_free(order);
    if (!ok) {
        mod_registry_discard_scan(scan);
        return NULL;
    }
    return scan;
}

void mod_registry_discard_scan(ModRegistryScan *scan) {
    if (scan) {
        registry_free(scan);
        free(scan);
    }
}

static int watch_audio(const char *path) {
    return _strnicmp(path, "audio/", 6) == 0 || _strnicmp(path, "sounds/", 7) == 0;
}

static int watch_ui(const char *path) {
    return !_strnicmp(path, "ui/", 3);
}

static int watch_asset(const char *path) {
    return _strnicmp(path, "models/", 7) == 0 ||
           _strnicmp(path, "battlemap/battlemodel/6/", 24) == 0 ||
           _strnicmp(path, "battlebg/", 9) == 0 ||
           _strnicmp(path, "worldmap/", 9) == 0 ||
           _strnicmp(path, "backgrounds/", 12) == 0 ||
           _strnicmp(path, "textures/", 9) == 0 || watch_audio(path) || watch_ui(path);
}

static int same_stamp(const OverrideFile *a, const OverrideFile *b) {
    return a->size_hi == b->size_hi && a->size_lo == b->size_lo &&
           CompareFileTime(&a->mtime, &b->mtime) == 0;
}

static int scans_match(const Registry *a, const Registry *b, int compare_stamps) {
    if (!a || !b || a->mod_count != b->mod_count || a->file_count != b->file_count)
        return 0;
    for (int i = 0; i < a->mod_count; i++) {
        if (memcmp(&a->mods[i].info, &b->mods[i].info, sizeof(ModRegistryInfo)) ||
            strcmp(a->mods[i].folder, b->mods[i].folder))
            return 0;
    }
    for (size_t i = 0; i < a->file_count; i++) {
        const OverrideFile *left = &a->files[i], *right = &b->files[i];
        if (left->owner != right->owner || strcmp(left->path, right->path))
            return 0;
        if (compare_stamps && watch_asset(left->path) &&
            (watch_audio(left->path) || watch_ui(left->path) || !i || _stricmp(a->files[i - 1].path, left->path)) &&
            !same_stamp(left, right))
            return 0;
    }
    return 1;
}

int mod_registry_scans_match(const ModRegistryScan *a, const ModRegistryScan *b) {
    return a && b && same_order_stamp(a, b) && scans_match(a, b, 1);
}

static const char *owner_folder(const Registry *r, int owner) {
    return owner == r->mod_count ? "" : r->mods[owner].folder;
}

static size_t next_winner(const Registry *r, size_t i) {
    const char *path = r->files[i++].path;
    while (i < r->file_count && !_stricmp(path, r->files[i].path))
        i++;
    return i;
}

/* Paired assets come from one provider, so a shadowed sheet or sidecar can
 * still be in use. */
static int paired_providers_changed(const Registry *old, size_t a, size_t b) {
    const size_t end_a = next_winner(old, a), end_b = next_winner(&registry, b);
    if (end_a - a != end_b - b)
        return 1;
    for (; a < end_a; ++a, ++b) {
        const OverrideFile *left = &old->files[a], *right = &registry.files[b];
        if (!same_stamp(left, right) || strcmp(left->path, right->path) ||
            strcmp(owner_folder(old, left->owner), owner_folder(&registry, right->owner)))
            return 1;
    }
    return 0;
}

int mod_registry_publish_scan(ModRegistryScan *scan, void (*changed)(const char *path, void *ctx),
                              void *ctx) {
    if (!order_stamp_current(scan) || mod_registry_scans_match(&registry, scan)) {
        mod_registry_discard_scan(scan);
        return 0;
    }

    const int layout_changed = !scans_match(&registry, scan, 0);
    Registry old = publish_registry(*scan);
    free(scan);
    if (layout_changed)
        log_conflicts(&registry);
    size_t a = 0, b = 0;
    while (a < old.file_count || b < registry.file_count) {
        const OverrideFile *left = a < old.file_count ? &old.files[a] : NULL;
        const OverrideFile *right = b < registry.file_count ? &registry.files[b] : NULL;
        const int cmp = !left ? 1 : !right ? -1 : _stricmp(left->path, right->path);
        const char *path = cmp < 0 ? left->path : right->path;
        if (watch_asset(path) &&
            (cmp || !same_stamp(left, right) || strcmp(left->path, right->path) ||
             strcmp(owner_folder(&old, left->owner), owner_folder(&registry, right->owner)) ||
             ((watch_audio(path) || watch_ui(path)) && paired_providers_changed(&old, a, b))))
            changed(path, ctx);
        if (cmp <= 0)
            a = next_winner(&old, a);
        if (cmp >= 0)
            b = next_winner(&registry, b);
    }
    registry_free(&old);
    return 1;
}
