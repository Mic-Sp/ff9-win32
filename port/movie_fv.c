/* Win32 external HD FMV override hook (movie_fv.h).
 * Looks for ./mods/fmv/d<disc>/<lba>.{mp4,mkv,webm}. When present, probes
 * geometry/fps with ffprobe and streams raw RGBA frames from ffmpeg on a
 * background thread, anchored to the 15 fps STR clock with smooth advancement
 * in movie_fv_idle() for higher frame-rate sources. Without an override (or
 * if ffmpeg/ffprobe is unavailable), returns 0 so the built-in MDEC runs. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "movie_fv.h"
#include "platform.h"
#include "psx_runtime.h"

int psx_cd_disc(void);
unsigned long long plat_time_us(void);

enum { FV_MAX_W = 1920, FV_MAX_H = 1440 };

static CRITICAL_SECTION fv_cs;
static int fv_cs_init;

static volatile LONG fv_active;
static volatile LONG fv_stop_flag;
static volatile LONG fv_target_frame;

static HANDLE fv_thread;
static HANDLE fv_proc;
static HANDLE fv_pipe_read;
static HANDLE fv_stop_event;

static unsigned char *fv_buf[2];
static size_t fv_frame_bytes;
static int fv_width, fv_height;
static double fv_fps;

static int fv_front_idx;
static int fv_front_ready;
static unsigned int fv_frame_seq;

static unsigned int fv_anchor_str_frame;
static unsigned long long fv_anchor_time_us;
static unsigned int fv_cur_target;

static int file_exists(const char *path) {
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static int find_override_file(int disc, unsigned int lba, char *out, size_t out_size) {
    static const char *const exts[] = { "mp4", "mkv", "webm" };
    for (unsigned i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        int n = snprintf(out, out_size, "./mods/fmv/d%d/%u.%s", disc, lba, exts[i]);
        if (n > 0 && (size_t)n < out_size && file_exists(out))
            return 1;
    }
    return 0;
}

static HANDLE spawn_stdout_process(char *cmdline, HANDLE *out_proc) {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = NULL, write_pipe = NULL;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 1 << 20))
        return NULL;
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (nul != INVALID_HANDLE_VALUE) ? nul : NULL;
    si.hStdOutput = write_pipe;
    si.hStdError = (nul != INVALID_HANDLE_VALUE) ? nul : NULL;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, NULL, &si, &pi);

    CloseHandle(write_pipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);

    if (!ok) {
        CloseHandle(read_pipe);
        return NULL;
    }
    CloseHandle(pi.hThread);
    *out_proc = pi.hProcess;
    return read_pipe;
}

static int probe_video(const char *path, int *out_w, int *out_h, double *out_fps) {
    char cmd[1024];
    int n = snprintf(cmd, sizeof(cmd),
                     "ffprobe -v error -select_streams v:0 "
                     "-show_entries stream=width,height,r_frame_rate "
                     "-of csv=p=0:s=x \"%s\"", path);
    if (n <= 0 || (size_t)n >= sizeof(cmd)) return 0;

    HANDLE proc = NULL;
    HANDLE pipe = spawn_stdout_process(cmd, &proc);
    if (!pipe) return 0;

    char buf[256];
    DWORD total = 0, got = 0;
    while (total + 1 < sizeof(buf) && ReadFile(pipe, buf + total, (DWORD)(sizeof(buf) - 1 - total), &got, NULL) && got > 0)
        total += got;
    buf[total] = '\0';

    CloseHandle(pipe);
    WaitForSingleObject(proc, 5000);
    DWORD exit_code = 1;
    GetExitCodeProcess(proc, &exit_code);
    CloseHandle(proc);
    if (exit_code != 0) return 0;

    int w = 0, h = 0, num = 0, den = 0;
    double fps = 0.0;
    if (sscanf(buf, "%dx%dx%d/%d", &w, &h, &num, &den) == 4 && den > 0) {
        fps = (double)num / (double)den;
    } else if (sscanf(buf, "%dx%dx%lf", &w, &h, &fps) != 3) {
        return 0;
    }
    if (w <= 0 || h <= 0 || fps <= 0.1 || fps > 240.0) return 0;

    *out_w = w;
    *out_h = h;
    *out_fps = fps;
    return 1;
}

static int read_exact(HANDLE pipe, unsigned char *dst, size_t bytes) {
    size_t off = 0;
    while (off < bytes) {
        if (InterlockedCompareExchange(&fv_stop_flag, 0, 0))
            return 0;
        DWORD chunk = (bytes - off > (1u << 20)) ? (1u << 20) : (DWORD)(bytes - off);
        DWORD got = 0;
        if (!ReadFile(pipe, dst + off, chunk, &got, NULL) || got == 0)
            return 0;
        off += got;
    }
    return 1;
}

static DWORD WINAPI decoder_thread(LPVOID param) {
    (void)param;
    unsigned int decoded_idx = 0;

    while (!InterlockedCompareExchange(&fv_stop_flag, 0, 0)) {
        int back_idx;
        EnterCriticalSection(&fv_cs);
        back_idx = 1 - fv_front_idx;
        LeaveCriticalSection(&fv_cs);

        unsigned char *dst = fv_buf[back_idx];
        if (!read_exact(fv_pipe_read, dst, fv_frame_bytes))
            break;

        unsigned int cur = decoded_idx++;
        for (;;) {
            if (InterlockedCompareExchange(&fv_stop_flag, 0, 0))
                return 0;
            unsigned int target = (unsigned int)InterlockedCompareExchange(&fv_target_frame, 0, 0);
            int ready;
            EnterCriticalSection(&fv_cs);
            ready = fv_front_ready;
            LeaveCriticalSection(&fv_cs);

            if (!ready || cur == target) {
                EnterCriticalSection(&fv_cs);
                fv_front_idx = back_idx;
                fv_front_ready = 1;
                fv_frame_seq++;
                LeaveCriticalSection(&fv_cs);
                break;
            }
            if (cur < target) {
                /* Behind the target frame: drop this frame and read the next one. */
                break;
            }
            /* Ahead of the target frame: wait until the clock catches up. */
            if (WaitForSingleObject(fv_stop_event, 1) == WAIT_OBJECT_0)
                return 0;
        }
    }
    return 0;
}

static void update_target_frame(void) {
    if (!InterlockedCompareExchange(&fv_active, 0, 0) || !fv_anchor_str_frame)
        return;
    unsigned long long now = plat_time_us();
    double elapsed = (now >= fv_anchor_time_us) ? (double)(now - fv_anchor_time_us) * 1e-6 : 0.0;
    if (elapsed > 0.25) elapsed = 0.25;
    double str_time = (double)(fv_anchor_str_frame - 1u) / 15.0;
    double target_d = (str_time + elapsed) * fv_fps;
    unsigned int target = target_d > 0.0 ? (unsigned int)target_d : 0u;
    if (target < fv_cur_target && fv_cur_target - target < 4u)
        target = fv_cur_target;
    fv_cur_target = target;
    InterlockedExchange(&fv_target_frame, (LONG)target);
}

int movie_fv_start(void *work, unsigned int size, unsigned int lba) {
    (void)work;
    (void)size;

    movie_fv_stop();

    int disc = psx_cd_disc();
    char path[512];
    if (!find_override_file(disc, lba, path, sizeof(path))) {
        port_log("movie: no override for d%d/%u\n", disc, lba);
        return 0;
    }

    int src_w = 0, src_h = 0;
    double fps = 0.0;
    if (!probe_video(path, &src_w, &src_h, &fps)) {
        port_log("movie: ffprobe failed for %s, falling back to MDEC\n", path);
        return 0;
    }

    int out_w = src_w, out_h = src_h;
    if (out_w > FV_MAX_W || out_h > FV_MAX_H) {
        double sx = (double)FV_MAX_W / (double)out_w;
        double sy = (double)FV_MAX_H / (double)out_h;
        double s = sx < sy ? sx : sy;
        out_w = (int)(out_w * s) & ~1;
        out_h = (int)(out_h * s) & ~1;
        if (out_w < 2) out_w = 2;
        if (out_h < 2) out_h = 2;
    }

    size_t frame_bytes = (size_t)out_w * (size_t)out_h * 4u;
    unsigned char *b0 = (unsigned char *)malloc(frame_bytes);
    unsigned char *b1 = (unsigned char *)malloc(frame_bytes);
    if (!b0 || !b1) {
        free(b0);
        free(b1);
        port_log("movie: out of memory allocating %ux%u RGBA buffers\n", (unsigned)out_w, (unsigned)out_h);
        return 0;
    }

    char cmd[1024];
    int n;
    if (out_w != src_w || out_h != src_h) {
        n = snprintf(cmd, sizeof(cmd),
                     "ffmpeg -v error -nostdin -i \"%s\" -vf scale=%d:%d -f rawvideo -pix_fmt rgba -",
                     path, out_w, out_h);
    } else {
        n = snprintf(cmd, sizeof(cmd),
                     "ffmpeg -v error -nostdin -i \"%s\" -f rawvideo -pix_fmt rgba -",
                     path);
    }
    if (n <= 0 || (size_t)n >= sizeof(cmd)) {
        free(b0);
        free(b1);
        return 0;
    }

    HANDLE proc = NULL;
    HANDLE pipe = spawn_stdout_process(cmd, &proc);
    if (!pipe) {
        free(b0);
        free(b1);
        port_log("movie: failed to spawn ffmpeg for %s, falling back to MDEC\n", path);
        return 0;
    }

    if (!fv_cs_init) {
        InitializeCriticalSection(&fv_cs);
        fv_cs_init = 1;
    }

    fv_stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!fv_stop_event) {
        TerminateProcess(proc, 0);
        CloseHandle(proc);
        CloseHandle(pipe);
        free(b0);
        free(b1);
        return 0;
    }

    fv_buf[0] = b0;
    fv_buf[1] = b1;
    fv_frame_bytes = frame_bytes;
    fv_width = out_w;
    fv_height = out_h;
    fv_fps = fps;
    fv_front_idx = 0;
    fv_front_ready = 0;
    fv_frame_seq = 0;
    fv_anchor_str_frame = 0;
    fv_anchor_time_us = 0;
    fv_cur_target = 0;
    fv_proc = proc;
    fv_pipe_read = pipe;

    InterlockedExchange(&fv_stop_flag, 0);
    InterlockedExchange(&fv_target_frame, 0);
    InterlockedExchange(&fv_active, 1);

    fv_thread = CreateThread(NULL, 0, decoder_thread, NULL, 0, NULL);
    if (!fv_thread) {
        movie_fv_stop();
        port_log("movie: failed to start decoder thread for %s\n", path);
        return 0;
    }

    port_log("movie: override %s (%dx%d -> %dx%d @ %.3f fps)\n",
             path, src_w, src_h, out_w, out_h, fps);
    return 1;
}

void movie_fv_frame(unsigned int frame) {
    if (!InterlockedCompareExchange(&fv_active, 0, 0) || !frame)
        return;
    fv_anchor_str_frame = frame;
    fv_anchor_time_us = plat_time_us();
    update_target_frame();
}

void movie_fv_idle(void) {
    if (InterlockedCompareExchange(&fv_active, 0, 0))
        update_target_frame();
}

void movie_fv_stop(void) {
    if (!InterlockedExchange(&fv_active, 0) && !fv_thread && !fv_proc && !fv_pipe_read && !fv_buf[0])
        return;

    InterlockedExchange(&fv_stop_flag, 1);
    if (fv_stop_event) SetEvent(fv_stop_event);

    if (fv_proc) {
        TerminateProcess(fv_proc, 0);
    }
    if (fv_pipe_read) {
        CloseHandle(fv_pipe_read);
        fv_pipe_read = NULL;
    }
    if (fv_thread) {
        WaitForSingleObject(fv_thread, 2000);
        CloseHandle(fv_thread);
        fv_thread = NULL;
    }
    if (fv_proc) {
        WaitForSingleObject(fv_proc, 1000);
        CloseHandle(fv_proc);
        fv_proc = NULL;
    }
    if (fv_stop_event) {
        CloseHandle(fv_stop_event);
        fv_stop_event = NULL;
    }

    free(fv_buf[0]);
    free(fv_buf[1]);
    fv_buf[0] = NULL;
    fv_buf[1] = NULL;
    fv_frame_bytes = 0;
    fv_width = fv_height = 0;
    fv_fps = 0.0;
    fv_front_ready = 0;
    fv_frame_seq = 0;
    fv_anchor_str_frame = 0;
    fv_anchor_time_us = 0;
    fv_cur_target = 0;
}

int movie_fv_active(void) {
    return (int)InterlockedCompareExchange(&fv_active, 0, 0);
}

int movie_fv_lock_frame(const void **out_pixels, int *out_w, int *out_h, unsigned int *out_seq) {
    if (!fv_cs_init || !InterlockedCompareExchange(&fv_active, 0, 0))
        return 0;
    EnterCriticalSection(&fv_cs);
    if (!fv_front_ready || !fv_buf[fv_front_idx]) {
        LeaveCriticalSection(&fv_cs);
        return 0;
    }
    *out_pixels = fv_buf[fv_front_idx];
    *out_w = fv_width;
    *out_h = fv_height;
    *out_seq = fv_frame_seq;
    return 1;
}

void movie_fv_unlock_frame(void) {
    if (fv_cs_init)
        LeaveCriticalSection(&fv_cs);
}

int movie_fv_mbg_start(void *work, unsigned int size, unsigned int lba) {
    (void)work;
    (void)size;
    (void)lba;
    return 0;
}

int movie_fv_mbg_frame(unsigned int frame) {
    (void)frame;
    return 0;
}

void movie_fv_mbg_slice(unsigned short *dst, int x, int w, int h, unsigned int stp) {
    (void)dst; (void)x; (void)w; (void)h; (void)stp;
}

void movie_fv_mbg_stop(void) {
}

int movie_fv_mbg_active(void) {
    return 0;
}
