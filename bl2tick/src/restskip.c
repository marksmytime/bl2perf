/* "partrest" and "gunrest" (2026-12-23): less work for effects nobody sees and guns nobody holds.
 *  - partrest: an active particle system that has not been drawn for a second, and has been ticked without a gap
 *    for RS_PART_WARM frames since, ticks every 4th frame; the time is carried over. A new or reused effect, one
 *    that is drawn, and the player's own always tick.
 *  - gunrest: a weapon actor without Instigator (looked up by name) and without movement (Physics +0xA0 = none), so one in a
 *    pickup or a container, ticks every 4th frame with its components; the time is carried over. A skipped weapon
 *    gets the "ticked this frame" bit the way AActor::Tick (0x811E338E) sets it.
 * "restcycle": blocks of 6 s, odd = gunrest on (partrest was tested in sess125 and stays on). */
#define RS_PART_WARM 30u
#define RS_WEAPON_VT 0x820C3BDCu
#define RS_CYCLE_US  6000000u
static int g_partrest, g_gunrest, g_restcycle, g_partrest_now, g_gunrest_now;
static SceUInt32 g_rs_frame, g_rs_types;       /* bit n: the walk was called with tick type n */
static SceUInt32 g_rs_part, g_rs_part_idle, g_rs_part_unseen, g_rs_part_skip;
static SceUInt32 g_rs_gun, g_rs_gun_free, g_rs_gun_mine, g_rs_gun_moving, g_rs_gun_skip, g_rs_full, g_rs_gun_grouped;
/* A table of their own: effects come and go, and the shared g_slots never frees a slot (19,031 misses in one run).
 * An entry not used in the last two frames is free. */
#define RS_SLOTS 1024                   /* power of 2 */
static SceUInt32 g_rs_seen_far[4];
typedef struct {
	void *obj;
	SceUInt32 place;                /* frame of the last call */
	float skipped_dt;
	SceUInt16 calls, warm;
} RestSlot;
static RestSlot g_rs_slots[RS_SLOTS];
static RestSlot *rs_slot(void *obj) {
	SceUInt32 h = ((SceUInt32)obj >> 4) * 2654435761u >> 16;
	RestSlot *use = NULL;
	for (int i = 0; i < 8; i++) {
		RestSlot *s = &g_rs_slots[(h + i) & (RS_SLOTS - 1)];
		if (s->obj == obj)
			return s;
		if (!use && (!s->obj || g_rs_frame - s->place > 1))
			use = s;
	}
	if (use) {
		use->obj = obj;
		use->place = 0;
		use->skipped_dt = 0.0f;
		use->warm = 0;
		use->calls = (SceUInt16)(h & 3);        /* not all on the same frame */
	}
	return use;
}static void sl_line(const char *name, const char *what, const SceUInt32 *v, int n);

static void rs_frame(SceUInt32 now) {
	SceUInt32 id = now / RS_CYCLE_US;
	g_rs_frame++;
	g_partrest_now = g_partrest;
	g_gunrest_now = g_gunrest && (!g_restcycle || (id & 1));
}

/* 1 = leave this weapon out this frame; otherwise the time to add is in *dt */
static int rs_gun(unsigned char *a, const unsigned char *gw, float *dt) {
	g_rs_gun++;
	if (!g_pr_done)
		pr_actor(a);
	if (!g_inst_off)
		return 0;
	const void *inst = *(void **)(a + g_inst_off);
	if (inst) {
		if (inst == g_player_pawn)
			g_rs_gun_mine++;
		return 0;
	}
	g_rs_gun_free++;
	if (*(a + 0xA0) != 0) {
		g_rs_gun_moving++;
		return 0;
	}
	RestSlot *s = rs_slot(a);
	if (!s) {
		g_rs_full++;
		return 0;
	}
	if (s->place != g_rs_frame - 1)         /* new here, or away for a while */
		s->skipped_dt = 0.0f;
	s->place = g_rs_frame;
	if (g_gunrest_now && g_player_pawn && (s->calls++ & 3) != 0) {
		s->skipped_dt += *dt;
		U32(a, 0xBC) = (U32(a, 0xBC) & ~0x20u) | ((U32(gw, 0x154) & 1) << 5);
		g_rs_gun_skip++;
		return 1;
	}
	*dt += s->skipped_dt;
	s->skipped_dt = 0.0f;
	return 0;
}

static int rs_part(unsigned char *c, float *dt) {
	g_rs_part++;
	if (!(U32(c, 0x25C) & 0x102)) {         /* the tick's own first test: nothing to do */
		g_rs_part_idle++;
		return 0;
	}
	RestSlot *s = rs_slot(c);
	if (!s) {
		g_rs_full++;
		return 0;
	}
	if (s->place != g_rs_frame - 1) {
		s->skipped_dt = 0.0f;
		s->warm = 0;
	}
	s->place = g_rs_frame;
	int unseen = g_time_ok && g_player_pawn && *(float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f &&
	             *(unsigned char **)(c + COMP_OWNER_OFFSET) != g_player_pawn;
	if (!unseen) {
		const unsigned char *ow = *(unsigned char *const *)(c + COMP_OWNER_OFFSET);
		if (g_gov_level && ow && g_player_pawn) {
			float d2 = dist_sq(ow, g_player_pawn);
			g_rs_seen_far[d2 < 1500.0f * 1500.0f ? 0 : d2 < 3000.0f * 3000.0f ? 1 : d2 < 6000.0f * 6000.0f ? 2 : 3]++;
		}
		s->warm = 0;
	} else {
		g_rs_part_unseen++;
		if (s->warm < RS_PART_WARM) {
			s->warm++;
		} else if (g_partrest_now && (s->calls++ & 3) != 0) {
			s->skipped_dt += *dt;
			g_rs_part_skip++;
			return 1;
		}
	}
	*dt += s->skipped_dt;
	s->skipped_dt = 0.0f;
	return 0;
}

static void rs_log(void) {
	/* effects on screen ticked while the governor acts: within 15 m, 30 m, 60 m, farther */
	sl_line("rest: seen effects by distance", "", g_rs_seen_far, 4);
	/* effects: ticks, idle, unseen, left out; guns: ticks, no holder, the player's, no holder but moving, left out; table full; frames; guns in a tick group; tick types seen */
	SceUInt32 v[13] = { g_rs_part, g_rs_part_idle, g_rs_part_unseen, g_rs_part_skip,
	                    g_rs_gun, g_rs_gun_free, g_rs_gun_mine, g_rs_gun_moving, g_rs_gun_skip, g_rs_full, g_rs_frame, g_rs_gun_grouped, g_rs_types };
	sl_line("rest", "", v, 13);
	SceUInt32 o[2] = { g_inst_off, g_owner_off };
	sl_line("rest offsets", " Instigator, Owner", o, 2);
}