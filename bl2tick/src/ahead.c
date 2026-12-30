/* ---- the main thread may be two frames ahead of the render thread (switch files "ahead" / "aheadcycle", 2026-12-25) ----
 * At the end of every frame the main thread waits until the render thread is done with the frame before (UE3's FFrameEndSync, 0x81C15330:
 * a pair of events; bOneFrameThreadLag). When frames vary in length this costs time although the main thread is the longer one on average:
 * about 2 ms per frame in sess146, 3.4 in slow stretches.
 * Here: three events instead of two, given to the game's own function as a pair per call: trigger the event of frame k, wait for frame k-2
 * ("ahead") or k-1 (as the game does it). Only while the player ticks and the world clock runs; in menus, pauses and loads the game's
 * own pair is used, untouched. On every change between the two the main thread once waits for everything.
 * Right after this wait the game frees the objects it queued for clean-up one frame earlier (list taken with 0x811039E8). The first build
 * (2A36779C) kept those lists one frame longer, also in menus, and crashed at the load of the main menu (sess152). Now they are freed at
 * the game's own time: in a frame with such a list the wait is the game's own (k-1).
 * "aheadcycle": AH_PHASE_US on, the same time off. ahead.bin: one row per frame, also with the time the render thread finished it. */
#define AH_SYNC       0x00C15330u       /* void (EventPair *, int one_frame_lag) */
#define AH_CLEANUP    0x001039E8u       /* void *(void): takes the list of objects to clean up */
#define AH_MAKE       0x00C152F4u       /* EventPair *(EventPair *): makes two events, triggers the first */
#define AH_PHASE_US   6000000u
#define AH_ROWS       1024u
typedef struct AhEvent AhEvent;
typedef struct { void *ev[2]; int index; } AhPair;
struct AhEvent { const void *const *vt; void *real; int set; volatile SceUInt32 row; };
typedef struct { SceUInt32 end_us, wait_us, done_us, flags; } AhRow;     /* flags: 1 ahead, 2 live, 4 follows the row before, 8 objects to clean up, rest = frame number */

static int g_ahead, g_ah_cycle, g_ah_state;      /* g_ah_state: 0 = events not made yet, 1 = in use, -1 = left to the game */
static tai_hook_ref_t g_ref_ah_sync, g_ref_ah_clean;
static SceUID g_hook_ah_sync = -1, g_hook_ah_clean = -1, g_fd_ah = -1;
static AhEvent g_ah_ev[3];
static AhRow g_ah_rows[AH_ROWS];
static volatile SceUInt32 g_ah_n;
static SceUInt32 g_ah_written, g_ah_lost;
static int g_ah_k, g_ah_ring;                    /* g_ah_ring: 1 = our three events are in use */
static void *g_ah_list, *g_ah_list_old;          /* taken in this frame / one frame earlier, freed after this wait */
static SceUInt32 g_ah_changes, g_ah_cleans;
static SceUInt32 g_ah_frames[2], g_ah_wait[2], g_ah_time[2], g_ah_long[2], g_ah_last;

#define AH_CALL(e, i, type) ((type)(*(void *const *const *)(e)->real)[i])

/* the game calls these through the function table: trigger on the render thread, reset and wait on the main thread */
static void ah_trigger(AhEvent *e) {
	g_ah_rows[e->row % AH_ROWS].done_us = sceKernelGetProcessTimeLow();
	AH_CALL(e, 3, void (*)(void *))(e->real);
}
static void ah_reset(AhEvent *e) {
	AH_CALL(e, 4, void (*)(void *))(e->real);
}
static int ah_wait(AhEvent *e, int ms) {
	return AH_CALL(e, 6, int (*)(void *, int))(e->real, ms);
}
static int ah_unused(void) {
	return 0;
}
static const void *const g_ah_vt[7] = { ah_unused, ah_unused, ah_unused, ah_trigger, ah_reset, ah_unused, ah_wait };

static int ah_make(void) {
	void *(*make)(AhPair *) = (void *(*)(AhPair *))((SceUInt32)(g_seg0 + AH_MAKE) | 1);
	AhPair a = { { 0, 0 }, 0 }, b = { { 0, 0 }, 0 };
	make(&a);
	make(&b);
	if (!a.ev[0] || !a.ev[1] || !b.ev[0])
		return 0;
	void *const real[3] = { a.ev[1], a.ev[0], b.ev[0] };     /* some are triggered already: reset or let pass before use */
	for (int i = 0; i < 3; i++) {
		g_ah_ev[i].vt = g_ah_vt;
		g_ah_ev[i].real = real[i];
		g_ah_ev[i].set = 0;
		g_ah_ev[i].row = AH_ROWS - 1;
	}
	return 1;
}

static void hook_ah_sync(AhPair *pair, int lag) {
	SceUInt32 now = sceKernelGetProcessTimeLow();
	int live = lag && g_hp_live && now - g_fill_stamp < 200000u;
	if (live && !g_ah_state)
		g_ah_state = ah_make() ? 1 : -1;
	if (!live || g_ah_state < 0) {
		if (g_ah_ring) {                /* leaving: wait for this frame too, then nothing of ours is under way */
			g_ah_ring = 0;
			g_ah_changes++;
			lag = 0;
		}
		TAI_CONTINUE(void, g_ref_ah_sync, pair, lag);
		return;
	}
	if (!g_ah_ring) {                   /* entering: the same */
		g_ah_ring = 1;
		g_ah_changes++;
		g_ah_last = now - 2000000u;
		TAI_CONTINUE(void, g_ref_ah_sync, pair, 0);
		for (int i = 0; i < 3; i++)
			g_ah_ev[i].set = 0;
		return;
	}
	SceUInt32 n = g_ah_n;
	int want = !g_ah_cycle || ((now / AH_PHASE_US) & 1), two = want && !g_ah_list_old;
	int k = g_ah_k, other = (k + (two ? 1 : 2)) % 3;
	AhPair t = { { &g_ah_ev[k], &g_ah_ev[other] }, 0 };
	AhRow *w = &g_ah_rows[n % AH_ROWS];
	w->end_us = now;
	w->done_us = 0;
	w->flags = (want ? 1u : 0u) | 2u | (now - g_ah_last < 1000000u ? 4u : 0u) | (g_ah_list_old ? 8u : 0u) | (n << 4);
	if (g_ah_list_old)
		g_ah_cleans++;
	g_ah_ev[k].row = n;
	if (!g_ah_ev[other].set)            /* that frame was waited for already: let the wait pass */
		AH_CALL(&g_ah_ev[other], 3, void (*)(void *))(g_ah_ev[other].real);
	g_ah_ev[k].set = 1;
	TAI_CONTINUE(void, g_ref_ah_sync, &t, 1);
	g_ah_ev[other].set = 0;
	w->wait_us = sceKernelGetProcessTimeLow() - now;
	SceUInt32 f = now - g_ah_last;
	if (f < 1000000u) {
		g_ah_frames[want]++;
		g_ah_time[want] += f;
		g_ah_wait[want] += w->wait_us;
		if (f > 33400u)
			g_ah_long[want]++;
	}
	g_ah_last = now;
	g_ah_k = (k + 1) % 3;
	__atomic_store_n(&g_ah_n, n + 1, __ATOMIC_RELEASE);
}

/* only looks: the list goes on to the game at its usual time */
static void *hook_ah_clean(void) {
	g_ah_list_old = g_ah_list;
	g_ah_list = TAI_CONTINUE(void *, g_ref_ah_clean);
	return g_ah_list;
}

/* worker thread, once a second */
static void ahead_write(SceUInt32 ticks) {
	SceUInt32 n = __atomic_load_n(&g_ah_n, __ATOMIC_ACQUIRE);
	SceUInt32 to = n > 8 ? n - 8 : 0;   /* the render thread may still be busy with the last ones */
	if (to - g_ah_written > AH_ROWS - 64) {
		g_ah_lost += to - g_ah_written - (AH_ROWS - 64);
		g_ah_written = to - (AH_ROWS - 64);
	}
	while (g_fd_ah >= 0 && g_ah_written < to) {
		SceUInt32 at = g_ah_written % AH_ROWS, len = to - g_ah_written;
		if (len > AH_ROWS - at)
			len = AH_ROWS - at;
		sceIoWrite(g_fd_ah, &g_ah_rows[at], len * sizeof(AhRow));
		g_ah_written += len;
	}
	if (ticks % 15)
		return;
	for (int p = 0; p < 2; p++) {
		SceUInt32 v[4] = { g_ah_frames[p], g_ah_time[p], g_ah_wait[p], g_ah_long[p] };
		sl_line(p ? "ahead 2" : "ahead 1", " frames, us, us waiting at the end of the frame, frames over 33.4 ms", v, 4);
	}
	SceUInt32 s[5] = { (SceUInt32)g_ah_state, n, g_ah_lost, g_ah_cleans, g_ah_changes };
	sl_line("ahead", " state, frames in all, rows lost, frames with objects to clean up, changes between the game's way and ours", s, 5);
}

static void ahead_init(SceUID modid) {
	/* without the movw / movt pairs, which hold addresses */
	static const unsigned char sync0[4] = { 0xf0, 0xb5, 0x89, 0xb0 }, sync1[14] = { 0x3a, 0x68, 0x08, 0x92, 0x04, 0x1c, 0xa0, 0x68, 0x0d, 0x1c, 0x54, 0xf8, 0x20, 0x00 };
	static const unsigned char clean[10] = { 0x01, 0x68, 0x00, 0x22, 0x02, 0x60, 0x08, 0x1c, 0x70, 0x47 };
	static const unsigned char make0[2] = { 0x70, 0xb5 }, make1[14] = { 0x05, 0x1c, 0x20, 0x68, 0x00, 0x21, 0x02, 0x68, 0x53, 0x68, 0x00, 0x22, 0x98, 0x47 };
	SceIoStat st;
	if (!TESTS)
		return;
	SW(g_ah_cycle, sceIoGetstat(OUT_DIR "/aheadcycle", &st) >= 0);
	SW(g_ahead, g_ah_cycle || sceIoGetstat(OUT_DIR "/ahead", &st) >= 0);
	if (!g_ahead || !g_seg0)
		return;
	if (sceClibMemcmp(g_seg0 + AH_SYNC, sync0, 4) || sceClibMemcmp(g_seg0 + AH_SYNC + 12, sync1, 14) ||
	    sceClibMemcmp(g_seg0 + AH_CLEANUP + 8, clean, 10) || sceClibMemcmp(g_seg0 + AH_MAKE, make0, 2) ||
	    sceClibMemcmp(g_seg0 + AH_MAKE + 10, make1, 14)) {
		log_line("ahead: OFF, code differs", 0);
		g_ahead = 0;
		return;
	}
	/* the list first: without it a frame with objects to clean up would not be noticed */
	g_hook_ah_clean = taiHookFunctionOffset(&g_ref_ah_clean, modid, 0, AH_CLEANUP, 1, hook_ah_clean);
	log_line("ahead: hook on the clean-up list", (SceUInt32)g_hook_ah_clean);
	if (g_hook_ah_clean >= 0)
		g_hook_ah_sync = taiHookFunctionOffset(&g_ref_ah_sync, modid, 0, AH_SYNC, 1, hook_ah_sync);
	log_line("ahead: hook on the frame end", (SceUInt32)g_hook_ah_sync);
	g_ahead = g_hook_ah_sync >= 0;
	if (g_ahead && g_ah_cycle)
		g_fd_ah = sceIoOpen(OUT_DIR "/ahead.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	log_line(g_ah_cycle ? "ahead: ON, 6 s on / 6 s off" : "ahead: ON", (SceUInt32)g_ahead);
}