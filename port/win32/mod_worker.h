/* Background mod-asset worker: one Win32 thread that does disk reads and image/GLB decoding off the game thread.
 *
 * A job moves pending -> (worker) run -> ready -> (main thread, mod_worker_pump) complete. `run` must not touch
 * OpenGL or renderer state; `complete` runs on the GL/game thread and owns freeing the job. Both lists are guarded
 * by one CRITICAL_SECTION. mod_worker_stop joins the thread and hands every job that never completed to `discard`
 * (free CPU buffers only), so no decoded buffers or GDI+ bitmaps outlive shutdown. */
#ifndef MOD_WORKER_H
#define MOD_WORKER_H

typedef struct ModJob ModJob;
struct ModJob {
    ModJob *next;
    void (*run)(ModJob *job);      /* worker thread: file I/O + CPU decode */
    void (*complete)(ModJob *job); /* main thread: GL upload / cache insert, then free the job */
    void (*discard)(ModJob *job);  /* main thread at shutdown: free CPU buffers and the job */
};

int mod_worker_start(void);
void mod_worker_stop(void);
/* urgent: put at the front of the queue (the field being entered now) */
void mod_worker_submit(ModJob *job, int urgent);
/* Complete up to max_jobs finished jobs on the calling (main) thread. Returns the number completed. */
int mod_worker_pump(int max_jobs);
/* Jobs queued or decoding (for logs). */
int mod_worker_busy(void);

#endif
