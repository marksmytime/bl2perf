/* "inerttick" (2026-12-25): the Tick of an actor that has nothing to do, without the calls.
 * AActor::Tick (0x811E338E) with the plain functions behind it (disassembly read in full, re/hot-code.md) is:
 *   - the "ticked this frame" bit (+0xBC bit 5) is set to the world's (+0x154 bit 0)
 *   - vt +0x268 TickAuthoritative 0x811E3592: the script Tick event if +0xBC & 0x100; ProcessState (vt +0x108, 0x810AFF28: leaves at
 *     once without a StateFrame (+0x18) or without code in it (its +0x18)); the timers (+0xB0, count +0xB4); LifeSpan (+0xE8);
 *     physics if +0xA0 is not 0
 *   - vt +0x270 TickSpecial 0x811E369C: only if +0xC4 & 0x4000 and +0x15C are set
 *   - an event if +0xC4 & 0x800
 *   - returns 1.
 * With none of that wanted, only the bit is left. That is tested here from the actor's own fields, and only for classes whose
 * vtable has exactly these functions (a class with one of our wrappers does not). AEmitter::Tick (0x813A17C0) is the same
 * followed by a list (+0x174 count, +0x18C) that must be empty.
 * So this is not a throttle: the outcome is the game's. The first IN_CHECKS cases, and later one in 1,024, run the game's Tick
 * and compare the actor; a class with a difference is left to the game from then on.
 * "inertcycle": 4 s phases, odd = on. */
#define IN_TICK_ELF     0x811E338Fu
#define IN_EMITTER_ELF  0x813A17C1u
#define IN_AUTH_ELF     0x811E3593u
#define IN_STATE_ELF    0x810AFF29u
#define IN_SPECIAL_ELF  0x811E369Du
#define IN_CLASSES      512u             /* power of 2 */
#define IN_CHECKS       4000u
#define IN_WORDS        88               /* AActor up to +0x160 */
#define IN_CYCLE_US     4000000u
enum { IN_NEW = 0, IN_NO, IN_PLAIN, IN_EMITTER };
typedef struct {
	void *vt;
	SceUInt32 kind;
} InertClass;
static InertClass g_in_class[IN_CLASSES] __attribute__((aligned(32)));
static int g_inert, g_inert_cycle, g_inert_now;
static SceUInt32 g_in_done, g_in_busy, g_in_checked, g_in_bad, g_in_bad_at, g_in_bad_vt, g_in_full;
static int g_walkrest;
static SceUInt32 g_wr_left, g_wr_woken;
static SceUInt32 g_in_group_seen, g_in_group_inert;   /* actors of tick groups 1-4, every 16th frame: could they use it too? */

static SceUInt32 in_fn(const void *vt, SceUInt32 off) {
	return *(const SceUInt32 *)((const unsigned char *)vt + off) - (SceUInt32)g_seg0 + ELF_BASE;
}

static InertClass *in_class(void *vt) {
	SceUInt32 h = ((SceUInt32)vt >> 2) * 2654435761u >> 23;
	for (SceUInt32 i = 0; i < 16; i++) {
		InertClass *c = &g_in_class[(h + i) & (IN_CLASSES - 1)];
		if (c->vt == vt)
			return c;
		if (!c->vt) {
			SceUInt32 tick = in_fn(vt, 0x20C);
			c->kind = in_fn(vt, 0x268) != IN_AUTH_ELF || in_fn(vt, 0x108) != IN_STATE_ELF || in_fn(vt, 0x270) != IN_SPECIAL_ELF ? IN_NO
			        : tick == IN_TICK_ELF ? IN_PLAIN : tick == IN_EMITTER_ELF ? IN_EMITTER : IN_NO;
			c->vt = vt;
			return c;
		}
	}
	g_in_full++;
	return NULL;
}

/* the actor's Tick would do nothing but set its bit (the caller has tested bDeleteMe, +0xBC & 0x10) */
static InertClass *in_idle(const unsigned char *a, SceUInt32 bc) {
	SceUInt32 a0 = U32(a, 0xA0);
	if ((a0 & 0xFF) != 0 || ((a0 >> 8) & 0xFF) == 2 || ((a0 >> 16) & 0xFF) < 2)
		return NULL;
	if (S32(a, 0xB4) > 0 || (U32(a, 0xE8) << 1) != 0)
		return NULL;
	SceUInt32 c4 = U32(a, 0xC4);
	if ((c4 & 0x800) || ((c4 & 0x4000) && U32(a, 0x15C)))
		return NULL;
	InertClass *c = in_class(*(void **)a);
	if (!c || c->kind < IN_PLAIN)
		return NULL;
	const unsigned char *sf = *(const unsigned char *const *)(a + 0x18);
	if (sf) {
		if (U32(sf, 0x18) || ((bc & 0x100) && (U32(sf, 0x2C) & 0x20000)))
			return NULL;
	} else if (bc & 0x100) {
		return NULL;
	}
	if (c->kind == IN_EMITTER && S32(a, 0x174) > 0 && U32(a, 0x18C))
		return NULL;
	return c;
}

static int in_check(unsigned char *a, InertClass *c, SceUInt32 want_bc, int tick_type, float dt) {
	SceUInt32 before[IN_WORDS];
	for (int i = 0; i < IN_WORDS; i++)
		before[i] = U32(a, i * 4);
	before[0xBC / 4] = want_bc;
	int r = ((FdlActorTickFn)VFN(a, 0x20C))(a, tick_type, dt);
	g_in_checked++;
	int at = r != 1 ? 0xFFF : 0;
	for (int i = 0; i < IN_WORDS && !at; i++)
		if (U32(a, i * 4) != before[i])
			at = i * 4 + 1;                 /* + 1: a difference at 0 is one too */
	if (at) {
		if (!g_in_bad++) {
			g_in_bad_at = (SceUInt32)at;
			g_in_bad_vt = (SceUInt32)c->vt - (SceUInt32)g_seg0 + ELF_BASE;
		}
		c->kind = IN_NO;
	}
	return r;
}

/* what the call of the actor's Tick in the walk returns */
static int in_tick(unsigned char *a, SceUInt32 bc, const unsigned char *gw, int tick_type, float dt) {
	InertClass *c = in_idle(a, bc);
	if (!c) {
		g_in_busy++;
		return ((FdlActorTickFn)VFN(a, 0x20C))(a, tick_type, dt);
	}
	SceUInt32 want = (bc & ~0x20u) | ((U32(gw, 0x154) & 1) << 5);
	g_in_done++;
	if (g_in_checked < IN_CHECKS || !(g_in_done & 1023))
		return in_check(a, c, want, tick_type, dt);
	U32(a, 0xBC) = want;
	return 1;
}

static void in_log(void) {
	SceUInt32 w[2] = { g_wr_left, g_wr_woken };
	if (g_walkrest)
		sl_line("walkrest: left out, woken early", "", w, 2);
	SceUInt32 v[9] = { g_in_done, g_in_busy, g_in_checked, g_in_bad, g_in_bad_at, g_in_bad_vt, g_in_full, g_in_group_seen, g_in_group_inert };
	/* nothing to do, ticked, compared, different, first at + 1, its vtable, table full, grouped seen, of those idle */
	sl_line("inert", "", v, 9);
}

static void in_init(const unsigned char *code) {
	/* pieces of the four functions without addresses in them */
	static const struct { SceUInt32 at; unsigned char b[8]; } sig[] = {
		{ 0x811E34FCu, { 0x21,0x68,0x20,0x1C,0xB0,0xEE,0x48,0x0A } }, { 0x811E350Au, { 0xD4,0xF8,0xC4,0x00,0x10,0xF4,0x00,0x60 } },
		{ 0x811E35EAu, { 0x21,0x68,0x20,0x1C,0xB0,0xEE,0x48,0x0A } }, { 0x811E364Au, { 0x12,0xF0,0x10,0x01,0x14,0xD1,0x94,0xF8 } },
		{ 0x811E36AEu, { 0xD4,0xF8,0xC4,0x00,0x10,0xF4,0x80,0x40 } }, { 0x810AFF3Cu, { 0xDB,0xF8,0x18,0x90,0xB9,0xF1,0x00,0x0F } },
		{ 0x810AFF4Cu, { 0xD9,0xF8,0x18,0x00,0x00,0x28,0x00,0xF0 } }, { 0x813A17DAu, { 0x00,0x28,0x00,0xF0,0xBF,0x82,0xDB,0xF8 } },
	};
	SceIoStat st;
	SW(g_inert_cycle, sceIoGetstat(OUT_DIR "/inertcycle", &st) >= 0);
	SW(g_inert, g_fdl_fast && (g_inert_cycle || sceIoGetstat(OUT_DIR "/inerttick", &st) >= 0));
	for (unsigned i = 0; g_inert && i < sizeof(sig) / sizeof(sig[0]); i++)
		if (sceClibMemcmp(code + (sig[i].at - ELF_BASE), sig[i].b, 8) != 0) {
			g_inert = 0;
			log_line("inerttick: code not as expected, OFF, at", sig[i].at);
		}
	if (TESTS && !g_inert)
		g_inert_cycle = 0;
	log_line("inerttick", (SceUInt32)g_inert);
	log_line("inertcycle", (SceUInt32)g_inert_cycle);
}
/* "walkrest" (2026-12-25, needs "inerttick"): an actor whose Tick had nothing to do and that had no ticking component WR_QUIET
 * walks in a row gets the full look only every 4th walk, by its place in the list. On the others only the line with Physics (+0xA0),
 * the timer count (+0xB4) and the flags (+0xBC) is read; if any of that changed it is looked at in full at once. Something else that
 * wakes it (state code, LifeSpan, a component switched on) is seen up to 3 frames late.
 * "restlistcycle" (test): 4 s blocks, bit 0 of the block number = "cucfast" (main.c), bit 1 = "walkrest". */
#define WR_MAX    6144
#define WR_QUIET  63u
#define RL_CYCLE_US 4000000u
static int g_walkrest, g_wr_now, g_cucfast, g_cf_now, g_rl_cycle;
static void *g_wr_actor[WR_MAX];
static SceUInt32 g_wr_flags[WR_MAX];    /* +0xBC without the ticked bit, bit 5 = counted enough walks */
static SceUInt8 g_wr_count[WR_MAX];
static SceUInt32 g_wr_left, g_wr_woken;

static void rl_init(void) {
	SceIoStat st;
	SW(g_rl_cycle, sceIoGetstat(OUT_DIR "/restlistcycle", &st) >= 0);
	if (TESTS)
		SW(g_walkrest, g_inert && (g_rl_cycle || sceIoGetstat(OUT_DIR "/walkrest", &st) >= 0));
	SW(g_cucfast, g_rl_cycle || sceIoGetstat(OUT_DIR "/cucfast", &st) >= 0);
	log_line("walkrest", (SceUInt32)g_walkrest);
	log_line("cucfast", (SceUInt32)g_cucfast);
	log_line("restlistcycle", (SceUInt32)g_rl_cycle);
}

static void rl_frame(SceUInt32 now) {
	SceUInt32 id = now / RL_CYCLE_US;
	g_cf_now = g_cucfast && (!g_rl_cycle || (id & 1));
	if (TESTS)
		g_wr_now = g_walkrest && (!g_rl_cycle || (id & 2));
}

/* resting in this walk, by the table alone */
static inline int wr_rests(SceUInt32 pos, const void *a) {
	return pos < WR_MAX && g_wr_actor[pos] == a && ((pos ^ g_frame) & 3u) && (g_wr_flags[pos] & 0x20u);
}

/* 1 = left out (the ticked bit is set as the Tick would) */
static inline int wr_leave(SceUInt32 pos, unsigned char *a, const unsigned char *gw) {
	SceUInt32 bc = U32(a, 0xBC);
	if ((bc | 0x20u) != g_wr_flags[pos] || S32(a, 0xB4) > 0 || (U32(a, 0xA0) & 0xFF) != 0) {
		g_wr_flags[pos] &= ~0x20u;
		g_wr_count[pos] = 0;
		g_wr_woken++;
		return 0;
	}
	U32(a, 0xBC) = (bc & ~0x20u) | ((U32(gw, 0x154) & 1) << 5);
	g_wr_left++;
	return 1;
}

/* after a full look: quiet = nothing to do and no ticking component */
static inline void wr_note(SceUInt32 pos, unsigned char *a, int quiet) {
	if (pos >= WR_MAX)
		return;
	SceUInt32 f = U32(a, 0xBC) & ~0x20u;
	if (!quiet || g_wr_actor[pos] != a || (g_wr_flags[pos] & ~0x20u) != f) {
		g_wr_actor[pos] = a;
		g_wr_count[pos] = 0;
		g_wr_flags[pos] = f;
		return;
	}
	if (g_wr_count[pos] < WR_QUIET)
		g_wr_count[pos]++;
	else
		g_wr_flags[pos] = f | 0x20u;
}