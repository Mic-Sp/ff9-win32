#ifndef WIN32_MOD_WATCH_H
#define WIN32_MOD_WATCH_H

#include <stdint.h>

/* Game-thread calls. Order changes are always polled. */
void mod_watch_tick(uint32_t now_ms, int watch_assets);
void mod_watch_reset(void);
void mod_watch_report(const char *path, int ok);

#endif
