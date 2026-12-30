/* ---- moving map pieces far away and out of sight (switch file "moverskip") ----
 * 0x81245114 physInterpolating(actor, dt): an actor on a Matinee path. +0x250 finds the running SeqAct_Interp, whose
 * Position (+0x134) alone gives the place, so a frame left out loses nothing while the path plays. Census of 2026-12-22
 * (benchmarks/2026-12-22-movers): nearly all the time goes to movers beyond 50 m that nobody sees (about 17 a frame at
 * 0.27 ms late in Hero's Pass), and all 25 paths that ended had their playing bit (+0x13C bit 0) cleared at the last
 * update already. So: never skip unless that bit is set, and the last place is always applied.
 * Skipped only if neither the mover nor anything attached to it was drawn in the last second, no pawn rides on it, and the
 * path has been seen for a few updates: every 2nd update runs beyond 25 m, every 4th beyond 50 m; dt is carried over. */
#define MV_OFFSET   0x00245114u
#define MV_SLOTS    512                 /* power of 2 */
#define MV_WARM     4
#define MV_ATT_MAX  32
#define MV_GAP_US   1000000u
typedef void (*MvFn)(void *actor, float dt);
typedef int (*MvFindFn)(void *actor, void **track, void **inst, void **interp);
typedef struct { void *actor, *interp; SceUInt32 seen, runs, calls; float dt; } MvSlot;
static MvSlot g_mv[MV_SLOTS];
static unsigned char g_mv_known[256];   /* set once a mover with this hash had a path: saves mv_gone the table walk */
/* why an update on a path was not skipped: 0 not playing, 1 not playing but bit 20 set, 2 near, 3 itself drawn, 4 something
 * attached drawn, 5 a pawn or the list odd, 6 may skip (warming up or its turn) */
static SceUInt32 g_mv_why, g_mv_why_n[7], g_mv_why_us[7];
static SceUID g_hook_mv = -1;
static tai_hook_ref_t g_ref_mv;
static int g_moverskip;
static SceUInt32 g_mv_run, g_mv_run_us, g_mv_far, g_mv_far_us, g_mv_skip, g_mv_skip_us, g_mv_last, g_mv_full, g_mv_rider, g_mv_lost;

static MvSlot *mv_slot(void *actor, SceUInt32 now) {
	SceUInt32 h = ((SceUInt32)actor >> 4) * 2654435761u >> 16;
	MvSlot *use = NULL;
	for (int i = 0; i < 8; i++) {
		MvSlot *s = &g_mv[(h + i) & (MV_SLOTS - 1)];
		int old = !s->actor || now - s->seen > MV_GAP_US;
		if (s->actor == actor && !old)
			return s;
		if (old && !use)
			use = s;
	}
	if (use) {
		sceClibMemset(use, 0, sizeof(*use));
		use->actor = actor;
		g_mv_known[h & 255u] = 1;
		use->calls = ((SceUInt32)actor >> 6) & 3u;      /* not all movers on the same frame */
	} else {
		g_mv_full++;
	}
	return use;
}

/* The path is gone (or another one took over) while updates were left out: the mover may be a little short of its end.
 * Never seen in the census; counted so the log proves it. */
static void mv_gone(void *actor) {
	SceUInt32 h = ((SceUInt32)actor >> 4) * 2654435761u >> 16;
	if (!g_mv_known[h & 255u])
		return;
	for (int i = 0; i < 8; i++) {
		MvSlot *s = &g_mv[(h + i) & (MV_SLOTS - 1)];
		if (s->actor == actor && s->interp) {
			if (s->dt > 0.0f)
				g_mv_lost++;
			s->interp = NULL;
			s->dt = 0.0f;
			s->runs = 0;
			return;
		}
	}
}

static int mv_drawn(const unsigned char *a) {
	const unsigned char *c = *(const unsigned char *const *)(a + 0x15C);
	return !c || !(*(const float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f);
}

/* 0 = run every update, else the mask of updates to leave out */
static SceUInt32 mv_mask(const unsigned char *a, const unsigned char *interp) {
	SceUInt32 fl = *(const SceUInt32 *)(interp + 0x13C);
	g_mv_why = !(fl & 1u) && (fl & 0x100000u) ? 1u : 0u;
	if (!g_player_pawn || !g_time_ok || !(fl & 1u))
		return 0;
	float d = dist_sq(a, g_player_pawn);
	g_mv_why = 2;
	if (!(d >= 2500.0f * 2500.0f))
		return 0;
	g_mv_why = 3;
	if (mv_drawn(a))
		return 0;
	g_mv_why = 5;
	SceInt32 n = *(const SceInt32 *)(a + 0x13C);
	unsigned char *const *att = *(unsigned char *const *const *)(a + 0x138);
	if (n < 0 || n > MV_ATT_MAX || (n && !att))
		return 0;
	for (int i = 0; i < n; i++) {
		const unsigned char *o = att[i];
		if (!o)
			continue;
		if (is_pawn(o)) {
			g_mv_rider++;
			return 0;
		}
		if (*(const unsigned char *const *)(o + 0x15C) && mv_drawn(o)) {
			g_mv_why = 4;
			return 0;
		}
	}
	g_mv_why = 6;
	return d >= 5000.0f * 5000.0f ? 3u : 1u;
}

static void hook_movers(void *actor, float dt) {
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_mv;
	struct _tai_hook_user *next = (struct _tai_hook_user *)cur->next;
	MvFn fn = (MvFn)(next ? next->func : cur->old);
	unsigned char *a = (unsigned char *)actor;
	if (*(const SceInt32 *)(a + 0x180) <= 0) {      /* no latent actions: at rest, nothing to look up */
		mv_gone(actor);
		fn(actor, dt);
		return;
	}
	SceUInt32 t0 = sceKernelGetProcessTimeLow(), mask = 0;
	void *track = NULL, *inst = NULL, *interp = NULL;
	MvSlot *s = NULL;
	SceUInt32 why = 0;
	if (((MvFindFn)(*(void ***)a)[0x250 / 4])(a, &track, &inst, &interp) && interp) {
		s = mv_slot(actor, t0);
		if (s) {
			s->seen = t0;
			if (s->interp != interp) {
				if (s->interp && s->dt > 0.0f)
					g_mv_lost++;
				s->interp = interp;
				s->runs = 0;
			}
			mask = mv_mask(a, (const unsigned char *)interp);
			why = g_mv_why;
			if (mask && s->runs >= MV_WARM && (++s->calls & mask) != 0) {
				s->dt += dt;
				g_mv_skip++;
				g_mv_skip_us += sceKernelGetProcessTimeLow() - t0;
				return;
			}
			if (s->dt > 0.0f && !(*(const SceUInt32 *)((unsigned char *)interp + 0x13C) & 1u))
				g_mv_last++;                    /* path over with skipped time open: applied now */
			s->runs++;
			dt += s->dt;
			s->dt = 0.0f;
		}
	} else {
		mv_gone(actor);
	}
	fn(actor, dt);
	SceUInt32 us = sceKernelGetProcessTimeLow() - t0;
	g_mv_run++;
	g_mv_run_us += us;
	g_mv_why_n[why]++;
	g_mv_why_us[why] += us;
	if (mask) {
		g_mv_far++;
		g_mv_far_us += us;
	}
}

static void movers_log(void) {
	for (int k = 0; k < 7; k++) {
		log_line("moverskip: reason", (SceUInt32)k);
		log_line("moverskip:   updates", g_mv_why_n[k]);
		log_line("moverskip:   us", g_mv_why_us[k]);
	}
	log_line("moverskip: updates run", g_mv_run);
	log_line("moverskip: us in those", g_mv_run_us);
	log_line("moverskip: of those far and unseen", g_mv_far);
	log_line("moverskip: us in those (far)", g_mv_far_us);
	log_line("moverskip: updates left out", g_mv_skip);
	log_line("moverskip: us in those (left out)", g_mv_skip_us);
	log_line("moverskip: last updates applied after a skip", g_mv_last);
	log_line("moverskip: path gone with skipped time open", g_mv_lost);
	log_line("moverskip: not skipped, a pawn rides", g_mv_rider);
	log_line("moverskip: table full", g_mv_full);
}

static void movers_init(SceUID modid) {
	static const unsigned char sig[10] = { 0x2d, 0xe9, 0xf0, 0x43, 0x2d, 0xed, 0x02, 0x8a, 0x85, 0xb0 };
	SceIoStat st;
	if (sceIoGetstat(OUT_DIR "/moverskip", &st) < 0 || !g_seg0)
		return;
	if (sceClibMemcmp(g_seg0 + MV_OFFSET, sig, 10) != 0) {
		log_line("moverskip: OFF, code differs", *(const SceUInt32 *)(g_seg0 + MV_OFFSET));
		return;
	}
	g_hook_mv = taiHookFunctionOffset(&g_ref_mv, modid, 0, MV_OFFSET, 1, hook_movers);
	log_line("moverskip: ON, hook", (SceUInt32)g_hook_mv);
	g_moverskip = g_hook_mv >= 0;
}
