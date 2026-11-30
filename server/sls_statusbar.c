/* The status bar: the windows that clients register with SystemStatusBarRegisterSortedWindow (SkyLight transaction op 58 of macOS 26.7.2: wid, priority, name,
 * flags, a number, width, a number).  On the Mac the window server places them itself (SystemStatusBarRegisterWindow and a rebuild of the bar): measured
 * on the Mac VM (CGWindowList, layer 25), they sit side by side from the right edge of the display, the highest priority rightmost (ControlCenter's clock
 * 0x7ffffff5 at 1143 with 137, its icon 0x7fffffe1 at 1101 with 42, Wi-Fi 1000 at 1063 with 38, then the other applications' items to the left), y 0.
 * The width is the window's own (a client reshapes its item window when the item changes: the bar is laid out again).  Our own code (BSD-2-Clause). */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "wsd_priv.h"
#include "sls_statusbar.h"
extern void wsd_tell_window_moved(uint32_t wid);	/* WindowServer/src/wsd.c: the AppKit-defined "window moved" event for the owner */

#define SB_MAX 64
static struct { uint32_t wid; uint64_t prio, flags; } sb[SB_MAX];
static int nsb;

void sls_statusbar_register(uint32_t wid, uint64_t priority, uint64_t flags, float width)
{
	(void)width;
	if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: status bar: window %u priority %#llx flags %#llx width %g\n", wid, (unsigned long long)priority, (unsigned long long)flags, width);
	for (int i = 0; i < nsb; i++) if (sb[i].wid == wid) { sb[i].prio = priority; sb[i].flags = flags; return; }
	if (nsb < SB_MAX) { sb[nsb].wid = wid; sb[nsb].prio = priority; sb[nsb].flags = flags; nsb++; }
}

int sls_statusbar_is_item(uint32_t wid) { for (int i = 0; i < nsb; i++) if (sb[i].wid == wid) return 1; return 0; }

void sls_statusbar_unregister(uint32_t wid)
{
	for (int i = 0; i < nsb; i++) if (sb[i].wid == wid) { sb[i] = sb[--nsb]; return; }
}

void sls_render_follow(uint32_t wid);
void sls_statusbar_layout(int screen_w)
{
	int i, j;
	for (i = 0; i < nsb; ) {			/* windows that went away */
		if (!ws_window_exists(srv, sb[i].wid)) { sb[i] = sb[--nsb]; continue; }
		i++;
	}
	for (i = 1; i < nsb; i++) for (j = i; j > 0 && (sb[j].prio > sb[j - 1].prio || (sb[j].prio == sb[j - 1].prio && sb[j].wid < sb[j - 1].wid)); j--) {	/* priority, high first; equal ones in the order they came (older first: lower window id) */
		__typeof__(sb[0]) t = sb[j]; sb[j] = sb[j - 1]; sb[j - 1] = t;
	}
	int x = screen_w;
	for (i = 0; i < nsb; i++) {
		ws_rect f;
		if (ws_window_frame(srv, sb[i].wid, &f) != 0 || f.w <= 0) continue;
		if (!ws_window_on_screen(srv, sb[i].wid)) { if (getenv("WSD_TRACE")) { static uint32_t lastoff; if (lastoff != sb[i].wid) { lastoff = sb[i].wid; fprintf(stderr, "WindowServer: status bar: window %u is not on screen\n", sb[i].wid); } } continue; }	/* an item that is not shown takes no room */
		x -= f.w;
		if (f.x != x || f.y != 0) { ws_move_window(srv, sb[i].wid, x, 0); sls_render_follow(sb[i].wid); wsd_tell_window_moved(sb[i].wid); if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: status bar: window %u to %d\n", sb[i].wid, x); }
	}
}
