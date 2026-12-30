#ifndef FF9_LAUNCHER_CONFIG_H
#define FF9_LAUNCHER_CONFIG_H

/* Serialize the launcher's full save with the game's read/modify/replace. */
static inline HANDLE ff9_lock_launcher_config(void) {
    HANDLE lock = CreateMutexA(NULL, FALSE, "Local\\ff9-win32-launcher-config");
    if (!lock) return NULL;
    const DWORD result = WaitForSingleObject(lock, 1000);
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) return lock;
    CloseHandle(lock);
    return NULL;
}

static inline void ff9_unlock_launcher_config(HANDLE lock) {
    ReleaseMutex(lock);
    CloseHandle(lock);
}

#endif
