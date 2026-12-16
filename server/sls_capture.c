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

/* HWCaptureWindowListToIOSurface (30259): the pictures of a list of windows (macOS 26: CGWindowListCreateImage of a window list).  Layout from SkyLight 26.7.2 (__XHWCaptureWindowListToIOSurface):
 *   request 0x6c + 4 * n: NDR@0x18, rect A@0x20, rect B@0x40 (CGRect, doubles), count@0x60 (at most 0x400), window ids@0x64
 *   reply   0x34 (30359): complex, one port descriptor@0x1c (the IOSurface), NDR@0x28, return code@0x30
 * The part of the screen is the rectangle of the request when it names one, else the union of the frames of the windows.  WindowServer renders the composed scene, so windows in front of a
 * listed window show in its rectangle (the compositor has no render of one window alone yet).  The pixels go out as shared memory; the width goes in the unused word of the port descriptor
 * (@0x20), for the bridge of the Mac programs (d/darwin/wsbridge), which makes the IOSurface of them (the height is the object's size / 4 / width). */
static int window_list_capture(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (len < 0x64 || h->msgh_size < 0x64) return reply_simple(c->fd, h, -304);
	uint32_t n = rd32(buf, 0x60);
	if (n == 0 || n > 0x400 || len < 0x64 + 4 * (size_t)n || h->msgh_size != 0x64 + 4 * n + 8) return reply_simple(c->fd, h, -304);
	double a[4], b[4];
	memcpy(a, buf + 0x20, sizeof a); memcpy(b, buf + 0x40, sizeof b);
	const double *r = usable(b) ? b : usable(a) ? a : NULL;
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0, have = 0;
	if (r) { x0 = (int)floor(r[0]); y0 = (int)floor(r[1]); x1 = (int)ceil(r[0] + r[2]); y1 = (int)ceil(r[1] + r[3]); have = 1; }
	else for (uint32_t i = 0; i < n; i++) {
		ws_rect f; if (ws_window_frame(srv, (ws_wid)rd32(buf, 0x64 + 4 * i), &f)) continue;
		int fx0 = (int)f.x, fy0 = (int)f.y, fx1 = (int)(f.x + f.w), fy1 = (int)(f.y + f.h);
		if (!have) { x0 = fx0; y0 = fy0; x1 = fx1; y1 = fy1; have = 1; }
		else { if (fx0 < x0) x0 = fx0; if (fy0 < y0) y0 = fy0; if (fx1 > x1) x1 = fx1; if (fy1 > y1) y1 = fy1; }
	}
	if (!have) return reply_simple(c->fd, h, 1000);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > wsd_screen_w) x1 = wsd_screen_w;
	if (y1 > wsd_screen_h) y1 = wsd_screen_h;
	int w = x1 - x0, hh = y1 - y0;
	if (w <= 0 || hh <= 0) return reply_simple(c->fd, h, 1000);
	int fd = wsd_capture_shm(x0, y0, w, hh, 0);
	if (fd < 0) return reply_simple(c->fd, h, 1000);
	uint8_t rp[0x34];
	memset(rp, 0, sizeof rp);
	mach_msg_header_t rh; fill_reply_header(&rh, h, sizeof rp, 1); memcpy(rp, &rh, sizeof rh);
	wr32(rp, 0x18, 1);
	wr32(rp, 0x1c, 1);
	wr32(rp, 0x20, (uint32_t)w);
	rp[0x26] = MACH_MSG_TYPE_MOVE_SEND;
	memcpy(rp + 0x28, &WS_NDR, sizeof WS_NDR);
	int rc = ws_ipc_send(c->fd, &(struct iovec){ rp, sizeof rp }, 1, &fd, 1);
	close(fd);
	return rc;
}

int sls_capture_dispatch(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (h->msgh_id == 30259) return window_list_capture(c, buf, len);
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
