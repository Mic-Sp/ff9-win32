#ifndef WIN32_MOD_WATCH_H
#define WIN32_MOD_WATCH_H

#include <stdint.h>

/* Game-thread calls. Tick is only called while hot reload is enabled. */
void mod_watch_tick(uint32_t now_ms);
void mod_watch_reset(void);
void mod_watch_report(const char *path, int ok);

#endif
