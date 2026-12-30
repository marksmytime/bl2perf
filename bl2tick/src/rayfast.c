/* ---- the ray test over the objects that are not in PhysX's search tree (switch file "rayfast", 2026-12-25) ----
 * 0x81773F1C(list, count, callback, user, ray, distance, groups): tests the ray against the box of every object in a plain list, for each
 * box with 2 to 9 calls of the library's fabsf. The static objects of the level sit in that list, so one floor test of a dropped item
 * (lootray.c) took about 4 ms: 0.86 ms per frame in the seconds under 30 FPS of sess146, 0.17 in the others.
 * Here: the same tests in the same order with the processor's own abs, and the next objects fetched ahead. Same callback, same result.
 * A ray without an end (distance = FLT_MAX) goes to the game's code.
 * Self-check: in the first RF_CHECKS calls both versions first run with a callback that only notes which objects it is given; one
 * difference turns this off. The two times go to the log.
 * Second part: the import stub of fabsf itself (0x81D23EDC, 882 call sites) becomes "vabs.f32 s0, s0; bx lr".
 * Object: +0x04 owner, +0x08 flags (bit 1 = box is up to date), +0x18 pool (+0x10 = boxes of 24 bytes: min, max), +0x1C group,
 * +0x20 number of its box. */
#define RF_OFFSET     0x00773F1Cu
#define RF_UPDATE     0x0003B72Cu       /* seg1: void (*)(owner, box), brings a box up to date */
#define RF_FABSF      0x00D23EDCu       /* seg0: import stub */
#define RF_CHECKS     64u
#define RF_FLT_MAX    0x7F7FFFFFu
typedef int (*RfCallback)(void *object, float *distance, void *user);
typedef struct { SceUInt32 n, hash; } RfNote;

static tai_hook_ref_t g_ref_rf;
static SceUID g_hook_rf = -1;
static volatile int g_rayfast;          /* 1 = on, -1 = turned off by the self-check */
static SceUInt32 g_rf_calls, g_rf_us, g_rf_us_max, g_rf_objects, g_rf_most, g_rf_endless;
static SceUInt32 g_rf_checked, g_rf_differ, g_rf_chk_game_us, g_rf_chk_own_us, g_rf_chk_given;

static int rf_note(void *object, float *distance, void *user) {
	RfNote *n = (RfNote *)user;
	(void)distance;
	n->n++;
	n->hash = (n->hash ^ (SceUInt32)object) * 16777619u;
	return 0;
}

static inline __attribute__((always_inline)) float rf_abs(float x) {
	__asm__("vabs.f32 %0, %0" : "+t"(x));
	return x;
}

static int rf_walk(unsigned char *const *list, int count, RfCallback cb, void *user, const float *ray, float distance, SceUInt32 groups) {
	const float ox = ray[0], oy = ray[1], oz = ray[2];
	float ex = ox + ray[3] * distance, ey = oy + ray[4] * distance, ez = oz + ray[5] * distance;
	for (int i = 0; i < count; i++) {
		if (i + 8 < count) {
			const unsigned char *far = list[i + 8], *near = list[i + 3];
			__builtin_prefetch(far + 0x08);
			__builtin_prefetch(far + 0x20);
			SceUInt32 k = *(const unsigned short *)(near + 0x20);
			const unsigned char *pool = *(const unsigned char *const *)(near + 0x18);
			if (pool && k != 0xFFFF)
				__builtin_prefetch(*(const unsigned char *const *)(pool + 0x10) + k * 24);
		}
		unsigned char *o = list[i];
		if (!(groups & *(const SceUInt32 *)(o + 0x1C)))
			continue;
		SceUInt32 k = *(const unsigned short *)(o + 0x20);
		if (k == 0xFFFF)                /* no box: the game would read address 0 here */
			continue;
		const unsigned char *pool = *(const unsigned char *const *)(o + 0x18);
		if (!(*(SceUInt32 *)(o + 8) & 2u)) {
			*(SceUInt32 *)(o + 8) |= 2u;
			void (*update)(void *, void *) = *(void (**)(void *, void *))(g_seg1 + RF_UPDATE);
			if (update) {
				update(*(void **)(o + 4), *(unsigned char *const *)(pool + 0x10) + k * 24);
				k = *(const unsigned short *)(o + 0x20);
			}
		}
		const float *b = (const float *)(*(const unsigned char *const *)(pool + 0x10) + k * 24);
		float dx = ex - ox, bx = b[3] - b[0], cx = (ox + ex) - (b[3] + b[0]), ax = rf_abs(dx);
		if (!(rf_abs(cx) <= bx + ax))
			continue;
		float dy = ey - oy, by = b[4] - b[1], cy = (oy + ey) - (b[4] + b[1]), ay = rf_abs(dy);
		if (!(rf_abs(cy) <= by + ay))
			continue;
		float dz = ez - oz, bz = b[5] - b[2], cz = (oz + ez) - (b[5] + b[2]), az = rf_abs(dz);
		if (!(rf_abs(cz) <= bz + az) ||
		    !(rf_abs(cz * dy - cy * dz) <= bz * ay + by * az) ||
		    !(rf_abs(cx * dz - cz * dx) <= bz * ax + bx * az) ||
		    !(rf_abs(cy * dx - cx * dy) <= by * ax + bx * ay))
			continue;
		int r = cb(o, &distance, user);
		if (r & 1)
			return 1;
		if (r & 2) {                    /* hit: the ray ends there now */
			ex = ox + ray[3] * distance;
			ey = oy + ray[4] * distance;
			ez = oz + ray[5] * distance;
		}
	}
	return 0;
}

static int hook_rayfast(unsigned char *const *list, int count, RfCallback cb, void *user, const float *ray, const float *distance, SceUInt32 groups) {
	if (g_rayfast <= 0 || *(const SceUInt32 *)distance == RF_FLT_MAX) {
		g_rf_endless++;
		return TAI_CONTINUE(int, g_ref_rf, list, count, cb, user, ray, distance, groups);
	}
	if (g_rf_checked < RF_CHECKS) {
		RfNote a = { 0, 2166136261u }, b = { 0, 2166136261u };
		/* own version first: the other one then finds the objects in the cache, so the gain in the log is on the low side */
		SceUInt32 t0 = sceKernelGetProcessTimeLow();
		rf_walk(list, count, rf_note, &b, ray, *distance, groups);
		SceUInt32 t1 = sceKernelGetProcessTimeLow();
		TAI_CONTINUE(int, g_ref_rf, list, count, rf_note, &a, ray, distance, groups);
		SceUInt32 t2 = sceKernelGetProcessTimeLow();
		g_rf_checked++;
		g_rf_chk_own_us += t1 - t0;
		g_rf_chk_game_us += t2 - t1;
		g_rf_chk_given += a.n;
		if (a.n != b.n || a.hash != b.hash) {
			g_rf_differ++;
			g_rayfast = -1;
			return TAI_CONTINUE(int, g_ref_rf, list, count, cb, user, ray, distance, groups);
		}
	}
	SceUInt32 t = sceKernelGetProcessTimeLow();
	int r = rf_walk(list, count, cb, user, ray, *distance, groups);
	t = sceKernelGetProcessTimeLow() - t;
	g_rf_calls++;
	g_rf_us += t;
	if (t > g_rf_us_max)
		g_rf_us_max = t;
	g_rf_objects = (SceUInt32)count;
	if ((SceUInt32)count > g_rf_most)
		g_rf_most = (SceUInt32)count;
	return r;
}

/* every 15 s */
static void rayfast_log(void) {
	SceUInt32 v[7] = { (SceUInt32)g_rayfast, g_rf_calls, g_rf_us, g_rf_us_max, g_rf_objects, g_rf_most, g_rf_endless };
	SceUInt32 c[5] = { g_rf_checked, g_rf_differ, g_rf_chk_game_us, g_rf_chk_own_us, g_rf_chk_given };
	sl_line("rayfast", " on, tests, us, longest us, objects in the list, most, left to the game", v, 7);
	sl_line("rayfast", " compared, different, us of the game's code, us of this one, objects handed on", c, 5);
}

static void rayfast_init(SceUID modid) {
	/* stmdb sp!, {r4-r11, lr}; vpush {s16-s31}; sub sp, #76 */
	static const unsigned char sig[10] = { 0x2d, 0xe9, 0xf0, 0x4f, 0x2d, 0xed, 0x10, 0x8a, 0x93, 0xb0 };
	static const SceUInt32 vabs[2] = { 0xEEB00AC0u, 0xE12FFF1Eu };    /* vabs.f32 s0, s0; bx lr */
	SceIoStat st;
	if (sceIoGetstat(OUT_DIR "/rayfast", &st) < 0 || !g_seg0 || !g_seg1)
		return;
	/* movw ip, #x; movt ip, #x; bx ip: a filled-in import stub */
	const SceUInt32 *s = (const SceUInt32 *)(g_seg0 + RF_FABSF);
	if ((s[0] & 0xFFF0F000u) == 0xE300C000u && (s[1] & 0xFFF0F000u) == 0xE340C000u && s[2] == 0xE12FFF1Cu)
		log_line("rayfast: fabsf in place, answer", (SceUInt32)taiInjectData(modid, 0, RF_FABSF, vabs, sizeof(vabs)));
	else
		log_line("rayfast: fabsf left alone, its stub differs", s[0]);
	if (sceClibMemcmp(g_seg0 + RF_OFFSET, sig, sizeof(sig)) != 0) {
		log_line("rayfast: OFF, code differs", *(const SceUInt32 *)(g_seg0 + RF_OFFSET));
		return;
	}
	g_hook_rf = taiHookFunctionOffset(&g_ref_rf, modid, 0, RF_OFFSET, 1, hook_rayfast);
	log_line("rayfast: ON, hook", (SceUInt32)g_hook_rf);
	g_rayfast = g_hook_rf >= 0;
}
