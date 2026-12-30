/*
 * Draw calls issued by a helper thread (2026-12-25, switch files "gxmq" and "gxmqcycle"; needs "hudfast").
 *
 * In fights 66-90% of one processor core is idle while the main and the render thread are both full
 * (re/hot-code.md). About 2 ms of the render thread's frame is spent inside GXM's draw and state calls. Here
 * the render thread only writes those calls into a queue, and a helper thread makes them, in the same order.
 *
 * Queued: the state setters, the default uniform buffers and sceGxmDraw, only between a BeginScene and its
 * EndScene. Every other hooked GXM call, every marker of the HUD replay and the end of the frame first empty
 * the queue (gq_sync), so nothing overtakes anything and only one thread at a time uses the context.
 * The render thread never depends on the helper: if the helper is not working when the queue has to be empty,
 * the render thread takes the rest over itself (g_gq_busy says who is issuing).
 *
 * Uniform buffers: sceGxmReserve*DefaultUniformBuffer has to answer at once, so the memory comes from a block
 * of our own (4 slots, one per frame, as in hudrec.c) and is bound with sceGxmSet*DefaultUniformBuffer. The
 * size is the library's; before the queue is used at all, GQ_NEED shader values are checked to lie inside it.
 *
 * The end of the frame (second version, "late"): once the HUD has been drawn, the replay of its recording (hudrec.c), the
 * EndScene and sceGxmDisplayQueueAddEntry go through the queue as well, and the render thread goes on with the next
 * frame; its first BeginScene empties the queue. The game itself waits only for the frame before (0x814A5E12), and
 * hands the display callback 4 bytes (0x814AA77E), which are copied. Not while frame generation is on.
 * g_gq_in stays 1 as long as the queue may hold something, so everything else keeps its order.
 *
 * "gxmqcycle": 2 s phases on the process clock, 0 = off, 1 = queue, 2 = queue + late; one log line per phase.
 * "gxmq": queue + late always.
 * Included from main.c before hudfast.c.
 */

#define GQ_N        32768u              /* words, power of 2; about 9,000 per frame */
#define GQ_LONG     8u                  /* no command is longer; it may run over the ring's end by that much */
#define GQ_WAKE     144u                /* wake the helper when this many are waiting (about 7 draws) */
#define GQ_SLOTS    4
#define GQ_SLOT     (1024u * 1024u)     /* uniform data per frame */
#define GQ_NEED     5000u
#define GQ_PHASE_US 2000000u
#define GQ_SIZES    512u
#define GQ_SUBMIT   73                  /* kinds after g_cimp and the viewport; also its slot in g_go */
#define GQ_REPLAY   74

extern void *g_go[80];                  /* hudfast.c: the next function of each hook chain */
static int fg_quiet(void);              /* framegen.c: nothing of it is going on */

/* a command: place in g_cimp | index << 8 | words << 24, then its values. The counters below count words. */
static SceUInt32 g_gq[GQ_N + GQ_LONG] __attribute__((aligned(32)));
static SceUInt32 g_gq_w __attribute__((aligned(64)));   /* render thread: next word to write */
static SceUInt32 g_gq_rseen;
static SceUInt32 g_gq_pub __attribute__((aligned(64))); /* commands before this one may be issued */
static SceUInt32 g_gq_rd __attribute__((aligned(64)));  /* commands before this one have been issued */
static SceUInt32 g_gq_busy __attribute__((aligned(64)));
static volatile int g_gq_sleep;

static int g_gqon, g_gq_cycle, g_gq_want, g_gq_late_on;
static int g_gq_hud;                    /* render thread: the HUD of this frame is done, what follows is its end */
static SceUInt32 g_gq_n_replay, g_gq_n_end, g_gq_n_submit;
static SceGxmContext *g_gq_ctx;
static SceUID g_gq_owner, g_gq_sema = -1, g_gq_thread = -1, g_gq_blk = -1;
static unsigned char *g_gq_mem;
static volatile int g_gq_mapped;
static SceUInt32 g_gq_slot, g_gq_used;

static struct { const void *prog; SceUInt32 size; } g_gq_size[2][GQ_SIZES];
/* learning: the buffers the library handed out last, and how many values lay inside / outside their size */
static const void *g_gq_lbuf[2];
static SceUInt32 g_gq_lsize[2], g_gq_fit, g_gq_tight, g_gq_over;

/* totals */
static SceUInt32 g_gq_draws, g_gq_wakes, g_gq_syncs, g_gq_wait_us, g_gq_taken, g_gq_full, g_gq_nomem, g_gq_max_used;
static SceUInt32 g_gq_err, g_gq_err_first, g_gq_err_kind;

typedef struct { SceUInt32 v[14]; } GqBlock;
static GqBlock g_gq_blocks[8];
static SceUInt32 g_gq_head, g_gq_tail;
static SceUInt32 g_gq_phase, g_gq_t0, g_gq_last, g_gq_frames, g_gq_longest, g_gq_base[10];

/* ---- issuing: whoever holds g_gq_busy ---- */

static inline void gq_check(int r, SceUInt32 k) {
	if (__builtin_expect(r < 0, 0) && !g_gq_err++) {
		g_gq_err_first = (SceUInt32)r;
		g_gq_err_kind = k;
	}
}

static void gq_run(SceUInt32 until) {
	SceGxmContext *c = g_gq_ctx;
	SceUInt32 rd = g_gq_rd;
	for (; rd != until; rd += g_gq[rd & (GQ_N - 1)] >> 24) {
		const SceUInt32 *w = &g_gq[rd & (GQ_N - 1)];
		SceUInt32 k = w[0] & 0xFFu, idx = (w[0] >> 8) & 0xFFFFu;
		switch (k) {
		case 12:
			/* progress for the wake-up test; this draw only counts once the barrier below has run */
			__atomic_store_n(&g_gq_rd, rd, __ATOMIC_RELEASE);
			gq_check(((int (*)(void *, SceUInt32, SceUInt32, SceUInt32, SceUInt32))g_go[12])(c, w[1], w[2], w[3], w[4]), k);
			break;
		case 29:
			gq_check(sceGxmSetFragmentDefaultUniformBuffer(c, (const void *)w[1]), k);
			break;
		case 30:
			gq_check(sceGxmSetVertexDefaultUniformBuffer(c, (const void *)w[1]), k);
			break;
		case 36:
			gq_check(((int (*)(void *, SceUInt32, const void *))g_go[36])(c, idx, &w[1]), k);
			break;
		case 48:
			gq_check(((int (*)(void *, SceUInt32, SceUInt32))g_go[48])(c, idx, w[1]), k);
			break;
		case 37:
			((void (*)(void *, SceUInt32, SceUInt32))g_go[37])(c, w[1], w[2]);
			break;
		case 32: case 41:
			((void (*)(void *, SceUInt32, SceUInt32, SceUInt32, SceUInt32, SceUInt32, SceUInt32))g_go[k])(c, w[1], w[2], w[3], w[4], w[5], w[6]);
			break;
		case CIMP_COUNT: {
			union { SceUInt32 u[6]; float f[6]; } v;
			for (int i = 0; i < 6; i++)
				v.u[i] = w[1 + i];
			((void (*)(void *, float, float, float, float, float, float))g_go[CIMP_COUNT])(c, v.f[0], v.f[1], v.f[2], v.f[3], v.f[4], v.f[5]);
			break;
		}
		case CI_END:    /* idx: bit 0 = vertex, bit 1 = fragment notification given */
			gq_check(((int (*)(void *, const void *, const void *))g_go[CI_END])(c, idx & 1u ? &w[1] : NULL, idx & 2u ? &w[3] : NULL), k);
			break;
		case GQ_SUBMIT:
			gq_check(((int (*)(SceUInt32, SceUInt32, const void *))g_go[GQ_SUBMIT])(w[1], w[2], &w[3]), k);
			break;
		case GQ_REPLAY:
			rec_replay_late();
			break;
		default:        /* one value after the context */
			((void (*)(void *, SceUInt32))g_go[k])(c, w[1]);
			break;
		}
	}
	/* what GXM wrote on this core must have reached memory before another core ends the scene */
	__asm__ volatile("dsb sy" ::: "memory");
	__atomic_store_n(&g_gq_rd, rd, __ATOMIC_RELEASE);
}

static inline int gq_take(void) {
	SceUInt32 zero = 0;
	return __atomic_compare_exchange_n(&g_gq_busy, &zero, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static int gq_helper(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (g_running) {
		SceUInt to = 200000;
		g_gq_sleep = 1;
		/* gq_kick writes g_gq_pub, then reads g_gq_sleep; here it is the other way round: one of the two sees the other */
		__asm__ volatile("dmb sy" ::: "memory");
		if (__atomic_load_n(&g_gq_pub, __ATOMIC_ACQUIRE) == __atomic_load_n(&g_gq_rd, __ATOMIC_ACQUIRE))
			sceKernelWaitSema(g_gq_sema, 1, &to);
		g_gq_sleep = 0;
		while (__atomic_load_n(&g_gq_pub, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_gq_rd, __ATOMIC_ACQUIRE)) {
			if (!gq_take()) {
				sceKernelDelayThread(50);       /* the render thread is finishing the queue itself */
				break;
			}
			gq_run(__atomic_load_n(&g_gq_pub, __ATOMIC_ACQUIRE));
			__atomic_store_n(&g_gq_busy, 0u, __ATOMIC_RELEASE);
		}
	}
	return 0;
}

/* ---- render thread ---- */

/* returns with every queued call made. From any other thread (memory mapping and the like): does nothing, those
 * calls ran next to the render thread's before, too */
static void gq_sync(void) {
	SceUInt32 w = g_gq_w;
	if (w == __atomic_load_n(&g_gq_rd, __ATOMIC_ACQUIRE) || sceKernelGetThreadId() != g_gq_owner)
		return;
	SceUInt32 t0 = now32();
	__asm__ volatile("dmb sy" ::: "memory");
	__atomic_store_n(&g_gq_pub, w, __ATOMIC_RELEASE);
	for (int n = 0; __atomic_load_n(&g_gq_rd, __ATOMIC_ACQUIRE) != w; n++) {
		if (gq_take()) {
			g_gq_taken += w - g_gq_rd;
			gq_run(w);
			__atomic_store_n(&g_gq_busy, 0u, __ATOMIC_RELEASE);
			break;
		}
		if (n < 300)
			__asm__ volatile("yield");
		else
			sceKernelDelayThread(20);       /* the helper may be waiting for this very core */
	}
	g_gq_syncs++;
	g_gq_wait_us += now32() - t0;
}

static __attribute__((noinline)) void gq_make_room(void) {
	g_gq_rseen = __atomic_load_n(&g_gq_rd, __ATOMIC_ACQUIRE);
	if (g_gq_w - g_gq_rseen < GQ_N - 2u * GQ_LONG)
		return;
	g_gq_full++;
	gq_sync();
	g_gq_rseen = g_gq_rd;
}

/* n values follow the head */
static inline SceUInt32 *gq_put(SceUInt32 head, SceUInt32 n) {
	if (__builtin_expect(g_gq_w - g_gq_rseen >= GQ_N - 2u * GQ_LONG, 0))
		gq_make_room();
	SceUInt32 *w = &g_gq[g_gq_w & (GQ_N - 1)];
	g_gq_w += n + 1u;
	w[0] = head | (n + 1u) << 24;
	return w;
}

/* after a draw: what is written so far may be issued */
static inline void gq_publish(void) {
	SceUInt32 w = g_gq_w;
	__asm__ volatile("dmb sy" ::: "memory");        /* the shader values in uncached memory first, for the GPU as well */
	__atomic_store_n(&g_gq_pub, w, __ATOMIC_RELAXED);
	/* a wake-up missed here only means that a later draw or gq_sync does it */
	if (g_gq_sleep && w - __atomic_load_n(&g_gq_rd, __ATOMIC_RELAXED) >= GQ_WAKE) {
		g_gq_sleep = 0;
		g_gq_wakes++;
		sceKernelSignalSema(g_gq_sema, 1);
	}
}

/* the same, and the helper is to start now */
static void gq_kick(void) {
	__asm__ volatile("dmb sy" ::: "memory");
	__atomic_store_n(&g_gq_pub, g_gq_w, __ATOMIC_RELEASE);
	__asm__ volatile("dmb sy" ::: "memory");
	if (g_gq_sleep) {
		g_gq_sleep = 0;
		g_gq_wakes++;
		sceKernelSignalSema(g_gq_sema, 1);
	}
}

/* may the end of this frame go through the queue? */
static inline int gq_late(void) {
	return g_gq_in && g_gq_late_on && !g_rec_open && fg_quiet();
}

static int gq_may_queue_replay(void) {
	return !g_gq_hud && gq_late();
}

static void gq_queue_replay(void) {
	gq_put(GQ_REPLAY, 0);
	g_gq_n_replay++;
	gq_kick();
}

static void gq_hud_drawn(void) {
	g_gq_hud = 1;
}

static int gq_end_scene(void *c, const SceUInt32 *vn, const SceUInt32 *fn) {
	(void)c;
	SceUInt32 *w = gq_put((SceUInt32)CI_END | (vn ? 0x100u : 0u) | (fn ? 0x200u : 0u), 4);
	w[1] = vn ? vn[0] : 0;
	w[2] = vn ? vn[1] : 0;
	w[3] = fn ? fn[0] : 0;
	w[4] = fn ? fn[1] : 0;
	g_gq_n_end++;
	gq_kick();
	return 0;
}

static void gq_submit(const void *old_buf, const void *new_buf, const void *callback_data) {
	SceUInt32 *w = gq_put(GQ_SUBMIT, 3);
	w[1] = (SceUInt32)old_buf;
	w[2] = (SceUInt32)new_buf;
	w[3] = *(const SceUInt32 *)callback_data;
	g_gq_n_submit++;
	gq_kick();
}

/* size in bytes of the default uniform buffer of a program: kind 0 vertex, 1 fragment */
static SceUInt32 gq_ubsize(int kind, const void *prog) {
	SceUInt32 h = (((SceUInt32)prog >> 3) ^ ((SceUInt32)prog >> 12)) & (GQ_SIZES - 1);
	if (g_gq_size[kind][h].prog == prog)
		return g_gq_size[kind][h].size;
	const SceGxmProgram *p = kind ? sceGxmFragmentProgramGetProgram((const SceGxmFragmentProgram *)prog)
	                              : sceGxmVertexProgramGetProgram((const SceGxmVertexProgram *)prog);
	SceUInt32 n = p ? sceGxmProgramGetDefaultUniformBufferSize(p) : 0;
	g_gq_size[kind][h].prog = prog;
	g_gq_size[kind][h].size = n;
	return n;
}

/* sceGxmReserve*DefaultUniformBuffer; k = 30 vertex, 29 fragment */
static int gq_reserve(int k, void *c, SceUInt32 out) {
	if (!g_gqon)
		return ((int (*)(void *, SceUInt32))g_go[k])(c, out);
	int kind = k == 29;
	const void *prog = kind ? g_sh.fprog : g_sh.vprog;
	SceUInt32 n = prog && out ? gq_ubsize(kind, prog) : 0;
	if (g_gq_in) {
		SceUInt32 at = (g_gq_used + 63u) & ~63u;
		if (n && n <= 65536u && at + n <= GQ_SLOT) {
			unsigned char *p = g_gq_mem + g_gq_slot * GQ_SLOT + at;
			g_gq_used = at + n;
			*(void **)out = p;
			gq_put((SceUInt32)k, 1)[1] = (SceUInt32)p;
			return 0;
		}
		if (n)
			g_gq_nomem++;
		gq_sync();
	}
	int r = ((int (*)(void *, SceUInt32))g_go[k])(c, out);
	if (r >= 0 && n) {
		g_gq_lbuf[kind] = *(void *const *)out;
		g_gq_lsize[kind] = n;
	}
	return r;
}

/* a shader value is about to be written: does it lie inside the size we would have reserved? */
static __attribute__((noinline)) void gq_learn(const void *buf, const void *param, SceUInt32 off, SceUInt32 n) {
	for (int i = 0; i < 2; i++)
		if (buf && buf == g_gq_lbuf[i] && param) {
			SceUInt32 end = (sceGxmProgramParameterGetResourceIndex((const SceGxmProgramParameter *)param) + off + n) * 4u;
			g_gq_fit += end <= g_gq_lsize[i];
			g_gq_tight += end == g_gq_lsize[i];
			g_gq_over += end > g_gq_lsize[i];
			return;
		}
}
#define GQ_LEARNING() __builtin_expect(g_gqon && !g_gq_over && g_gq_fit < GQ_NEED, 0)

/* from the BeginScene wrapper, after the call */
static void gq_begin_done(int ctx, int ret) {
	if (!g_gqon || !g_gq_want || ret < 0 || !g_gq_mapped || g_gq_over || g_gq_fit < GQ_NEED)
		return;
	g_gq_ctx = (SceGxmContext *)ctx;        /* the queue is empty here: nobody is reading it */
	g_gq_owner = sceKernelGetThreadId();
	g_gq_in = 1;
}

/* once per frame, when the frame is queued for the display (outside every scene, the queue is empty) */
static void gq_frame(void) {
	if (!g_gqon)
		return;
	if (g_gq_used > g_gq_max_used)
		g_gq_max_used = g_gq_used;
	g_gq_slot = (g_gq_slot + 1) % GQ_SLOTS;
	g_gq_used = 0;
	g_gq_hud = 0;
	if (!g_gq_cycle) {
		g_gq_want = g_gq_late_on = 1;
		return;
	}
	SceUInt32 now = now32(), phase = now / GQ_PHASE_US, dt = now - g_gq_last;
	g_gq_last = now;
	g_gq_frames++;
	if (dt > g_gq_longest)
		g_gq_longest = dt;
	if (phase == g_gq_phase)
		return;
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	SceUInt32 helper = sceKernelGetThreadInfo(g_gq_thread, &info) >= 0 ? (SceUInt32)info.runClocks : 0;
	const SceUInt32 cur[10] = { fu_run_clock(), helper, g_gq_draws, g_fu_fast + g_fu_slow, g_gq_w, g_gq_wakes, g_gq_syncs, g_gq_wait_us, g_gq_taken, g_gq_err };
	SceUInt32 head = g_gq_head;
	if (g_gq_t0 && head - __atomic_load_n(&g_gq_tail, __ATOMIC_ACQUIRE) < 8) {
		GqBlock *b = &g_gq_blocks[head & 7];
		b->v[0] = (SceUInt32)(g_gq_want && g_gq_mapped && !g_gq_over && g_gq_fit >= GQ_NEED) * (g_gq_phase % 3u);
		b->v[1] = g_gq_frames;
		b->v[2] = now - g_gq_t0;
		b->v[3] = g_gq_longest;
		for (int i = 0; i < 10; i++)
			b->v[4 + i] = cur[i] - g_gq_base[i];
		__atomic_store_n(&g_gq_head, head + 1, __ATOMIC_RELEASE);
	}
	for (int i = 0; i < 10; i++)
		g_gq_base[i] = cur[i];
	g_gq_phase = phase;
	g_gq_t0 = now;
	g_gq_frames = 0;
	g_gq_longest = 0;
	g_gq_want = phase % 3u != 0;
	g_gq_late_on = phase % 3u == 2;
}

/* ---- set-up and log ---- */

static void gq_line(const char *text, const SceUInt32 *v, int n) {
	char line[480];
	Out o = { line, 0, sizeof(line) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	out_str(&o, text);
	for (int i = 0; i < n; i++) {
		out_ch(&o, ' ');
		out_u64(&o, v[i]);
	}
	out_ch(&o, '\n');
	write_out(g_fd_log, &o);
}

/* worker, once a second */
static void gq_log(void) {
	static SceUInt32 seconds;
	if (!g_gqon)
		return;
	if (!g_gq_mapped && g_gq_mem) {         /* works only once the game has initialised GXM */
		int m = sceGxmMapMemory(g_gq_mem, GQ_SLOTS * GQ_SLOT, SCE_GXM_MEMORY_ATTRIB_READ);
		if (m >= 0) {
			__atomic_store_n(&g_gq_mapped, 1, __ATOMIC_RELEASE);
			log_line("gxmq: uniform memory mapped", m);
		}
	}
	while (g_gq_tail != __atomic_load_n(&g_gq_head, __ATOMIC_ACQUIRE)) {
		gq_line(" gxmqcycle: on, frames, us, longest frame us, render run us, helper run us, draws, shader values, words, wakes, syncs, sync us, taken over, errors:",
		        g_gq_blocks[g_gq_tail & 7].v, 14);
		__atomic_store_n(&g_gq_tail, g_gq_tail + 1, __ATOMIC_RELEASE);
	}
#ifdef BL2_RELEASE
	return;
#endif
	if (++seconds % 30 != 0)
		return;
	const SceUInt32 v[16] = { g_gq_fit, g_gq_tight, g_gq_over, g_gq_draws, g_gq_w, g_gq_syncs, g_gq_taken, g_gq_full, g_gq_nomem, g_gq_max_used,
	                          g_gq_err, g_gq_err_first, g_gq_err_kind, g_gq_n_replay, g_gq_n_end, g_gq_n_submit };
	gq_line(" gxmq: values inside, exactly at the end, outside; draws, words, syncs, taken over, queue full, no uniform memory, most uniform bytes, errors, first error, its call; late: replays, scene ends, hand-offs:",
	        v, 16);
}

/* after hudfast has decided whether it runs; the threads start once g_running is set */
static void gq_init(int hudfast_on) {
	SceIoStat st;
	int cycle = sceIoGetstat(ROOT_DIR "/gxmqcycle", &st) >= 0;
	int want = cycle || sceIoGetstat(ROOT_DIR "/gxmq", &st) >= 0;
	/* "gpu" puts timing hooks behind ours, "resscale" changes viewports: not together with the queue */
	if (sceIoGetstat(ROOT_DIR "/gpu", &st) >= 0 || sceIoGetstat(ROOT_DIR "/resscale", &st) >= 0)
		want = 0;
	if (want && hudfast_on) {
		void *base = NULL;
		g_gq_blk = sceKernelAllocMemBlock("bl2gxmq", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, GQ_SLOTS * GQ_SLOT, NULL);
		if (g_gq_blk >= 0 && sceKernelGetMemBlockBase(g_gq_blk, &base) >= 0)
			g_gq_mem = (unsigned char *)base;
		g_gq_sema = sceKernelCreateSema("bl2prof_gxmq", 0, 0, 1, NULL);
		/* below the main (158) and the render thread (159): it only gets a core those two leave free */
		g_gq_thread = g_gq_sema >= 0 ? sceKernelCreateThread("bl2prof_gxmq", gq_helper, 0xA0, 0x8000, 0, 0, NULL) : -1;
		g_gqon = g_gq_mem && g_gq_thread >= 0;
		SW(g_gq_cycle, cycle);
		log_line("gxmq: memory block", g_gq_blk);
		log_line("gxmq: helper thread", g_gq_thread);
	}
	log_line("gxmq (draw calls by a helper thread)", g_gqon);
	log_line("gxmqcycle (2 s: off / queue / queue + frame end)", g_gqon && g_gq_cycle);
}

static void gq_start(void) {
	if (g_gqon && sceKernelStartThread(g_gq_thread, 0, NULL) < 0)
		log_line("gxmq: helper did not start (the render thread does it all)", 1);
}

/* module stop, g_running already 0 */
static void gq_stop(void) {
	g_gq_want = 0;
	if (g_gq_thread >= 0) {
		sceKernelSignalSema(g_gq_sema, 1);
		sceKernelWaitThreadEnd(g_gq_thread, NULL, NULL);
		sceKernelDeleteThread(g_gq_thread);
	}
}
