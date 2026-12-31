#ifndef FF9_AUDIO_VORBIS_H
#define FF9_AUDIO_VORBIS_H

#include <stdint.h>

enum { AUDIO_REPLACEMENT_RATE = 44100 };

typedef struct AudioVorbis AudioVorbis;

typedef enum {
    AUDIO_VORBIS_EFFECT,
    AUDIO_VORBIS_LOOP,
    AUDIO_VORBIS_ONESHOT,
    AUDIO_VORBIS_UNKNOWN
} AudioVorbisMode;

typedef struct {
    unsigned rate, samples, loop_start, loop_end;
} AudioVorbisInfo;

AudioVorbis *audio_vorbis_open(const char *path, AudioVorbisMode mode, AudioVorbisInfo *info);
void audio_vorbis_close(AudioVorbis *stream);
unsigned audio_vorbis_read(AudioVorbis *stream, uint64_t frame, float (*out)[2], unsigned count);
uint64_t audio_vorbis_source_phase(const AudioVorbisInfo *info, uint64_t frame);

#endif
