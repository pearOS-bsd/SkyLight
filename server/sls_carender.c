/* The CoreAnimation render server of WindowServer: the commits of the clients arrive from carender-stub (the Mach side, one per system) on a stream socket, are decoded and composed by
 * ca_scene.c into the backing store of a window of WindowServer, and that window goes through the compositor of WindowServer like any other.
 *
 * Wire (SOCK_STREAM): records  u32 type, u32 length, payload.
 *   type 1: a commit message (the bytes of the Mach message of the render server protocol, from the header on)
 *   type 2: out-of-line data of a message that follows: u32 message number, u32 descriptor, the bytes (sent before the message that names them)
 *   type 5: the newest image of an image queue: u32 message number, u32 descriptor (the queue's memory), u32 IOSurface id, u32 order
 * and from WindowServer to carender-stub:
 *   type 10: watch an image queue: u32 message number, u32 descriptor, u32 capacity, u32 descriptor of the queue's client port (the ImageQueue object of a layer names them)
 * The window: one for the whole scene for now (the screen's size).  WSD_CA_LEVEL sets its level (default 5). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include "ws.h"
#include "ca_scene.h"
#include "wsd_priv.h"
#include "sls_menubar.h"
#include <signal.h>
#include <errno.h>

#define CA_MAXC 4
#define CA_OOLN 512
static struct { int fd; uint8_t *buf; size_t n, cap; } cl[CA_MAXC];
static int ool_pending = -1;		/* the number of the message whose out-of-line data came last: the commit that names it follows (carender-stub numbers them, WindowServer may have been restarted since) */
static struct { int used, msg, desc; uint8_t *data; size_t size; } ool[CA_OOLN];
static uint8_t *ool_take(void *ctx, int msg, int desc, size_t *sz)
{
	(void)ctx;
	if (getenv("CA_DEBUG")) fprintf(stderr, "wscarender: asked for out-of-line data %d/%d\n", msg, desc);
	for (int i = 0; i < CA_OOLN; i++)
		if (ool[i].used && ool[i].msg == msg && ool[i].desc == desc) { uint8_t *d = ool[i].data; *sz = ool[i].size; ool[i].used = 0; return d; }
	return NULL;
}
static int feeding_fd = -1;		/* the carender-stub whose commit is being decoded: the image queues it names are watched by it */
/* the payload of a context: a transaction of the client's SkyLight that waited for this commit (the key of the scene is the client's pid) */
static void ca_payload(uint32_t key, uint32_t ctx, const uint8_t *txn, size_t n)
{
	conn *c = wsd_conn_by_client_pid((int)key);
	if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: payload of context %u (pid %u): transaction of %zu bytes, connection %u\n", ctx, key, n, c ? c->id : 0);
	if (c && !(getenv("WSD_NO_CA_TXN") && *getenv("WSD_NO_CA_TXN"))) (void)sls_transaction_apply(c, txn, n);	/* WSD_NO_CA_TXN=1: not applied (a debugging aid) */
}
static void queue_watch(int msg, int desc, int cap, int pdesc)
{
	uint32_t rec[6] = { 10, 16, (uint32_t)msg, (uint32_t)desc, (uint32_t)cap, (uint32_t)pdesc };
	if (feeding_fd >= 0 && write(feeding_fd, rec, sizeof rec) != (ssize_t)sizeof rec && getenv("CA_DEBUG")) fprintf(stderr, "wscarender: watch request not sent\n");
}
/* the luma of a glass's backdrop (CA::OGL::update_backdrop_luma sends BackdropDidChangeLuma 0x9dd9 to the client): type 11 to carender-stub (u32 pid, u64 layer id, f32 luma), which has the client's port */
static int stub_fd = -1;
void ws_glass_luma(int owner, uint64_t backdrop_id, float luma)
{
	uint32_t rec[2 + 4]; rec[0] = 11; rec[1] = 16;
	memcpy(&rec[2], &owner, 4); memcpy(&rec[3], &backdrop_id, 8); memcpy(&rec[5], &luma, 4);
	if (stub_fd >= 0 && write(stub_fd, rec, sizeof rec) != (ssize_t)sizeof rec && getenv("CA_DEBUG")) fprintf(stderr, "wscarender: luma not sent\n");
	if (getenv("CA_DEBUG_LUMA")) fprintf(stderr, "wscarender: backdrop %llx of %d: luma %.4f\n", (unsigned long long)backdrop_id, owner, luma);
}
static void ool_put(int msg, int desc, const uint8_t *d, size_t n)
{
	int slot = -1;
	for (int i = 0; i < CA_OOLN; i++) if (!ool[i].used) { slot = i; break; }
	if (slot < 0) { slot = 0; for (int i = 1; i < CA_OOLN; i++) if (ool[i].msg < ool[slot].msg) slot = i; free(ool[slot].data); }	/* full: the oldest goes */
	uint8_t *c = malloc(n ? n : 1);
	if (getenv("CA_DEBUG")) fprintf(stderr, "wscarender: out-of-line data %d/%d: %zu bytes\n", msg, desc, n);
	if (!c) { ool[slot].used = 0; return; }
	memcpy(c, d, n);
	ool[slot].used = 1; ool[slot].msg = msg; ool[slot].desc = desc; ool[slot].data = c; ool[slot].size = n;
}

int wsd_ca_listen(const char *path)
{
	struct sockaddr_un sa;
	int s;

	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX; strlcpy(sa.sun_path, path, sizeof sa.sun_path);
	if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) return -1;
	unlink(path);
	mode_t old = umask(0177);
	int b = bind(s, (struct sockaddr *)&sa, sizeof sa);
	umask(old);
	if (b < 0 || listen(s, 4) < 0) { close(s); return -1; }
	ca_set_ool_loader(ool_take, NULL);
	ca_set_queue_watcher(queue_watch);
	ca_set_payload_handler(ca_payload);
	for (int i = 0; i < CA_MAXC; i++) cl[i].fd = -1;
	return s;
}

int wsd_ca_accept(int ls)
{
	int fd = accept(ls, NULL, NULL);
	if (fd < 0) return -1;
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	for (int i = 0; i < CA_MAXC; i++)
		if (cl[i].fd < 0) { cl[i].fd = fd; cl[i].n = 0; return fd; }
	close(fd);
	return -1;
}

int wsd_ca_client(int fd) { for (int i = 0; i < CA_MAXC; i++) if (cl[i].fd == fd && fd >= 0) return 1; return 0; }

#define CA_WINS 16
static int ca_dirty[CA_WINS];


/* How Apple does it: every render context (CAContext) of a client has its own tree of layers, and the window server shows the tree in the window that the context was bound to
 * (SetWindowLayerContext), at the frame of that window, with its level and order.  So a window of WindowServer for each context with a root layer: the frame, level and order of the window that its
 * context is bound to; a context that is bound to none (the Dock's layers) fills the screen.  A client whose contexts have no root yet is painted as one scene on the screen. */
#define CA_CTXS 96		/* ControlCenter has 12 contexts (its windows, each status item and the scene it hosts in it), the Finder one for every menu AppKit ever opened (ca_scene.c MAXROOTS is 96 too) */
static int ca_pend_order[CA_WINS][CA_CTXS + 1];		/* a window that waits to be ordered in until its content has something to show */
static ws_wid ca_bwins[CA_WINS][CA_CTXS + 1];		/* the window of the client that a render window shows (0: none) */
static ws_wid ca_cwins[CA_WINS][CA_CTXS + 1];		/* [scene][root index]; the last one: the whole scene (no roots known) */
static int ca_cw[CA_WINS][CA_CTXS + 1], ca_ch[CA_WINS][CA_CTXS + 1];
static int ca_px[CA_WINS][CA_CTXS + 1], ca_py[CA_WINS][CA_CTXS + 1];		/* where the bound window was when its context was last painted (the content below its glass depends on it) */

static int ca_glass_used[CA_WINS][CA_CTXS + 1];
static void ca_show(ws_server *srv, int sw, int sh, int scene, int slot, uint32_t ctx, int root)
{
	ws_surface *b;
	ws_rect fr = { 0, 0, sw, sh };
	int lvl = 5;
	ws_wid bound = ctx ? (ws_wid)wsd_layer_ctx_window(ctx) : 0;
	int dirty = root >= 0 ? ca_scene_root_take_dirty(scene, root) : 1, fresh = 0;	/* painted again only when the context committed (or its window is new): the Finder keeps the windows of all its menus, a hundred of them are not repainted for every commit */

	static uint32_t was_bound[256]; static int nwb;
	int wb = 0;
	for (int q = 0; q < nwb; q++) if (was_bound[q] == ctx) wb = 1;
	if (ctx && bound && !wb && nwb < 256) was_bound[nwb++] = ctx;
	if (ctx && !bound && (wb || ca_ctx_hosted(ctx))) {	/* a context that left its window (AppKit binds a status item window to a new context when it hosts a scene in it): shown nowhere, as on the Mac;	/* the content of a CALayerHost (a hosted status item scene): the window server shows it inside the host layer only */
		if (ca_cwins[scene][slot]) { ws_release_window(srv, ca_cwins[scene][slot]); ca_cwins[scene][slot] = 0; ca_bwins[scene][slot] = 0; }
		return;
	}

	if (bound && ws_window_exists(srv, bound) && root >= 0) {
		/* the window server of the Mac takes the size of a window from the root layer of its context (a window made by AppKit has an empty shape and is 1x1 here).  The position is not sent to the window server
		 * by any message that was found (see docs/EVIDENCE.md, 34th pass): until it is known the window is centred on the screen, and ordered in. */
		double gx, gy, gw, gh; ws_rect cur;
		if (ws_window_frame(srv, bound, &cur) == 0 && cur.w <= 1 && cur.h <= 1 && ca_scene_root_geom(scene, root, &gx, &gy, &gw, &gh) && gw > 1 && gh > 1 && gw <= sw && gh <= sh) {
			/* AppKit centres a window that has no frame in the visible frame of the screen (measured on the Mac with a SwiftUI window of 900 x 450 on 1920 x 1080: NSWindow frame 510,335 = top 295;
		 * the visible frame is 0,65 1920x985: the menu bar takes 30 above, the Dock 65 below; slightly above the centre: -2.5), and it believes this frame in everything it computes (the location of a click is the
		 * screen point minus this frame): the window server has to put the window where AppKit thinks it is */
		ws_set_window_frame(srv, bound, (int)((sw - gw) / 2), (int)(30 + (sh - 95 - gh) / 2.0 - 2.5 + 0.5), (int)gw, (int)gh);
			int wl = 0; ws_window_level(srv, bound, &wl);
			/* ordered in by its program only (SLSOrderWindow / the transaction's order operation), as on the Mac.  Until 2026-11-30 the server ordered in every such window once it had content
			 * (1717e50, before the order operations were all decoded); that put Spotlight's window (never ordered in by its program) on the screen at the start.  Checked on the lab VM:
			 * without it a plain AppKit window (mbapp) is still ordered in by its own message and Spotlight's stays out.  WSD_AUTO_ORDER=1 brings the old rule back for a test. */
			if (gh > 40 && getenv("WSD_AUTO_ORDER")) ca_pend_order[scene][slot] = 1;			/* the thin full-width windows of AppKit (the title bar: 1920x30) stay out, as on the Mac (they are not on screen there) */
			fprintf(stderr, "WindowServer: window %u (level %d, %s) takes the size of its root layer: %gx%g, centred\n", (unsigned)bound, wl, ws_window_on_screen(srv, bound) ? "on screen" : "off screen", gw, gh);
		}
	}
	if (bound && ws_window_exists(srv, bound)) {
		ws_rect r;
		if (ws_window_frame(srv, bound, &r) == 0 && r.w > 1 && r.h > 1) fr = r;
		ws_window_level(srv, bound, &lvl);
	} else
		bound = 0;
	if (ca_cwins[scene][slot] && (ca_cw[scene][slot] != fr.w || ca_ch[scene][slot] != fr.h)) { ws_release_window(srv, ca_cwins[scene][slot]); ca_cwins[scene][slot] = 0; }	/* another size: a new window (its backing has the size) */
	if (!ca_cwins[scene][slot]) {
		const char *lv = getenv("WSD_CA_LEVEL");
		ws_wid w = ws_create_window(srv, fr);
		if (!w) { ca_scene_root_mark_dirty(scene, root); return; }
		fresh = 1;
		ca_cwins[scene][slot] = w; ca_cw[scene][slot] = fr.w; ca_ch[scene][slot] = fr.h; ca_bwins[scene][slot] = bound;
		ws_set_window_level(srv, w, bound ? lvl : (lv ? atoi(lv) : 5));
		{ ws_rect none = { 0, 0, 0, 0 }; ws_window_set_event_shape(srv, w, &none, 1); }	/* a render window only shows content: pointer events go to what is below it (the client's window when it is bound; an unbound one, a client's
		 * whole scene or a context without its window yet, covered the screen above the applications and took every click: windows could not be moved) */
		if (bound) ws_window_set_ordering_parent(srv, w, 1, bound);	/* the render window stays just above the client's window whenever the client orders it (Control Center orders its panel front again after the
		 * render window exists: the panel's glass, drawn with the client's window, then covered the panel's content); out with it too */
		if (!bound || ws_window_on_screen(srv, bound)) ws_order_window(srv, w, WS_ABOVE, bound ? bound : 0);	/* the render window of a window that AppKit never ordered in (a hidden helper: TUINSWindow 500 x 500, isVisible false on the Mac too) stays out */
		fprintf(stderr, "WindowServer: render context %u (client %u): window %u%s (%d,%d %dx%d)\n", (unsigned)ctx, (unsigned)ca_scene_ctx(scene), (unsigned)w, bound ? " at the window of the client" : "", fr.x, fr.y, fr.w, fr.h);
	} else if (bound) {
		if (ca_bwins[scene][slot] != bound) { ws_window_set_ordering_parent(srv, ca_cwins[scene][slot], 1, bound); fresh = 1; }
		ca_bwins[scene][slot] = bound;
		ws_move_window(srv, ca_cwins[scene][slot], fr.x, fr.y);
		ws_set_window_level(srv, ca_cwins[scene][slot], lvl);
	}
	if (ca_px[scene][slot] != fr.x || ca_py[scene][slot] != fr.y) { ca_px[scene][slot] = fr.x; ca_py[scene][slot] = fr.y; fresh = 1; }
	if ((b = ws_window_backing(srv, ca_cwins[scene][slot])) == NULL) return;
	if (bound && root >= 0 && !dirty && !fresh && !ca_pend_order[scene][slot]) {		/* nothing new in this context: only the order of its render window follows the client's window */
		int bon = ws_window_on_screen(srv, bound), ron = ws_window_on_screen(srv, ca_cwins[scene][slot]);
		if (bon && !ron) ws_order_window(srv, ca_cwins[scene][slot], WS_ABOVE, bound);
		else if (!bon && ron) ws_order_window(srv, ca_cwins[scene][slot], WS_OUT, 0);
		return;
	}
	if (root >= 0 && bound) sls_menubar_painted(bound);
	if (root >= 0) {
		ws_surface *u = bound && !(getenv("WSD_NO_UNDER") && *getenv("WSD_NO_UNDER")) ? ws_window_under(srv, bound, b->w, b->h) : NULL;	/* what lies below the glass of the bound window in the tree goes under it (the glass reads it), the rest stays in the render window above */
		if (u) ws_window_set_has_under(srv, bound, ca_paint_root_split(scene, root, b->px, b->w, b->h, (int)b->stride, u->px, (int)u->stride));
		else ca_paint_root(scene, root, b->px, b->w, b->h, (int)b->stride);
	}
	if (bound && ws_window_exists(srv, ca_cwins[scene][slot])) {
		int bon = ws_window_on_screen(srv, bound), ron = ws_window_on_screen(srv, ca_cwins[scene][slot]);
		if (bon && !ron) ws_order_window(srv, ca_cwins[scene][slot], WS_ABOVE, bound);
		else if (!bon && ron) ws_order_window(srv, ca_cwins[scene][slot], WS_OUT, 0);
	}
	if (root >= 0 && bound && ca_pend_order[scene][slot]) {		/* ordered in only when the window has something to show: AppKit makes empty helper windows (SwiftUI's text field opens a 500 x 500 one) that must not take the pointer or the keyboard */
		size_t nzp = 0;
		for (int yy = 0; yy < b->h && !nzp; yy++) for (int xx = 0; xx < b->w; xx++) if (((const uint8_t *)b->px)[yy * b->stride + xx * 4 + 3]) { nzp = 1; break; }
		if (nzp) { ca_pend_order[scene][slot] = 0; ws_order_window(srv, bound, WS_ABOVE, 0); wsd_window_visible_pid((int)ca_scene_ctx(scene), (uint32_t)bound); }
	}
	if (root >= 0 && getenv("WSD_CA_DEBUG")) { size_t nz = 0; for (int yy = 0; yy < b->h; yy++) for (int xx = 0; xx < b->w; xx++) if (((const uint8_t *)b->px)[yy * b->stride + xx * 4 + 3]) nz++; fprintf(stderr, "WindowServer: context %u painted into %dx%d: %zu non-transparent pixels\n", (unsigned)ctx, b->w, b->h, nz); }
	if (root >= 0 && bound) {		/* the Liquid Glass of the context (CASDFElementLayers): the glass of the window it is bound to, drawn by the compositor under the content */
		ca_glass gl[32]; int ng = ca_scene_glass(scene, root, b->h, gl, 32);
		if (getenv("WSD_GLASS_RECTS")) for (int q = 0; q < ng; q++) fprintf(stderr, "WindowServer: window %u glass %d at %d,%d %dx%d radius %d (backing %dx%d)\n", (unsigned)bound, q, gl[q].x, gl[q].y, gl[q].w, gl[q].h, gl[q].radius, b->w, b->h);
		for (int q = 0; q < 32; q++) { if (q < ng) { ws_set_window_glass_slot(srv, bound, q, (ws_rect){ gl[q].x, gl[q].y, gl[q].w, gl[q].h }, gl[q].radius, gl[q].mode); ws_set_window_glass_params(srv, bound, q, gl[q].p, gl[q].set, gl[q].src_blur, gl[q].nfill, (const float (*)[24])gl[q].fill, gl[q].backdrop_id, (int)ca_scene_ctx(scene)); ws_set_window_glass_group(srv, bound, q, gl[q].nel, (const int (*)[5])gl[q].el, gl[q].smooth); } else if (ca_glass_used[scene][slot] > q) ws_set_window_glass_slot(srv, bound, q, (ws_rect){ 0, 0, 0, 0 }, 0, 0); }
		ca_glass_used[scene][slot] = ng;
	}
	if (root < 0 || (getenv("CA_SCENE_DEBUG") && !bound)) ca_paint_scene(scene, b->px, b->w, b->h, (int)b->stride);	/* only a client with no roots known is painted as one scene: this was the else of the glass block above, so every context bound to no window
		 * (ControlCenter has six) was painted over with the whole scene of its client, every root at its own place: with Solarium on, the panel of Control Center showed on the left of the screen */
	/* the pixels of the render window were drawn in place: its whole content changed.  The GL compositor keeps a texture per window and uploads only damaged content, so without this the screen
	 * kept the first frame of a scene (the Dock's tiles stayed white placeholders when its icons arrived in later commits; the software compositor reads the backing directly and showed them) */
	ws_window_damage(srv, ca_cwins[scene][slot], NULL);
	if (bound && root >= 0 && ws_window_exists(srv, bound)) ws_window_damage(srv, bound, NULL);	/* and what went under its glass */
	if (!bound && !getenv("WSD_CA_LEVEL")) {
		/* a context that no window of the window server is bound to and that covers the whole screen without a hole is the desktop picture (the Dock draws it: "WallpaperLayer"): it goes below everything else */
		const uint8_t *p = b->px;
		size_t st = b->stride;
		int opaque = b->w > 0 && b->h > 0 && p[3] == 255 && p[(b->w - 1) * 4 + 3] == 255 && p[(b->h - 1) * st + 3] == 255 && p[(b->h - 1) * st + (b->w - 1) * 4 + 3] == 255 && p[(b->h / 2) * st + (b->w / 2) * 4 + 3] == 255;

		ws_set_window_level(srv, ca_cwins[scene][slot], opaque ? -2147483623 /* kCGDesktopWindowLevel: the icons of the Finder (-2147483603) are above */ : 5);
	}
}

/* the pixels of a client window: the backing of the render window that shows it (painted even when the window is not on the screen, like the menu-bar images of AppKit) */
ws_surface *sls_render_backing(uint32_t wid)
{
	for (int i = 0; i < CA_WINS; i++) for (int j = 0; j <= CA_CTXS; j++) if (wid && ca_bwins[i][j] == wid && ca_cwins[i][j]) return ws_window_backing(srv, ca_cwins[i][j]);
	return NULL;
}

/* the server moved a client's window itself (the status bar lays out the status items when the screen changes size): the render windows that show it go with it now, not at the next commit of
 * its scene (they showed the items one layout late: off the screen after a resize to a smaller display) */
void sls_render_follow(uint32_t wid)
{
	ws_rect r;
	if (!wid || ws_window_frame(srv, wid, &r) != 0) return;
	for (int i = 0; i < CA_WINS; i++) for (int j = 0; j <= CA_CTXS; j++) if (ca_bwins[i][j] == wid && ca_cwins[i][j]) { ws_move_window(srv, ca_cwins[i][j], r.x, r.y); ws_window_damage(srv, ca_cwins[i][j], NULL); }
}

/* the client's window that a render window shows: keyboard focus and events of the render window belong to it (0: not a render window of a client window) */
ws_wid sls_render_bound_window(ws_wid rw)
{
	for (int i = 0; i < CA_WINS; i++) for (int j = 0; j <= CA_CTXS; j++) if (rw && ca_cwins[i][j] == rw && ca_bwins[i][j]) return ca_bwins[i][j];
	return 0;
}

static void repaint(ws_server *srv, int sw, int sh)
{
	{	/* a CALayerHost shows another scene (the content of a hosted status item comes from the application's process): the scenes that host follow every change */
		int any = 0;
		for (int i = 0; i < ca_nscenes() && i < CA_WINS; i++) if (ca_dirty[i]) any = 1;
		if (any) for (int i = 0; i < ca_nscenes() && i < CA_WINS; i++) if (ca_scene_hosts(i)) { ca_dirty[i] = 1; ca_scene_dirty_all(i); }
	}
	for (int i = 0; i < ca_nscenes() && i < CA_WINS; i++) {
		int nr = ca_scene_nroots(i);

		if (!ca_dirty[i]) continue;
		ca_dirty[i] = 0;
		if (nr == 0) ca_show(srv, sw, sh, i, CA_CTXS, 0, -1);
		for (int k = 0; k < nr && k < CA_CTXS; k++) ca_show(srv, sw, sh, i, k, ca_scene_root_ctx(i, k), k);
		if (getenv("WSD_CA_DEBUG")) for (int k = 0; k < nr && k < CA_CTXS; k++) { double gx, gy, gw, gh; if (ca_scene_root_geom(i, k, &gx, &gy, &gw, &gh)) fprintf(stderr, "WindowServer:   root %d layer: position %g,%g size %gx%g\n", k, gx, gy, gw, gh); }
		if (getenv("WSD_CA_DEBUG")) for (int k = 0; k < nr && k < CA_CTXS; k++) { uint32_t cx = ca_scene_root_ctx(i, k); fprintf(stderr, "WindowServer:   scene %d root %d: context %u bound to window %u\n", i, k, (unsigned)cx, (unsigned)wsd_layer_ctx_window(cx)); }
		if (getenv("WSD_CA_DEBUG")) { int nl, ni; ca_scene_info(i, &nl, &ni); fprintf(stderr, "WindowServer: scene %d (client %u): %d layers, %d images, %d contexts\n", i, (unsigned)ca_scene_ctx(i), nl, ni, nr); }
	}
	sls_menubar_refresh(sw, sh);
	ws_server_invalidate(srv);
}

/* the clients that are gone: on the Mac the windows of a client go with its connection; here the scenes are keyed by the pid that carender-stub reports, so a scene whose process
 * no longer exists loses its render windows and its layers (without this a Dock that was restarted left its old full-screen windows above the new one).  Called about once a second. */
int wsd_ca_reap(ws_server *srv)
{
	int gone = 0;

	for (int i = 0; i < ca_nscenes() && i < CA_WINS; i++) {
		uint32_t pid = ca_scene_ctx(i);

		if (pid == 0 || pid > 0x7fffffff || kill((pid_t)pid, 0) == 0 || errno != ESRCH) continue;
		for (int k = 0; k <= CA_CTXS; k++) {
			if (ca_cwins[i][k]) ws_release_window(srv, ca_cwins[i][k]);
			ca_cwins[i][k] = 0; ca_bwins[i][k] = 0; ca_cw[i][k] = ca_ch[i][k] = 0; ca_pend_order[i][k] = 0; ca_glass_used[i][k] = 0;
		}
		ca_dirty[i] = 0;
		ca_scene_drop(i);
		gone = 1;
		fprintf(stderr, "WindowServer: the render client %u is gone: its windows are released\n", (unsigned)pid);
	}
	if (gone) ws_server_invalidate(srv);
	return (gone);
}

/* data is readable on the client's descriptor: returns -1 when it closed (the caller drops it from its queue) */
int wsd_ca_read(int fd, ws_server *srv, int sw, int sh)
{
	int ci = -1, fed = 0;
	for (int i = 0; i < CA_MAXC; i++) if (cl[i].fd == fd) ci = i;
	if (ci < 0) return -1;
	for (;;) {
		if (cl[ci].cap - cl[ci].n < 65536) { size_t nc = cl[ci].cap ? cl[ci].cap * 2 : 262144; uint8_t *nb = realloc(cl[ci].buf, nc); if (!nb) return -1; cl[ci].buf = nb; cl[ci].cap = nc; }
		ssize_t r = read(fd, cl[ci].buf + cl[ci].n, cl[ci].cap - cl[ci].n);
		if (r <= 0) {
			if (r < 0 && (errno == EAGAIN || errno == EINTR)) break;
			close(fd); cl[ci].fd = -1; free(cl[ci].buf); cl[ci].buf = NULL; cl[ci].cap = cl[ci].n = 0;
			return -1;
		}
		cl[ci].n += (size_t)r;
		size_t p = 0;
		while (cl[ci].n - p >= 8) {
			uint32_t type, len;
			memcpy(&type, cl[ci].buf + p, 4); memcpy(&len, cl[ci].buf + p + 4, 4);
			if (len > (64u << 20)) { close(fd); cl[ci].fd = -1; return -1; }
			if (cl[ci].n - p - 8 < len) break;
			const uint8_t *pl = cl[ci].buf + p + 8;
			feeding_fd = fd; stub_fd = fd;
			if (type == 3 && len > 4) { uint32_t pid; if (ool_pending >= 0) { ca_set_msg_number(ool_pending); ool_pending = -1; } memcpy(&pid, pl, 4); int si = ca_feed_key(pid, pl + 4, len - 4); if (si >= 0 && si < CA_WINS) { ca_dirty[si] = 1; fed = 1; } }
			else if (type == 1) { if (ool_pending >= 0) { ca_set_msg_number(ool_pending); ool_pending = -1; } int si = ca_feed(pl, len); if (si >= 0 && si < CA_WINS) { ca_dirty[si] = 1; fed = 1; } }
			else if (type == 5 && len >= 16) { uint32_t q[4]; memcpy(q, pl, 16); int si = ca_queue_frame((int)q[0], (int)q[1], q[2]); if (si >= 0 && si < CA_WINS) { ca_dirty[si] = 1; ca_scene_dirty_all(si); fed = 1; } }	/* a frame of an image queue: it is not in one context's commit, so every root of the scene is painted again */
			else if (type == 2 && len >= 8) { uint32_t m, d; memcpy(&m, pl, 4); memcpy(&d, pl + 4, 4); ool_put((int)m, (int)d, pl + 8, len - 8); ool_pending = (int)m; }
			p += 8 + len;
		}
		if (p) { memmove(cl[ci].buf, cl[ci].buf + p, cl[ci].n - p); cl[ci].n -= p; }
		if (r < (ssize_t)(cl[ci].cap - 65536)) break;		/* a short read: nothing more now */
	}
	if (fed) repaint(srv, sw, sh);
	return 0;
}
