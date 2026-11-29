/* The status bar of the window server: windows registered with SystemStatusBarRegisterSortedWindow (transaction op 58) laid out right to left by priority. */
#ifndef SLS_STATUSBAR_H
#define SLS_STATUSBAR_H
#include <stdint.h>
void sls_statusbar_register(uint32_t wid, uint64_t priority, uint64_t flags, float width);
void sls_statusbar_unregister(uint32_t wid);
void sls_statusbar_layout(int screen_w);
int sls_statusbar_is_item(uint32_t wid);                 /* 1 for a registered status item window */           /* called every frame: windows that moved, resized or went away */
#endif
