/* ---- the floor test of dropped items (switch file "lootray") ----
 * 0x812ECE04 (vtable +0x32C) copies a physics body's position to its actor. While bit 17 of actor +0xBC is set it also
 * shoots a ray straight down through the whole level (0x812EDA46) to lay the item flat; the bit is cleared only when the
 * ray hits something. An item without a floor under it repeats that every frame: 11 items took 6 ms per frame in
 * benchmarks/2026-12-22-heavyfight/sess116 (366-399 s), about 0.56 ms each, against 0.02 ms for an item at rest.
 * Only this function reads or clears the bit. The first LR_FREE tests always run; after that an item is tested every
 * LR_MOVED-th call, or every LR_STILL-th while it lies still (LR_LOST-th once LR_GIVEUP tests found nothing: each test
 * of a stuck item cost 2.4 ms in benchmarks/2026-12-22-moverskip). On the other calls the bit is hidden during the call. */
#define LR_OFFSET    0x002ECE04u
#define LR_FLAGS     0xBC
#define LR_BIT       0x20000u
#define LR_FREE      8
#define LR_MOVED     8u
#define LR_STILL     32u
#define LR_GIVEUP    24
#define LR_LOST      128u
#define LR_SLOTS     128             /* power of 2 */
#define LR_GAP_US    1000000u        /* not seen for so long: another item at the same address */
typedef struct {
	void *actor;
	SceUInt32 seen, pos[3];
	SceUInt32 tests, since;
	float first[3];         /* where it was at its first test */
	SceUInt32 saves;        /* times brought back by lootrescue */
	SceUInt32 pick;         /* bPickupable at the first test: 0, 1, 2 = unknown */
	SceUInt32 refused;
} LootRay;
/* items that found no floor in LR_GIVEUP tests: moved since the first test (x, y, z) and place relative to the player */
#define LR_LOSTROWS 128
static struct {
	const char *what;
	char cls[28];
	int v[10];              /* pickupable at the first test, now; body: 0 plain, n = skeletal with n bodies; saves; moved; from the player */
} g_lr_lost[LR_LOSTROWS];
static volatile SceUInt32 g_lr_losts;
static LootRay g_lr[LR_SLOTS];
static SceUID g_hook_lr = -1;
static tai_hook_ref_t g_ref_lr;
static int g_lootray;
static SceUInt32 g_lr_run, g_lr_run_us, g_lr_hidden, g_lr_hidden_us, g_lr_found, g_lr_still, g_lr_most, g_lr_full;

/* "lootrescue" (2026-12-23): items fall through the level (9 of 22 floorless ones in sess124, 9 of 24 in sess125, 20-67 m).
 * One that is LR_FELL below its first place and LR_BELOW below the player is put back on a place the player walked over a
 * moment ago: body asleep, then moved, the two calls the function itself makes after a floor hit (0x812EDAAA-0x812EDABE).
 * The body is NxActor *(BodyInstance +0x64); its vtable 0x820F5E90 is checked first: +0x1C setGlobalPosition (1 uu = 0.02),
 * +0x164 putToSleep. After that the floor test starts over and lays the item flat if it finds the floor. */
#define LR_FELL    1000.0f
#define LR_BELOW   800.0f
#define LR_SAVES   5u
#define LR_NX_VT   0x820F5E90u
#define LR_ISSKEL  0x819C71C1u          /* the component if it is a skeletal mesh, else NULL */
#define LR_TRAIL   8
static float g_lr_trail[LR_TRAIL][3];
static SceUInt32 g_lr_trail_n;          /* places kept so far */
static SceUInt32 g_lr_saved, g_lr_saved_again, g_lr_no_place, g_lr_no_body, g_lr_saved_floor;

/* once a frame: the last places the player walked over, 1 m or more apart */
static void lr_trail(void) {
	static const unsigned char *pawn;
	const unsigned char *pp = g_player_pawn;
	if (!pp || !g_hp_live)
		return;
	if (pp != pawn) {
		pawn = pp;
		g_lr_trail_n = 0;
	}
	if (*(pp + 0xA0) != 1)          /* Physics: walking */
		return;
	const float *p = (const float *)(pp + ACTOR_LOC_OFFSET);
	if (g_lr_trail_n) {
		const float *q = g_lr_trail[(g_lr_trail_n - 1) % LR_TRAIL];
		float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2], d2 = dx * dx + dy * dy + dz * dz;
		if (d2 < 100.0f * 100.0f)
			return;
		if (d2 > 1500.0f * 1500.0f)     /* travelled or respawned */
			g_lr_trail_n = 0;
	}
	for (int i = 0; i < 3; i++)
		g_lr_trail[g_lr_trail_n % LR_TRAIL][i] = p[i];
	g_lr_trail_n++;
}

/* bPickupable of a pickup class, found by name in the class and its parents: UStruct parent +0x44, Children +0x48;
 * UProperty Next +0x40, Offset +0x5C. Where a bool property keeps its bit is not known: it is the word that holds
 * different single bits in all bool properties at the same offset. */
#define LR_BOOLS 32
static const unsigned char *g_lr_pk_cls;        /* the class that was looked up */
static SceUInt32 g_lr_pk_off, g_lr_pk_mask, g_lr_pk_word, g_lr_pk_bools;
static void lr_find_pickupable(const unsigned char *cls) {
	g_lr_pk_cls = cls;
	g_lr_pk_mask = 0;
	const unsigned char *found = pr_find(cls, "bPickupable", &cls), *p;
	if (found) {
		const unsigned char *pcls = *(const unsigned char *const *)(found + OBJ_CLASS_OFFSET);
		const unsigned char *b[LR_BOOLS];
		int nb = 0;
		p = *(const unsigned char *const *)(cls + 0x48);
		for (int k = 0; k < 2000 && lod_ptr_ok(p) && nb < LR_BOOLS; k++, p = *(const unsigned char *const *)(p + 0x40))
			if (*(const unsigned char *const *)(p + OBJ_CLASS_OFFSET) == pcls && U32(p, 0x5C) == U32(found, 0x5C))
				b[nb++] = p;
		g_lr_pk_off = U32(found, 0x5C);
		g_lr_pk_bools = (SceUInt32)nb;
		for (SceUInt32 w = 0x60; w < 0x98 && nb > 1 && !g_lr_pk_mask; w += 4) {
			SceUInt32 all = 0;
			int ok = 1;
			for (int i = 0; i < nb && ok; i++) {
				SceUInt32 v = U32(b[i], w);
				ok = v && !(v & (v - 1)) && !(all & v);
				all |= v;
			}
			if (ok) {
				g_lr_pk_mask = U32(found, w);
				g_lr_pk_word = w;
			}
		}
	}
}

static SceUInt32 lr_pickupable(const unsigned char *actor) {
	const unsigned char *cls = *(const unsigned char *const *)(actor + OBJ_CLASS_OFFSET);
	if (!lod_ptr_ok(cls) || *(void *const *)(*(unsigned char *const *)actor + TICK_SLOT * 4) != (void *)g_loot_tick)
		return 2;
	if (cls != g_lr_pk_cls)
		lr_find_pickupable(cls);
	if (!g_lr_pk_mask || g_lr_pk_off < 0x100 || g_lr_pk_off > 0x1000)
		return 2;
	return (U32(actor, g_lr_pk_off) & g_lr_pk_mask) != 0;
}

/* skeletal mesh items (guns): the bodies of the physics asset, as 0x812ECE78 finds them. Number of bodies, 0 = plain body. */
static int lr_bodies(const unsigned char *skel, unsigned char ***list, int *root) {
	const unsigned char *inst = skel ? *(const unsigned char *const *)(skel + 0x2B8) : NULL;
	if (!skel || *(void *const *)(skel + 0x418) || !inst)
		return 0;
	*root = S32(inst, 0x44);
	*list = *(unsigned char ***)(inst + 0x48);
	int n = S32(inst, 0x4C);
	return *list && n > 0 && n <= 32 && *root >= 0 && *root < n ? n : 0;
}

static void lr_note(const char *what, const LootRay *s, const unsigned char *actor, const float *at) {
	if (g_lr_losts >= LR_LOSTROWS || !g_player_pawn)
		return;
	const float *pp = (const float *)(g_player_pawn + ACTOR_LOC_OFFSET);
	unsigned char *comp = *(unsigned char *const *)(actor + 0x15C), **list;
	unsigned char *skel = comp ? ((unsigned char *(*)(void *))(g_seg0 + (LR_ISSKEL - ELF_BASE)))(comp) : NULL;
	const unsigned char *cls = *(const unsigned char *const *)(actor + OBJ_CLASS_OFFSET);
	int root, *v = g_lr_lost[g_lr_losts].v;
	g_lr_lost[g_lr_losts].what = what;
	g_lr_lost[g_lr_losts].cls[0] = 0;
	if (lod_ptr_ok(cls))
		pr_name(cls, g_lr_lost[g_lr_losts].cls, sizeof(g_lr_lost[0].cls));
	v[0] = (int)s->pick;
	v[1] = (int)lr_pickupable(actor);
	v[2] = lr_bodies(skel, &list, &root);
	v[3] = (int)s->saves;
	for (int i = 0; i < 3; i++) {
		v[4 + i] = (int)(at[i] - s->first[i]);
		v[7 + i] = (int)(at[i] - pp[i]);
	}
	AS_DMB();
	g_lr_losts++;
}

static int lr_body_ok(const unsigned char *body) {
	void *nx = lod_ptr_ok(body) ? *(void *const *)(body + 0x64) : NULL;
	return nx && *(void **)nx == (void *)(g_seg0 + (LR_NX_VT - ELF_BASE));
}
static void lr_put(const unsigned char *body, const float *nxat) {
	void *nx = *(void *const *)(body + 0x64);
	((void (*)(void *))VFN(nx, 0x164))(nx);
	((void (*)(void *, const float *))VFN(nx, 0x1C))(nx, nxat);
}

static int lr_rescue(unsigned char *actor) {	const float *pp = (const float *)(g_player_pawn + ACTOR_LOC_OFFSET);
	const float *to = NULL;
	SceUInt32 have = g_lr_trail_n < LR_TRAIL ? g_lr_trail_n : LR_TRAIL;
	for (SceUInt32 k = 0; k < have && !to; k++) {
		/* newest first, starting one further back for every item saved, so they do not lie in one heap */
		const float *q = g_lr_trail[(g_lr_trail_n - 1 - (k + g_lr_saved) % have) % LR_TRAIL];
		float dx = q[0] - pp[0], dy = q[1] - pp[1], dz = q[2] - pp[2], d2 = dx * dx + dy * dy;
		if (d2 < 700.0f * 700.0f && dz < 300.0f && dz > -300.0f)
			to = q;
	}
	if (!to) {
		g_lr_no_place++;
		return 0;
	}
	unsigned char *comp = *(unsigned char **)(actor + 0x15C);
	unsigned char *skel = comp ? ((unsigned char *(*)(void *))(g_seg0 + (LR_ISSKEL - ELF_BASE)))(comp) : NULL;
	unsigned char **list = NULL, *body = NULL;
	int root = 0, n = lr_bodies(skel, &list, &root);
	if (n)
		body = list[root];
	else if (comp && (!skel || *(void **)(skel + 0x418)))
		body = *(unsigned char **)(comp + 0x184);
	if (!lr_body_ok(body)) {
		g_lr_no_body++;
		return 0;
	}
	float *loc = (float *)(actor + ACTOR_LOC_OFFSET);
	float at[3] = { to[0], to[1], to[2] - 40.0f }, nxat[3];
	for (int i = 0; i < 3; i++)
		nxat[i] = at[i] * 0.02f;
	if (n) {
		/* every body by the same way, so the parts stay together */
		float was[3], q[3];
		void *nx = *(void **)(body + 0x64);
		((void (*)(float *, void *))VFN(nx, 0x2C))(was, nx);
		for (int b = 0; b < n; b++) {
			if (list[b] == body || !lr_body_ok(list[b]))
				continue;
			nx = *(void **)(list[b] + 0x64);
			((void (*)(float *, void *))VFN(nx, 0x2C))(q, nx);
			for (int i = 0; i < 3; i++)
				q[i] += nxat[i] - was[i];
			lr_put(list[b], q);
		}
	}
	lr_put(body, nxat);
	/* the call that follows moves the actor the rest of the way and updates its components */
	loc[0] = at[0];
	loc[1] = at[1];
	loc[2] = at[2] + 20.0f;
	return 1;
}

static LootRay *lr_slot(void *actor, SceUInt32 now) {
	SceUInt32 h = ((SceUInt32)actor >> 4) * 2654435761u >> 16;
	LootRay *use = NULL;
	for (int i = 0; i < 8; i++) {
		LootRay *s = &g_lr[(h + i) & (LR_SLOTS - 1)];
		int old = !s->actor || now - s->seen > LR_GAP_US;
		if (s->actor == actor && !old)
			return s;
		if (old && !use)
			use = s;
	}
	if (use) {
		sceClibMemset(use, 0, sizeof(*use));
		use->actor = actor;
		use->since = ((SceUInt32)actor >> 6) & 7u;      /* not all items on the same frame */
	}
	return use;
}

static int hook_lootray(unsigned char *actor) {
	SceUInt32 *flags = (SceUInt32 *)(actor + LR_FLAGS);
	if (!(*flags & LR_BIT))
		return TAI_CONTINUE(int, g_ref_lr, actor);
	SceUInt32 t0 = sceKernelGetProcessTimeLow();
	LootRay *s = lr_slot(actor, t0);
	int hide = 0;
	if (s) {
		const SceUInt32 *p = (const SceUInt32 *)(actor + ACTOR_LOC_OFFSET);
		int still = p[0] == s->pos[0] && p[1] == s->pos[1] && p[2] == s->pos[2];
		s->seen = t0;
		s->since++;
		if (g_lootrescue && s->tests && s->saves < LR_SAVES && g_player_pawn && g_hp_live) {
			float was[3] = { ((const float *)p)[0], ((const float *)p)[1], ((const float *)p)[2] };
			int fell = was[2] < s->first[2] - LR_FELL &&
			           was[2] < ((const float *)(g_player_pawn + ACTOR_LOC_OFFSET))[2] - LR_BELOW;
			int ok = fell && lr_rescue(actor);
			if (fell && !ok && s->refused++ == 60)
				lr_note("lootrescue refused ", s, actor, was);
			if (ok) {
				lr_note("lootrescue moved ", s, actor, was);
				g_lr_saved++;
				if (s->saves++)
					g_lr_saved_again++;
				s->tests = 0;
				still = 0;
			}
		}
		if (s->tests >= LR_FREE && s->since < (!still ? LR_MOVED : s->tests < LR_GIVEUP ? LR_STILL : LR_LOST)) {
			hide = 1;
			g_lr_still += (SceUInt32)still;
		} else {
			s->pos[0] = p[0]; s->pos[1] = p[1]; s->pos[2] = p[2];   /* where the last test was made */
			const float *fp = (const float *)p;
			if (!s->tests) {
				s->pick = lr_pickupable(actor);
				for (int i = 0; i < 3; i++)
					s->first[i] = fp[i];
			}
			s->tests++;
			if (s->tests == LR_GIVEUP)
				lr_note("lootray no floor ", s, actor, fp);
			if (s->tests >= LR_FREE)
				s->since = s->tests == LR_FREE ? s->since & 7u : 0;
			if (s->tests > g_lr_most)
				g_lr_most = s->tests;
		}
	} else {
		g_lr_full++;
	}
	if (hide)
		*flags &= ~LR_BIT;
	int r = TAI_CONTINUE(int, g_ref_lr, actor);
	if (hide)
		*flags |= LR_BIT;
	SceUInt32 us = sceKernelGetProcessTimeLow() - t0;
	if (hide) {
		g_lr_hidden++;
		g_lr_hidden_us += us;
	} else {
		g_lr_run++;
		g_lr_run_us += us;
		if (!(*flags & LR_BIT)) {
			g_lr_found++;
			if (s) {
				if (s->saves)
					g_lr_saved_floor++;
				s->actor = NULL;
			}
		}
	}
	return r;
}

static void lootray_log(void) {
	static SceUInt32 done;
	/* pickupable at the first test, now (2 = unknown); bodies (0 = plain); saves; moved x y z since the first test; x y z from the player */
	for (; done < g_lr_losts; done++)
		sl_line(g_lr_lost[done].what, g_lr_lost[done].cls, (const SceUInt32 *)g_lr_lost[done].v, 10);
	if (g_lr_pk_cls) {
		SceUInt32 v[4] = { g_lr_pk_off, g_lr_pk_mask, g_lr_pk_word, g_lr_pk_bools };
		sl_line("lootray", " bPickupable offset, mask, word in the property, bools at the offset", v, 4);
	}
	log_line("lootray: floor tests run", g_lr_run);
	log_line("lootray: us in those calls", g_lr_run_us);
	log_line("lootray: of those that found a floor", g_lr_found);
	log_line("lootray: tests left out", g_lr_hidden);
	log_line("lootray: us in those calls (left out)", g_lr_hidden_us);
	log_line("lootray: left out for items lying still", g_lr_still);
	log_line("lootray: most tests for one item", g_lr_most);
	log_line("lootray: table full", g_lr_full);
	if (g_lootrescue) {
		SceUInt32 v[5] = { g_lr_saved, g_lr_saved_again, g_lr_saved_floor, g_lr_no_place, g_lr_no_body };
		sl_line("lootrescue", " brought back, of those again, then found a floor, no place (tries), no body (tries)", v, 5);
	}
}

static void lootray_init(SceUID modid) {
	static const unsigned char sig[8] = { 0x2d, 0xe9, 0xf0, 0x4f, 0x2d, 0xed, 0x10, 0x8a };
	/* ands.w r0, r1, #0x20000 at 0x812ED9CA: the test of the bit */
	static const unsigned char sig2[4] = { 0x11, 0xf4, 0x00, 0x30 };
	SceIoStat st;
	if (sceIoGetstat(OUT_DIR "/lootray", &st) < 0 || !g_seg0)
		return;
	if (sceClibMemcmp(g_seg0 + LR_OFFSET, sig, 8) != 0 || sceClibMemcmp(g_seg0 + 0x002ED9CAu, sig2, 4) != 0) {
		log_line("lootray: OFF, code differs", *(const SceUInt32 *)(g_seg0 + 0x002ED9CAu));
		return;
	}
	g_hook_lr = taiHookFunctionOffset(&g_ref_lr, modid, 0, LR_OFFSET, 1, hook_lootray);
	log_line("lootray: ON, hook", (SceUInt32)g_hook_lr);
	g_lootray = g_hook_lr >= 0;
	/* push {r4, r5, r6, lr}; adds r4, r0, #0 */
	static const unsigned char sig3[4] = { 0x70, 0xb5, 0x04, 0x1c };
	g_lootrescue = g_lootray && sceIoGetstat(OUT_DIR "/lootrescue", &st) >= 0 &&
	               sceClibMemcmp(g_seg0 + (LR_ISSKEL - 1 - ELF_BASE), sig3, 4) == 0;
	log_line("lootrescue", (SceUInt32)g_lootrescue);
}
