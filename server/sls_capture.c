/* HWCaptureDesktop (30258): the request behind CGWindowListCreateImage and CGDisplayCreateImage of macOS 26 (SLSHWCaptureDesktop).  Wire layout from the decompiled client and server
 * routines (SkyLight of macOS 26.7.2: _hw_capture_desktop_internal_direct and __XHWCaptureDesktop).
 *   request 0x68: NDR@0x18, rect A@0x20, rect B@0x40 (CGRect, doubles), display@0x60, options@0x64
 *   reply   0x54: complex, one port descriptor@0x1c (MOVE_SEND: the IOSurface), NDR@0x28, the captured rect@0x30, a byte@0x50
 * The server sends the pixels as a shared memory descriptor (BGRA, width * height of the captured rect): the bridge of the Mac programs (d/darwin/wsbridge) makes the IOSurface of them. */
#include "wsd_priv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* the part of the screen a request names: a finite, not empty rectangle is used; CGRectNull, CGRectInfinite and an empty one mean "all of it" */
static int usable(const double *r) { return isfinite(r[0]) && isfinite(r[1]) && r[2] > 0 && r[3] > 0 && r[2] < 1e6 && r[3] < 1e6; }

int sls_capture_dispatch(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (h->msgh_id != 30258) return -2;
	if (!simple_ok(h, len, 0x68)) return reply_simple(c->fd, h, -304);
	double a[4], b[4];
	memcpy(a, buf + 0x20, sizeof a); memcpy(b, buf + 0x40, sizeof b);
	if (getenv("WSD_CAPTURE_DEBUG")) fprintf(stderr, "WindowServer: HWCaptureDesktop A %g,%g %gx%g B %g,%g %gx%g display %u options %#x\n", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], rd32(buf, 0x60), rd32(buf, 0x64));
	const double *r = usable(b) ? b : usable(a) ? a : NULL;
	int x = 0, y = 0, w = wsd_screen_w, hh = wsd_screen_h;
	if (r) {
		x = (int)floor(r[0]); y = (int)floor(r[1]); w = (int)ceil(r[0] + r[2]) - x; hh = (int)ceil(r[1] + r[3]) - y;
		if (x < 0) { w += x; x = 0; }
		if (y < 0) { hh += y; y = 0; }
		if (x + w > wsd_screen_w) w = wsd_screen_w - x;
		if (y + hh > wsd_screen_h) hh = wsd_screen_h - y;
		if (w <= 0 || hh <= 0) return reply_simple(c->fd, h, 1000);
	}
	int fd = wsd_capture_shm(x, y, w, hh, 0);
	if (fd < 0) return reply_simple(c->fd, h, 1000);
	uint8_t rp[0x54];
	memset(rp, 0, sizeof rp);
	mach_msg_header_t rh; fill_reply_header(&rh, h, sizeof rp, 1); memcpy(rp, &rh, sizeof rh);
	wr32(rp, 0x18, 1);                                              /* descriptors */
	wr32(rp, 0x1c, 1);                                              /* the first descriptor of the socket */
	rp[0x26] = MACH_MSG_TYPE_MOVE_SEND;
	memcpy(rp + 0x28, &WS_NDR, sizeof WS_NDR);
	double out[4] = { x, y, w, hh };
	memcpy(rp + 0x30, out, sizeof out);
	int rc = ws_ipc_send(c->fd, &(struct iovec){ rp, sizeof rp }, 1, &fd, 1);
	close(fd);
	return rc;
}
