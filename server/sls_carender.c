/* The CoreAnimation render server of WindowServer: the commits of the clients arrive from carender-stub (the Mach side, one per system) on a stream socket, are decoded and composed by
 * ca_scene.c into the backing store of a window of WindowServer, and that window goes through the compositor of WindowServer like any other.
 *
 * Wire (SOCK_STREAM): records  u32 type, u32 length, payload.
 *   type 1: a commit message (the bytes of the Mach message of the render server protocol, from the header on)
 *   type 2: out-of-line data of a message that follows: u32 message number, u32 descriptor, the bytes (sent before the message that names them)
 *   type 3: a commit message with the pid of its sender in front (u32 pid, then the message): the scene is the client's, the context is in the message
 *   type 4: a render context is gone (the client released its CAContext, CASDeleteClient 0x9d0b): u32 pid, u32 context id.  Its layers, images, root and render window go (ca_context_gone)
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
#ifdef __FreeBSD__
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#elif defined(__APPLE__)
/* <libproc.h> brings the mach headers, which clash with mach_compat.h: the one call is declared here */
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
#endif
#include <errno.h>

#define CA_MAXC 4
#define CA_OOLN 8192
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
/* the out-of-line data of a message that a commit has named and decoded is not wanted again: what the commit did not take (a layer it did not decode, the stream itself) went on filling the table, and
 * after five openings of a menu the table was full and the next images of the newest messages were taken from slots that were reused (rows drawn as noise or not at all) */
static void ool_drop(int msg)
{
	for (int i = 0; i < CA_OOLN; i++) if (ool[i].used && ool[i].msg == msg) { free(ool[i].data); ool[i].data = NULL; ool[i].used = 0; }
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

/* How Apple does it: every render context (CAContext) of a client has its own tree of layers, and the window server shows the tree in the window that the context was bound to
 * (SetWindowLayerContext), at the frame of that window, with its level and order.  So a window of WindowServer for each context with a root layer: the frame, level and order of the window that its
 * context is bound to; a context that is bound to none (the Dock's layers) fills the screen.  A client whose contexts have no root yet is painted as one scene on the screen.
 * Nothing here has a fixed size: AppKit makes a context for every window (the Finder: one for each menu, sub-menu and pop-up), so a scene has a slot for every root of ca_scene.c (the same index), and the
 * slots and the scenes grow as needed.  A context that is gone (ca_context_gone) gives its slot back with its render window. */
typedef struct {
	ws_wid cwin;		/* the render window of the context (0: none yet) */
	ws_wid bwin;		/* the window of the client that the render window shows (0: none) */
	int cw, ch;		/* the size of the render window */
	int px, py;		/* where the bound window was when its context was last painted (the content below its glass depends on it) */
	int glass_used;
	int pend_order;		/* the window waits to be ordered in until its content has something to show */
	int was_bound;		/* the context has had a window of its own */
	int nhost;		/* the CALayerHosts of the context's picture (remote views), from its last paint */
	ca_host host[4];
} cslot_t;
typedef struct { cslot_t *s; int cap; cslot_t whole; int dirty; } cscene_t;		/* whole: the client's contexts have no root yet, the scene is painted as one */
static cscene_t *csc; static int ncsc;
static cscene_t *cscene(int scene)
{
	if (scene < 0) return NULL;
	if (scene >= ncsc) {
		cscene_t *n = realloc(csc, (size_t)(scene + 1) * sizeof *n);
		if (!n) return NULL;
		csc = n; memset(csc + ncsc, 0, (size_t)(scene + 1 - ncsc) * sizeof *csc); ncsc = scene + 1;
	}
	return &csc[scene];
}
static cslot_t *cslot(int scene, int slot)		/* slot -1: the whole scene */
{
	cscene_t *c = cscene(scene);
	if (!c) return NULL;
	if (slot < 0) return &c->whole;
	if (slot >= c->cap) {
		int nc = c->cap ? c->cap : 16; cslot_t *n;
		while (nc <= slot) nc *= 2;
		if (!(n = realloc(c->s, (size_t)nc * sizeof *n))) return NULL;
		memset(n + c->cap, 0, (size_t)(nc - c->cap) * sizeof *n); c->s = n; c->cap = nc;
	}
	return &c->s[slot];
}
static cslot_t *slotp(int i, int j) { return j < 0 ? &csc[i].whole : &csc[i].s[j]; }	/* for i < ncsc, -1 <= j < csc[i].cap */
static void slot_release(ws_server *srv, cslot_t *st)	/* the render window of a slot goes, the slot is empty */
{
	ws_wid w = st->cwin;
	memset(st, 0, sizeof *st);
	if (w) ws_release_window(srv, w);
}
static void ca_mark_dirty(int scene) { cscene_t *c = cscene(scene); if (c) c->dirty = 1; }

static void ca_show(ws_server *srv, int sw, int sh, int scene, int slot, uint32_t ctx, int root)
{
	cslot_t *st = cslot(scene, slot);
	if (!st) { if (getenv("WSD_CA_SHOW")) fprintf(stderr, "WindowServer: ca_show scene %d slot %d: no slot (the table did not grow)\n", scene, slot); return; }
	ws_surface *b;
	ws_rect fr = { 0, 0, sw, sh };
	int lvl = 5;
	ws_wid bound = ctx ? (ws_wid)wsd_layer_ctx_window(ctx) : 0;
	int dirty = root >= 0 ? ca_scene_root_take_dirty(scene, root) : 1, fresh = 0;	/* painted again only when the context committed (or its window is new): the Finder keeps the windows of all its menus, a hundred of them are not repainted for every commit */

	int wb = st->was_bound;
	if (getenv("WSD_CA_SHOW") && ctx >= 100) { static int nt; if (nt++ < 600) fprintf(stderr, "WindowServer: ca_show scene %d slot %d context %u: bound %u dirty %d cwin %u root %d\n", scene, slot, (unsigned)ctx, (unsigned)bound, dirty, (unsigned)st->cwin, root); }
	if (ctx && !bound && getenv("CA_HOST_DEBUG")) fprintf(stderr, "WindowServer: ca_show context %u unbound: hosted %d was_bound %d window %u\n", (unsigned)ctx, ca_ctx_hosted(ctx), wb, (unsigned)st->cwin);
	if (ctx && bound) st->was_bound = 1;
	if (ctx && !bound && (wb || ca_ctx_hosted(ctx))) {	/* a context that left its window (AppKit binds a status item window to a new context when it hosts a scene in it): shown nowhere, as on the Mac;	/* the content of a CALayerHost (a hosted status item scene): the window server shows it inside the host layer only */
		if (st->cwin) { ws_release_window(srv, st->cwin); st->cwin = 0; st->bwin = 0; }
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
			if (gh > 40 && getenv("WSD_AUTO_ORDER")) st->pend_order = 1;			/* the thin full-width windows of AppKit (the title bar: 1920x30) stay out, as on the Mac (they are not on screen there) */
			fprintf(stderr, "WindowServer: window %u (level %d, %s) takes the size of its root layer: %gx%g, centred\n", (unsigned)bound, wl, ws_window_on_screen(srv, bound) ? "on screen" : "off screen", gw, gh);
		}
	}
	if (bound && ws_window_exists(srv, bound)) {
		ws_rect r;
		if (ws_window_frame(srv, bound, &r) == 0 && r.w > 1 && r.h > 1) fr = r;
		ws_window_level(srv, bound, &lvl);
	} else
		bound = 0;
	if (st->cwin && (st->cw != fr.w || st->ch != fr.h)) { ws_release_window(srv, st->cwin); st->cwin = 0; }	/* another size: a new window (its backing has the size) */
	if (!st->cwin) {
		const char *lv = getenv("WSD_CA_LEVEL");
		ws_wid w = ws_create_window(srv, fr);
		if (!w) { if (getenv("WSD_CA_SHOW")) fprintf(stderr, "WindowServer: ca_show context %u: ws_create_window %dx%d failed\n", (unsigned)ctx, fr.w, fr.h); ca_scene_root_mark_dirty(scene, root); return; }
		fresh = 1;
		st->cwin = w; st->cw = fr.w; st->ch = fr.h; st->bwin = bound;
		ws_set_window_level(srv, w, bound ? lvl : (lv ? atoi(lv) : 5));
		{ ws_rect none = { 0, 0, 0, 0 }; ws_window_set_event_shape(srv, w, &none, 1); }	/* a render window only shows content: pointer events go to what is below it (the client's window when it is bound; an unbound one, a client's
		 * whole scene or a context without its window yet, covered the screen above the applications and took every click: windows could not be moved) */
		if (bound) ws_window_set_alpha_parent(srv, w, bound);	/* it is drawn with the alpha of the client's window: AppKit hides a window by the alpha of that window (docs/development/FINDER-PIXEL-DIFF.md, ghost) */
		if (bound) ws_window_set_ordering_parent(srv, w, 1, bound);	/* the render window stays just above the client's window whenever the client orders it (Control Center orders its panel front again after the
		 * render window exists: the panel's glass, drawn with the client's window, then covered the panel's content); out with it too */
		if (!bound || ws_window_on_screen(srv, bound)) ws_order_window(srv, w, WS_ABOVE, bound ? bound : 0);	/* the render window of a window that AppKit never ordered in (a hidden helper: TUINSWindow 500 x 500, isVisible false on the Mac too) stays out */
		fprintf(stderr, "WindowServer: render context %u (client %u): window %u%s (%d,%d %dx%d)\n", (unsigned)ctx, (unsigned)ca_scene_ctx(scene), (unsigned)w, bound ? " at the window of the client" : "", fr.x, fr.y, fr.w, fr.h);
	} else if (bound) {
		if (st->bwin != bound) { ws_window_set_ordering_parent(srv, st->cwin, 1, bound); ws_window_set_alpha_parent(srv, st->cwin, bound); fresh = 1; }
		st->bwin = bound;
		ws_move_window(srv, st->cwin, fr.x, fr.y);
		ws_set_window_level(srv, st->cwin, lvl);
	}
	if (st->px != fr.x || st->py != fr.y) { st->px = fr.x; st->py = fr.y; fresh = 1; }
	if ((b = ws_window_backing(srv, st->cwin)) == NULL) { if (getenv("WSD_CA_SHOW")) fprintf(stderr, "WindowServer: ca_show context %u: the render window %u has no backing\n", (unsigned)ctx, (unsigned)st->cwin); return; }
	if (bound && root >= 0 && !dirty && !fresh && !st->pend_order) {		/* nothing new in this context: only the order of its render window follows the client's window */
		int bon = ws_window_on_screen(srv, bound), ron = ws_window_on_screen(srv, st->cwin);
		if (bon && !ron) ws_order_window(srv, st->cwin, WS_ABOVE, bound);
		else if (!bon && ron) ws_order_window(srv, st->cwin, WS_OUT, 0);
		return;
	}
	if (root >= 0 && bound) sls_menubar_painted(bound);
	if (root >= 0) {
		ws_surface *u = bound && !(getenv("WSD_NO_UNDER") && *getenv("WSD_NO_UNDER")) ? ws_window_under(srv, bound, b->w, b->h) : NULL;	/* what lies below the glass of the bound window in the tree goes under it (the glass reads it), the rest stays in the render window above */
		if (u) ws_window_set_has_under(srv, bound, ca_paint_root_split(scene, root, b->px, b->w, b->h, (int)b->stride, u->px, (int)u->stride));
		else ca_paint_root(scene, root, b->px, b->w, b->h, (int)b->stride);
		st->nhost = ca_painted_hosts(st->host, 4);
	}
	if (bound && ws_window_exists(srv, st->cwin)) {
		int bon = ws_window_on_screen(srv, bound), ron = ws_window_on_screen(srv, st->cwin);
		if (bon && !ron) ws_order_window(srv, st->cwin, WS_ABOVE, bound);
		else if (!bon && ron) ws_order_window(srv, st->cwin, WS_OUT, 0);
	}
	if (root >= 0 && bound && st->pend_order) {		/* ordered in only when the window has something to show: AppKit makes empty helper windows (SwiftUI's text field opens a 500 x 500 one) that must not take the pointer or the keyboard */
		size_t nzp = 0;
		for (int yy = 0; yy < b->h && !nzp; yy++) for (int xx = 0; xx < b->w; xx++) if (((const uint8_t *)b->px)[yy * b->stride + xx * 4 + 3]) { nzp = 1; break; }
		if (nzp) { st->pend_order = 0; ws_order_window(srv, bound, WS_ABOVE, 0); wsd_window_visible_pid((int)ca_scene_ctx(scene), (uint32_t)bound); }
	}
	if (root >= 0 && getenv("WSD_CA_DEBUG")) { size_t nz = 0; for (int yy = 0; yy < b->h; yy++) for (int xx = 0; xx < b->w; xx++) if (((const uint8_t *)b->px)[yy * b->stride + xx * 4 + 3]) nz++; fprintf(stderr, "WindowServer: context %u painted into %dx%d: %zu non-transparent pixels\n", (unsigned)ctx, b->w, b->h, nz); }
	if (root >= 0 && bound) {		/* the Liquid Glass of the context (CASDFElementLayers): the glass of the window it is bound to, drawn by the compositor under the content */
		ca_glass gl[32]; int ng = ca_scene_glass(scene, root, b->h, gl, 32);
		if (getenv("WSD_GLASS_RECTS")) for (int q = 0; q < ng; q++) fprintf(stderr, "WindowServer: window %u glass %d at %d,%d %dx%d radius %d (backing %dx%d)\n", (unsigned)bound, q, gl[q].x, gl[q].y, gl[q].w, gl[q].h, gl[q].radius, b->w, b->h);
		for (int q = 0; q < 32; q++) { if (q < ng) { ws_set_window_glass_slot(srv, bound, q, (ws_rect){ gl[q].x, gl[q].y, gl[q].w, gl[q].h }, gl[q].radius, gl[q].mode); ws_set_window_glass_params(srv, bound, q, gl[q].p, gl[q].set, gl[q].src_blur, gl[q].nfill, (const float (*)[24])gl[q].fill, gl[q].backdrop_id, (int)ca_scene_ctx(scene)); ws_set_window_glass_group(srv, bound, q, gl[q].nel, (const int (*)[5])gl[q].el, gl[q].smooth); } else if (st->glass_used > q) ws_set_window_glass_slot(srv, bound, q, (ws_rect){ 0, 0, 0, 0 }, 0, 0); }
		st->glass_used = ng;
	}
	if (root < 0 || (getenv("CA_SCENE_DEBUG") && !bound)) ca_paint_scene(scene, b->px, b->w, b->h, (int)b->stride);	/* only a client with no roots known is painted as one scene: this was the else of the glass block above, so every context bound to no window
		 * (ControlCenter has six) was painted over with the whole scene of its client, every root at its own place: with Solarium on, the panel of Control Center showed on the left of the screen */
	/* the pixels of the render window were drawn in place: its whole content changed.  The GL compositor keeps a texture per window and uploads only damaged content, so without this the screen
	 * kept the first frame of a scene (the Dock's tiles stayed white placeholders when its icons arrived in later commits; the software compositor reads the backing directly and showed them) */
	ws_window_damage(srv, st->cwin, NULL);
	if (bound && root >= 0 && ws_window_exists(srv, bound)) ws_window_damage(srv, bound, NULL);	/* and what went under its glass */
	if (!bound && !getenv("WSD_CA_LEVEL")) {
		/* a context that no window of the window server is bound to and that covers the whole screen without a hole is the desktop picture (the Dock draws it: "WallpaperLayer"): it goes below everything else */
		const uint8_t *p = b->px;
		size_t rowb = b->stride;
		int opaque = b->w > 0 && b->h > 0 && p[3] == 255 && p[(b->w - 1) * 4 + 3] == 255 && p[(b->h - 1) * rowb + 3] == 255 && p[(b->h - 1) * rowb + (b->w - 1) * 4 + 3] == 255 && p[(b->h / 2) * rowb + (b->w / 2) * 4 + 3] == 255;

		ws_set_window_level(srv, st->cwin, opaque ? -2147483623 /* kCGDesktopWindowLevel: the icons of the Finder (-2147483603) are above */ : 5);
	}
}

/* the pixels of a client window: the backing of the render window that shows it (painted even when the window is not on the screen, like the menu-bar images of AppKit) */
ws_surface *sls_render_backing(uint32_t wid)
{
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) { cslot_t *st = slotp(i, j); if (wid && st->bwin == wid && st->cwin) return ws_window_backing(srv, st->cwin); }
	return NULL;
}

/* the server moved a client's window itself (the status bar lays out the status items when the screen changes size): the render windows that show it go with it now, not at the next commit of
 * its scene (they showed the items one layout late: off the screen after a resize to a smaller display) */
void sls_render_follow(uint32_t wid)
{
	ws_rect r;
	if (!wid || ws_window_frame(srv, wid, &r) != 0) return;
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) { cslot_t *st = slotp(i, j); if (st->bwin == wid && st->cwin) { ws_move_window(srv, st->cwin, r.x, r.y); ws_window_damage(srv, st->cwin, NULL); } }
}

/* the client's window that a render window shows: keyboard focus and events of the render window belong to it (0: not a render window of a client window) */
ws_wid sls_render_bound_window(ws_wid rw)
{
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) { cslot_t *st = slotp(i, j); if (rw && st->cwin == rw && st->bwin) return st->bwin; }
	return 0;
}

/* The events of a remote view.  On the Mac the program of a view service gets the pointer and key events itself, with its own window (of the same frame, never ordered in) as the event's window; the host
 * program hears of a click from the service (ViewBridge).  Traced on macOS 26.7.2 with NSOpenPanel: docs development/REMOTE-VIEWS.md.  So: a CALayerHost of the window that shows a context whose window
 * belongs to another program and is not on the screen sends the events over it to that window.  key: the Mac's host says so with BKSHIDEventDeliveryManager rules, which pearOS does not serve: the
 * keyboard goes to a remote view that covers at least half of the key window. */
ws_wid sls_render_remote_target(ws_server *srv, ws_wid host, int x, int y, int key, int *rx, int *ry)
{
	ws_rect f;
	if (!host || ws_window_frame(srv, host, &f) != 0) return 0;
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) {
		cslot_t *st = slotp(i, j);
		if (st->bwin != host || !st->cwin) continue;
		for (int k = st->nhost - 1; k >= 0; k--) {
			ca_host *h = &st->host[k];
			ws_wid w = (ws_wid)wsd_layer_ctx_window(h->ctx);
			if (!w || w == host || !ws_window_exists(srv, w) || ws_window_on_screen(srv, w) || ws_window_owner(srv, w) == ws_window_owner(srv, host)) continue;
			if (key ? (long)h->w * h->h * 2 < (long)f.w * (long)f.h : x < h->x || y < h->y || x >= h->x + h->w || y >= h->y + h->h) continue;
			if (rx) *rx = x - h->x;
			if (ry) *ry = y - h->y;
			return w;
		}
	}
	return 0;
}

/* What the window server says about every remote view on the screen (development/REMOTE-VIEWS.md): whether something covers it, and whether it is drawn as it is.  Called after the requests of a pass of the
 * main loop and before a button or a key reaches a remote view.  On the Mac the region is the one that the program of the view names (-[CAContext setUnobscuredRegionOfInterest:]); the whole hosted layer
 * is looked at here, which is never less. */
void sls_remote_views_check(ws_server *srv)
{
	wsd_remote_views_begin();
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) {
		cslot_t *st = slotp(i, j);
		if (!st->cwin || !st->bwin || !st->nhost) continue;
		ws_rect f;
		if (ws_window_frame(srv, st->cwin, &f) != 0) continue;
		for (int k = 0; k < st->nhost; k++) {
			ca_host *h = &st->host[k];
			ws_wid w = (ws_wid)wsd_layer_ctx_window(h->ctx), by = 0;
			if (!w || !ws_window_exists(srv, w) || ws_window_owner(srv, w) == ws_window_owner(srv, st->bwin)) continue;
			int covered = h->covered || ws_window_rect_obscured(srv, st->cwin, (ws_rect){ f.x + h->x, f.y + h->y, h->w, h->h }, &by);
			int trusted = ws_window_drawn_trusted(srv, st->cwin) && ws_window_drawn_trusted(srv, st->bwin);
			static uint64_t said; uint64_t now = (uint64_t)h->ctx << 32 | (uint64_t)by << 3 | (uint64_t)h->covered << 2 | (uint64_t)covered << 1 | (uint64_t)trusted;
			if (getenv("WSD_REMOTE_DEBUG") && now != said && (said = now)) fprintf(stderr, "WindowServer: remote view context %u at %d,%d %dx%d in window %u: covered %d (tree %d, window %u) trusted %d\n", h->ctx, (int)(f.x + h->x), (int)(f.y + h->y), h->w, h->h, (unsigned)st->bwin, covered, h->covered, (unsigned)by, trusted);
			wsd_remote_view_state(ws_window_owner(srv, w), h->ctx, ws_window_on_screen(srv, st->bwin), !covered, trusted);
		}
	}
	wsd_remote_views_end();
}

/* ValidateUnobscuredRemoteRegionSecurityToken (30479): {context, the 64-bit token of the unobscured notification} -> one byte, true while the view has been unobscured since then (__XValidateUnobscuredRemoteRegionSecurityToken) */
int sls_remote_dispatch(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (h->msgh_id == 30480) {	/* WindowSetTrustedForObscuring: window @0x20, Boolean @0x24; the Dock calls it for its full screen window.  A routine without a reply on the Mac: answered all the same, wsbridge reads and drops the answer of such a request (see PackagesDragWindowRelativeToMouse in wsd.c) */
		if (len < 0x28) return -2;
		uint32_t wid; memcpy(&wid, buf + 0x20, 4);
		int32_t rc = !ws_window_exists(srv, wid) ? 1001 : !wsd_may_trust_for_obscuring(c) ? 1002 : 0;
		if (!rc) ws_set_window_trusted_for_obscuring(srv, wid, buf[0x24] != 0);
		if (getenv("WSD_REMOTE_DEBUG")) fprintf(stderr, "WindowServer: window %u trusted for obscuring %d: %d\n", wid, buf[0x24], rc);
		uint8_t rr[0x24]; memset(rr, 0, sizeof rr);
		mach_msg_header_t th; fill_reply_header(&th, h, sizeof rr, 0); memcpy(rr, &th, sizeof th);
		memcpy(rr + 0x18, &WS_NDR, sizeof WS_NDR); memcpy(rr + 0x20, &rc, 4);
		return ws_ipc_send(c->fd, &(struct iovec){ rr, sizeof rr }, 1, NULL, 0);
	}
	if (h->msgh_id != 30479) return -2;
	if (len < 0x2c) return -2;
	uint32_t ctx; uint64_t token;
	memcpy(&ctx, buf + 0x20, 4); memcpy(&token, buf + 0x24, 8);
	sls_remote_views_check(srv);
	uint8_t rp[0x28];
	memset(rp, 0, sizeof rp);
	mach_msg_header_t rh; fill_reply_header(&rh, h, sizeof rp, 0); memcpy(rp, &rh, sizeof rh);
	memcpy(rp + 0x18, &WS_NDR, sizeof WS_NDR);
	rp[0x24] = wsd_remote_view_token_valid(ctx, token);
	if (getenv("WSD_REMOTE_DEBUG")) fprintf(stderr, "WindowServer: remote view context %u validate token %llu: %d\n", ctx, (unsigned long long)token, rp[0x24]);
	return ws_ipc_send(c->fd, &(struct iovec){ rp, sizeof rp }, 1, NULL, 0);
}

/* a window of a client was released (SLSReleaseWindow, or its client went away): the render windows that show it go with it.  Without this the render window of a released menu or panel stayed on the screen
 * above everything (it is not the client's window: no owner, and its content is still there) until the client itself went.  The context stays (it lives until CASDeleteClient: ca_context_gone) and the
 * window is made again if the context is bound to another window. */
void sls_window_state_released(uint32_t wid);
void sls_render_window_released(ws_wid wid)
{
	if (!wid) return;
	sls_window_state_released((uint32_t)wid);		/* what sls_window.c kept for the window: properties, shape, colour profile, render context binding ... */
	for (int i = 0; i < ncsc; i++) for (int j = -1; j < csc[i].cap; j++) {
		cslot_t *st = slotp(i, j);
		if (st->bwin == wid) { ws_wid w = st->cwin; st->cwin = 0; st->bwin = 0; st->cw = st->ch = 0; st->pend_order = 0; st->glass_used = 0; if (w) ws_release_window(srv, w); }
		else if (st->cwin == wid) st->cwin = 0;
	}
}

/* a render context is gone (the client released its CAContext: CASDeleteClient, which the render server answers by deleting the context; message 0x9d0b, carender-stub sends it as record 4): its layers, images and
 * root are freed (ca_scene.c) and its render window goes, the slot is free for the next context */
void ca_context_gone(ws_server *srv_, uint32_t pid, uint32_t ctx)
{
	int root = -1, si = ca_scene_context_release(pid, ctx, &root);
	if (si < 0 || root < 0 || si >= ncsc || root >= csc[si].cap) return;
	cslot_t *st = slotp(si, root);
	if (st->bwin && ws_window_exists(srv_, st->bwin)) for (int q = 0; q < st->glass_used; q++) ws_set_window_glass_slot(srv_, st->bwin, q, (ws_rect){ 0, 0, 0, 0 }, 0, 0);
	slot_release(srv_, st);
	if (getenv("WSD_CA_DEBUG")) fprintf(stderr, "WindowServer: render context %u of client %u is gone: slot %d free\n", (unsigned)ctx, (unsigned)pid, root);
	ws_server_invalidate(srv_);
}

static void repaint(ws_server *srv, int sw, int sh)
{
	{	/* a CALayerHost shows another scene (the content of a hosted status item comes from the application's process): the scenes that host follow every change */
		int any = 0;
		for (int i = 0; i < ca_nscenes() && i < ncsc; i++) if (csc[i].dirty) any = 1;
		if (any) for (int i = 0; i < ca_nscenes(); i++) if (ca_scene_hosts(i)) { ca_mark_dirty(i); ca_scene_dirty_all(i); }
		/* a remote context (WebKit's WebContent process makes one with +[CAContext remoteContextWithOptions:], no window of ours) commits before its host layer exists: it got a render window
		 * of its own then.  When a CALayerHost names it, the window goes (ca_show releases it): the scene of a hosted context is shown again for that */
		if (any) for (int i = 0; i < ca_nscenes() && i < ncsc; i++) for (int k = 0; k < ca_scene_nroots(i); k++) {
			cslot_t *st;
			if (!ca_scene_root_used(i, k) || k >= csc[i].cap) continue;
			st = slotp(i, k);
			if (st->cwin && ca_ctx_hosted(ca_scene_root_ctx(i, k))) { ca_mark_dirty(i); break; }
		}
	}
	for (int i = 0; i < ca_nscenes() && i < ncsc; i++) {
		int nr = ca_scene_nroots(i);

		if (!csc[i].dirty) continue;
		csc[i].dirty = 0;
		if (ca_scene_nlive_roots(i) == 0) ca_show(srv, sw, sh, i, -1, 0, -1);
		for (int k = 0; k < nr; k++) if (ca_scene_root_used(i, k)) ca_show(srv, sw, sh, i, k, ca_scene_root_ctx(i, k), k);
		if (getenv("WSD_CA_DEBUG")) for (int k = 0; k < nr; k++) { double gx, gy, gw, gh; if (ca_scene_root_geom(i, k, &gx, &gy, &gw, &gh)) fprintf(stderr, "WindowServer:   root %d layer: position %g,%g size %gx%g\n", k, gx, gy, gw, gh); }
		if (getenv("WSD_CA_DEBUG")) for (int k = 0; k < nr; k++) if (ca_scene_root_used(i, k)) { uint32_t cx = ca_scene_root_ctx(i, k); fprintf(stderr, "WindowServer:   scene %d root %d: context %u bound to window %u\n", i, k, (unsigned)cx, (unsigned)wsd_layer_ctx_window(cx)); }
		if (getenv("WSD_CA_DEBUG")) { int nl, ni; ca_scene_info(i, &nl, &ni); fprintf(stderr, "WindowServer: scene %d (client %u): %d layers, %d images, %d contexts\n", i, (unsigned)ca_scene_ctx(i), nl, ni, ca_scene_nlive_roots(i)); }
	}
	sls_menubar_refresh(sw, sh);
	ws_server_invalidate(srv);
}

/* is the process gone?  A process that was killed and not waited for yet is a zombie: kill(pid, 0) still succeeds, but it has no windows and no layers any more (the e2e tests that kill -9 the Finder
 * left its render windows on the screen for as long as the shell that started it did not wait) */
static int pid_gone(pid_t pid)
{
	if (kill(pid, 0) != 0) return errno == ESRCH;
#ifdef __FreeBSD__
	{
		struct kinfo_proc kp; size_t len = sizeof kp; int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
		if (sysctl(mib, 4, &kp, &len, NULL, 0) == 0 && len > 0) return kp.ki_stat == SZOMB;
	}
#elif defined(__APPLE__)
	{
		uint32_t bi[34];	/* struct proc_bsdinfo, 136 bytes: pbi_status is the second word */
		if (proc_pidinfo(pid, 3 /* PROC_PIDTBSDINFO */, 0, bi, sizeof bi) == (int)sizeof bi) return bi[1] == 5 /* SZOMB */;
	}
#endif
	return 0;
}
int wsd_pid_gone(int pid) { return pid > 0 && pid_gone((pid_t)pid); }		/* the process is gone or a zombie (WindowServer drops the connections of such clients itself: wsbridge only sees ESRCH) */
/* a scene whose client is gone: its render windows are released, its layers and images freed, the slot of the scene stays for the next client */
static void scene_gone(ws_server *srv_, int i)
{
	if (i < ncsc) {
		for (int k = -1; k < csc[i].cap; k++) { cslot_t *st = slotp(i, k); if (st->bwin && ws_window_exists(srv_, st->bwin)) for (int q = 0; q < st->glass_used; q++) ws_set_window_glass_slot(srv_, st->bwin, q, (ws_rect){ 0, 0, 0, 0 }, 0, 0); slot_release(srv_, st); }
		free(csc[i].s); csc[i].s = NULL; csc[i].cap = 0; csc[i].dirty = 0;
	}
	ca_scene_drop(i);
}

/* the clients that are gone: on the Mac the windows of a client go with its connection; here the scenes are keyed by the pid that carender-stub reports, so a scene whose process
 * no longer exists loses its render windows and its layers (without this a Dock that was restarted left its old full-screen windows above the new one).  Called about once a second. */
int wsd_ca_reap(ws_server *srv)
{
	int gone = 0;

	for (int i = 0; i < ca_nscenes(); i++) {
		uint32_t pid = ca_scene_ctx(i);

		if (pid == 0 || pid > 0x7fffffff || !pid_gone((pid_t)pid)) continue;
		scene_gone(srv, i);
		gone = 1;
		fprintf(stderr, "WindowServer: the render client %u is gone: its windows are released\n", (unsigned)pid);
	}
	if (gone) ws_server_invalidate(srv);
	return (gone);
}

/* the connection of a client to the window server closed (it exited, or was killed): when its process is gone too, its render windows and layers go now, not at the next second (wsd_ca_reap) */
void wsd_ca_client_closed(ws_server *srv, int pid)
{
	if (pid <= 0) return;
	for (int i = 0; i < ca_nscenes(); i++) if (ca_scene_ctx(i) == (uint32_t)pid && pid_gone((pid_t)pid)) { scene_gone(srv, i); ws_server_invalidate(srv); fprintf(stderr, "WindowServer: the render client %d is gone: its windows are released\n", pid); }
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
			if (type == 3 && len > 4) { uint32_t pid; int pm = ool_pending; if (ool_pending >= 0) { ca_set_msg_number(ool_pending); ool_pending = -1; } memcpy(&pid, pl, 4); int si = ca_feed_key(pid, pl + 4, len - 4); if (si >= 0) { ca_mark_dirty(si); fed = 1; } if (pm >= 0) ool_drop(pm); }
			else if (type == 1) { int pm = ool_pending; if (ool_pending >= 0) { ca_set_msg_number(ool_pending); ool_pending = -1; } int si = ca_feed(pl, len); if (si >= 0) { ca_mark_dirty(si); fed = 1; } if (pm >= 0) ool_drop(pm); }
			else if (type == 5 && len >= 16) { uint32_t q[4]; memcpy(q, pl, 16); int si = ca_queue_frame((int)q[0], (int)q[1], q[2]); if (si >= 0) { ca_mark_dirty(si); ca_scene_dirty_all(si); fed = 1; } }	/* a frame of an image queue: it is not in one context's commit, so every root of the scene is painted again */
			else if (type == 4 && len >= 8) { uint32_t pid, ctx; memcpy(&pid, pl, 4); memcpy(&ctx, pl + 4, 4); ca_context_gone(srv, pid, ctx); fed = 1; }		/* the client released a context: CASDeleteClient (message 0x9d0b) */
			else if (type == 2 && len >= 8) { uint32_t m, d; memcpy(&m, pl, 4); memcpy(&d, pl + 4, 4); ool_put((int)m, (int)d, pl + 8, len - 8); ool_pending = (int)m; }
			p += 8 + len;
		}
		if (p) { memmove(cl[ci].buf, cl[ci].buf + p, cl[ci].n - p); cl[ci].n -= p; }
		if (r < (ssize_t)(cl[ci].cap - 65536)) break;		/* a short read: nothing more now */
	}
	if (fed) repaint(srv, sw, sh);
	return 0;
}
