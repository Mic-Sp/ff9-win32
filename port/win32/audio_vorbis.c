/* Worker-owned Vorbis decoder. Loop points and interpolation use source samples. */
#include "audio_vorbis.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include "mod_json.h"

/* stb_vorbis v1.22, nothings/stb commit 2c980bb59875b0d32144a71867fbdebb2f77cd20.
 * The vendored seek parser checks short header reads before using the buffers. */
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_STDIO
#include "../../third_party/stb/stb_vorbis.c"

enum { DECODE_FRAMES = 1024, SEAM_FRAMES = 32 };

struct AudioVorbis {
    stb_vorbis *decoder;
    unsigned char *bytes;
    AudioVorbisInfo info;
    unsigned channels;
    unsigned first, count;
    uint64_t seam_frame;
    float seam_offset[2];
    float buffer[DECODE_FRAMES * 2];
};

static int json_sample(const JVal *root, const char *name, unsigned *sample) {
    const JVal *v = j_get(root, name);
    if (!v || v->type != J_NUM || !(v->u.num >= 0.0 && v->u.num <= UINT_MAX)
        || v->u.num != (unsigned)v->u.num)
        return 0;
    *sample = (unsigned)v->u.num;
    return 1;
}

/* Keep the sidecar paired with the same physical provider as the OGG. */
static int sidecar_loop(const char *path, unsigned *start, unsigned *end) {
    char sidecar[512], json[4097];
    int n = snprintf(sidecar, sizeof(sidecar), "%.*s.loop.json", (int)strlen(path) - 4, path);
    if (n < 0 || (size_t)n >= sizeof(sidecar))
        return 0;
    FILE *file = fopen(sidecar, "rb");
    if (!file)
        return 0;
    size_t len = fread(json, 1, sizeof(json) - 1, file);
    int complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!complete)
        return 0;
    json[len] = '\0';
    JParser parser = {json, json + len, 0};
    JVal *root = j_parse_value(&parser);
    j_skip_ws(&parser);
    int valid = parser.p == parser.end && json_sample(root, "loop_start_sample", start)
              && json_sample(root, "loop_end_sample", end);
    jval_free(root);
    return valid;
}

static int comment_sample(stb_vorbis_comment comments, const char *name, unsigned *sample) {
    size_t len = strlen(name);
    for (int i = 0; i < comments.comment_list_length; ++i) {
        const char *tag = comments.comment_list[i];
        if (_strnicmp(tag, name, len) || tag[len] != '=' || tag[len + 1] < '0' || tag[len + 1] > '9')
            continue;
        char *end;
        errno = 0;
        unsigned long number = strtoul(tag + len + 1, &end, 10);
        if (!*end && !errno && number <= UINT_MAX) {
            *sample = (unsigned)number;
            return 1;
        }
    }
    return 0;
}

static void read_loop(AudioVorbis *stream, const char *path, AudioVorbisMode mode) {
    AudioVorbisInfo *info = &stream->info;
    unsigned start = 0, end = 0, length;
    if (mode == AUDIO_VORBIS_EFFECT)
        return;
    int sidecar = sidecar_loop(path, &start, &end);
    if (sidecar && start < end && end <= info->samples) {
        info->loop_start = start;
        info->loop_end = end;
        return;
    }
    int explicit_one_shot = sidecar && end == 0;
    stb_vorbis_comment tags = stb_vorbis_get_comment(stream->decoder);
    if (comment_sample(tags, "LOOPSTART", &start)) {
        int has_end = comment_sample(tags, "LOOPEND", &end);
        if (!has_end && comment_sample(tags, "LOOPLENGTH", &length) && length <= UINT_MAX - start) {
            end = start + length;
            has_end = 1;
        }
        if (has_end && start < end && end <= info->samples) {
            info->loop_start = start;
            info->loop_end = end;
            return;
        }
    }
    if (mode == AUDIO_VORBIS_LOOP || (mode == AUDIO_VORBIS_UNKNOWN && !explicit_one_shot))
        info->loop_end = info->samples;
}

void audio_vorbis_close(AudioVorbis *stream) {
    if (!stream)
        return;
    if (stream->decoder)
        stb_vorbis_close(stream->decoder);
    free(stream->bytes);
    free(stream);
}

AudioVorbis *audio_vorbis_open(const char *path, AudioVorbisMode mode, AudioVorbisInfo *info) {
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    AudioVorbis *stream = size > 0 && size <= INT_MAX && fseek(file, 0, SEEK_SET) == 0
        ? calloc(1, sizeof(*stream)) : NULL;
    if (stream)
        stream->bytes = malloc((size_t)size);
    int read = stream && stream->bytes && fread(stream->bytes, 1, (size_t)size, file) == (size_t)size;
    fclose(file);
    if (read)
        stream->decoder = stb_vorbis_open_memory(stream->bytes, (int)size, NULL, NULL);
    if (stream && stream->decoder) {
        stb_vorbis_info format = stb_vorbis_get_info(stream->decoder);
        stream->info.rate = format.sample_rate;
        stream->info.samples = stb_vorbis_stream_length_in_samples(stream->decoder);
        stream->channels = format.channels;
        if ((format.channels == 1 || format.channels == 2) && format.sample_rate && stream->info.samples) {
            read_loop(stream, path, mode);
            *info = stream->info;
            return stream;
        }
    }
    audio_vorbis_close(stream);
    return NULL;
}

uint64_t audio_vorbis_source_phase(const AudioVorbisInfo *info, uint64_t frame) {
    uint64_t phase = frame * info->rate;
    uint64_t end = (uint64_t)info->loop_end * AUDIO_REPLACEMENT_RATE;
    if (end && phase >= end) {
        uint64_t start = (uint64_t)info->loop_start * AUDIO_REPLACEMENT_RATE;
        phase = start + (phase - end) % (end - start);
    }
    return phase;
}

static int source_sample(AudioVorbis *stream, unsigned at, float value[2]) {
    if (at < stream->first || at - stream->first >= stream->count) {
        if (at != stream->first + stream->count && !stb_vorbis_seek(stream->decoder, at))
            return 0;
        stream->first = at;
        stream->count = stb_vorbis_get_samples_float_interleaved(stream->decoder, stream->channels,
                                                                stream->buffer, DECODE_FRAMES * stream->channels);
        if (!stream->count)
            return 0;
    }
    const float *src = &stream->buffer[(at - stream->first) * stream->channels];
    value[0] = src[0];
    value[1] = src[stream->channels - 1];
    return 1;
}

static int output_sample(AudioVorbis *stream, uint64_t phase, float out[2]) {
    const AudioVorbisInfo *info = &stream->info;
    uint64_t at = phase / AUDIO_REPLACEMENT_RATE;
    if (at >= info->samples || !source_sample(stream, (unsigned)at, out))
        return 0;
    unsigned fraction = phase % AUDIO_REPLACEMENT_RATE;
    if (fraction) {
        unsigned next = (unsigned)at + 1;
        float b[2];
        if (info->loop_end && next == info->loop_end)
            next = info->loop_start;
        if (next < info->samples && source_sample(stream, next, b)) {
            float blend = (float)fraction / AUDIO_REPLACEMENT_RATE;
            for (unsigned channel = 0; channel < 2; ++channel)
                out[channel] += (b[channel] - out[channel]) * blend;
        }
    }
    return 1;
}

static void smooth_seam(AudioVorbis *stream, uint64_t frame, uint64_t phase, float out[2]) {
    const AudioVorbisInfo *info = &stream->info;
    uint64_t end = (uint64_t)info->loop_end * AUDIO_REPLACEMENT_RATE;
    uint64_t start = (uint64_t)info->loop_start * AUDIO_REPLACEMENT_RATE;
    uint64_t elapsed = frame * info->rate;
    if (!end || elapsed < end || phase - start >= (uint64_t)SEAM_FRAMES * info->rate)
        return;
    unsigned offset = (unsigned)((phase - start) / info->rate);
    uint64_t seam = frame - offset;
    if (stream->seam_frame != seam) {
        float previous[2], first[2];
        stream->seam_frame = seam;
        stream->seam_offset[0] = stream->seam_offset[1] = 0;
        if (output_sample(stream, audio_vorbis_source_phase(info, seam - 1), previous) &&
            output_sample(stream, audio_vorbis_source_phase(info, seam), first)) {
            for (unsigned channel = 0; channel < 2; ++channel) {
                float jump = previous[channel] - first[channel];
                if (jump < -0.02f || jump > 0.02f)
                    stream->seam_offset[channel] = jump;
            }
        }
    }
    /* Keep the exact loop cursor and taper only a discontinuity at the seam. */
    const float remaining = (float)(SEAM_FRAMES - 1 - offset) / SEAM_FRAMES;
    for (unsigned channel = 0; channel < 2; ++channel)
        out[channel] += stream->seam_offset[channel] * remaining;
}

unsigned audio_vorbis_read(AudioVorbis *stream, uint64_t frame, float (*out)[2], unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        uint64_t phase = audio_vorbis_source_phase(&stream->info, frame + i);
        if (!output_sample(stream, phase, out[i]))
            return i;
        smooth_seam(stream, frame + i, phase, out[i]);
    }
    return count;
}
