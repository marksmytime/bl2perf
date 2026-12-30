/*
 * HUD replay, fast path (2026-12-22, switch files "hudfast" and "hudfastcycle"; needs "hudlive").
 *
 * The recorder (hudrec.c) hooks every GXM import, and the generic wrappers cost about 1.6 ms of render-thread
 * time per frame in Sanctuary (benchmarks/2026-12-20-sanctuary-breakdown), because every call of the whole
 * frame counts, looks up the hook chain and runs the recorder's switch. Outside a recording only the shadow
 * state is needed. Here the busy imports get small typed functions instead:
 *   - a recording is open (g_rec_open, only ever changed on the render thread): the old wrapper does everything
 *   - otherwise: store the shadow state if the call is a state setter, then jump to the next function
 * Imports the recorder ignores (rec_benign) are not hooked at all.
 *
 * Filter: a simple state setter that sets the value already in force since BeginScene is left out. g_fv* say
 * which shadow values are known to be in force: cleared at every BeginScene and after a replay; a new vertex
 * program clears the streams, a new fragment program the textures. Programs, uniforms and draws are never
 * left out.
 *
 * "hudfastcycle": 15 s phases on the process clock, 0 = old wrappers, 1 = fast, 2 = fast + filter.
 * "hudfast": fast + filter always.
 * Included from main.c after hudrec.c.
 */

#define FK_VIEWPORT  CIMP_COUNT             /* slot of sceGxmSetViewport in the tables below */
void *g_go[80] __attribute__((used));       /* the next function of each hook chain */
void *g_entry[80] __attribute__((used));    /* cycle mode: where the hook goes in this phase */
static int g_fast_cycle, g_fast_phase = -1;
static SceUInt32 g_fmask;                   /* all ones: filter on; 0: off */
static SceUInt32 g_fast_draw_err[3], g_fast_draw_first;

#define OPEN() __builtin_expect(g_rec_open, 0)

/* The generic wrappers take 12 words and pass them all on; they are called here with the import's real argument
 * list. The empty asm keeps the compiler from seeing (and rejecting) the difference. */
static inline void *old_fn(const void *f) {
	void *p = (void *)f;
	__asm__("" : "+r"(p));
	return p;
}

typedef float __attribute__((may_alias)) AliasFloat;

typedef int (*F2)(void *, SceUInt32);
typedef int (*F3)(void *, SceUInt32, SceUInt32);
typedef int (*FTex)(void *, SceUInt32, const SceUInt32 *);
typedef int (*FUni)(void *, const void *, SceUInt32, SceUInt32, const float *);
typedef int (*FDraw)(void *, SceUInt32, SceUInt32, const void *, SceUInt32);
typedef void (*FVp)(SceGxmContext *, float, float, float, float, float, float);

/* the call goes into the queue of gxmq.c, or straight on */
static inline int go2(int k, void *c, SceUInt32 v) {
	if (!g_gq_in)
		return ((F2)g_go[k])(c, v);
	gq_put((SceUInt32)k, 1)[1] = v;
	return 0;
}

/* one value after the context */
#define FAST_SET1(k, field, bit)                                    \
	static int fs_##k(void *c, SceUInt32 v) {                       \
		if (OPEN())                                                 \
			return ((F2)old_fn((const void *)cwrap_##k))(c, v);                           \
		if ((g_fv & (bit)) && g_sh.field == v)                      \
			return 0;                                               \
		g_sh.field = v;                                             \
		g_sh.seen |= (bit);                                         \
		g_fv |= (bit) & g_fmask;                                    \
		return go2(k, c, v);                                        \
	}
FAST_SET1(40, polyf, SH_POLYF)
FAST_SET1(31, polyb, SH_POLYB)
FAST_SET1(34, cull, SH_CULL)
FAST_SET1(38, dfunc, SH_DFUNC)
FAST_SET1(39, dwrite, SH_DWRITE)

static int fs_37(void *c, SceUInt32 factor, SceUInt32 units) {
	if (OPEN())
		return ((F3)old_fn((const void *)cwrap_37))(c, factor, units);
	if ((g_fv & SH_DBIAS) && g_sh.dbias[0] == factor && g_sh.dbias[1] == units)
		return 0;
	g_sh.dbias[0] = factor;
	g_sh.dbias[1] = units;
	g_sh.seen |= SH_DBIAS;
	g_fv |= SH_DBIAS & g_fmask;
	if (g_gq_in) {
		SceUInt32 *w = gq_put(37, 2);
		w[1] = factor;
		w[2] = units;
		return 0;
	}
	return ((F3)g_go[37])(c, factor, units);
}

static int fs_47(void *c, SceUInt32 p) {    /* vertex program */
	if (OPEN())
		return ((F2)old_fn((const void *)cwrap_47))(c, p);
	if (g_sh.vprog != (const void *)p)
		g_fvs = 0;
	g_rctx = (SceGxmContext *)c;
	g_sh.vprog = (const void *)p;
	g_sh.seen |= SH_VPROG;
	return go2(47, c, p);
}

static int fs_35(void *c, SceUInt32 p) {    /* fragment program */
	if (OPEN())
		return ((F2)old_fn((const void *)cwrap_35))(c, p);
	if (g_sh.fprog != (const void *)p)
		g_fvt = 0;
	g_sh.fprog = (const void *)p;
	g_sh.seen |= SH_FPROG;
	return go2(35, c, p);
}

static int fs_36(void *c, SceUInt32 unit, const SceUInt32 *t) {    /* fragment texture: 16 bytes */
	if (OPEN())
		return ((FTex)old_fn((const void *)cwrap_36))(c, unit, t);
	if (unit < 16 && t) {
		SceUInt32 *s = g_sh.tex[unit], bit = 1u << unit;
		SceUInt32 t0 = t[0], t1 = t[1], t2 = t[2], t3 = t[3];
		/* stay in core registers: reading NEON registers back stalls the Cortex-A9 */
		__asm__("" : "+r"(t0), "+r"(t1), "+r"(t2), "+r"(t3));
		if ((g_fvt & bit) && s[0] == t0 && s[1] == t1 && s[2] == t2 && s[3] == t3)
			return 0;
		s[0] = t0;
		s[1] = t1;
		s[2] = t2;
		s[3] = t3;
		g_sh.texseen |= bit;
		g_fvt |= bit & g_fmask;
		if (g_gq_in) {
			SceUInt32 *w = gq_put(36u | unit << 8, 4);
			w[1] = t0;
			w[2] = t1;
			w[3] = t2;
			w[4] = t3;
			return 0;
		}
	}
	GQ_SYNC();
	return ((FTex)g_go[36])(c, unit, t);
}

static int fs_48(void *c, SceUInt32 i, const SceUInt32 *data) {    /* vertex stream */
	if (OPEN())
		return ((FTex)old_fn((const void *)cwrap_48))(c, i, data);
	if (i < 4) {
		SceUInt32 bit = 1u << i;
		if ((g_fvs & bit) && g_cs_stream[i] == (const void *)data)
			return 0;
		g_cs_stream[i] = data;
		g_fvs |= bit & g_fmask;
	}
	if (g_gq_in) {
		gq_put(48u | i << 8, 1)[1] = (SceUInt32)data;
		return 0;
	}
	return ((FTex)g_go[48])(c, i, data);
}

/* no state of their own: only looked at while a recording is open */
static int fs_46(void *buf, const void *param, SceUInt32 off, SceUInt32 n, const float *src) {
	if (OPEN())
		return ((FUni)old_fn((const void *)cwrap_46))(buf, param, off, n, src);
	if (GQ_LEARNING())
		gq_learn(buf, param, off, n);
	return fu_set((FuCall)g_go[46], buf, param, off, n, src);         /* unifast.c */
}

static int fs_30(void *c, SceUInt32 out) {
	return OPEN() ? ((F2)old_fn((const void *)cwrap_30))(c, out) : gq_reserve(30, c, out);
}

static int fs_29(void *c, SceUInt32 out) {
	return OPEN() ? ((F2)old_fn((const void *)cwrap_29))(c, out) : gq_reserve(29, c, out);
}

static int fs_12(void *c, SceUInt32 prim, SceUInt32 fmt, const void *idx, SceUInt32 n) {
	if (OPEN())
		return ((FDraw)old_fn((const void *)cwrap_12))(c, prim, fmt, idx, n);
	g_fg_drawn++;               /* framegen.c: draws after the HUD */
	g_gq_draws++;
	if (g_gq_in) {
		SceUInt32 *w = gq_put(12, 4);
		w[1] = prim;
		w[2] = fmt;
		w[3] = (SceUInt32)idx;
		w[4] = n;
		gq_publish();
		return 0;
	}
	return ((FDraw)g_go[12])(c, prim, fmt, idx, n);
}

/* cycle mode: the same, and counts refused draws, so the filter's phase can be compared with the others */
static int fs_12_check(void *c, SceUInt32 prim, SceUInt32 fmt, const void *idx, SceUInt32 n) {
	int ph = g_fast_phase;
	int r = OPEN() || ph == 0 ? ((FDraw)old_fn((const void *)cwrap_12))(c, prim, fmt, idx, n) : ((FDraw)g_go[12])(c, prim, fmt, idx, n);
	if (r < 0 && ph >= 0 && ph < 3) {
		if (!g_fast_draw_err[0] && !g_fast_draw_err[1] && !g_fast_draw_err[2])
			g_fast_draw_first = (SceUInt32)r;
		g_fast_draw_err[ph]++;
	}
	return r;
}

static void fs_vp(SceGxmContext *c, float xo, float xs, float yo, float ys, float zo, float zs) {
	if (OPEN()) {
		hook_cvp(c, xo, xs, yo, ys, zo, zs);
		return;
	}
	volatile AliasFloat *v = (volatile AliasFloat *)g_sh.vp;    /* plain stores, no detour over the stack */
	v[0] = xo;
	v[1] = xs;
	v[2] = yo;
	v[3] = ys;
	v[4] = zo;
	v[5] = zs;
	g_sh.vpseen = 1;
	if (g_gq_in) {
		volatile AliasFloat *w = (volatile AliasFloat *)gq_put(FK_VIEWPORT, 6);
		w[1] = xo;
		w[2] = xs;
		w[3] = yo;
		w[4] = ys;
		w[5] = zo;
		w[6] = zs;
		return;
	}
	((FVp)g_go[FK_VIEWPORT])(c, xo, xs, yo, ys, zo, zs);
}

/* rarer setters, through the old wrapper unless the queue is in use (gxmq.c) */
#define QUEUE_SET1(k)                                               \
	static int fs_##k(void *c, SceUInt32 v) {                       \
		if (OPEN() || !g_gq_in)                                     \
			return ((F2)old_fn((const void *)cwrap_##k))(c, v);     \
		rec_before(k, (int)c, (int)v, 0, 0, 0, 0, 0);               \
		return go2(k, c, v);                                        \
	}
QUEUE_SET1(33) QUEUE_SET1(42) QUEUE_SET1(43) QUEUE_SET1(44) QUEUE_SET1(45)

typedef int (*FSten)(void *, SceUInt32, SceUInt32, SceUInt32, SceUInt32, SceUInt32, SceUInt32);
#define QUEUE_STENCIL(k)                                            \
	static int fs_##k(void *c, SceUInt32 f, SceUInt32 s, SceUInt32 z, SceUInt32 p, SceUInt32 cm, SceUInt32 wm) { \
		if (OPEN() || !g_gq_in)                                     \
			return ((FSten)old_fn((const void *)cwrap_##k))(c, f, s, z, p, cm, wm); \
		rec_before(k, (int)c, (int)f, (int)s, (int)z, (int)p, (int)cm, (int)wm);  \
		SceUInt32 *w = gq_put(k, 6);                                 \
		w[1] = f; w[2] = s; w[3] = z; w[4] = p; w[5] = cm; w[6] = wm; \
		return 0;                                                   \
	}
QUEUE_STENCIL(32) QUEUE_STENCIL(41)

/* EndScene: only the one that ends the frame, after the HUD */
static int fs_14(void *c, const SceUInt32 *vn, const SceUInt32 *fn) {
	if (!g_gq_hud || !gq_late())
		return ((int (*)(void *, const SceUInt32 *, const SceUInt32 *))old_fn((const void *)cwrap_14))(c, vn, fn);
	fg_note_end((const SceGxmNotification *)fn);
	g_cs_in_hud = 0;
	return gq_end_scene(c, vn, fn);
}
static const struct { int k; void *fn; } g_queue_tab[] = {
	{ 14, fs_14 }, { 32, fs_32 }, { 33, fs_33 }, { 41, fs_41 }, { 42, fs_42 }, { 43, fs_43 }, { 44, fs_44 }, { 45, fs_45 },
};
#define QUEUE_COUNT ((int)(sizeof(g_queue_tab) / sizeof(g_queue_tab[0])))

static const struct { int k; void *fast; } g_fast_tab[] = {
	{ 12, fs_12 }, { 29, fs_29 }, { 30, fs_30 }, { 31, fs_31 }, { 34, fs_34 }, { 35, fs_35 }, { 36, fs_36 }, { 37, fs_37 },
	{ 38, fs_38 }, { 39, fs_39 }, { 40, fs_40 }, { 46, fs_46 }, { 47, fs_47 }, { 48, fs_48 },
};
#define FAST_COUNT ((int)(sizeof(g_fast_tab) / sizeof(g_fast_tab[0])))

/* cycle mode: jump through g_entry; touches only ip, so every argument stays where it is */
#define ENTRY(k) ENTRY_AT(ent_##k, k)
#define ENTRY_AT(fn, k)                                             \
	__attribute__((naked)) static void fn(void) {                   \
		__asm__ volatile("movw ip, #:lower16:g_entry\n\t"           \
		                 "movt ip, #:upper16:g_entry\n\t"           \
		                 "ldr.w ip, [ip, %0]\n\t"                   \
		                 "bx ip" :: "i"((k) * 4));                  \
	}
ENTRY(12) ENTRY(29) ENTRY(30) ENTRY(31) ENTRY(34) ENTRY(35) ENTRY(36) ENTRY(37) ENTRY(38) ENTRY(39) ENTRY(40)
ENTRY(46) ENTRY(47) ENTRY(48)
/* the slot comes from the table: a wrong constant here (72 for 71) sent the first viewport call to address 0
 * (benchmarks/2026-12-22-hudfast-crash, right after the intro, the first time the game sets a viewport) */
ENTRY_AT(ent_viewport, FK_VIEWPORT)
static void *const g_fast_ent[FAST_COUNT] = {
	ent_12, ent_29, ent_30, ent_31, ent_34, ent_35, ent_36, ent_37, ent_38, ent_39, ent_40, ent_46, ent_47, ent_48,
};

static void *fast_next(tai_hook_ref_t ref) {
	struct _tai_hook_user *cur = (struct _tai_hook_user *)ref;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	return nx ? nx->func : cur->old;
}

static void fast_set_phase(int ph) {
	if (ph == g_fast_phase)
		return;
	g_fast_scan = ph != 0;
	g_fmask = ph == 2 ? 0xFFFFFFFFu : 0;
	if (g_fast_cycle) {
		for (int i = 0; i < FAST_COUNT; i++)
			g_entry[g_fast_tab[i].k] = ph ? g_fast_tab[i].fast : g_cwraps[g_fast_tab[i].k];
		g_entry[12] = (void *)fs_12_check;
		g_entry[FK_VIEWPORT] = ph ? (void *)fs_vp : (void *)hook_cvp;
	}
	g_fast_phase = ph;
}

/* the hook function for import k: 0 = leave this import alone */
static void *fast_hook_for(int k) {
	if (rec_benign(k))
		return NULL;
	for (int i = 0; i < FAST_COUNT; i++)
		if (g_fast_tab[i].k == k)
			return g_fast_cycle ? g_fast_ent[i] : g_fast_tab[i].fast;
	for (int i = 0; g_gqon && i < QUEUE_COUNT; i++)
		if (g_queue_tab[i].k == k)
			return g_queue_tab[i].fn;
	return g_cwraps[k];
}

static void *fast_viewport_hook(void) {
	return g_fast_cycle ? (void *)ent_viewport : (void *)fs_vp;
}

static int fast_empty_slots(void);

/* after the hooks are in, before the game's code runs */
static void fast_link(void) {
	for (int i = 0; i < FAST_COUNT; i++)
		if (g_ch[g_fast_tab[i].k] >= 0)
			g_go[g_fast_tab[i].k] = fast_next(g_cref[g_fast_tab[i].k]);
	if (g_hook_cvp >= 0)
		g_go[FK_VIEWPORT] = fast_next(g_ref_cvp);
	for (int i = 0; g_gqon && i < QUEUE_COUNT; i++) {
		int k = g_queue_tab[i].k;
		g_go[k] = g_ch[k] >= 0 ? fast_next(g_cref[k]) : NULL;
		if (!g_go[k])
			g_gqon = 0;
	}
	if (g_gqon && fast_empty_slots())
		g_gqon = 0;
	log_line("gxmq: every call has its next function", g_gqon);
	log_line("hudfast: empty slots (must be 0)", fast_empty_slots());
}

/* every slot a hook can jump through must be filled before the game runs; the count goes to the log */
static int fast_empty_slots(void) {
	int bad = !g_go[FK_VIEWPORT] || (g_fast_cycle && !g_entry[FK_VIEWPORT]);
	for (int i = 0; i < FAST_COUNT; i++)
		bad += !g_go[g_fast_tab[i].k] || (g_fast_cycle && !g_entry[g_fast_tab[i].k]);
	return bad;
}

static void fast_init(void) {
	SceIoStat st;
	SW(g_fast_cycle, sceIoGetstat(ROOT_DIR "/hudfastcycle", &st) >= 0);
	int want = g_fast_cycle || sceIoGetstat(ROOT_DIR "/hudfast", &st) >= 0;
	g_fast = want && g_rp_live && !g_dup && !g_census;
	log_line("hudfast", g_fast);
	log_line("hudfastcycle (15 s: old / fast / fast + filter)", g_fast && g_fast_cycle);
	if (g_fast)
		fast_set_phase(g_fast_cycle ? 0 : 2);
	fu_init(g_fast && !g_fast_cycle);
	gq_init(g_fast && !g_fast_cycle);
}

/* worker, every 50 ms */
static void fast_poll(void) {
	if (g_fast && g_fast_cycle)
		fast_set_phase((int)((sceKernelGetProcessTimeWide() / 15000000u) % 3));
}

/* worker, with the other counters */
static void fast_log(void) {
	if (!g_fast || !g_fast_cycle)
		return;
	log_line("hudfast: draws refused, old", (int)g_fast_draw_err[0]);
	log_line("hudfast: draws refused, fast", (int)g_fast_draw_err[1]);
	log_line("hudfast: draws refused, fast + filter", (int)g_fast_draw_err[2]);
	log_line("hudfast: first refusal", (int)g_fast_draw_first);
}
