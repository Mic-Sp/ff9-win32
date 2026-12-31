#ifndef FF9_AUDIO_REPLACEMENT_H
#define FF9_AUDIO_REPLACEMENT_H

#include <stdint.h>

int audio_replacement_start(void);
void audio_replacement_stop(void);
void audio_replacement_log(void);
void audio_replacement_reload(const char *changed_path);

/* AKAO lifecycle events mirror each mutation of the saved slot. */
void audio_replacement_music_start(unsigned sequence);
void audio_replacement_music_save(void);
void audio_replacement_music_push(void);
void audio_replacement_music_resume(int crossfade);
void audio_replacement_music_end(int sub);
void audio_replacement_se_start(unsigned id, uint32_t voices, int continuation);

typedef struct {
    uint32_t voices;
    int active;
    float volume, pan;
} AudioAkaoMusic;

typedef struct {
    AudioAkaoMusic main, sub;
    uint32_t se_active, se_paused, stream_voices;
    float se_volume[16], se_pan[16];
    int mono;
} AudioAkaoState;

void audio_replacement_akao_state(AudioAkaoState *state);

/* The game thread consumes one SPU render buffer at a time. */
extern uint32_t audio_replacement_muted_voices;
void audio_replacement_prepare(unsigned frames, uint32_t key_on);
void audio_replacement_mix(int16_t *output, unsigned frames);

#endif
