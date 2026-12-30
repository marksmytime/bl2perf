/* ---- what the main and the render thread wait for (switch file "slowcalls", a measurement) ----
 * Times the game's own system calls that can block or are slow in themselves, on these two threads only: how often, how
 * long, how much of it in frames of 45-250 ms, and for calls of 2 ms or more where in the game they come from. Every 5 s
 * the log also gets the run time of both threads, so that a slow stretch shows which of them is the limit.
 * The cost of the hooks on locks is not known; do not use a run with them as a baseline.
 * sceKernelLockLwMutex is tried without waiting first; only a lock somebody else holds is timed. */
#define SL_LONG_US   45000u
#define SL_SITE_US   2000u
#define SL_SITES     48
enum { SL_ALLOC, SL_FREE, SL_MAP, SL_UNMAP, SL_NOTIFY, SL_TRANSFER, SL_FINISH, SL_QUEUE, SL_SEMA, SL_COND, SL_FLAG, SL_LWCOND,
       SL_MUTEX, SL_LWMUTEX, SL_DELAY, SL_READ, SL_OPEN, SL_N };
static const char *const sl_name[SL_N] = { "alloc block", "free block", "gpu map", "gpu unmap", "gpu notification wait", "gpu transfer finish",
	"gpu finish", "display queue", "semaphore", "condition", "event flag", "light condition", "mutex", "light mutex held by another",
	"delay", "file read", "file open" };
static const SceUInt32 sl_nid[SL_N] = { 0xB9D5EBDEu, 0xA91E15EEu, 0xC61E34FCu, 0x828C68E8u, 0x9F448E79u, 0x45229C39u,
	0x0733D8AEu, 0xEC5C26B5u, 0x0C7B834Bu, 0xC88D44ADu, 0x83C0E2AFu, 0xE1878282u, 0x1D8D7945u, 0x46E7BE7Bu, 0x4B675D05u, 0xFDB32293u,
	0x6C60AC61u };
static SceUID g_hook_sl[SL_N];
static tai_hook_ref_t g_ref_sl[SL_N];
static struct { SceUInt32 calls, us, frame_us, long_us, most; } g_sl[SL_N][2];     /* [main, render] */
static struct { SceUInt32 from, fn, who, calls, us; } g_sl_site[SL_SITES];
static int g_slowcalls, g_load5s, g_sl_lock;
static SceUInt32 g_sl_last, g_sl_frames, g_sl_long, g_sl_long_us, g_sl_sites_full;
static SceUInt32 g_sl_w_frames, g_sl_w_most;
static SceUInt64 g_sl_run[2];

static int sl_who(void) {
	SceUID t = sceKernelGetThreadId();
	return t == g_main_tid ? 0 : t == g_render_tid ? 1 : -1;
}

static void sl_done(int fn, int who, SceUInt32 t0, const void *from) {
	SceUInt32 us = (SceUInt32)sceKernelGetProcessTimeWide() - t0;
	g_sl[fn][who].calls++;
	g_sl[fn][who].us += us;
	g_sl[fn][who].frame_us += us;
	if (us > g_sl[fn][who].most)
		g_sl[fn][who].most = us;
	if (us < SL_SITE_US || __atomic_exchange_n(&g_sl_lock, 1, __ATOMIC_ACQUIRE))
		return;
	int i = 0;
	for (; i < SL_SITES && g_sl_site[i].calls; i++)
		if (g_sl_site[i].from == (SceUInt32)from && g_sl_site[i].fn == (SceUInt32)fn && g_sl_site[i].who == (SceUInt32)who)
			break;
	if (i < SL_SITES) {
		g_sl_site[i].from = (SceUInt32)from;
		g_sl_site[i].fn = (SceUInt32)fn;
		g_sl_site[i].who = (SceUInt32)who;
		g_sl_site[i].us += us;
		g_sl_site[i].calls++;
	} else {
		g_sl_sites_full++;
	}
	__atomic_store_n(&g_sl_lock, 0, __ATOMIC_RELEASE);
}

#define SL_HOOK(name, id, params, ...)                                            \
	static int name params {                                                  \
		int who = sl_who();                                               \
		if (who < 0)                                                      \
			return TAI_CONTINUE(int, g_ref_sl[id], ##__VA_ARGS__);    \
		SceUInt32 t0 = (SceUInt32)sceKernelGetProcessTimeWide();          \
		int r = TAI_CONTINUE(int, g_ref_sl[id], ##__VA_ARGS__);           \
		sl_done(id, who, t0, __builtin_return_address(0));                \
		return r;                                                         \
	}
SL_HOOK(sl_alloc, SL_ALLOC, (const char *a, SceUInt32 b, SceUInt32 c, void *d), a, b, c, d)
SL_HOOK(sl_free, SL_FREE, (SceUID a), a)
SL_HOOK(sl_map, SL_MAP, (void *a, SceUInt32 b, SceUInt32 c), a, b, c)
SL_HOOK(sl_unmap, SL_UNMAP, (void *a), a)
SL_HOOK(sl_notify, SL_NOTIFY, (void *a), a)
SL_HOOK(sl_finish, SL_FINISH, (void *a), a)
SL_HOOK(sl_queue, SL_QUEUE, (void *a, void *b, const void *c), a, b, c)
SL_HOOK(sl_sema, SL_SEMA, (SceUID a, int b, SceUInt32 *c), a, b, c)
SL_HOOK(sl_cond, SL_COND, (SceUID a, SceUInt32 *b), a, b)
SL_HOOK(sl_flag, SL_FLAG, (SceUID a, SceUInt32 b, SceUInt32 c, SceUInt32 *d, SceUInt32 *e), a, b, c, d, e)
SL_HOOK(sl_lwcond, SL_LWCOND, (void *a, SceUInt32 *b), a, b)
SL_HOOK(sl_mutex, SL_MUTEX, (SceUID a, int b, SceUInt32 *c), a, b, c)
SL_HOOK(sl_delay, SL_DELAY, (SceUInt32 a), a)
SL_HOOK(sl_read, SL_READ, (SceUID a, void *b, SceUInt32 c), a, b, c)
SL_HOOK(sl_open, SL_OPEN, (const char *a, int b, int c), a, b, c)
/* no arguments: written out */
typedef int (*SlVoidFn)(void);
static int sl_transfer(void) {
	int who = sl_who();
	SceUInt32 t0 = who < 0 ? 0 : (SceUInt32)sceKernelGetProcessTimeWide();
	int r = CHAIN_FN(SlVoidFn, g_ref_sl[SL_TRANSFER])();
	if (who >= 0)
		sl_done(SL_TRANSFER, who, t0, __builtin_return_address(0));
	return r;
}
static int sl_lwmutex(SceKernelLwMutexWork *a, int b, SceUInt32 *c) {
	int who = sl_who();
	if (who < 0)
		return TAI_CONTINUE(int, g_ref_sl[SL_LWMUTEX], a, b, c);
	if (sceKernelTryLockLwMutex(a, b) >= 0)
		return 0;
	SceUInt32 t0 = (SceUInt32)sceKernelGetProcessTimeWide();
	int r = TAI_CONTINUE(int, g_ref_sl[SL_LWMUTEX], a, b, c);
	sl_done(SL_LWMUTEX, who, t0, __builtin_return_address(0));
	return r;
}

/* main thread, once a frame */
static void slow_frame(SceUInt32 now) {
	SceUInt32 dt = now - g_sl_last;
	g_sl_last = now;
	if (!g_slowcalls && !g_load5s)
		return;
	int slow = dt >= SL_LONG_US && dt < 250000u;
	g_sl_frames++;
	g_sl_w_frames++;
	if (dt > g_sl_w_most)
		g_sl_w_most = dt;
	if (slow) {
		g_sl_long++;
		g_sl_long_us += dt;
	}
	if (!g_slowcalls)
		return;
	for (int i = 0; i < SL_N; i++)
		for (int w = 0; w < 2; w++) {
			if (slow)
				g_sl[i][w].long_us += g_sl[i][w].frame_us;
			g_sl[i][w].frame_us = 0;
		}
}

static void frame_tick(void) {
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
	bonefix_frame();
	slow_frame(now);
}

static void slow_init(void) {
	static const void *const fn[SL_N] = { sl_alloc, sl_free, sl_map, sl_unmap, sl_notify, sl_transfer, sl_finish, sl_queue, sl_sema, sl_cond,
		sl_flag, sl_lwcond, sl_mutex, sl_lwmutex, sl_delay, sl_read, sl_open };
	SceIoStat st;
	SW(g_load5s, sceIoGetstat(OUT_DIR "/load5s", &st) >= 0);     /* run time of both threads per 5 s, without any hook */
	log_line("load5s", (SceUInt32)g_load5s);
	log_line("bisect: start", (SceUInt32)g_bis_start);
	if (sceIoGetstat(OUT_DIR "/slowcalls", &st) < 0)
		return;
	int ok = 0;
	for (int i = 0; i < SL_N; i++) {
		g_hook_sl[i] = taiHookFunctionImport(&g_ref_sl[i], TAI_MAIN_MODULE, TAI_ANY_LIBRARY, sl_nid[i], fn[i]);
		if (g_hook_sl[i] >= 0)
			ok++;
		else
			log_line(sl_name[i], (SceUInt32)g_hook_sl[i]);
	}
	g_slowcalls = 1;
	log_line("slowcalls: hooks set (of 17)", (SceUInt32)ok);
}

static void sl_line(const char *head, const char *name, const SceUInt32 *v, int n) {
	char buf[192];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	out_ch(&o, ' ');
	out_str(&o, head);
	out_str(&o, name);
	for (int i = 0; i < n; i++) {
		out_ch(&o, i ? ' ' : ':');
		if (!i)
			out_ch(&o, ' ');
		out_u64(&o, v[i]);
	}
	out_ch(&o, '\n');
	if (g_fd_log >= 0)
		sceIoWrite(g_fd_log, buf, o.len);
}

/* worker thread, once a second */
static void slow_write(SceUInt32 ticks) {
	if (ticks % 5 == 0) {
		SceUInt32 v[4] = { g_sl_w_frames, g_sl_w_most, 0, 0 };
		g_sl_w_frames = g_sl_w_most = 0;
		for (int w = 0; w < 2; w++) {
			SceUID t = w ? g_render_tid : g_main_tid;
			SceKernelThreadInfo info;
			sceClibMemset(&info, 0, sizeof(info));
			info.size = sizeof(info);
			if (t > 0 && sceKernelGetThreadInfo(t, &info) >= 0) {
				v[2 + w] = (SceUInt32)(info.runClocks - g_sl_run[w]);
				g_sl_run[w] = info.runClocks;
			}
		}
		sl_line("load5s", " frames, longest us, main run us, render run us", v, 4);
	}
	if (ticks % 60 != 0 || !g_slowcalls)
		return;
	SceUInt32 f[3] = { g_sl_frames, g_sl_long, g_sl_long_us };
	sl_line("slowcalls", " frames, long frames, us in long frames", f, 3);
	for (int i = 0; i < SL_N; i++)
		for (int w = 0; w < 2; w++)
			if (g_sl[i][w].calls) {
				SceUInt32 v[4] = { g_sl[i][w].calls, g_sl[i][w].us, g_sl[i][w].long_us, g_sl[i][w].most };
				sl_line(w ? "slowcalls render calls, us, us in long frames, longest; " : "slowcalls main calls, us, us in long frames, longest; ",
				        sl_name[i], v, 4);
			}
	for (int i = 0; i < SL_SITES && g_sl_site[i].calls; i++) {
		SceUInt32 v[3] = { g_sl_site[i].from - (SceUInt32)g_seg0, g_sl_site[i].calls, g_sl_site[i].us };
		sl_line(g_sl_site[i].who ? "slowcalls render site, calls of 2 ms, us; " : "slowcalls main site, calls of 2 ms, us; ", sl_name[g_sl_site[i].fn], v, 3);
	}
	if (g_sl_sites_full)
		log_line("slowcalls: sites left out", g_sl_sites_full);
}
