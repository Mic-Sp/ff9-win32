/* The decoder thread owns compressed files and Vorbis state. The SPU thread
 * publishes requests and consumes bounded PCM rings, with no file operations. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <string.h>

#include "audio_replacement.h"
#include "audio_vorbis.h"
#include "audio_music_ids.h"
#include "mod_registry.h"
#include "psx_runtime.h"

enum { SE_SLOTS = 16, SLOT_COUNT = 2 + SE_SLOTS, RING_FRAMES = 8192, DECODE_CHUNK = 512 };

typedef struct {
    unsigned generation;
    AudioVorbisMode mode;
    char path[MOD_REGISTRY_PATH_SIZE];
    uint64_t read, write;
    AudioVorbisInfo info;
    int eof, failed, reloading;
    float ring[RING_FRAMES][2];
} Stream;

typedef struct {
    int valid, imported, heard;
    AudioVorbisMode mode;
    unsigned id, sequence;
    uint32_t voices;
    uint64_t frame;
    float left, right;
    char rel[MOD_REGISTRY_PATH_SIZE], path[MOD_REGISTRY_PATH_SIZE];
} Playback;

typedef struct {
    unsigned generation;
    AudioVorbis *decoder;
} Decoder;

static SRWLOCK ring_lock = SRWLOCK_INIT;
static HANDLE wake, worker;
static volatile LONG stopping;
static Stream streams[SLOT_COUNT];
static Playback playbacks[SLOT_COUNT];
static unsigned main_slot, sub_slot = 1;
static int current_se = -1;
static unsigned starved;
static float mixed[256][2];
static int has_mix;
uint32_t audio_replacement_muted_voices;

static unsigned service_stream(unsigned slot, Decoder *decoder) {
    Stream *s = &streams[slot];
    unsigned generation, count;
    AudioVorbisMode mode;
    int reopen, reloading;
    uint64_t at;
    char path[MOD_REGISTRY_PATH_SIZE];
    AcquireSRWLockShared(&ring_lock);
    generation = s->generation;
    reopen = decoder->generation != generation;
    reloading = reopen && s->reloading;
    if (reopen)
        memcpy(path, s->path, sizeof(path));
    mode = s->mode;
    at = s->write > s->read ? s->write : s->read;
    count = RING_FRAMES - (unsigned)(at - s->read);
    if (count > DECODE_CHUNK)
        count = DECODE_CHUNK;
    if (s->eof || s->failed)
        count = 0;
    ReleaseSRWLockShared(&ring_lock);

    if (reopen) {
        audio_vorbis_close(decoder->decoder);
        decoder->decoder = NULL;
        decoder->generation = generation;
        if (!path[0])
            return 0;
        AudioVorbisInfo info = {0};
        decoder->decoder = audio_vorbis_open(path, mode, &info);
        AcquireSRWLockExclusive(&ring_lock);
        if (s->generation == generation) {
            s->info = info;
            s->failed = !decoder->decoder;
            if (reloading) {
                /* Keep the queued old samples playable while the file opens.
                 * Decode the new stream from the current consumer position. */
                at = s->read;
                count = DECODE_CHUNK;
                s->reloading = 0;
            }
        }
        ReleaseSRWLockExclusive(&ring_lock);
    }
    if (!decoder->decoder || !count)
        return 0;

    float pcm[DECODE_CHUNK][2];
    unsigned decoded = audio_vorbis_read(decoder->decoder, at, pcm, count);
    AcquireSRWLockExclusive(&ring_lock);
    if (s->generation == generation) {
        for (unsigned i = 0; i < decoded; ++i) {
            unsigned index = (unsigned)(at + i) & (RING_FRAMES - 1);
            s->ring[index][0] = pcm[i][0];
            s->ring[index][1] = pcm[i][1];
        }
        s->write = at + decoded;
        s->eof = decoded < count;
    }
    ReleaseSRWLockExclusive(&ring_lock);
    return decoded;
}

static unsigned __stdcall decode_thread(void *unused) {
    (void)unused;
    Decoder decoders[SLOT_COUNT] = {{0}};
    while (!InterlockedCompareExchange(&stopping, 0, 0)) {
        unsigned work = 0;
        for (unsigned i = 0; i < SLOT_COUNT; ++i)
            work += service_stream(i, &decoders[i]);
        if (!work)
            WaitForSingleObject(wake, INFINITE);
    }
    for (unsigned i = 0; i < SLOT_COUNT; ++i)
        audio_vorbis_close(decoders[i].decoder);
    return 0;
}

int audio_replacement_start(void) {
    if (worker)
        return 1;
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!wake)
        return 0;
    InterlockedExchange(&stopping, 0);
    worker = (HANDLE)_beginthreadex(NULL, 0, decode_thread, NULL, 0, NULL);
    if (!worker) {
        CloseHandle(wake);
        wake = NULL;
    }
    return worker != NULL;
}

void audio_replacement_stop(void) {
    if (!worker)
        return;
    InterlockedExchange(&stopping, 1);
    SetEvent(wake);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    CloseHandle(wake);
    worker = wake = NULL;
    audio_replacement_muted_voices = 0;
}

static void request_stream(unsigned slot, int reload) {
    Playback *p = &playbacks[slot];
    Stream *s = &streams[slot];
    if (!worker)
        return;
    AcquireSRWLockExclusive(&ring_lock);
    ++s->generation;
    s->mode = p->mode;
    memcpy(s->path, p->path, sizeof(s->path));
    s->reloading = reload && s->write > s->read;
    if (!s->reloading) {
        s->read = s->write = p->frame;
        s->info = (AudioVorbisInfo){0};
    }
    s->failed = s->eof = 0;
    ReleaseSRWLockExclusive(&ring_lock);
    SetEvent(wake);
}

static void clear_slot(unsigned slot) {
    Playback *p = &playbacks[slot];
    if (p->valid) {
        int had_stream = p->path[0] != '\0';
        *p = (Playback){0};
        if (had_stream)
            request_stream(slot, 0);
    }
}

static void resolve_playback(Playback *p) {
    p->rel[0] = p->path[0] = '\0';
    snprintf(p->rel, sizeof(p->rel), "audio/%s/%u.ogg", p->mode != AUDIO_VORBIS_EFFECT ? "music" : "sfx", p->id);
    if (mod_registry_resolve(p->rel, p->path, sizeof(p->path)))
        return;
    if (p->mode != AUDIO_VORBIS_EFFECT) {
        snprintf(p->rel, sizeof(p->rel), "audio/music/music%03u.ogg", p->id);
        if (mod_registry_resolve(p->rel, p->path, sizeof(p->path)))
            return;
        if (p->imported >= 0) {
            snprintf(p->rel, sizeof(p->rel), "sounds/sounds01/bgm_/music%03d.ogg", p->imported);
            if (mod_registry_resolve(p->rel, p->path, sizeof(p->path)))
                return;
        }
    }
    p->rel[0] = p->path[0] = '\0';
}

static void begin_playback(unsigned slot, Playback playback) {
    int had_stream = playbacks[slot].path[0] != '\0';
    resolve_playback(&playback);
    playbacks[slot] = playback;
    if (had_stream || playback.path[0])
        request_stream(slot, 0);
}

void audio_replacement_music_start(unsigned sequence) {
    Playback p = {.valid = 1, .sequence = sequence, .id = sequence,
                  .imported = -1, .mode = AUDIO_VORBIS_UNKNOWN};
    for (unsigned i = 0; i < sizeof(music_ids) / sizeof(*music_ids); ++i) {
        if (music_ids[i].sequence == sequence) {
            p.id = music_ids[i].resource;
            p.imported = music_ids[i].imported;
            p.mode = music_ids[i].loops ? AUDIO_VORBIS_LOOP : AUDIO_VORBIS_ONESHOT;
            break;
        }
    }
    begin_playback(main_slot, p);
}

void audio_replacement_music_save(void) {
    Playback saved = playbacks[main_slot];
    if (saved.valid) {
        saved.left = saved.right = 0;
        begin_playback(sub_slot, saved);
    } else {
        clear_slot(sub_slot);
    }
}

static void swap_music_slots(void) {
    unsigned old = main_slot;
    main_slot = sub_slot;
    sub_slot = old;
}

void audio_replacement_music_push(void) {
    swap_music_slots();
    clear_slot(main_slot);
}

void audio_replacement_music_resume(int crossfade) {
    swap_music_slots();
    if (!crossfade)
        clear_slot(sub_slot);
}

void audio_replacement_music_end(int sub) {
    clear_slot(sub ? sub_slot : main_slot);
}

void audio_replacement_se_start(unsigned id, uint32_t voices, int continuation) {
    if (!continuation)
        current_se = -1;
    /* New native allocations always revoke an older replacement on those voices. */
    for (unsigned i = 2; i < SLOT_COUNT; ++i) {
        playbacks[i].voices &= ~voices;
        if (!playbacks[i].voices && (int)i != current_se)
            clear_slot(i);
    }
    if (continuation && current_se >= 0 && playbacks[current_se].id == id) {
        playbacks[current_se].voices |= voices;
        return;
    }
    current_se = -1;
    if (id > 0x3ff)
        return;
    for (unsigned i = 2; i < SLOT_COUNT; ++i) {
        if (playbacks[i].voices)
            continue;
        Playback p = {.valid = 1, .id = id, .voices = voices, .imported = -1};
        begin_playback(i, p);
        current_se = (int)i;
        break;
    }
}

static int companion_changed(const Playback *p, const char *path) {
    size_t n = strlen(p->rel);
    return n > 4 && (!_stricmp(p->rel, path) ||
           (!_strnicmp(p->rel, path, n - 4) && !_stricmp(path + n - 4, ".loop.json")));
}

void audio_replacement_reload(const char *changed_path) {
    for (unsigned i = 0; i < SLOT_COUNT; ++i) {
        Playback *p = &playbacks[i];
        if (!p->valid)
            continue;
        char previous[MOD_REGISTRY_PATH_SIZE];
        memcpy(previous, p->path, sizeof(previous));
        int dirty = !changed_path || companion_changed(p, changed_path);
        resolve_playback(p);
        if ((previous[0] || p->path[0]) && (dirty || _stricmp(previous, p->path))) {
            request_stream(i, previous[0] && p->path[0]);
        }
    }
}

static uint32_t render_playback(unsigned slot, unsigned frames, uint32_t voices, float volume, float pan, int mono) {
    Playback *p = &playbacks[slot];
    Stream *s = &streams[slot];
    if (!p->valid || !p->path[0] || !worker)
        return 0;

    float pcm[256][2];
    unsigned take = 0;
    int done, failed, low_water;
    AcquireSRWLockExclusive(&ring_lock);
    uint64_t end = p->frame + frames;
    if (p->frame < s->write) {
        take = (unsigned)((end < s->write ? end : s->write) - p->frame);
        for (unsigned i = 0; i < take; ++i) {
            unsigned index = (unsigned)(p->frame + i) & (RING_FRAMES - 1);
            pcm[i][0] = s->ring[index][0];
            pcm[i][1] = s->ring[index][1];
        }
    }
    failed = s->failed;
    done = s->eof && end >= s->write;
    /* Before the first decoded block, leave native audio audible. Music
     * follows elapsed time; a one-shot SFX starts at its first sample. */
    if (p->mode != AUDIO_VORBIS_EFFECT || take || p->heard)
        p->frame += done && take < frames ? take : frames;
    s->read = p->frame;
    low_water = s->write <= s->read || s->write - s->read < RING_FRAMES / 2;
    ReleaseSRWLockExclusive(&ring_lock);

    if (low_water && !failed && !done)
        SetEvent(wake);
    if (!take || (take < frames && !done)) {
        if (p->heard && !done && !failed) {
            ++starved;
            p->left = p->right = 0;
        }
        return p->heard && done ? voices : 0;
    }

    if (pan < -1) pan = -1;
    if (pan > 1) pan = 1;
    const float left = volume * (pan > 0 ? 1 - pan : 1);
    const float right = volume * (pan < 0 ? 1 + pan : 1);
    const float dl = (left - p->left) / frames, dr = (right - p->right) / frames;
    for (unsigned i = 0; i < take; ++i) {
        p->left += dl;
        p->right += dr;
        float center = (pcm[i][0] + pcm[i][1]) * 0.5f;
        mixed[i][0] += (mono ? center : pcm[i][0]) * p->left;
        mixed[i][1] += (mono ? center : pcm[i][1]) * p->right;
    }
    p->heard = 1;
    has_mix = 1;
    p->left = left;
    p->right = right;
    return voices;
}

void audio_replacement_prepare(unsigned frames, uint32_t key_on) {
    has_mix = 0;
    if (!worker)
        return;
    memset(mixed, 0, frames * sizeof(mixed[0]));
    AudioAkaoState state = {0};
    audio_replacement_akao_state(&state);
    uint32_t mask = 0;
    if (state.main.active)
        mask |= render_playback(main_slot, frames, state.main.voices, state.main.volume, state.main.pan, state.mono);
    if (state.sub.active)
        mask |= render_playback(sub_slot, frames, state.sub.voices, state.sub.volume, state.sub.pan, state.mono);
    for (unsigned i = 2; i < SLOT_COUNT; ++i) {
        Playback *p = &playbacks[i];
        if (!p->valid)
            continue;
        uint32_t active = p->voices & state.se_active;
        if (active) {
            unsigned v = (unsigned)__builtin_ctz(active) - 8;
            mask |= render_playback(i, frames, active, state.se_volume[v], state.se_pan[v], state.mono);
        } else if (!(p->voices & state.se_paused)) {
            if (current_se == (int)i)
                current_se = -1;
            clear_slot(i);
        }
    }
    /* Let already-muted release tails stay silent. A newly allocated voice,
     * including an SE or stream voice, always gets its new owner's decision. */
    uint32_t assigned = state.main.voices | state.sub.voices | state.se_active | state.se_paused | state.stream_voices;
    audio_replacement_muted_voices = mask | (audio_replacement_muted_voices & ~(assigned | key_on));
}

void audio_replacement_mix(int16_t *output, unsigned frames) {
    if (!has_mix)
        return;
    for (unsigned i = 0; i < frames; ++i) {
        for (unsigned ch = 0; ch < 2; ++ch) {
            float value = output[2 * i + ch] + mixed[i][ch] * 32768.0f;
            output[2 * i + ch] = value > 32767 ? 32767 : value < -32768 ? -32768 : (int16_t)value;
        }
    }
}

void audio_replacement_log(void) {
    for (unsigned j = 0; j < 2; ++j) {
        unsigned slot = j ? sub_slot : main_slot;
        Playback *p = &playbacks[slot];
        if (!p->valid || !p->path[0])
            continue;
        AudioVorbisInfo info;
        int failed;
        AcquireSRWLockShared(&ring_lock);
        info = streams[slot].info;
        failed = streams[slot].failed;
        ReleaseSRWLockShared(&ring_lock);
        port_log("OGG %s: music %u AKAO %u %s sample %llu loop [%u,%u) %u Hz %s, gain %.3f/%.3f, %u stream underruns\n",
                 j ? "saved/sub" : "main", p->id, p->sequence, p->path,
                 (unsigned long long)(audio_vorbis_source_phase(&info, p->frame) / AUDIO_REPLACEMENT_RATE),
                 info.loop_start, info.loop_end, info.rate,
                 failed ? "decode failed" : p->heard ? "ready" : "buffering", p->left, p->right, starved);
    }
}
