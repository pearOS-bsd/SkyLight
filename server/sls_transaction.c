/* Transactions: TransactionCommitAsync / CommitSync (30429 / 30430). A transaction is a byte stream of operations; the decoder follows PKGTransactionCommit.
 * Stream: opcode byte (1..0x8c, 0xff ends), then the operation's arguments. Argument encodings (from _SLSTransactionDecode_packed64 and the PKGTransaction* decoders):
 *   packed64: tag byte t; t < 0x10: value = -(t & 1) (0 or -1); else n = t >> 4 big-endian bytes follow, sign-extended when t & 1
 *   float: byte 'H' (0x48) + 4 raw bytes, otherwise a packed64 integer converted to float; double: byte 0x88 + 8 raw bytes, otherwise a packed64 integer
 *   region: packed64 length, then that many raw bytes (a serialized region)
 * Opcode numbers are those of the macOS 27.0 SkyLight (the table PKGTransactionOpcodeInfos); other releases number them differently.
 * Message: complex, OOL descriptor (count@0x18 = 1, type@0x27, size@0x28), NDR@0x2c, flags@0x34, id64@0x38, inline length@0x40 (<= 0x4000), inline bytes@0x44,
 * repeated OOL size after the padded inline bytes; size = pad4(inline) + 0x48. Exactly one of inline / OOL carries the stream, else 1001. */
#include "wsd_priv.h"
#include "sls_menubar.h"
#include "sls_statusbar.h"
#include "ws_region.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum {
	OP_ORDER_WINDOW = 1, OP_SET_ALPHA = 3, OP_SET_LEVEL = 6, OP_SET_OPAQUE_SHAPE = 7, OP_SET_RESOLUTION = 10, OP_SET_SHAPE = 11, OP_SET_SUBLEVEL = 12, OP_MOVE_WITH_GROUP = 22, OP_BIND_SURFACE = 51, OP_ORDER_SURFACE = 52, OP_SET_SURFACE_BOUNDS = 53, OP_SET_SURFACE_OPACITY = 54, OP_REMOVE_SURFACE = 95, OP_SET_CORNER_RADIUS = 105, OP_SET_TAGS = 118, OP_CONTENT_BLUR = 134,
};

typedef struct { const uint8_t *p; size_t n; int bad; } rd_t;

static uint64_t get_packed(rd_t *r)
{
	if (!r->n) { r->bad = 1; return 0; }
	uint8_t t = *r->p++; r->n--;
	uint64_t v = (uint64_t)0 - (uint64_t)(t & 1);
	if (t < 0x10) return v;
	size_t k = t >> 4;
	if (k > r->n || k > 8) { r->bad = 1; return 0; }
	while (k--) { v = (uint64_t)*r->p++ | (v << 8); r->n--; }
	return v;
}
static double get_double(rd_t *r)
{
	if (!r->n) { r->bad = 1; return 0; }
	if (*r->p == 0x88) { if (r->n < 9) { r->bad = 1; return 0; } double d; memcpy(&d, r->p + 1, 8); r->p += 9; r->n -= 9; return d; }
	return (double)(int64_t)get_packed(r);
}
static float get_float(rd_t *r)
{
	if (!r->n) { r->bad = 1; return 0; }
	if (*r->p == 'H') { if (r->n < 5) { r->bad = 1; return 0; } float f; memcpy(&f, r->p + 1, 4); r->p += 5; r->n -= 5; return f; }
	return (float)(int64_t)get_packed(r);
}
static int get_byte(rd_t *r) { if (!r->n) { r->bad = 1; return 0; } r->n--; return *r->p++; }

/* a CFString of the stream: a byte (0: none; 1: UTF-16, 2: 8 bit), a 32 bit length, the characters (2 bytes each for 1) */
static void skip_cfstring(rd_t *r)
{
	uint8_t t = get_byte(r);
	uint32_t n;

	if (r->bad || t == 0) return;
	if (t > 2 || r->n < 4) { r->bad = 1; return; }
	memcpy(&n, r->p, 4); r->p += 4; r->n -= 4;
	{ uint64_t bytes = (uint64_t)n << (t == 1); if (n == 0 || bytes > r->n) { r->bad = 1; return; } r->p += bytes; r->n -= bytes; }
}

/* a CFString of the stream copied out as ASCII (non-ASCII characters become '?'); returns its length, 0 for none or a bad stream */
static size_t read_cfstring(rd_t *r, char *out, size_t max)
{
	uint8_t t = get_byte(r);
	uint32_t n; size_t i = 0;

	out[0] = 0;
	if (r->bad || t == 0) return 0;
	if (t > 2 || r->n < 4) { r->bad = 1; return 0; }
	memcpy(&n, r->p, 4); r->p += 4; r->n -= 4;
	{ uint64_t bytes = (uint64_t)n << (t == 1); if (n == 0 || bytes > r->n) { r->bad = 1; return 0; }
	  for (uint32_t k = 0; k < n; k++) { int ch = t == 1 ? r->p[2 * k] | (r->p[2 * k + 1] << 8) : r->p[k]; if (i + 1 < max) out[i++] = ch > 31 && ch < 127 ? (char)ch : '?'; }
	  r->p += bytes; r->n -= bytes; }
	out[i] = 0;
	return i;
}

/* SetWindowShadowProperties (AppKit's NSWindow shadow, _SLSTransactionSetWindowShadowProperties): the dictionary keys are
 * com.apple.WindowShadow<Property><Active|Inactive> (Radius, Density, VerticalOffset, the Rim ones, ContentAware ...) and the 'kCGWindowShadow*' constants of the same names without the state;
 * the window server draws the shadow of the window shape from them (ws_window_set_shadow_props).  A property that is not in the list keeps the default. */
static void window_shadow_props(conn *c, uint32_t wid, int n, char (*key)[96], const float *val, const int *isflt)
{
	float over[2][WS_SHADOW_OVER]; int any = 0, off = 0;

	for (int i = 0; i < 2; i++) for (int k = 0; k < WS_SHADOW_OVER; k++) over[i][k] = -1.0f;
	for (int i = 0; i < n; i++) {
		const char *k = key[i];
		int st = strstr(k, "Inactive") || strstr(k, "Inctive") ? 1 : strstr(k, "Active") ? 0 : -1, slot = -1;
		if (strstr(k, "ContentAware") || strstr(k, "Style") || !isflt[i]) continue;
		if (strstr(k, "InnerRimDensity")) slot = 4; else if (strstr(k, "RimDensity")) slot = 3;
		else if (strstr(k, "Rim")) continue;                                     /* the rim radii: the generator's own (measured) */
		else if (strstr(k, "VerticalOffset")) slot = 2; else if (strstr(k, "Density")) slot = 1; else if (strstr(k, "Radius")) slot = 0;
		if (slot < 0) continue;
		if (st < 0) over[0][slot] = over[1][slot] = val[i]; else over[st][slot] = val[i];
		any = 1;
		if (slot == 1 && val[i] <= 0) off = 1;
	}
	if (getenv("WSD_TRACE")) {
		fprintf(stderr, "WindowServer: transaction SetWindowShadowProperties window %u:", wid);
		for (int i = 0; i < n; i++) fprintf(stderr, " %s=%g%s", key[i], val[i], isflt[i] ? "" : "(flag)");
		fprintf(stderr, " (rights %d)\n", holds_rights(c, wid) != 0);
	}
	if (holds_rights(c, wid)) ws_window_set_shadow_props(srv, wid, off ? 0 : 1, any ? (const float (*)[WS_SHADOW_OVER])over : NULL);
}

/* The numbers of the operations are those of macOS 27.0 above (the table PKGTransactionOpcodeInfos of that SkyLight).  The SkyLight of macOS 26.7.2 (WSD_OPSET=26, read from its table) has the same numbers up to 54 and a few
 * operations fewer in between after that: the ones that are decoded here are 93 (RemoveSurface), 102 (SetWindowCornerRadius), 113 (SetWindowTags) and 129 (SetWindowContentBlurRadius); any other number above 54 stays
 * undecoded (shifted out of the way, so that it is not taken for another operation of the table of 27). */
static int op_translate(int op)
{
	static int set = -1;

	if (set < 0) { const char *e = getenv("WSD_OPSET"); set = e && atoi(e) == 26 ? 26 : 27; }
	if (set != 26 || op <= 54) return op;
	switch (op) {
	case 93: return OP_REMOVE_SURFACE;
	case 102: return OP_SET_CORNER_RADIUS;
	case 113: return OP_SET_TAGS;
	case 129: return OP_CONTENT_BLUR;
	default: return op + 1000;
	}
}

/* applies the operations; returns 0, or 1001 for a stream it cannot decode */
static int run_stream(conn *c, const uint8_t *p, size_t n)
{
	rd_t r = { p, n, 0 };
	if (getenv("WSD_TRACE_RAW")) { fprintf(stderr, "WindowServer: transaction stream of %zu bytes (pid %d):", n, c->pid); for (size_t q = 0; q < n && q < 700; q++) fprintf(stderr, "%s%02x", q % 4 ? "" : " ", p[q]); fprintf(stderr, "\n"); }
	while (r.n) {
		int op = get_byte(&r);
		if (op == 0xff) return 0;
		if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction op %#x (%zu bytes left, pid %d)\n", op, r.n, c->pid);
		if (op < 1 || op > 0x8c) return 1001;                                    /* "invalid transaction opcode" */
		op = op_translate(op);
		switch (op) {
		case 2:						/* OrderWindowGroup: the same arguments (the group is not kept) */
		case OP_ORDER_WINDOW: {
			uint32_t wid = (uint32_t)get_packed(&r); int mode = (int8_t)get_byte(&r); uint32_t rel = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction order window %u mode %d rel %u rights %d (conn %u pid %d app \"%s\" registered %d)\n", wid, mode, rel, holds_rights(c, wid) != 0, c->id, c->pid, c->app, c->registered);
			if (holds_rights(c, wid)) { ws_order_window(srv, wid, mode, rel); if (mode > 0) wsd_window_visible(c, wid); }
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: window %u on screen: %d\n", wid, ws_window_on_screen(srv, wid));
			break;
		}
		case OP_SET_ALPHA: {
			uint32_t wid = (uint32_t)get_packed(&r); float a = get_float(&r); (void)get_float(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_set_window_alpha(srv, wid, a);
			break;
		}
		case 15: {					/* SetWindowTransform: wid, two packed values (0x08000000 each: options), then a b c d tx ty as six doubles (found with a Mac: 10 01 | 40 08000000 | 40 08000000 | 88 .. x6 | ff): the order-in animation of AppKit sets the scale (about 1.02) and the offset at every step; kept nowhere yet */
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t o1 = get_packed(&r), o2 = get_packed(&r); double t[6];
			for (int i = 0; i < 6; i++) t[i] = get_double(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction SetWindowTransform window %u options %#llx %#llx [%g %g %g %g %g %g]\n", wid, (unsigned long long)o1, (unsigned long long)o2, t[0], t[1], t[2], t[3], t[4], t[5]);
			break;
		}
		case OP_SET_LEVEL: {
			uint32_t wid = (uint32_t)get_packed(&r); int lv = (int)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_set_window_level(srv, wid, lv);
			break;
		}
		case OP_SET_SUBLEVEL: {
			uint32_t wid = (uint32_t)get_packed(&r); int sub = (int)(int16_t)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_set_window_sublevel(srv, wid, sub);
			break;
		}
		case OP_MOVE_WITH_GROUP: {
			uint32_t wid = (uint32_t)get_packed(&r); double x = get_double(&r), y = get_double(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_move_window(srv, wid, (int)x, (int)y);
			break;
		}
		case OP_SET_SHAPE: {
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t len = get_packed(&r);
			if (r.bad || len > r.n) return 1001;
			if (holds_rights(c, wid) && len) {
				ws_rect *rc = NULL; int nr = 0; ws_rect bb;
				if (ws_region_parse(r.p, (uint32_t)len, &rc, &nr, &bb) == 0 && bb.w > 0 && bb.h > 0) {
					ws_rect cur;
					/* the shape is in the coordinates of the window: it gives the size, the origin stays where the window was moved (op 66 comes before the shape) */
					if (getenv("WSD_OPSET") && atoi(getenv("WSD_OPSET")) == 26 && ws_window_frame(srv, wid, &cur) == 0) ws_set_window_frame(srv, wid, cur.x, cur.y, bb.w, bb.h);
					else ws_set_window_frame(srv, wid, bb.x, bb.y, bb.w, bb.h);
				}
				free(rc);
			}
			r.p += len; r.n -= len;
			break;
		}
		case 1067: case 1073: case 1074: case 1075: case 1076: case 1077: case 1098: {	/* (macOS 26.7.2) SetWindowEventShape (67), Drag / Activation / Button / SpecialCommand region (73..76), CursorRestrictionShape (77), ResizeEventShape (98): wid, region length (0: none), region bytes: accepted, not used yet */
			(void)get_packed(&r); uint64_t len = get_packed(&r);
			if (r.bad || len > r.n) return 1001;
			r.p += len; r.n -= len;
			break;
		}
		case 1103: case 1105: {				/* (macOS 26.7.2) ClearWindowCornerRadius, ClearWindowSystemCornerRadius: wid */
			uint32_t wid = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction %s window %u\n", op == 1103 ? "ClearWindowCornerRadius" : "ClearWindowSystemCornerRadius", wid);
			break;
		}
		case 1104: {					/* SetWindowSystemCornerRadius: wid, radius */
			uint32_t wid = (uint32_t)get_packed(&r); double rad = get_double(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction SetWindowSystemCornerRadius window %u radius %g (rights %d)\n", wid, rad, holds_rights(c, wid) != 0);
			break;
		}
		case 1118: {					/* (macOS 26.7.2) SetWindowBoundsPath: wid, a path id (0: none) */
			(void)get_packed(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			break;
		}
		case 1071:					/* (macOS 26.7.2, number 71) wid and a byte (seen in AppKit's first CA-fenced transaction of a window, after SetWindowShadowProperties: 10 01 01): the name is not read yet; accepted */
		case 1078: case 1079: case 1115: case 1117: {	/* (macOS 26.7.2) HasKeyAppearance, HasMainAppearance, ShouldIgnoreHDR, IsActiveOffscreen: wid, a byte */
			uint32_t wid = (uint32_t)get_packed(&r); int on = get_byte(&r) & 1;
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction op %d window %u byte %d\n", op - 1000, wid, on);
			if ((op == 1078 || op == 1079) && holds_rights(c, wid)) ws_window_set_appearance(srv, wid, op == 1078 ? 1 : 2, on);	/* the window is drawn active (its shadow) */
			break;
		}
		case 1058: {					/* (macOS 26.7.2, number 58) SystemStatusBarRegisterSortedWindow: wid, priority (the sort key: ControlCenter's clock 0x7ffffff5, its icon 0x7fffffe1, Wi-Fi 1000),
						 * the item's name (CFString: the autosave name), flags (0x490; 0x590 for the clock), a number (2; 0 for the clock), the width (a float), a number (0).  Decompiled:
						 * PKGTransactionSystemStatusBarRegisterSortedWindow (SkyLight 26.7.2) reads packed, packed, CFString, packed, packed, float, packed, then, when the connection may manage the
						 * status bar (CGXConnectionIsStatusBarManagementPermitted) and holds the window, SystemStatusBarRegisterWindow + a full rebuild of the status bar.  The client places its items
						 * the server places the window (sls_statusbar.c) */
			{
				uint32_t wid = (uint32_t)get_packed(&r); uint64_t prio = get_packed(&r); skip_cfstring(&r);
				uint64_t fl = get_packed(&r); (void)get_packed(&r); float width = get_float(&r); (void)get_packed(&r);
				if (r.bad) return 1001;
				if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: op 58 window %u rights %d\n", wid, holds_rights(c, wid) != 0);
				if (holds_rights(c, wid)) {
					sls_statusbar_register(wid, prio, fl, width);	/* laid out by the server, as on the Mac (sls_statusbar.c) */
					/* the server shows the item itself (SystemStatusBarRegisterWindow, decompiled: an item without flag 0x20 appears, status_item_animate_appearance; AppKit
					 * sends no OrderWindow for a status item) */
					if (!(fl & 0x20) && !ws_window_on_screen(srv, wid)) { ws_order_window(srv, wid, 1, 0); wsd_window_visible(c, wid); }
				}
			}
			break;
		}
		case 1059: {					/* (macOS 26.7.2, number 59) SystemStatusBarRegisterReplicantWindow: wid, a window (the item it replicates), CFString, 2 numbers (PKGTransaction...
						 * decompiled: packed, packed, CFString, packed, packed); laid out like a sorted item of the same window's priority (not seen from AppKit yet) */
			uint32_t wid = (uint32_t)get_packed(&r); (void)get_packed(&r); skip_cfstring(&r); (void)get_packed(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			(void)wid;
			break;
		}
		case 1060: {					/* (number 60) SystemStatusBarUnregisterWindow: wid */
			uint32_t wid = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) sls_statusbar_unregister(wid);
			break;
		}
		case 1061: {					/* (number 61) SystemStatusBarSetSelectedContentFrame: wid, 4 values (a rectangle: the item's selected content), a number; AppKit sends it for
						 * the hosted items (10 05 00 00 00 00 10 01: window 5, an empty rectangle, 1).  The highlight of a selected item is not drawn by this server yet */
			(void)get_packed(&r); for (int i = 0; i < 4; i++) (void)get_double(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			break;
		}
		case 1062: {					/* (number 62) SystemStatusBarSetDropPriority: wid, a value (the order in which items drop out when the bar is full) */
			(void)get_packed(&r); (void)get_double(&r);
			if (r.bad) return 1001;
			break;
		}
		case 1096: {					/* (macOS 26.7.2, number 96) SetMenuBars (SLSTransactionSetMenuBars, decompiled with its per-bar block; the layout is in sls_menubar.c):
						 * the global settings (4 numbers, 4 floats, 6 flag bytes), then the bars: an array of { 4 image windows, flags, display, a u64, 2 floats,
						 * the space left for status items, the end of the Apple menu, 8 doubles, the array of title break offsets } */
			for (int i = 0; i < 4; i++) (void)get_packed(&r);
			for (int i = 0; i < 4; i++) (void)get_float(&r);
			for (int i = 0; i < 6; i++) (void)get_byte(&r);
			uint64_t nbars = get_packed(&r);
			if (r.bad || nbars > 16) return 1001;
			for (uint64_t b = 0; b < nbars; b++) {
				sls_menubar mb; memset(&mb, 0, sizeof mb);
				for (int i = 0; i < 4; i++) mb.wid[i] = (uint32_t)get_packed(&r);
				mb.flags = (uint32_t)get_packed(&r); mb.display = (uint32_t)get_packed(&r); (void)get_packed(&r);
				mb.revealed = get_float(&r); (void)get_float(&r);
				mb.status_space = (uint32_t)get_packed(&r); mb.first_max_x = (uint32_t)get_packed(&r);
				for (int i = 0; i < 8; i++) (void)get_double(&r);
				uint64_t nb = get_packed(&r);
				if (r.bad || nb > 4096) return 1001;
				for (uint64_t i = 0; i < nb; i++) { int32_t v = (int32_t)get_packed(&r); if (mb.nbreak < MB_MAXBREAK) mb.brk[mb.nbreak++] = v; }
				if (r.bad) return 1001;
				if (holds_rights(c, mb.wid[0])) {			/* the images are windows of the client */
					sls_menubar_set(c->id, &mb);
					for (int i = 0; i < 4; i++) if (mb.wid[i] && holds_rights(c, mb.wid[i])) wsd_window_visible(c, mb.wid[i]);	/* the window server shows them (in "Menubar"): AppKit commits the layers of a window only when it is told the window is visible */
				}
			}
			break;
		}
		case 1112:					/* (macOS 26.7.2, number 112) EnsureSpaceSwitchToActiveProcess: no arguments (PKGTransactionEnsureSpaceSwitchToActiveProcess reads nothing from the
								 * stream: it asks the server to show the active process's space).  AppKit puts it in front of an order-front: undecoded it ended the stream and the window was never
								 * shown.  Nothing to switch here yet */
			break;
		case 17:					/* (number 17) wid and two numbers (AppKit sends 10 01 00 00 when it orders a window in, before SetWindowAlpha): the name is not read yet; accepted */
			(void)get_packed(&r); (void)get_packed(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			break;
		case 1106: {					/* (macOS 26.7.2, number 106) wid and a number (AppKit: 10 01 10 0f, window 1 and 15, before SetWindowShape): the name is not read yet; accepted */
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t v = get_packed(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction op 106 window %u value %llu\n", wid, (unsigned long long)v);
			break;
		}
		case 1107: {					/* SetWindowOverlayContext: wid, context */
			(void)get_packed(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			break;
		}
		case 1072: {					/* SetWindowCornerMask: wid, data length, width, height, a number, 4 doubles, the data */
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t len = get_packed(&r); uint64_t mw = get_packed(&r), mh = get_packed(&r), fmt = get_packed(&r);
			double st[4]; for (int i = 0; i < 4; i++) st[i] = get_double(&r);
			if (r.bad || len > r.n) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction SetWindowCornerMask window %u: %llux%llu format %llu stretch [%g %g %g %g] data %llu bytes (rights %d)\n", wid, (unsigned long long)mw, (unsigned long long)mh, (unsigned long long)fmt, st[0], st[1], st[2], st[3], (unsigned long long)len, holds_rights(c, wid) != 0);
			if (holds_rights(c, wid)) ws_set_window_corner_radius(srv, wid, len && mw && mh && mw * mh == len ? ws_corner_radius_of_mask(r.p, (int)mw, (int)mh) : 0);
			r.p += len; r.n -= len;
			break;
		}
		case 1091: {					/* (macOS 26.7.2) OrderWindowGroupFrontConditionally: 4 numbers, the first is the window: ordered to the front */
			uint32_t wid = (uint32_t)get_packed(&r); (void)get_packed(&r); (void)get_packed(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) { ws_order_window(srv, wid, WS_ABOVE, 0); wsd_window_visible(c, wid); }
			break;
		}
		case 1070: {					/* (macOS 26.7.2, number 70) SetWindowShadowProperties: wid, a count; each: CFString key, a kind byte (1: a float, 0: a flag byte) */
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t cnt = get_packed(&r);
			char key[32][96]; float val[32]; int isflt[32]; int n = 0;
			for (uint64_t i = 0; i < cnt && !r.bad; i++) {
				char kb[96]; (void)read_cfstring(&r, kb, sizeof kb);
				uint8_t k = get_byte(&r); float f = 0;
				if (k == 1) f = get_float(&r); else f = (float)get_byte(&r);
				if (n < 32 && !r.bad) { memcpy(key[n], kb, sizeof kb); val[n] = f; isflt[n] = k == 1; n++; }
			}
			if (r.bad) return 1001;
			window_shadow_props(c, wid, n, key, val, isflt);
			break;
		}
		case 1065: {					/* (macOS 26.7.2, number 65) SetWindowOriginRelativeToWindow: the base window, the window to move (packed ids), dx, dy (doubles), a flag byte (the moved window takes the base as movement parent); decompiled: PKGTransactionSetWindowOriginRelativeToWindow.  Every pop-up menu window of AppKit is placed with it, and what follows in the stream (level 101, order in) was dropped while it was undecoded */
			uint32_t base = (uint32_t)get_packed(&r), wid = (uint32_t)get_packed(&r); double dx = get_double(&r), dy = get_double(&r); int flag = get_byte(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction SetWindowOriginRelativeToWindow window %u base %u offset %g,%g flag %d (rights %d)\n", wid, base, dx, dy, flag, holds_rights(c, wid) != 0 && holds_rights(c, base) != 0);
			(void)sls_set_origin_relative(c, wid, base, dx, dy, flag & 1);
			break;
		}
		case 1083: case 1084: {				/* (number 83, 84) AddWindowToWindowMovementGroup, RemoveWindowFromWindowMovementGroup: the parent, the child */
			uint32_t p = (uint32_t)get_packed(&r), ch = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, p) && holds_rights(c, ch)) {
				if (op == 1083) ws_window_set_movement_parent(srv, ch, p);
				else if (ws_window_movement_parent(srv, ch) == p) ws_window_set_movement_parent(srv, ch, 0);
			}
			break;
		}
		case 1085: case 1088: case 1089: {		/* (number 85, 88, 89) ClearWindowMovementGroup, RemoveWindowFromWindowOrderingGroup, ClearWindowOrderingGroup: the window */
			uint32_t wid = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) {
				if (op == 1085) ws_window_clear_movement_group(srv, wid);
				else if (op == 1089) ws_window_clear_ordering_group(srv, wid);
				else ws_window_set_ordering_parent(srv, wid, 0, 0);
			}
			break;
		}
		case 1087: {					/* (number 87) AddWindowToWindowOrderingGroup: the window, the relation (a signed byte: 1 above, -1 below), the parent */
			uint32_t wid = (uint32_t)get_packed(&r); int rel = (int8_t)get_byte(&r); uint32_t par = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			if (ws_window_exists(srv, wid) && ws_window_exists(srv, par) && holds_rights(c, wid) && holds_rights(c, par)) ws_window_set_ordering_parent(srv, wid, rel, par);
			break;
		}
		case 1066: {					/* (macOS 26.7.2, number 66) MoveWindowOnMatchingDisplayChangedSeed: wid, x, y (the new origin of the window), the display seed */
			uint32_t wid = (uint32_t)get_packed(&r); double x = get_double(&r), y = get_double(&r); (void)get_packed(&r);
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_move_window(srv, wid, (int)x, (int)y);
			break;
		}
		case OP_SET_TAGS: {
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t lo = get_packed(&r) & 0xffffffffu, hi = get_packed(&r); int clear = get_byte(&r) & 1;
			if (r.bad) return 1001;
			if (holds_rights(c, wid)) ws_window_set_tags(srv, wid, lo | (hi << 32), clear);
			break;
		}
		case OP_SET_OPAQUE_SHAPE: {                                                  /* wid, region length, region bytes */
			uint32_t wid = (uint32_t)get_packed(&r); uint64_t len = get_packed(&r);
			if (r.bad || len > r.n) return 1001;
			(void)wid; r.p += len; r.n -= len;                                       /* accepted, not used for composition yet */
			break;
		}
		case OP_SET_RESOLUTION: { uint32_t wid = (uint32_t)get_packed(&r); double res = get_double(&r); if (r.bad) return 1001; if (holds_rights(c, wid)) ws_set_window_resolution(srv, wid, (float)res); break; }
		case OP_SET_CORNER_RADIUS: {
			uint32_t wid = (uint32_t)get_packed(&r); double rad = get_double(&r);
			if (r.bad) return 1001;
			if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction SetWindowCornerRadius window %u radius %g (rights %d)\n", wid, rad, holds_rights(c, wid) != 0);
			if (holds_rights(c, wid)) ws_set_window_corner_radius(srv, wid, (int)rad);
			break;
		}
		case OP_BIND_SURFACE: {                                                       /* wid, surface id, kind, a, b: the BindSurface request */
			uint32_t wid = (uint32_t)get_packed(&r), sid = (uint32_t)get_packed(&r); int kind = (int)get_packed(&r); uint32_t a = (uint32_t)get_packed(&r), b = (uint32_t)get_packed(&r);
			if (r.bad) return 1001;
			(void)wsd_bind_surface(c, wid, sid, kind, a, b);
			break;
		}
		case OP_REMOVE_SURFACE: { uint32_t wid = (uint32_t)get_packed(&r), sid = (uint32_t)get_packed(&r); if (r.bad) return 1001; (void)wsd_remove_surface(c, wid, sid); break; }
		case OP_ORDER_SURFACE: { uint32_t wid = (uint32_t)get_packed(&r), sid = (uint32_t)get_packed(&r); (void)get_byte(&r); (void)get_packed(&r); if (r.bad) return 1001; (void)wid; (void)sid; break; }
		case OP_SET_SURFACE_BOUNDS: { (void)get_packed(&r); (void)get_packed(&r); (void)get_double(&r); (void)get_double(&r); (void)get_double(&r); (void)get_double(&r); if (r.bad) return 1001; break; }
		case OP_SET_SURFACE_OPACITY: { (void)get_packed(&r); (void)get_packed(&r); (void)get_byte(&r); if (r.bad) return 1001; break; }
		case OP_CONTENT_BLUR: {
			uint32_t wid = (uint32_t)get_packed(&r); (void)get_float(&r);
			if (r.bad) return 1001;
			(void)wid;                                                              /* content blur: accepted, drawn by the layer tree later */
			break;
		}
		default: if (getenv("WSD_TRACE")) { fprintf(stderr, "WindowServer: transaction op %#x not decoded:", op); for (size_t q = 0; q < r.n && q < 64; q++) fprintf(stderr, " %02x", r.p[q]); fprintf(stderr, "\n"); } return 1001;                                                        /* a valid opcode this server does not decode yet */
		}
	}
	return 0;
}

/* a transaction that came with a CoreAnimation commit (sls_transaction_commit_ca of the client's SkyLight puts the operations in the payload of its CAContext; the window
 * server applies them with the commit, WS::CA::callback::CGXConnectionPayloadOperationQueue of SkyLight 26.7.2): the same stream as an inline commit */
int sls_transaction_apply(conn *c, const uint8_t *ops, size_t n)
{
	if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: CA-fenced transaction: %zu bytes (pid %d)\n", n, c->pid);
	int rc = run_stream(c, ops, n);
	wsd_dirty = 1;
	return rc;
}

int sls_transaction_dispatch(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (h->msgh_id != SLS_MSG_TransactionCommitAsync && h->msgh_id != SLS_MSG_TransactionCommitSync) return -2;
	if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction message %u: bits %#x size %u len %zu descriptors %u type %u ool %u inline %u\n", h->msgh_id, h->msgh_bits, h->msgh_size, len, h->msgh_size >= 0x1c ? rd32(buf, 0x18) : 0, h->msgh_size >= 0x28 ? buf[0x27] : 0, h->msgh_size >= 0x2c ? rd32(buf, 0x28) : 0, h->msgh_size >= 0x44 ? rd32(buf, 0x40) : 0);
	if (!(h->msgh_bits & MACH_MSGH_BITS_COMPLEX) || h->msgh_size < 0x48 || h->msgh_size > 0x4048 || len < h->msgh_size || rd32(buf, 0x18) != 1) return reply_simple(c->fd, h, -304);
	if (buf[0x27] != 1) return reply_simple(c->fd, h, -300);
	uint32_t osz = rd32(buf, 0x28), il = rd32(buf, 0x40), P = (il + 3) & ~3u;
	if (il > 0x4000 || h->msgh_size != P + 0x48 || len != (size_t)h->msgh_size + osz) return reply_simple(c->fd, h, -304);
	if (rd32(buf, 0x44 + P) != osz) return reply_simple(c->fd, h, -300);
	if ((il != 0) == (osz != 0)) return reply_simple(c->fd, h, 1001);              /* exactly one of inline / out-of-line */
	if (getenv("WSD_TRACE")) fprintf(stderr, "WindowServer: transaction commit %u: inline %u, out of line %u (pid %d)\n", h->msgh_id, il, osz, c->pid);
	int rc = il ? run_stream(c, buf + 0x44, il) : run_stream(c, buf + h->msgh_size, osz);
	wsd_dirty = 1;
	return reply_simple(c->fd, h, rc);
}
