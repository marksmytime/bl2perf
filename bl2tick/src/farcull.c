/* ---- objects that cover only a few pixels are not drawn (switch file "farcull", test switch "farcullcycle") ----
 * Render thread. 0x810B6232 walks the primitives inside the view and calls 0x810B605E for each: distance limits,
 * occlusion, view relevance, then drawing. A primitive past its own MaxDrawDistance leaves there before the
 * occlusion test; most objects in Sanctuary seem to have no such limit. This leaves out a primitive in the same
 * place when its bounding sphere is small for its distance: radius / distance < limit. The view's
 * LOD factor (+0x410, the one the game applies to its own limits) keeps far things visible through a scope.
 * "farcull" may hold the limit in thousandths (default 8: about 8 to 11 pixels across for the whole sphere).
 * "farcullcycle": 15 s phases of the process clock / 15 s modulo 3: 0 the game's own walk, 1 limit 8, 2 limit 16;
 * phase 0 also counts, on every 8th walk, how many objects of each size are tested and get view relevance. */
#define VISWALK_OFFSET   0x000B6232u
#define VISONE_OFFSET    0x000B605Eu
#define FARCULL_DEF      8u
#define FARCULL_STRONG   16u
#define FC_BUCKETS       10
static const unsigned char viswalk_signature[] = { 0x2d, 0xe9, 0xf0, 0x41 };              /* push {r4-r8, lr} */
static const unsigned char visone_signature[] = { 0x2d, 0xe9, 0xf0, 0x43, 0x2d, 0xed, 0x02, 0x8a };
typedef void (*VisWalkFn)(char *renderer, int view, void *list);
typedef void (*VisOneFn)(char *renderer, int view, char *prim);
static int g_farcull, g_farcull_cycle;
static float g_fc_limit_sq[3];
static VisOneFn g_vis_one;
static tai_hook_ref_t g_ref_vis;
static SceUID g_hook_vis = -1;
static volatile SceUID g_render_tid;     /* also in bonefix.c; load5s reads its run time */
static SceUInt32 g_fc_walks[3], g_fc_seen[3], g_fc_cut[3], g_fc_us[3], g_fc_views_max, g_fc_factor_bits;
static SceUInt32 g_fc_hist_walks, g_fc_tested[FC_BUCKETS], g_fc_drawn[FC_BUCKETS], g_fc_limited;
static const float g_fc_edges[FC_BUCKETS - 1] = { 2e-3f, 4e-3f, 6e-3f, 8e-3f, 12e-3f, 16e-3f, 24e-3f, 32e-3f, 64e-3f };

static inline float fc_f(const char *p, int off) { return *(const float *)(p + off); }

/* squared distance from the view's origin to the middle of the primitive's bounds */
static inline float fc_dist_sq(const char *view, const char *prim) {
	float x = fc_f(view, 0x2E0) - fc_f(prim, 0x3C), y = fc_f(view, 0x2E4) - fc_f(prim, 0x40), z = fc_f(view, 0x2E8) - fc_f(prim, 0x44);
	return x * x + y * y + z * z;
}

/* the game's walk with a count per size (phase 0 of the cycle, every 8th walk) */
static void fc_census(char *renderer, int view_index, char *const *list) {
	const char *view = *(char *const *)(renderer + 0x58) + view_index * 0x1A60;
	float factor = fc_f(view, 0x410);
	g_fc_hist_walks++;
	g_fc_factor_bits = *(const SceUInt32 *)(view + 0x410);
	for (int i = 0; i < ((const int *)list)[1]; i++) {
		char *prim = ((char **)list[0])[i];
		float r = fc_f(prim, 0x54), size = r * r * factor, d = fc_dist_sq(view, prim), max_sq = fc_f(prim, 0x5C);
		int b = 0;
		while (b < FC_BUCKETS - 1 && !(size < g_fc_edges[b] * g_fc_edges[b] * d))
			b++;
		g_fc_tested[b]++;
		if (max_sq > 0.0f && max_sq < 1e11f) /* a limit under about 316,000 units */
			g_fc_limited++;
		g_vis_one(renderer, view_index, prim);
		const SceUInt32 *rel = *(SceUInt32 *const *)(view + 0x7A8);
		if (rel && (rel[*(const SceUInt32 *)(prim + 0x1C)] & 0x007FFFFFu))
			g_fc_drawn[b]++;
	}
}

static void hook_viswalk(char *renderer, int view_index, void *listp) {
	char *const *list = (char *const *)listp;
	SceUInt32 t0 = 0;
	int phase = 1;
	g_render_tid = sceKernelGetThreadId();   /* every time: the game makes a new thread after loading */
	if (g_farcull_cycle) {
		t0 = (SceUInt32)sceKernelGetProcessTimeWide();
		phase = (int)((t0 / 15000000u) % 3u);
		if ((SceUInt32)view_index + 1 > g_fc_views_max)
			g_fc_views_max = (SceUInt32)view_index + 1;
	}
	const char *view = *(char *const *)(renderer + 0x58) + view_index * 0x1A60;
	float factor = fc_f(view, 0x410), limit = g_fc_limit_sq[phase];
	int seen = ((const int *)list)[1], cut = 0;

	if (limit == 0.0f || !(factor > 0.0f)) {
		if (g_farcull_cycle && (g_fc_walks[phase] & 7) == 0)
			fc_census(renderer, view_index, list);
		else
			TAI_CONTINUE(void, g_ref_vis, renderer, view_index, listp);
	} else {
		for (int i = 0; i < ((const int *)list)[1]; i++) {
			char *prim = ((char **)list[0])[i];
			if (i + 4 < ((const int *)list)[1]) {
				const char *ahead = ((char **)list[0])[i + 4];
				__builtin_prefetch(ahead + 0x3C);
				__builtin_prefetch(ahead + 0x54);
			}
			float r = fc_f(prim, 0x54);
			/* no size, or anything that is not a number: left to the game */
			if (r > 0.0f && r * r * factor < limit * fc_dist_sq(view, prim)) {
				cut++;
				continue;
			}
			g_vis_one(renderer, view_index, prim);
		}
	}
	g_fc_walks[phase]++;
	g_fc_seen[phase] += (SceUInt32)seen;
	g_fc_cut[phase] += (SceUInt32)cut;
	if (g_farcull_cycle)
		g_fc_us[phase] += (SceUInt32)sceKernelGetProcessTimeWide() - t0;
}

static void farcull_init(SceUID modid) {
	SceIoStat st;
	SceUInt32 limit = 0;
	SceUID fd = sceIoOpen(OUT_DIR "/farcull", SCE_O_RDONLY, 0);
	if (fd < 0)
		return;
	char txt[16];
	int n = sceIoRead(fd, txt, sizeof(txt));
	sceIoClose(fd);
	for (int i = 0; i < n && txt[i] >= '0' && txt[i] <= '9'; i++)
		limit = limit * 10 + (SceUInt32)(txt[i] - '0');
	if (limit < 1 || limit > 50)
		limit = FARCULL_DEF;
	if (sceClibMemcmp(g_seg0 + VISWALK_OFFSET, viswalk_signature, sizeof(viswalk_signature)) != 0 ||
	    sceClibMemcmp(g_seg0 + VISONE_OFFSET, visone_signature, sizeof(visone_signature)) != 0) {
		log_line("farcull: code differs, OFF", 0);
		return;
	}
	SW(g_farcull_cycle, sceIoGetstat(OUT_DIR "/farcullcycle", &st) >= 0);
	float a = (float)(g_farcull_cycle ? FARCULL_DEF : limit) * 1e-3f, b = (float)FARCULL_STRONG * 1e-3f;
	g_fc_limit_sq[0] = 0.0f;
	g_fc_limit_sq[1] = a * a;
	g_fc_limit_sq[2] = b * b;
	g_vis_one = (VisOneFn)(g_seg0 + (VISONE_OFFSET | 1u));
	g_hook_vis = taiHookFunctionOffset(&g_ref_vis, modid, 0, VISWALK_OFFSET, 1, hook_viswalk);
	g_farcull = g_hook_vis >= 0;
	log_line("farcull: limit in thousandths", limit);
	log_line("farcullcycle (15 s: off / 8 / 16)", (SceUInt32)g_farcull_cycle);
	log_line("farcull: hook", (SceUInt32)g_hook_vis);
}

static void farcull_log(void) {
	static const char *const pw[3] = { "farcull phase 0 (off) walks", "farcull phase 1 walks", "farcull phase 2 walks" };
	static const char *const ps[3] = { "farcull phase 0 objects", "farcull phase 1 objects", "farcull phase 2 objects" };
	static const char *const pc[3] = { "farcull phase 0 left out", "farcull phase 1 left out", "farcull phase 2 left out" };
	static const char *const pu[3] = { "farcull phase 0 us", "farcull phase 1 us", "farcull phase 2 us" };
	for (int p = g_farcull_cycle ? 0 : 1; p < (g_farcull_cycle ? 3 : 2); p++) {
		log_line(pw[p], g_fc_walks[p]);
		log_line(ps[p], g_fc_seen[p]);
		log_line(pc[p], g_fc_cut[p]);
		if (g_farcull_cycle)
			log_line(pu[p], g_fc_us[p]);
	}
	if (!g_farcull_cycle)
		return;
	static const char *const bt[FC_BUCKETS] = { "farcull tested <2", "farcull tested <4", "farcull tested <6", "farcull tested <8",
		"farcull tested <12", "farcull tested <16", "farcull tested <24", "farcull tested <32", "farcull tested <64", "farcull tested bigger" };
	static const char *const bd[FC_BUCKETS] = { "farcull drawn <2", "farcull drawn <4", "farcull drawn <6", "farcull drawn <8",
		"farcull drawn <12", "farcull drawn <16", "farcull drawn <24", "farcull drawn <32", "farcull drawn <64", "farcull drawn bigger" };
	log_line("farcull: counted walks", g_fc_hist_walks);
	log_line("farcull: with a distance limit of their own", g_fc_limited);
	log_line("farcull: view factor (float bits)", g_fc_factor_bits);
	log_line("farcull: most views", g_fc_views_max);
	for (int b = 0; b < FC_BUCKETS; b++) {
		log_line(bt[b], g_fc_tested[b]);
		log_line(bd[b], g_fc_drawn[b]);
	}
}
