/* Background mod-asset worker (see mod_worker.h). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include "mod_worker.h"

static HANDLE worker_thread;
static HANDLE worker_wake; /* auto-reset */
static CRITICAL_SECTION worker_lock;
static int worker_lock_ready;
static volatile LONG worker_quit;
static ModJob *pending_head, *pending_tail;
static ModJob *ready_head, *ready_tail;
static int jobs_in_flight; /* pending + running, under worker_lock */

static void push_ready_locked(ModJob *job) {
    job->next = NULL;
    if (ready_tail) ready_tail->next = job;
    else ready_head = job;
    ready_tail = job;
}

static DWORD WINAPI worker_main(LPVOID arg) {
    (void)arg;
    /* Below the game thread, so decoding yields to the SPU mix and the frame loop on small CPUs. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        EnterCriticalSection(&worker_lock);
        while (!worker_quit && !pending_head) {
            LeaveCriticalSection(&worker_lock);
            WaitForSingleObject(worker_wake, INFINITE);
            EnterCriticalSection(&worker_lock);
        }
        if (worker_quit) {
            LeaveCriticalSection(&worker_lock);
            break;
        }
        ModJob *job = pending_head;
        pending_head = job->next;
        if (!pending_head) pending_tail = NULL;
        LeaveCriticalSection(&worker_lock);

        job->run(job);

        EnterCriticalSection(&worker_lock);
        push_ready_locked(job);
        jobs_in_flight--;
        LeaveCriticalSection(&worker_lock);
    }
    return 0;
}

int mod_worker_start(void) {
    if (worker_thread) return 1;
    if (!worker_lock_ready) {
        InitializeCriticalSection(&worker_lock);
        worker_lock_ready = 1;
    }
    worker_quit = 0;
    worker_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!worker_wake) return 0;
    worker_thread = CreateThread(NULL, 256 * 1024, worker_main, NULL, 0, NULL);
    if (!worker_thread) {
        CloseHandle(worker_wake);
        worker_wake = NULL;
        return 0;
    }
    return 1;
}

static void discard_list(ModJob *job) {
    while (job) {
        ModJob *next = job->next;
        job->discard(job);
        job = next;
    }
}

void mod_worker_stop(void) {
    if (!worker_lock_ready) return;
    if (worker_thread) {
        InterlockedExchange(&worker_quit, 1);
        SetEvent(worker_wake);
        /* The worker finishes the job it is decoding (it lands on the ready list) and exits. */
        WaitForSingleObject(worker_thread, INFINITE);
        CloseHandle(worker_thread);
        worker_thread = NULL;
    }
    if (worker_wake) {
        CloseHandle(worker_wake);
        worker_wake = NULL;
    }
    EnterCriticalSection(&worker_lock);
    ModJob *pending = pending_head, *ready = ready_head;
    pending_head = pending_tail = NULL;
    ready_head = ready_tail = NULL;
    jobs_in_flight = 0;
    LeaveCriticalSection(&worker_lock);
    discard_list(pending);
    discard_list(ready);
}

void mod_worker_submit(ModJob *job, int urgent) {
    if (!job) return;
    if (!worker_lock_ready) {
        InitializeCriticalSection(&worker_lock);
        worker_lock_ready = 1;
    }
    if (!worker_thread) {
        /* No thread (CreateThread failed): decode inline but still complete from the pump, so callers never
         * see their own state change re-entrantly. */
        job->run(job);
        EnterCriticalSection(&worker_lock);
        push_ready_locked(job);
        LeaveCriticalSection(&worker_lock);
        return;
    }
    EnterCriticalSection(&worker_lock);
    if (urgent) {
        job->next = pending_head;
        pending_head = job;
        if (!pending_tail) pending_tail = job;
    } else {
        job->next = NULL;
        if (pending_tail) pending_tail->next = job;
        else pending_head = job;
        pending_tail = job;
    }
    jobs_in_flight++;
    LeaveCriticalSection(&worker_lock);
    SetEvent(worker_wake);
}

int mod_worker_pump(int max_jobs) {
    if (!worker_lock_ready) return 0;
    int done = 0;
    while (done < max_jobs) {
        EnterCriticalSection(&worker_lock);
        ModJob *job = ready_head;
        if (job) {
            ready_head = job->next;
            if (!ready_head) ready_tail = NULL;
        }
        LeaveCriticalSection(&worker_lock);
        if (!job) break;
        job->next = NULL;
        job->complete(job);
        done++;
    }
    return done;
}

int mod_worker_busy(void) {
    if (!worker_lock_ready) return 0;
    EnterCriticalSection(&worker_lock);
    const int n = jobs_in_flight;
    LeaveCriticalSection(&worker_lock);
    return n;
}
