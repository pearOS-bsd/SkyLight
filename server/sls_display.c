/* GetDisplaySystemState (34003): the binary state of the main display. Layout recovered from the blob the real server returns (macOS runner):
 *   header 64 words: [4] index of the current mode, [23] marker 0x12345678 followed by the display UUID (16 bytes), doubles (width, height) at words 32/34, 40/42, 48/50
 *   (frame, bounds, ...), [63] the number of mode records
 *   mode record 33 words: [0]=4, [1]=index, [2]=mode id, [3]/[4] flags (1/3, the native mode 0x2000007), [5]=refresh 60.0f, [6..9]=width, height, pixel width, pixel height,
 *   [10]=row bytes, [11]=width*3/80, [12]=mode number, [13]=scale 1.0f, then the 32-character pixel encoding and IOKit mode flags
 *   tail 16 words
 * The fields that are not named are copied from the recorded state. Request: 0x28 with the display id@0x20 (the main display is 13 on the real system). */
#include "wsd_priv.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/uio.h>
#include "ws_buffer.h"

/* XXH64 (seed 0): CoreDisplay checks the 0x1400 bytes of the RealtimeDisplayInfo memory against the 8 bytes after them (found by reading GetLatestRealtimeDisplayInfoMemory, confirmed against a real dump) */
static uint64_t xxh_rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static uint64_t xxh_round(uint64_t a, uint64_t i) { return xxh_rotl(a + i * 14029467366897019727ULL, 31) * 11400714785074694791ULL; }
static uint64_t xxh_merge(uint64_t a, uint64_t v) { a ^= xxh_round(0, v); return a * 11400714785074694791ULL + 9650029242287828579ULL; }
static uint64_t xxh64(const uint8_t *d, size_t n)
{
	const uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL, P3 = 1609587929392839161ULL, P4 = 9650029242287828579ULL, P5 = 2870177450012600261ULL;
	size_t p = 0; uint64_t h, w; uint32_t w4;
	if (n >= 32) {
		uint64_t v[4] = { P1 + P2, P2, 0, (uint64_t)0 - P1 };
		for (; p + 32 <= n; p += 32) for (int i = 0; i < 4; i++) { memcpy(&w, d + p + 8 * i, 8); v[i] = xxh_round(v[i], w); }
		h = xxh_rotl(v[0], 1) + xxh_rotl(v[1], 7) + xxh_rotl(v[2], 12) + xxh_rotl(v[3], 18);
		for (int i = 0; i < 4; i++) h = xxh_merge(h, v[i]);
	} else h = P5;
	h += n;
	for (; p + 8 <= n; p += 8) { memcpy(&w, d + p, 8); h ^= xxh_round(0, w); h = xxh_rotl(h, 27) * P1 + P4; }
	if (p + 4 <= n) { memcpy(&w4, d + p, 4); h ^= (uint64_t)w4 * P1; h = xxh_rotl(h, 23) * P2 + P3; p += 4; }
	for (; p < n; p++) { h ^= d[p] * P5; h = xxh_rotl(h, 11) * P1; }
	h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
	return h;
}

extern const uint32_t disp_head[64], disp_rec[33], disp_tail[16];
extern int wsd_screen_w, wsd_screen_h;
/* the seed of the display system state: bytes 4 to 11 of the state (decompiled get_current_display_system_state: 4 bytes, then the 8-byte seed that the
 * process caches with the state).  A process fetches the state again only when notification 124 brings a newer seed (display_notify_proc), so the window server raises it
 * whenever the displays change (wsd.c display_changed); 13 is the value of the recorded state */
uint64_t sls_display_seed = 13;
static const uint8_t DISPLAY_UUID[16] = { 0x5E, 0x1D, 0x1A, 0x5B, 0x0C, 0x3E, 0x4D, 0x5B, 0x9D, 0x2A, 0x6F, 0x57, 0xA5, 0xB0, 0xC0, 0xDE };

extern const uint8_t disp_mac_state[]; extern const size_t disp_mac_state_len;
/* The state in the layout of macOS 26.7.2 (see sls_display_mac.c): the main display is patched into the recorded one (the sizes at 0x80, 0xa0, 0xc0 as doubles, the current mode record at 0x100: size twice, row bytes). */
static size_t sls_display_state_26(uint8_t *out, size_t cap, int W, int H)
{
	if (cap < disp_mac_state_len) return 0;
	memcpy(out, disp_mac_state, disp_mac_state_len);
	uint32_t *w = (uint32_t *)out;
	for (int i = 0; i < 3; i++) { double dw = W, dh = H; memcpy(out + 0x80 + 0x20 * i, &dw, 8); memcpy(out + 0x88 + 0x20 * i, &dh, 8); }
	w[64 + 6] = w[64 + 8] = (uint32_t)W; w[64 + 7] = w[64 + 9] = (uint32_t)H; w[64 + 10] = (uint32_t)W * 4;
	return disp_mac_state_len;
}

size_t sls_display_state(uint8_t *out, size_t cap, int W, int H)
{
	if (getenv("WSD_DSS_26")) return sls_display_state_26(out, cap, W, H);	/* the layout of the Mac VM (see sls_display_mac.c): displayID and refresh differ, not the default yet */
	static const int std[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 800 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1920, 1080 } };
	int mw[16], mh[16], n = 0, cur = 0;
	for (size_t i = 0; i < sizeof std / sizeof std[0] && n < 15; i++) if (std[i][0] < W && std[i][1] < H) { mw[n] = std[i][0]; mh[n] = std[i][1]; n++; }
	mw[n] = W; mh[n] = H; cur = n; n++;                                           /* the native mode last: it is the largest */
	size_t need = 64 * 4 + (size_t)n * 33 * 4 + 16 * 4 + 3;
	if (cap < need) return 0;
	uint32_t *w = (uint32_t *)out;
	memcpy(w, disp_head, sizeof disp_head);
	w[4] = (uint32_t)cur; w[63] = (uint32_t)n;
	w[1] = (uint32_t)sls_display_seed; w[2] = (uint32_t)(sls_display_seed >> 32);
	memcpy(&w[24], DISPLAY_UUID, 16);
	const int dpos[3] = { 32, 40, 48 };
	for (int i = 0; i < 3; i++) { double dw = W, dh = H; memcpy(&w[dpos[i]], &dw, 8); memcpy(&w[dpos[i] + 2], &dh, 8); }
	for (int i = 0; i < n; i++) {
		uint32_t *r = &w[64 + i * 33];
		memcpy(r, disp_rec, sizeof disp_rec);
		int native = i == cur;
		r[1] = r[2] = (uint32_t)i; r[3] = native ? 0x2000007u : 1; r[4] = native ? 0x2000007u : 3;
		r[6] = r[8] = (uint32_t)mw[i]; r[7] = r[9] = (uint32_t)mh[i]; r[10] = (uint32_t)mw[i] * 4; r[11] = (uint32_t)mw[i] * 3 / 80; r[12] = 0x20 + (uint32_t)i;
	}
	memcpy(&w[64 + n * 33], disp_tail, sizeof disp_tail);
	memset(out + need - 3, 0, 3);
	return need;
}


/* the realtime display data page (30504): the timestamps follow the vsync of a 59.976 Hz display, written by a thread every 16.673 ms like the real server does (a page that never changes made the display
 * link of CoreAnimation see a display that does not run) */
#if !defined(CLOCK_UPTIME) && defined(CLOCK_UPTIME_RAW)
#define CLOCK_UPTIME CLOCK_UPTIME_RAW	/* macOS (the CI build): the same clock, mach_absolute_time */
#endif
static uint8_t *rt_page; static int page_thread_started;
static void rt_page_update(uint8_t *page)
{
	struct timespec ts; clock_gettime(CLOCK_UPTIME, &ts);
	uint64_t now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec, per = 16673320ULL;
	uint64_t vs = now - now % per;
	uint64_t w64[] = { 0, per, vs, per, vs, per, per, vs, vs, vs - per };
	memcpy(page, w64, sizeof w64);
}
static void *rt_page_thread(void *arg)
{
	(void)arg;
	for (;;) {
		struct timespec d = { 0, 16673320 };
		nanosleep(&d, NULL);
		if (rt_page) rt_page_update(rt_page);
	}
	return NULL;
}

int sls_display_dispatch(conn *c, const uint8_t *buf, size_t len)
{
	const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
	if (h->msgh_id == 30473) {	/* IsDisplayChangedSeedValid: seed@0x20, size 0x24; reply 0x28: retcode, the answer as a byte at 0x24 (decompiled SLSIsDisplayChangedSeedValid, macOS 26.7.2).
				 * AppKit asks it in +[NSCGSDisplayConfiguration displaysWillChange] (= !valid) and ignores the window-moved events of the server while the displays
				 * "will change" (-[NSWindow _windowMoved:]).  The displays of this server never reconfigure (the seed does not change: sls_window.c,
				 * MoveWindowOnMatchingDisplayChangedSeed), so every seed a client got from the server is valid.  Seed 0 is nobody's: the Mac answers 0 to it (the recorded reply of
				 * sls_harvest.c, checked by test_props' "zero arguments"), and answering 0 to everything left the status item windows without their place.  Stale non-zero seeds are not
				 * told apart (the Mac does). */
		if (!simple_ok(h, len, 0x24)) return reply_simple(c->fd, h, -304);
		return reply_value(c->fd, h, rd32(buf, 0x20) != 0);
	}
	if (h->msgh_id == SLS_MSG_GetRealtimeDisplayInfoShmem) {                  /* size 0x18; the reply (32107) is complex, 0x28 bytes, one port: a memory of 0x1408 bytes that CoreDisplay maps (GetLatestRealtimeDisplayInfoMemory).
		 * Layout of a real dump (an idle display): u32 main display id twice, floats 1.0 and 2.0, zeros up to 0x1400, then XXH64 of the 0x1400 bytes.  The real server updates it with the timing of the display; ours has no
		 * timing to give, the page stays as it is.  Without it CoreDisplay logs "Fail to get RealtimeDisplayInfoShmem port" and SwiftUI's first graph update fails. */
		if (!simple_ok(h, len, 0x18)) return reply_simple(c->fd, h, -304);
		uint8_t mem[0x2000]; memset(mem, 0, sizeof mem);
		uint32_t did = 1; float f1 = 1.0f, f2 = 2.0f;
		memcpy(mem, &did, 4); memcpy(mem + 4, &did, 4); memcpy(mem + 8, &f1, 4); memcpy(mem + 12, &f2, 4);
		uint64_t ck = xxh64(mem, 0x1400); memcpy(mem + 0x1400, &ck, 8);
		int fd = ws_shm_create_anon();
		if (fd < 0 || ftruncate(fd, sizeof mem) != 0 || write(fd, mem, sizeof mem) != (ssize_t)sizeof mem) { if (fd >= 0) close(fd); return reply_simple(c->fd, h, CGS_ERROR_FAILURE); }
		uint8_t m[0x28]; memset(m, 0, sizeof m);
		fill_reply_header((mach_msg_header_t *)m, h, sizeof m, 1);
		wr32(m, 0x18, 1); wr32(m, 0x1c, 1); m[0x26] = MACH_MSG_TYPE_MOVE_SEND; m[0x27] = MACH_MSG_PORT_DESCRIPTOR;
		struct iovec v = { m, sizeof m };
		int rc = ws_ipc_send(c->fd, &v, 1, &fd, 1);
		close(fd);
		return rc;
	}
	if (h->msgh_id == 30504 /* GetRealtimeDisplayDataShmemPort */) {         /* request 0x24 bytes, the reply (30604) is complex, 0x28 bytes, one port: a page of 4 KB with the timing of the display that SkyLight's display_get_timing_common
		 * reads through realtime_data_for_display (decompiled): at +0x88 a byte 1 = valid; +0x08, +0x18, +0x28, +0x30 the refresh interval in nanoseconds (the Mac VM: 16673320 = 59.976 Hz; CALocalDisplay's update block
		 * divides it by 1e9, CADisplayLink takes it as the period, and 0 makes the display link never start); +0x10, +0x20, +0x38, +0x40, +0x48 host times (mach_absolute_time) of the last vsyncs; +0x58 two floats and
		 * +0x64 1.0f as on the Mac.  Found with SwiftUI/tools/msgtrace.c (the page dumped) and the decompilation of SkyLight and QuartzCore (SwiftUI/docs/EVIDENCE.md, 49th pass). */
		if (!simple_ok(h, len, 0x24)) return reply_simple(c->fd, h, -304);
		static int pfd = -1; static uint8_t *page;
		if (pfd < 0) {
			pfd = ws_shm_create_anon();
			if (pfd < 0 || ftruncate(pfd, 4096) != 0 || (page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, 0)) == MAP_FAILED) { if (pfd >= 0) close(pfd); pfd = -1; page = NULL; return reply_simple(c->fd, h, CGS_ERROR_FAILURE); }
			memset(page, 0, 4096);
		}
		if (!page_thread_started) { page_thread_started = 1; rt_page = page; pthread_t th; pthread_create(&th, NULL, rt_page_thread, NULL); pthread_detach(th); }
		rt_page_update(page);
		float f58 = 300.0f, f5c = 753.98f, f64 = 1.0f; uint64_t one = 1;
		memcpy(page + 0x58, &f58, 4); memcpy(page + 0x5c, &f5c, 4); memcpy(page + 0x64, &f64, 4); memcpy(page + 0x88, &one, 8);
		uint8_t m[0x28]; memset(m, 0, sizeof m);
		fill_reply_header((mach_msg_header_t *)m, h, sizeof m, 1);
		wr32(m, 0x18, 1); wr32(m, 0x1c, 1); m[0x26] = MACH_MSG_TYPE_MOVE_SEND; m[0x27] = MACH_MSG_PORT_DESCRIPTOR;
		struct iovec v = { m, sizeof m };
		return ws_ipc_send(c->fd, &v, 1, &pfd, 1);		/* the descriptor is a copy: pfd stays open (one page for every client) */
	}
	static uint32_t fade_token, fade_held;                                  /* DisplayFade reservations: a token per Acquire, one holder at a time */
	if (h->msgh_id == SLS_MSG_SetDisplayTransferByFormula) {                  /* decompiled __XSetDisplayTransferByFormula: size 0x4c, not complex; nine floats from 0x28 (min, max, gamma per channel); -304 otherwise */
		if (!simple_ok(h, len, 0x4c)) return reply_simple(c->fd, h, -304);
		float v[9]; memcpy(v, buf + 0x28, sizeof v); ws_display_gamma_formula(srv, v);
		return reply_simple(c->fd, h, 0);
	}
	if (h->msgh_id == SLS_MSG_SetDisplayTransferByTable) {                    /* decompiled __XSetDisplayTransferByTable: complex with one OOL of floats, size 0x40, count@0x38 = OOL size / 4 (else -300); -304 for a bad message */
		if (!(h->msgh_bits & MACH_MSGH_BITS_COMPLEX) || h->msgh_size != 0x40 || len < 0x40 || rd32(buf, 0x18) != 1) return reply_simple(c->fd, h, -304);
		uint32_t osz = rd32(buf, 0x28), cnt = rd32(buf, 0x38);
		if (buf[0x27] != 1 || (osz >> 2) != cnt || len < 0x40 + (size_t)osz) return reply_simple(c->fd, h, -300);
		if (cnt) { float *tb = malloc(osz); if (tb) { memcpy(tb, buf + 0x40, osz); ws_display_gamma_table(srv, tb, (int)cnt); free(tb); } }
		return reply_simple(c->fd, h, 0);
	}
	if (h->msgh_id == SLS_MSG_AcquireDisplayFadeReservation) {                /* decompiled __XAcquireDisplayFadeReservation: size 0x24 (display id@0x20); the reply grows to 0x28 with the token@0x24 */
		if (!simple_ok(h, len, 0x24)) return reply_simple(c->fd, h, -304);
		uint32_t did; memcpy(&did, buf + 0x20, 4); if (did != 1) return reply_simple(c->fd, h, 1006);      /* the real server answers 1006 for an unknown display (golden: zero arguments); the one display here is 1 */
		uint8_t r[0x28]; memset(r, 0, sizeof r); fill_reply_header((mach_msg_header_t *)r, h, sizeof r, 0);
		memcpy(r + 0x18, &WS_NDR, 8); fade_token = fade_token + 1 ? fade_token + 1 : 1; fade_held = fade_token; memcpy(r + 0x24, &fade_token, 4);
		return ws_ipc_send(c->fd, &(struct iovec){ r, sizeof r }, 1, NULL, 0);
	}
	if (h->msgh_id == SLS_MSG_ReleaseDisplayFadeReservation) {                /* decompiled __XReleaseDisplayFadeReservation: size 0x24, token@0x20; the fade ends (the screen returns) */
		if (!simple_ok(h, len, 0x24)) return reply_simple(c->fd, h, -304);
		uint32_t tk; memcpy(&tk, buf + 0x20, 4); if (tk == fade_held) { fade_held = 0; ws_display_fade(srv, 0, 0, 0, 0, 0, 0); }
		return reply_simple(c->fd, h, 0);
	}
	if (h->msgh_id == SLS_MSG_DisplayFade) {                                  /* decompiled __XDisplayFade: size 0x40, six 32-bit values from 0x24: seconds, start and end blend, red, green, blue (floats) */
		if (!simple_ok(h, len, 0x40)) return reply_simple(c->fd, h, -304);
		float v[6]; memcpy(v, buf + 0x24, sizeof v); ws_display_fade(srv, v[0], v[1], v[2], v[3], v[4], v[5]);
		return reply_simple(c->fd, h, 0);
	}
	static float brightness = 1.0f;                    /* the one display's brightness, kept (the hardware backlight is the backend's business) */
	if (h->msgh_id == SLS_MSG_SetDisplayBrightness || h->msgh_id == SLS_MSG_GetDisplayBrightness) {   /* size 0x28: brightness float@0x20 (set), display id@0x24; Get replies 0x28 with the float@0x24; always 0 (decompiled __XSet/GetDisplayBrightness) */
		if (!simple_ok(h, len, 0x28)) return reply_simple(c->fd, h, -304);
		if (h->msgh_id == SLS_MSG_SetDisplayBrightness) { memcpy(&brightness, buf + 0x20, 4); return reply_simple(c->fd, h, 0); }
		uint8_t r[0x28]; memset(r, 0, sizeof r);
		fill_reply_header((mach_msg_header_t *)r, h, sizeof r, 0);
		memcpy(r + 0x18, &WS_NDR, 8); memcpy(r + 0x24, &brightness, 4);
		return ws_ipc_send(c->fd, &(struct iovec){ r, sizeof r }, 1, NULL, 0);
	}
	if (h->msgh_id != SLS_MSG_GetDisplaySystemState) return -2;
	if (!simple_ok(h, len, 0x28)) return reply_simple(c->fd, h, -304);
	uint8_t blob[4096];
	size_t n = sls_display_state(blob, sizeof blob, wsd_screen_w, wsd_screen_h);
	uint8_t m[0x38]; memset(m, 0, sizeof m);
	fill_reply_header((mach_msg_header_t *)m, h, sizeof m, 1);
	wr32(m, 0x18, 1); m[0x24] = 1; m[0x25] = 1; m[0x27] = 1; wr32(m, 0x28, (uint32_t)n); memcpy(m + 0x2c, &WS_NDR, 8); wr32(m, 0x34, (uint32_t)n);
	struct iovec v[2] = { { m, sizeof m }, { blob, n } };
	return ws_ipc_send(c->fd, v, 2, NULL, 0);
}
