/* ---- a second core reads ahead (switch file "coreassist", test "coreassistcycle": 4 s phases, odd = on) ----
 * In fights the three cores are 70-78% busy (threads.csv of sess120/121) while the main thread is the limit, and the group 0
 * walk spends much of its time waiting for memory. A helper thread walks a copy of the level actor lists up to AS_WINDOW
 * entries ahead of the main thread and only READS the lines the walk and the ticks need, so they are in the shared L2 cache.
 * It never writes game memory. It runs only during the walk: objects are freed by the garbage collection, which is not run
 * inside it, and the walk's end waits until the helper has let go (as_end). A component array the main thread replaces
 * meanwhile is noticed by reading the header again. */
#define AS_MAX     6144
#define AS_WINDOW  192
#define AS_NEAR    6
static int g_assist, g_assist_cycle, g_as_now;
static unsigned char *g_as_list[AS_MAX];
static int g_as_base[64], g_as_levels;
static volatile int g_as_n, g_as_pos, g_as_stop = 1, g_as_busy, g_as_waiting;
static SceUID g_as_sema = -1, g_as_thread = -1;
static volatile SceUInt32 g_as_read, g_as_jump, g_as_comps, g_as_run_us, g_as_sink;
static SceUInt32 g_as_wait_us, g_as_wait_max;
static volatile SceUInt32 g_as_gen;
/* one row per 4 s block, written by the main thread, logged by the worker: phase, frames, ms-free sums in us (walk, frame
 * time, main thread run time, helper run time), longest frame, entries, read, too late, components */
#define AS_ROWS 16
#define AS_COLS 9
#define BT_CUC_US 8000000u               /* "cucskelcycle": phases of 8 s (an actor needs 63 frames to count as quiet) */
static SceUInt32 g_as_row[AS_ROWS][AS_COLS];
static volatile SceUInt32 g_as_rows, g_as_rows_done;
static void sl_line(const char *head, const char *name, const SceUInt32 *v, int n);

#define AS_DMB() __sync_synchronize()
#define AS_READ(p) (*(const volatile SceUInt32 *)(p))
#define AS_OK(p) ((SceUInt32)(p) >= (SceUInt32)g_seg1 && (SceUInt32)(p) < 0x90000000u && !((SceUInt32)(p) & 3u))

static SceUInt32 as_touch(const unsigned char *a) {
	SceUInt32 x = AS_READ(a);
	SceUInt32 bc = AS_READ(a + 0xBC);
	if ((bc & 0x10) || (AS_READ(a + 0xC) & 0x20000000u))
		return x;
	x += AS_READ(a + 0x40) + AS_READ(a + 0x64) + AS_READ(a + 0xC4) + AS_READ(a + 0xE4) + AS_READ(a + 0x108) + AS_READ(a + 0x17C);
	int n = (int)AS_READ(a + 0x5C);
	const unsigned char *d = (const unsigned char *)AS_READ(a + 0x58);
	if (n <= 0 || n > 64 || !AS_OK(d))
		return x;
	for (int i = 0; i < n && !g_as_stop; i++) {
		const unsigned char *c = (const unsigned char *)AS_READ(d + i * 4);
		AS_DMB();
		if (AS_READ(a + 0x58) != (SceUInt32)d || (int)AS_READ(a + 0x5C) != n)
			break;
		if (!AS_OK(c))
			continue;
		SceUInt32 f = AS_READ(c + 0x58);
		g_as_comps++;
		if (!(f & 8))
			continue;
		x += AS_READ(c);
		/* a small component may end before +0x220: stay in the 4 KB page of its flags word, which is certainly mapped */
		for (int o = 0x60; o <= 0x220 && !((((SceUInt32)c + o) ^ ((SceUInt32)c + 0x58)) & ~0xFFFu); o += 0x20)
			x += AS_READ(c + o);
	}
	return x;
}

static int as_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	int i = 0;
	SceUInt32 gen = 0;
	for (;;) {
		g_as_waiting = i < g_as_n;
		AS_DMB();
		if (g_as_stop || (gen == g_as_gen && (i >= g_as_n || i > g_as_pos + AS_WINDOW))) {
			SceUInt32 to = 100000;
			sceKernelWaitSema(g_as_sema, 1, &to);
		}
		g_as_waiting = 0;
		g_as_busy = 1;
		AS_DMB();
		if (g_as_stop) {
			g_as_busy = 0;
			continue;
		}
		SceUInt32 t0 = sceKernelGetProcessTimeLow(), x = 0;
		if (gen != g_as_gen) {                   /* a new walk has begun */
			gen = g_as_gen;
			i = 0;
		}
		while (!g_as_stop) {
			int pos = g_as_pos;
			if (i < pos + AS_NEAR) {
				g_as_jump += (SceUInt32)(pos + AS_NEAR - i);
				i = pos + AS_NEAR;
			}
			if (i >= g_as_n || i > pos + AS_WINDOW)
				break;
			const unsigned char *a = g_as_list[i++];
			if (AS_OK(a)) {
				x += as_touch(a);
				g_as_read++;
			}
		}
		g_as_sink += x;
		AS_DMB();
		g_as_busy = 0;
		g_as_run_us += sceKernelGetProcessTimeLow() - t0;
	}
	return 0;
}

/* start of the walk, main thread: the helper is idle here (as_end waited for it) */
static void as_begin(const unsigned char *gw) {
	int n = 0, levels = S32(gw, 0x4C);
	g_as_levels = 0;
	if (levels <= 0 || levels > 64)
		return;
	for (int li = 0; li < levels; li++) {
		const unsigned char *lvl = (*(unsigned char *const *const *)(gw + 0x48))[li];
		g_as_base[li] = n;
		if (!lvl || (S32(lvl, 0x340) != 0 && S32(g_seg1, FDL_TICKALL_SEG1) == 0))
			continue;
		int k = S32(lvl, 0x2B0);
		void *const *d = *(void *const *const *)(lvl + 0x2AC);
		if (k <= 0 || !d)
			continue;
		if (k > AS_MAX - n)
			k = AS_MAX - n;
		sceClibMemcpy(&g_as_list[n], d, (SceSize)k * 4);
		n += k;
	}
	g_as_levels = levels;
	g_as_n = n;
	g_as_pos = 0;
	g_as_gen++;
	AS_DMB();
	g_as_stop = 0;
	AS_DMB();
	sceKernelSignalSema(g_as_sema, 1);
}

static inline void as_step(int li, int ai) {
	if (li >= g_as_levels)
		return;
	int pos = g_as_base[li] + ai;
	g_as_pos = pos;
	if ((pos & 31) == 0) {
		AS_DMB();
		if (g_as_waiting) {
			g_as_waiting = 0;
			sceKernelSignalSema(g_as_sema, 1);
		}
	}
}

static void as_end(void) {
	g_as_stop = 1;
	AS_DMB();
	if (g_as_busy) {
		SceUInt32 t0 = sceKernelGetProcessTimeLow();
		while (g_as_busy)
			sceKernelDelayThread(20);
		SceUInt32 us = sceKernelGetProcessTimeLow() - t0;
		g_as_wait_us += us;
		if (us > g_as_wait_max)
			g_as_wait_max = us;
	}
	g_as_n = 0;
}

static SceUInt32 as_run_clocks(SceUID t) {
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	return t > 0 && sceKernelGetThreadInfo(t, &info) >= 0 ? (SceUInt32)info.runClocks : 0;
}

/* main thread, before and after the walk. A block counts only if the game ran unpaused in all of its frames. */
static SceUInt32 g_as_b[AS_COLS], g_as_last, g_as_b_id, g_as_b_t0, g_as_b_main, g_as_b_help, g_as_b_read, g_as_b_skip;
static int g_as_b_ok;
static SceUInt32 g_cf_hits;              /* main.c: updates left out by "cucfast" */
static SceUInt32 g_as_b_part, g_as_b_gun, g_as_b_inert;
static void as_frame(SceUInt32 now) {
	SceUInt32 id = now / (g_cucskel_cycle ? BT_CUC_US : g_restcycle ? RS_CYCLE_US : 4000000u);
	g_as_now = g_assist && (!g_assist_cycle || (id & 1));
	if (!g_hp_live)
		g_as_b_ok = 0;
	if (id == g_as_b_id && g_as_b[1]) {
		SceUInt32 dt = now - g_as_last;
		if (dt > g_as_b[6])
			g_as_b[6] = dt;
	}
	g_as_last = now;
	if (id != g_as_b_id) {
		SceUInt32 run = as_run_clocks(sceKernelGetThreadId()), help = g_as_run_us;
		if (g_as_b_ok && g_as_b[1] > 20 && g_as_rows - g_as_rows_done < AS_ROWS) {
			SceUInt32 *r = g_as_row[g_as_rows % AS_ROWS];
			g_as_b[3] = now - g_as_b_t0;
			g_as_b[4] = run - g_as_b_main;
			g_as_b[5] = help - g_as_b_help;
			g_as_b[7] = g_cuc_skipped - g_as_b_skip;
			g_as_b[8] = g_as_read - g_as_b_read;
			if (g_restcycle) {              /* effects and guns left out instead of helper us and entries read */
				g_as_b[5] = g_rs_part_skip - g_as_b_part;
				g_as_b[8] = g_rs_gun_skip - g_as_b_gun;
			}
			if (g_inert_cycle)              /* Ticks that had nothing to do (counted only while on) */
				g_as_b[8] = g_in_done - g_as_b_inert;
			if (g_rl_cycle) {               /* updates left out by the compact list; actors left out by walkrest */
				g_as_b[5] = g_cf_hits - g_as_b_part;
				g_as_b[8] = g_wr_left - g_as_b_gun;
			}
			for (int i = 0; i < AS_COLS; i++)
				r[i] = g_as_b[i];
			AS_DMB();
			g_as_rows++;
		}
		for (int i = 0; i < AS_COLS; i++)
			g_as_b[i] = 0;
		g_as_b[0] = g_rl_cycle ? id & 3 : g_cucskel_cycle ? id & 1 : g_restcycle || g_inert_cycle ? id & 1 : (SceUInt32)g_as_now;
		g_as_b_part = g_rl_cycle ? g_cf_hits : g_rs_part_skip;
		g_as_b_gun = g_rl_cycle ? g_wr_left : g_rs_gun_skip;
		g_as_b_inert = g_in_done;
		g_as_b_id = id;
		g_as_b_t0 = now;
		g_as_b_main = run;
		g_as_b_help = help;
		g_as_b_read = g_as_read;
		g_as_b_skip = g_cuc_skipped;
		g_as_b_ok = g_hp_live;
	}
	g_as_b[1]++;
}

static void as_log(SceUInt32 ticks) {
	while (g_as_rows_done != g_as_rows) {
		/* on, frames, us: walk, time, main thread run, helper run, longest frame; component updates skipped, entries read */
		sl_line("blocktest", "",
		        g_as_row[g_as_rows_done % AS_ROWS], AS_COLS);
		g_as_rows_done++;
	}
	if (g_assist && ticks % 60 == 0) {
		log_line("coreassist: us the walk's end waited", g_as_wait_us);
		log_line("coreassist: longest wait", g_as_wait_max);
	}
}

static void as_init(void) {
	SceIoStat st;
	if (!TESTS)
		return;
	SW(g_assist_cycle, sceIoGetstat(OUT_DIR "/coreassistcycle", &st) >= 0);
	if (!g_fdl_fast || (!g_assist_cycle && sceIoGetstat(OUT_DIR "/coreassist", &st) < 0))
		return;
	g_as_sema = sceKernelCreateSema("bl2tick_assist", 0, 0, 1, NULL);
	/* below bl2prof's gxmq helper (0xA0), which feeds the render thread and may want the same free core */
	g_as_thread = g_as_sema >= 0 ? sceKernelCreateThread("bl2tick_assist", as_thread, 0xA4, 0x1000, 0, 0, NULL) : -1;
	log_line("coreassist: thread", (SceUInt32)g_as_thread);
	log_line("coreassistcycle", (SceUInt32)g_assist_cycle);
	if (g_as_thread >= 0 && sceKernelStartThread(g_as_thread, 0, NULL) >= 0)
		g_assist = 1;
}
