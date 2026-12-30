/*
 * bl2tick, stage 2a: measure UE3 actor ticking in Borderlands 2 (PS Vita, update 1.09).
 * Does not change game behavior.
 *
 * Stage 2a: per-class AActor::Tick timing via vtable shadowing. For each distinct actor
 * vtable seen in the loaded levels, a copy is made in a private pool with only the Tick slot
 * (vtable +0x20C) replaced by tick_wrapper; actors are pointed at the copy. Every other
 * virtual still resolves to the game's code. Per-class totals go to
 * ux0:data/bl2tick/classes.csv every 5 s (call times only while the file "timing" exists,
 * because the timer costs ~1.35 us per Tick).
 *
 * Stage 2b: tick throttling, only while ux0:data/bl2tick/throttle exists. NPC/enemy pawns
 * (Tick 0x8142726D) and AI controllers (Tick 0x811E3D4B, AController::Tick, Pawn at +0x194)
 * farther than THROTTLE_DIST from the player skip every 2nd of their own Tick calls; the
 * skipped DeltaSeconds is added to the next Tick, and actors are split between even and odd
 * calls. Skipping an
 * actor's Tick also skips its components (animation) that frame. The player is the pawn of
 * the player controller (vtable 0x820D2DA4); if that cannot be verified, nothing is throttled.
 *
 * Hooks FDeferredTickList filling (eboot seg0 +0xA0634C, see re/hot-code.md):
 *     void Fill(UWorld *world, int tick_type, TickLists *lists, float delta_seconds)
 * where `lists` holds 8 TArrays {data, num, max}: actors then components for each of the
 * 4 tick groups. After the original runs, the hook adds the list sizes, the total number
 * of actors in all loaded levels and the time the gathering took to per-second counters.
 * A low-priority worker writes them to ux0:data/bl2tick/ticks.csv (process time, so rows
 * line up with bl2prof's segment markers).
 *
 * The hook is only installed if the function's bytes match the 1.09 build.
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <taihen.h>

#define OUT_DIR        "ux0:data/bl2tick"
#define BIS_DIR OUT_DIR
#ifdef BL2_RELEASE
#include "../../bl2perf/src/release.h"
#else
#include "bisect.h"
#endif
#define FILL_OFFSET    0xA0634C     /* seg0 */
#define GWORLD_OFFSET  0x1E7EC      /* seg1: UWorld *GWorld */
#define GROUPS         4

#define CODE_LIMIT     0xD80000     /* seg0 offset where code ends (vtable entries point below) */
#define TICK_SLOT      (0x20C / 4)  /* AActor::Tick(float DeltaSeconds, int TickType) */
#define COMP_TICK_SLOT (0x154 / 4)  /* UActorComponent::Tick(float DeltaTime), via ConditionalTick */
#define ACTOR_COMPS    0x58         /* AActor::Components TArray */
#define MAX_VT_ENTRIES 2048
#define MAX_CLASSES    256
#define POOL_SIZE      0x60000      /* 384 KiB for shadow vtables (actors + components) */

/* ELF addresses (update 1.09), converted to runtime with the seg0 base */
#define ELF_BASE            0x81000000u
#define PAWN_TICK_ELF       0x8142726Du  /* shared by player and NPC pawns (Thumb) */
#define AICTRL_TICK_ELF     0x811E3D4Bu  /* AController::Tick (Thumb) */
#define PLAYERCTRL_VT_ELF   0x820D2DA4u  /* player controller vtable */
#define CTRL_PAWN_OFFSET    0x194        /* AController::Pawn */
#define ACTOR_LOC_OFFSET    0x64         /* AActor::Location (3 floats) */
#define SKEL_TICK_ELF       0x812B40A1u  /* USkeletalMeshComponent::Tick (Thumb) */
#define COMP_OWNER_OFFSET   0x54         /* UActorComponent::Owner */
#define LAST_RENDER_OFFSET  0x20C        /* UPrimitiveComponent::LastRenderTime (float) */
#define WORLD_PLEVEL_OFFSET 0x54         /* UWorld::PersistentLevel */
#define LEVEL_ACTORS_OFFSET 0x40         /* ULevel::Actors data; Actors[0] is the WorldInfo */
#define WI_TIME_OFFSET      0x3A8        /* AWorldInfo::TimeSeconds (float) */

#define THROTTLE_NEAR_DEF   2000         /* Unreal units: beyond this, skip 1 of 2 calls */
#define THROTTLE_FAR_DEF    6000         /* beyond this, skip 3 of 4 calls */
#define THROTTLE_SLOTS      4096         /* per-actor skipped-time table, power of 2 */

enum { KIND_OTHER, KIND_PAWN, KIND_AICTRL, KIND_PLAYERCTRL, KIND_COMPONENT, KIND_SKELMESH, KIND_PARTICLE, KIND_LIGHTENV, KIND_LOOT };
/* Loot lying in the world (work/decomp/pickuptick.c): AActor::Tick 0x811E338E, then the attached beam
 * component (+0x1D4) follows the item when it moved more than 0.25 units. */
#define LOOT_TICK_ELF       0x815C55B5u

#define PARTICLE_TICK_ELF   0x813A7C03u  /* UParticleSystemComponent::Tick (Thumb) */
#define LIGHTENV_TICK_ELF   0x810A9C69u  /* UDynamicLightEnvironmentComponent::Tick (Thumb) */

/* stmdb sp!,{r4-r11,lr}; vpush {s16-s17}; sub sp,#28; ldr.w r3,[r0,#0x14c]; vmov.f32 ... */
static const unsigned char fill_signature[16] = {
	0x2D, 0xE9, 0xF0, 0x4F, 0x2D, 0xED, 0x02, 0x8A,
	0x87, 0xB0, 0xD0, 0xF8, 0x4C, 0x31, 0xB0, 0xEE,
};

typedef struct {
	void *data;
	int num;
	int max;
} TArray;

typedef struct {
	TArray group[GROUPS][2]; /* [g][0] actors, [g][1] components */
} TickLists;

typedef void (*FillFn)(void *world, int tick_type, TickLists *lists, float delta_seconds);

typedef struct {
	SceUInt32 calls;
	SceUInt32 fill_us;
	SceUInt32 fill_us_max;
	SceUInt32 level_actors;      /* last value seen */
	SceUInt32 actors[GROUPS];
	SceUInt32 comps[GROUPS];
} Counters;

static SceUID g_hook = -1;
static tai_hook_ref_t g_ref;
static SceUID g_fd_csv = -1, g_fd_log = -1, g_worker = -1;
static volatile int g_running;
static unsigned char *g_seg1;

static Counters g_acc[2];
static volatile SceUInt32 g_cur;   /* buffer the hook writes into */

/* ---- frame breakdown: timing hooks on the per-frame engine functions (main thread) ----
 * All have one caller that ignores the return value; arguments are forwarded as
 * r0-r3 + s0-s3 (none of them takes stack arguments). */
enum { XH_ENGINE, XH_WORLD, XH_PHYS_START, XH_G1_ACTORS, XH_G1_COMPS, XH_G2,
       XH_G3, XH_G4, XH_POST_6FAA0, XH_NET, XH_POST_0D304,
       XH_ENG_7CD20, XH_ENG_VT1C8, XH_ENG_VT1D8, XH_ENG_VT1F4, XH_ENG_4939C,
       XH_PRE_6FA5C, XH_PRE_E623E, XH_PRE_E5756, XH_COUNT };

typedef struct {
	const char *name;
	SceUInt32 offset;               /* seg0 offset */
	unsigned char sig[16], mask[16];
} XHookDef;

static const XHookDef g_xdefs[XH_COUNT] = {
	/* UGameEngine::Tick(this, float DeltaSeconds) */
	{ "engine_tick", 0x1B5DBE,
	  { 0x2D,0xE9,0xF0,0x47,0xAD,0xF5,0x04,0x7D,0x46,0xF6,0x64,0x1A,0xC8,0xF2,0xD2,0x1A },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0 } },
	/* UWorld::Tick(this, int TickType, float DeltaSeconds) */
	{ "world_tick", 0x0B4622,
	  { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x02,0x8A,0x9D,0xB0,0x46,0xF6,0x64,0x12,0xC8,0xF2 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0 } },
	/* start physics (target of the thunk at 0x811E6332) */
	{ "phys_start", 0x312E40,
	  { 0x2D,0xE9,0xF0,0x43,0x2D,0xED,0x02,0x8A,0xAF,0xB0,0x46,0xF6,0x64,0x19,0xC8,0xF2 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0 } },
	/* deferred tick group 1: actors, then components */
	{ "g1_actors", 0xA06A80,
	  { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x02,0x8A,0x85,0xB0,0x45,0xF2,0x6C,0x55,0xD0,0xF8 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0xFF,0xFF } },
	{ "g1_comps", 0xA06FDC,
	  { 0x70,0xB5,0x2D,0xED,0x02,0x8A,0x00,0x24,0xB0,0xEE,0x40,0x8A,0x06,0x1C,0x25,0x1C },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	/* deferred tick group 2 */
	{ "g2", 0xA07020,
	  { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x02,0x8A,0x85,0xB0,0x45,0xF2,0x6C,0x55,0xD0,0xF8 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0xFF,0xFF } },
	/* tick groups 3 and 4, after the all-actors component pass */
	{ "g3", 0xA074A8,
	  { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x02,0x8A,0x85,0xB0,0x45,0xF2,0x6C,0x56,0xD0,0xF8 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0xFF,0xFF } },
	{ "g4", 0xA07850,
	  { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x02,0x8A,0x85,0xB0,0xD0,0xF8,0x4C,0x31,0xB0,0xEE },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	{ "post_6FAA0", 0x36FAA0,
	  { 0x2D,0xE9,0xF0,0x4F,0x91,0xB0,0x46,0xF6,0x64,0x1B,0xC8,0xF2,0xD2,0x1B,0xDB,0xF8 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF } },
	/* network tick, world+0xDC is the net driver */
	{ "net", 0x0B43F0,
	  { 0x2D,0xE9,0xF0,0x4F,0x85,0xB0,0x05,0x1C,0x8D,0xED,0x00,0x0A,0x00,0x21,0x35,0xF2 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	{ "post_0D304", 0x40D304,
	  { 0x10,0xB5,0x42,0xF2,0xE8,0x03,0xC8,0xF2,0x20,0x23,0xB3,0xF8,0xAE,0x00,0x00,0x28 },
	  { 0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	/* engine tick, after the world tick */
	{ "eng_7CD20", 0x17CD20,
	  { 0x10,0xB5,0x02,0x68,0x92,0x68,0x90,0x47,0x4E,0xF2,0x6C,0x40,0xC8,0xF2,0x1E,0x20 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0 } },
	{ "eng_vt1C8", 0x1A915C,
	  { 0x2D,0xE9,0xF0,0x4F,0x8B,0xB0,0x46,0xF6,0x64,0x11,0xC8,0xF2,0xD2,0x11,0x09,0x68 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF } },
	{ "eng_vt1D8", 0x1B9F22,
	  { 0x30,0xB5,0x85,0xB0,0x46,0xF6,0x64,0x15,0xC8,0xF2,0xD2,0x15,0x29,0x68,0x03,0x91 },
	  { 0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF } },
	{ "eng_vt1F4", 0x1BAFD2,
	  { 0x30,0xB5,0x83,0xB0,0x46,0xF6,0x64,0x15,0xC8,0xF2,0xD2,0x15,0x29,0x68,0x02,0x91 },
	  { 0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF } },
	{ "eng_4939C", 0x24939C,
	  { 0x2D,0xE9,0xF0,0x41,0x2D,0xED,0x02,0x8A,0xB0,0xEE,0x40,0x8A,0x06,0x1C,0x93,0xF0 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	/* world tick, before group 0 */
	{ "pre_6FA5C", 0x36FA5C,
	  { 0x70,0xB5,0x04,0x1C,0xA0,0x68,0x26,0x1D,0x21,0x6B,0x45,0x1A,0x30,0x1C,0x29,0x1C },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF } },
	{ "pre_E623E", 0x1E623E,
	  { 0xF0,0xB5,0x89,0xB0,0x46,0xF6,0x64,0x17,0xC8,0xF2,0xD2,0x17,0x39,0x68,0x08,0x91 },
	  { 0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF } },
	{ "pre_E5756", 0x1E5756,
	  { 0x2D,0xE9,0xF0,0x43,0x87,0xB0,0x46,0xF6,0x64,0x19,0xC8,0xF2,0xD2,0x19,0xD9,0xF8 },
	  { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF } },
};

typedef int (*GenFn)(int, int, int, int, float, float, float, float);

static SceUID g_xhook[XH_COUNT];
static tai_hook_ref_t g_xref[XH_COUNT];
static SceUInt64 g_xus[XH_COUNT];
static SceUInt32 g_xcalls[XH_COUNT], g_xmax[XH_COUNT];

/* Gaps between hooks give the blocks that are not hooked themselves. All run once per frame in
 * this order: engine enter, [pre_world], world enter, [pre_g0], group 0, [to_phys], phys start,
 * g1 actors, g1 comps, [finish_phys], g2, [post_world], world exit, [post_engine], engine exit,
 * [between] next engine enter. */
enum { GAP_PRE_WORLD, GAP_PRE_G0, GAP_TO_PHYS, GAP_FINISH_PHYS, GAP_POST_WORLD, GAP_POST_ENGINE, GAP_BETWEEN,
       GAP_COMP_PASS, GAP_COUNT };
static const char *const g_gap_names[GAP_COUNT] = {
	"pre_world", "pre_g0", "to_phys", "finish_phys", "post_world", "post_engine", "between",
	"comp_pass",
};
static SceUInt64 g_xenter[XH_COUNT], g_xexit[XH_COUNT];
static SceUInt64 g_fill_enter, g_fill_exit;
static SceUInt64 g_gap_us[GAP_COUNT];
static SceUInt32 g_gap_max[GAP_COUNT];
static SceUID g_fd_gaps = -1;

/* ---- per-phase totals for the HUD test (switch files "hudprof" / "hudcycle", see "HUD breakdown"
 * further down). The test cycles its cuts in 15 s phases on the process-time clock, the same
 * formula tools/bl2cycle.ps1 uses, and every block of the frame is summed per phase here so the
 * report can show where the time went. The first 2 s of each phase are not counted. Totals only
 * grow; the report takes differences. ---- */
#define HP_PHASES     4
#define HP_CYCLE_US   15000000u
#define HP_SETTLE_US  2000000u
typedef struct {
	SceUInt32 frames, fill_us;
	SceUInt32 gfx_calls, gfx_us, gfx_skipped, adv_us, disp_calls, disp_us, walk_us, tex_listed, tex_skipped;
	SceUInt32 x_us[XH_COUNT], gap_us[GAP_COUNT];
} HpPhase;
static int g_hudprof, g_hudcycle;
/* "hudlite": both cuts always on while the game is live. Measured 2026-11-12 (re/hot-code.md, "HUD test"):
 * the HUD's update every 2nd frame saves 0.5 ms per frame, the render-texture movies (Fast Travel sign,
 * item card) every 4th frame 0.2-0.3 ms. Optional file content "<update every> <texture every>". */
static int g_hudlite;
static SceUInt32 g_hud_update_every = 2;    /* 1-3: the engine lets a movie catch up 2 timeline frames */
static SceUInt32 g_hud_texture_every = 4;   /* 1-16 */
static SceUInt32 g_lite_ticks_skipped, g_lite_tex_held;
static HpPhase g_hp_ph[HP_PHASES];
static int g_hp_phase;             /* phase of the frame that is running */
static int g_hp_count;             /* this frame is added to the totals */
static volatile int g_hp_live;     /* gameplay with the world clock running: the cuts may apply */
static void hp_frame_begin(SceUInt64 t0);

static void add_gap(int gap, SceUInt64 from, SceUInt64 to) {
	if (!from || to < from)
		return;
	SceUInt32 us = (SceUInt32)(to - from);
	g_gap_us[gap] += us;
	if (us > g_gap_max[gap])
		g_gap_max[gap] = us;
	if (g_hp_count)
		g_hp_ph[g_hp_phase].gap_us[gap] += us;
}

/* called when the engine tick returns: every timestamp below belongs to this frame */
static void frame_gaps(void) {
	add_gap(GAP_PRE_WORLD, g_xenter[XH_ENGINE], g_xenter[XH_WORLD]);
	add_gap(GAP_PRE_G0, g_xenter[XH_WORLD], g_fill_enter);
	add_gap(GAP_TO_PHYS, g_fill_exit, g_xenter[XH_PHYS_START]);
	/* in menus and while quitting group 2 does not run: its timestamps would be stale */
	if (g_xenter[XH_G2] >= g_xenter[XH_WORLD]) {
		add_gap(GAP_FINISH_PHYS, g_xexit[XH_G1_COMPS], g_xenter[XH_G2]);
		add_gap(GAP_POST_WORLD, g_xexit[XH_G2], g_xexit[XH_WORLD]);
		/* group 2 -> group 3: mostly the all-actors component update pass */
		if (g_xenter[XH_G3] >= g_xexit[XH_G2])
			add_gap(GAP_COMP_PASS, g_xexit[XH_G2], g_xenter[XH_G3]);
	}
	add_gap(GAP_POST_ENGINE, g_xexit[XH_WORLD], g_xexit[XH_ENGINE]);
}

/* ---- phase stream (switch file "phases"): every hook enter/exit with its time, written to
 * phases.bin, so bl2samp's PC samples can be labelled with the block of the frame they fell in.
 * id = hook * 2 (enter) or hook * 2 + 1 (exit); hook XH_COUNT is group 0. Each flush starts with
 * a pair of records giving process time and system time (bl2samp stamps with system time). */
#define PHASE_RECS      4096
#define PHASE_SYNC_PROC 0xFFFFFFFEu
#define PHASE_SYNC_SYS  0xFFFFFFFDu
typedef struct {
	SceUInt32 t, id;
} PhaseRec;
static int g_phases;
static PhaseRec g_phase_buf[2][PHASE_RECS];
static SceUInt32 g_phase_n[2];
static volatile SceUInt32 g_phase_cur;
static SceUInt32 g_phase_lost;
static SceUID g_fd_phases = -1;
static void *volatile g_engine_this;

static inline void phase_mark(SceUInt32 id, SceUInt64 t) {
	if (!g_phases)
		return;
	SceUInt32 b = g_phase_cur & 1, n = g_phase_n[b];
	if (n >= PHASE_RECS) {
		g_phase_lost++;
		return;
	}
	g_phase_buf[b][n].t = (SceUInt32)t;
	g_phase_buf[b][n].id = id;
	g_phase_n[b] = n + 1;
}

/* one wrapper per hook: typed call of the next link in the chain, timed */
#define XWRAP(k)                                                                             \
	static int xwrap_##k(int a, int b, int c, int d, float e, float f, float g, float h) {  \
		struct _tai_hook_user *cur = (struct _tai_hook_user *)g_xref[k];                    \
		struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;                     \
		GenFn fn = (GenFn)(nx ? nx->func : cur->old);                                        \
		SceUInt64 t0 = sceKernelGetProcessTimeWide();                                        \
		if ((k) == XH_ENGINE) {                                                              \
			add_gap(GAP_BETWEEN, g_xexit[XH_ENGINE], t0);                                    \
			g_engine_this = (void *)a;                                                       \
			hp_frame_begin(t0);                                                              \
		}                                                                                    \
		g_xenter[k] = t0;                                                                    \
		phase_mark((k) * 2, t0);                                                             \
		int r = fn(a, b, c, d, e, f, g, h);                                                  \
		SceUInt64 t1 = sceKernelGetProcessTimeWide();                                        \
		phase_mark((k) * 2 + 1, t1);                                                         \
		g_xexit[k] = t1;                                                                     \
		SceUInt32 us = (SceUInt32)(t1 - t0);                                                 \
		g_xus[k] += us;                                                                      \
		g_xcalls[k]++;                                                                       \
		if (us > g_xmax[k])                                                                  \
			g_xmax[k] = us;                                                                  \
		if (g_hp_count)                                                                      \
			g_hp_ph[g_hp_phase].x_us[k] += us;                                               \
		if ((k) == XH_ENGINE)                                                                \
			frame_gaps();                                                                    \
		return r;                                                                            \
	}
XWRAP(0) XWRAP(1) XWRAP(2) XWRAP(3) XWRAP(4) XWRAP(5) XWRAP(6) XWRAP(7) XWRAP(8) XWRAP(9)
XWRAP(10) XWRAP(11) XWRAP(12) XWRAP(13) XWRAP(14) XWRAP(15) XWRAP(16) XWRAP(17) XWRAP(18)
static void *const g_xwraps[XH_COUNT] = {
	(void *)xwrap_0, (void *)xwrap_1, (void *)xwrap_2, (void *)xwrap_3, (void *)xwrap_4, (void *)xwrap_5,
	(void *)xwrap_6, (void *)xwrap_7, (void *)xwrap_8, (void *)xwrap_9, (void *)xwrap_10, (void *)xwrap_11,
	(void *)xwrap_12, (void *)xwrap_13, (void *)xwrap_14, (void *)xwrap_15, (void *)xwrap_16, (void *)xwrap_17,
	(void *)xwrap_18,
};
static SceUID g_fd_frame = -1;

/* ---- vtable shadowing state ---- */

typedef int (*TickFn)(void *actor, float delta_seconds, int tick_type);
typedef int (*CompTickFn)(void *component, float delta_time);

typedef struct {
	TickFn orig_tick;       /* actors: original Tick; components: original Tick, cast to CompTickFn */
	SceUInt16 idx;          /* index into g_classes */
	SceUInt16 kind;         /* KIND_* */
	SceUInt32 hdr[2];       /* copies of vtable[-2], vtable[-1] (offset-to-top, RTTI) */
	void *entries[];        /* actors point here */
} ShadowVt;

typedef struct {
	void *actor;
	float skipped_dt;
	SceUInt32 calls;        /* far-away Tick calls seen for this actor */
	SceUInt32 warm;         /* skeletal meshes: calls ticked normally since the slot was made */
	float loc[3];           /* loot: location at its last tick */
	SceUInt32 still;        /* loot: ticks in a row without moving; skeletal meshes (worldidle): ticks with the same pose */
	SceUInt32 pose, place;  /* worldidle: hash of the pose, and of the owner's Location and Rotation, at the last tick */
} ThrottleSlot;

typedef struct {
	void **orig_vt;
	ShadowVt *shadow;
	SceUInt32 entries;
	SceUInt32 calls;
	SceUInt64 total_us;
	SceUInt32 max_us;
} ClassStats;

static unsigned char *g_seg0;
static unsigned char *g_pool;
static SceUInt32 g_pool_used;
static ClassStats g_classes[MAX_CLASSES];
static SceUInt32 g_class_count;
static SceUInt32 g_shadow_fail;     /* classes we could not shadow (pool/table full, bad vtable) */
static SceUInt32 g_timer_overhead;  /* ns per timer call pair, measured at start */
static SceUID g_fd_classes = -1;

/* ---- throttling state (main thread only) ---- */
static int g_timing, g_throttle;    /* switch files present at start */
static TickFn g_pawn_tick, g_aictrl_tick;
static void **g_playerctrl_vt;
static unsigned char *g_player_pawn;    /* verified each frame, NULL if unknown; dropped by forget.c */
static SceUID g_hook_collect = -1;      /* forget.c */
static SceUInt32 g_frame;
static ThrottleSlot g_slots[THROTTLE_SLOTS];
static SceUInt32 g_ticks_total, g_ticks_skipped, g_ticks_throttle_candidates, g_frames_with_player;
static SceUInt32 g_ticks_far;       /* candidates beyond the far threshold */
static float g_near_sq, g_far_sq;   /* squared thresholds (the governor swaps in tighter ones) */
static float g_near_sq_base, g_far_sq_base;
static SceUInt32 g_skel_mask = 3;   /* off-screen skeletal meshes tick every (mask + 1)th call */
#define SKELFAR_DIST 2500.0f
#define SKELFAR_DIST2 5000.0f       /* beyond this, every 4th tick (since 2026-12-20) */
static int g_skelfar, g_skelfar_cycle;
static SceUInt32 g_skelfar_seen, g_skelfar_far, g_skelfar_skipped;
/* "skelfar" census (2026-12-20, Sanctuary): every skeletal-mesh tick by owner kind (0 player pawn, 1 NPC pawn,
 * 2 other actor, 3 no owner), on/off screen and distance band (<1500, <2500, <5000, more), per cycle phase;
 * ticks that ran, their time (with "timing") and ticks left out. Plus the other-actor owners seen on screen. */
#define SS_BUCKETS 32
static SceUInt32 g_ss_calls[2][SS_BUCKETS], g_ss_skip[2][SS_BUCKETS];
static SceUInt64 g_ss_us[2][SS_BUCKETS];
#define SS_VTS 16
static void *g_ss_vt[SS_VTS], *g_ss_vt_orig[SS_VTS];  /* owner vtable as seen (maybe our shadow) and the game's */
static SceUInt32 g_ss_vt_name[SS_VTS];                 /* FName index of the owner's class, 0 = not read */
static SceUInt32 g_ss_vt_calls[SS_VTS], g_ss_vt_far[SS_VTS];
static SceUInt64 g_ss_vt_us[SS_VTS];

/* "skellod" (2026-12-21): distant meshes on screen animate a lower LOD (fewer bones). The game's own
 * USkeletalMeshComponent::UpdateLODStatus (0x812A5AE2, work/decomp/skellod.c) picks PredictedLODLevel: the
 * lowest LOD when off screen, else the render side's MinDesiredLODLevel + SkeletalMeshLODBias, then clamps it
 * to [MinLodModel, LODs - 1] when MinLodModel > 0. A changed level clears bRequiredBonesUpToDate, so the
 * next pose update rebuilds RequiredBones (0x812AA070) and the render side draws that LOD. The hook sets
 * MinLodModel for the length of the tick only (beyond SKELLOD_DIST: 1; beyond SKELLOD_DIST2: the lowest) and
 * puts the game's value back. Only NPC pawns and plain world objects (skelfar / skelobj rules), only meshes the
 * game has not limited itself (ForcedLodModel and MinLodModel 0), never while the component's physics state
 * makes the game force LOD 0. "skellodcycle": 15 s phases, odd = on. The census (with "timing") adds per bucket
 * the meshes with several LODs, the LOD picked, RequiredBones, and the bone counts of LOD 0 and the lowest LOD. */
#define SKC_MESH        0x220   /* USkeletalMeshComponent::SkeletalMesh */
#define SKC_REQBONES_N  0x308   /* RequiredBones.Num (TArray<BYTE> at 0x304) */
#define SKC_FORCEDLOD   0x3C8   /* ForcedLodModel (0 = none, else LOD + 1) */
#define SKC_MINLOD      0x3CC   /* MinLodModel */
#define SKC_PREDLOD     0x3D0   /* PredictedLODLevel */
#define SKC_PHYS        0x648   /* read by UpdateLODStatus: +8 set and +0x34 != 2 forces LOD 0 while drawn */
#define SKM_LODS        0xD8    /* USkeletalMesh::LODModels (TIndirectArray: pointers) */
#define SKM_LODNUM      0xDC
#define LOD_REQBONES_N  0x28    /* FStaticLODModel::RequiredBones.Num (TArray<BYTE> at 0x24) */
#define SKELLOD_DIST    2500.0f
#define SKELLOD_DIST2   5000.0f
static int g_skellod, g_skellod_cycle;
static SceUInt32 g_skellod_seen, g_skellod_multi, g_skellod_forced, g_skellod_phys;
static SceUInt32 g_ss_multi[2][SS_BUCKETS];
static SceUInt64 g_ss_pred[2][SS_BUCKETS], g_ss_req[2][SS_BUCKETS], g_ss_l0[2][SS_BUCKETS], g_ss_low[2][SS_BUCKETS];
static SceUInt32 g_ss_vt_multi[SS_VTS];
static SceUInt64 g_ss_vt_req[SS_VTS], g_ss_vt_l0[SS_VTS], g_ss_vt_low[SS_VTS];
static int g_gov_level;             /* 1 while the load governor is tightening */

/* skeletal-mesh throttling (switch file "skelthrottle") */
static int g_skel_throttle;
static CompTickFn g_skel_tick;
static float g_time_seconds;        /* WorldInfo.TimeSeconds, read once per frame */
static int g_time_ok;
static SceUInt32 g_skel_ticks, g_skel_offscreen, g_skel_skipped;

/* particle and light environment throttling */
static int g_comp_throttle, g_comp_cycle, g_comp_throttle_now;
static CompTickFn g_particle_tick, g_lightenv_tick;
static TickFn g_loot_tick;
/* distant loot (switch "lootthrottle", test "lootcycle": 15 s phases, odd = on) */
static int g_loot_throttle, g_loot_cycle;
static SceUInt32 g_loot_ticks, g_loot_far_still, g_loot_skipped, g_loot_moving;
#define LOOT_DIST       1500.0f
#define LOOT_STILL      30      /* ticks without any movement before it counts as lying still */
static SceUInt32 g_part_ticks, g_part_offscreen, g_part_skipped, g_light_ticks, g_light_skipped;

/* ---- tiny output helpers (no libc) ---- */

typedef struct {
	char *buf;
	SceSize len, cap;
} Out;

static void out_str(Out *o, const char *s) {
	while (*s && o->len < o->cap)
		o->buf[o->len++] = *s++;
}

static void out_ch(Out *o, char c) {
	if (o->len < o->cap)
		o->buf[o->len++] = c;
}

static void out_u64(Out *o, SceUInt64 v) {
	char tmp[21];
	int n = 0;
	do {
		tmp[n++] = '0' + (char)(v % 10);
		v /= 10;
	} while (v);
	while (n && o->len < o->cap)
		o->buf[o->len++] = tmp[--n];
}

static void out_hex(Out *o, SceUInt32 v) {
	out_str(o, "0x");
	for (int s = 28; s >= 0; s -= 4)
		out_ch(o, "0123456789ABCDEF"[(v >> s) & 0xF]);
}

static void log_line(const char *msg, SceUInt32 value) {
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	out_ch(&o, ' ');
	out_str(&o, msg);
	out_ch(&o, ' ');
	out_hex(&o, value);
	out_ch(&o, '\n');
	if (g_fd_log >= 0)
		sceIoWrite(g_fd_log, buf, o.len);
}

/* skelfar census: ux0:data/bl2tick/skelstat.csv, rewritten with the running totals (worker thread) */
static void out_name(Out *o, SceUInt32 index);
static char g_ss_buf[12288];
static void skelstat_write(void) {
	Out o = { g_ss_buf, 0, sizeof(g_ss_buf) };
	out_str(&o, "row,t_us,phase,kind,offscreen,band,calls,skipped,us,class,multi_lod,pred_lod_sum,req_bones_sum,lod0_bones_sum,low_bones_sum\n");
	SceUInt64 now = sceKernelGetProcessTimeWide();
	for (int ph = 0; ph < 2; ph++)
		for (int b = 0; b < SS_BUCKETS; b++) {
			if (!g_ss_calls[ph][b] && !g_ss_skip[ph][b])
				continue;
			out_str(&o, "b,"); out_u64(&o, now); out_ch(&o, ',');
			out_u64(&o, (SceUInt64)ph); out_ch(&o, ',');
			out_u64(&o, (SceUInt64)(b / 8)); out_ch(&o, ',');
			out_u64(&o, (SceUInt64)((b / 4) & 1)); out_ch(&o, ',');
			out_u64(&o, (SceUInt64)(b & 3)); out_ch(&o, ',');
			out_u64(&o, g_ss_calls[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_skip[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_us[ph][b]); out_str(&o, ",,");
			out_u64(&o, g_ss_multi[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_pred[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_req[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_l0[ph][b]); out_ch(&o, ',');
			out_u64(&o, g_ss_low[ph][b]); out_ch(&o, '\n');
		}
	for (int i = 0; i < SS_VTS && g_ss_vt[i]; i++) {
		out_str(&o, "vt,"); out_u64(&o, now); out_ch(&o, ',');
		out_hex(&o, (SceUInt32)g_ss_vt[i]); out_ch(&o, ',');
		out_hex(&o, (SceUInt32)g_ss_vt_orig[i]); out_str(&o, ",,");
		out_u64(&o, g_ss_vt_far[i]); out_ch(&o, ',');
		out_u64(&o, g_ss_vt_calls[i]); out_str(&o, ",,");
		out_u64(&o, g_ss_vt_us[i]); out_ch(&o, ',');
		if (g_ss_vt_name[i])
			out_name(&o, g_ss_vt_name[i]);
		out_ch(&o, ',');
		out_u64(&o, g_ss_vt_multi[i]); out_str(&o, ",,");
		out_u64(&o, g_ss_vt_req[i]); out_ch(&o, ',');
		out_u64(&o, g_ss_vt_l0[i]); out_ch(&o, ',');
		out_u64(&o, g_ss_vt_low[i]); out_ch(&o, '\n');
	}
	SceUID fd = sceIoOpen("ux0:data/bl2tick/skelstat.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd >= 0) {
		sceIoWrite(fd, g_ss_buf, o.len);
		sceIoClose(fd);
	}
}

/* ---- no refresh wait in gameplay (switch file "novsync") ----
 * The game's display callback (0x814AF9F8) shows a finished frame at the next screen refresh and
 * waits for it: sceDisplaySetFrameBuf(fb, 1), then sceDisplayWaitVblankStart(). With only two
 * display buffers the GPU, and behind it the render and main threads, stand still during that wait.
 * Measured at 720x408 (re/hot-code.md, 2026-11-11): calm areas 36.4 -> 42.8 FPS and frames stop
 * alternating between 17 and 33 ms; fights unchanged. While the player's controller is ticking with
 * a pawn, show the frame at once (sync 0: it tears, not noticed on the handheld) and skip the wait.
 * Menus, videos and loading keep the wait: no pawn there, or the world tick is not running. */
#define NID_sceDisplaySetFrameBuf      0x7A410B64
#define NID_sceDisplayWaitVblankStart  0x5795E898
#define NOVSYNC_STALE_US               200000u  /* no world tick for this long: not gameplay */
static int g_novsync;
static volatile int g_player_ticked;        /* main thread: set by the player controller's tick */
static volatile int g_gameplay;             /* the last finished group-0 pass had a player pawn */
static volatile SceUInt32 g_fill_stamp;     /* process time (low 32 bits) of that pass */
static volatile int g_skip_wait;            /* display thread: the flip just made was immediate */
static volatile int g_flip_broken;          /* immediate flips kept failing: stop */
static SceUInt32 g_flips_forced, g_flips_failed, g_waits_skipped;
static int g_flip_last_err;
static SceUID g_hook_flip = -1, g_hook_vblank = -1;
static tai_hook_ref_t g_ref_flip, g_ref_vblank;

static int hook_flip(const void *fb, int sync) {
	if (sync != 0 && g_gameplay && !g_flip_broken &&
	    (SceUInt32)sceKernelGetProcessTimeWide() - g_fill_stamp < NOVSYNC_STALE_US) {
		int res = TAI_CONTINUE(int, g_ref_flip, fb, 0);
		if (res >= 0) {
			g_flips_forced++;
			g_skip_wait = 1;
			return res;
		}
		/* not accepted: show the frame the game's way, give up after a few of these */
		g_flip_last_err = res;
		if (++g_flips_failed >= 8)
			g_flip_broken = 1;
	}
	return TAI_CONTINUE(int, g_ref_flip, fb, sync);
}

static int hook_vblank(void) {
	if (g_skip_wait) {
		g_skip_wait = 0;
		g_waits_skipped++;
		return 0;
	}
	return TAI_CONTINUE(int, g_ref_vblank);
}

/* ---- hook ---- */

static SceUInt32 count_level_actors(void) {
	if (!g_seg1)
		return 0;
	const unsigned char *world = *(unsigned char *const *)(g_seg1 + GWORLD_OFFSET);
	if (!world)
		return 0;
	const TArray *levels = (const TArray *)(world + 0x48);
	if (!levels->data || levels->num <= 0 || levels->num > 256)
		return 0;
	SceUInt32 total = 0;
	for (int i = 0; i < levels->num; i++) {
		const unsigned char *level = ((unsigned char *const *)levels->data)[i];
		if (!level)
			continue;
		int n = ((const TArray *)(level + 0x2AC))->num;
		if (n > 0 && n < 1000000)
			total += (SceUInt32)n;
	}
	return total;
}

/* TAI_CONTINUE calls through an unprototyped pointer, which promotes float arguments to
 * double (passed in d0) while the game reads a float from s0. Walk the same hook chain
 * through a typed pointer instead. */
static void call_original_game(void *world, int tick_type, TickLists *lists, float delta_seconds) {
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref;
	struct _tai_hook_user *next = (struct _tai_hook_user *)cur->next;
	FillFn fn = (FillFn)(next ? next->func : cur->old);
	fn(world, tick_type, lists, delta_seconds);
}

/* ---- "fdlfast" (2026-12-21): FDeferredTickList::FillDeferredLists with prefetching ----
 * The game's function (0x81A0634C, disassembly in re/hot-code.md) walks every actor of every level each
 * frame, sorts actors and components of tick groups 1-4 into the deferred lists and ticks the rest (tick
 * group 0) on the spot, then the actors spawned meanwhile. 4.5% of the main thread is its own time in
 * Sanctuary, nearly all of it waiting for cache misses: each actor and each component it reads is cold.
 * This is the same walk, step for step, with the same calls, checks and order (arrays and counts read
 * again after every call, as the game does, since a tick can spawn actors or change components). Only
 * prefetches are added: the actor FDL_AHEAD places ahead (the cache lines holding the flags at +0x8/+0xC,
 * Components at +0x58 and the tick group / bDeleteMe at +0xA5/+0xBC), an actor's components array before
 * its Tick, and the next component while one is handled. A prefetch never faults and changes nothing.
 * Used only when this hook is the last one before the game's code. "fdlcycle": 15 s phases, odd = on. */
#define FDL_AHEAD           4
#define FDL_CALC_SLACK_ELF  0x8100678Cu   /* int CalculateSlack(int num, int max, int elem_size) */
#define FDL_PLACE_ELF       0x8199B978u   /* void *placement new(size, ptr) */
#define FDL_GMALLOC_INIT    0x81009874u   /* creates GMalloc */
#define FDL_COND_TICK_ELF   0x811427D8u   /* UActorComponent::ConditionalTick(comp, float dt) */
#define FDL_SPAWNED_ALT_ELF 0x810AD9C0u   /* used instead of the spawned-actor loop when world +0x158 == 1 */
#define FDL_GMALLOC_SEG1    0x756C        /* FMalloc *GMalloc (0x8211556C) */
#define FDL_TICKALL_SEG1    0x50400       /* global read at 0x8215E400: hidden levels tick when set */
typedef int (*FdlSlackFn)(int, int, int);
typedef void *(*FdlPlaceFn)(int, void *);
typedef void (*FdlVoidFn)(int);
typedef void (*FdlCondTickFn)(void *, float);
typedef void (*FdlAltFn)(void *, TickLists *);
typedef int (*FdlActorTickFn)(void *, int, float);
typedef int (*FdlActorBoolFn)(void *);
typedef void *(*FdlReallocFn)(void *, void *, int, int);
static int g_fdl_fast, g_fdl_cycle;
static SceUInt32 g_fdl_ph_calls[2], g_fdl_ph_frames_fast;
static SceUInt64 g_fdl_ph_us[2];
static FdlSlackFn g_fdl_slack;
static FdlPlaceFn g_fdl_place;
static FdlVoidFn g_fdl_gm_init;
static FdlCondTickFn g_fdl_cond_tick;
static FdlAltFn g_fdl_spawned_alt;

#define FDL_PLD(p) __builtin_prefetch((const void *)(p))
#define U32(p, off) (*(SceUInt32 *)((unsigned char *)(p) + (off)))
#define S32(p, off) (*(int *)((unsigned char *)(p) + (off)))
#define VFN(obj, off) (*(void **)(*(unsigned char **)(obj) + (off)))

static void *fdl_gmalloc(void) {
	void *gm = *(void **)(g_seg1 + FDL_GMALLOC_SEG1);
	if (!gm) {
		g_fdl_gm_init(0);   /* the game calls it with r0 = the null GMalloc it just read */
		gm = *(void **)(g_seg1 + FDL_GMALLOC_SEG1);
	}
	return gm;
}

/* TArray<UObject*>::AddItem exactly as the game inlines it */
static void fdl_add(TArray *a, void *obj) {
	int idx = a->num;
	a->num = idx + 1;
	if (a->num > a->max) {
		int m = g_fdl_slack(a->num, a->max, 4);
		void *old = a->data;
		a->max = m;
		if (old || m) {
			void *gm = fdl_gmalloc();
			a->data = ((FdlReallocFn)VFN(gm, 0x14))(gm, old, m * 4, 8);
		}
	}
	void **p = (void **)g_fdl_place(4, (void **)a->data + idx);
	if (p)
		*p = obj;
}

static void fdl_prefetch_actor(const unsigned char *a) {
	FDL_PLD(a);          /* vtable, ObjectFlags +0x8/+0xC */
	FDL_PLD(a + 0x40);   /* Components +0x58/+0x5C */
	FDL_PLD(a + 0xA0);   /* TickGroup +0xA5, bDeleteMe / bTicked +0xBC */
}

/* the components of an actor that may tick (both loops) */
/* returns how many wanted a tick (now or in a group) */
static int fdl_components(unsigned char *a, int tick_type, TickLists *lists, float dt, int bucket) {
	int wanted = 0;
	for (int ci = 0; ci < S32(a, 0x5C); ci++) {
		void **comps = *(void ***)(a + 0x58);
		if (ci + 1 < S32(a, 0x5C) && comps[ci + 1])
			FDL_PLD((unsigned char *)comps[ci + 1] + 0x40);
		unsigned char *c = comps[ci];
		if (!c)
			continue;
		SceUInt32 f = U32(c, 0x58);
		if (!(f & 8) || (tick_type == 2 && !(f & 0x10)))
			continue;
		wanted++;
		unsigned int g = bucket ? *(c + 0x5C) : 0;
		if (g >= 1 && g <= 4)
			fdl_add(&lists->group[g - 1][1], c);
		else
			g_fdl_cond_tick(c, dt);
	}
	return wanted;
}

static void fdl_prefetch_components(const unsigned char *a) {
	int n = S32(a, 0x5C);
	void *const *comps = *(void *const *const *)(a + 0x58);
	if (n <= 0 || !comps)
		return;
	for (int i = 0; i < n; i += 8)
		FDL_PLD(comps + i);
	if (comps[0])
		FDL_PLD((const unsigned char *)comps[0] + 0x40);
}

/* "fdldeep" (2026-12-21): a three-stage pipeline instead of one prefetch 4 actors ahead. Actor ai+8: its three
 * cache lines; ai+4 (its lines should be in by now): its components array; ai+2: the components themselves (their
 * +0x40 line, up to 8). Only reads what the walk itself reads a moment later (actor slots that are not NULL, the
 * actor's own components array within its count). With "fdlcycle" the phases are fdlfast (even) and fdldeep (odd). */
static int g_fdl_deep, g_fdl_deep_now;
static void fdl_prefetch_deep(unsigned char *const *actors, int n, int ai) {
	if (ai + 8 < n && actors[ai + 8])
		fdl_prefetch_actor(actors[ai + 8]);
	if (ai + 4 < n && actors[ai + 4]) {
		const unsigned char *a = actors[ai + 4];
		int cn = S32(a, 0x5C);
		void *const *comps = *(void *const *const *)(a + 0x58);
		if (cn > 0 && comps) {
			FDL_PLD(comps);
			if (cn > 8)
				FDL_PLD(comps + 8);
		}
	}
	if (ai + 2 < n && actors[ai + 2]) {
		const unsigned char *a = actors[ai + 2];
		int cn = S32(a, 0x5C);
		void *const *comps = *(void *const *const *)(a + 0x58);
		if (cn > 0 && comps) {
			if (cn > 8)
				cn = 8;
			for (int k = 0; k < cn; k++)
				if (comps[k])
					FDL_PLD((const unsigned char *)comps[k] + 0x40);
		}
	}
}

static int g_cucskel_cycle;
static SceUInt32 g_cuc_skipped;
#ifndef NAME_DICT_SEG1
#define NAME_DICT_SEG1  0x11058
#endif
#include "props.c"
static float dist_sq(const unsigned char *a, const unsigned char *b);
#include "restskip.c"
static int g_lootrescue;
static void lr_trail(void);
#include "inert.c"
#include "coreassist.c"

static void fill_fast(unsigned char *w, int tick_type, TickLists *lists, float dt) {
	int assist = g_as_now;
	const float frame_dt = dt;
	const int inert = g_inert_now && tick_type != 1 && tick_type != 2, census = inert && !(g_frame & 15);
	const int wr = g_wr_now && inert;
	SceUInt32 wr_base = 0, wr_num = 0;      /* place of this level's first actor in the table; its actors */
	g_rs_types |= 1u << (tick_type & 31);
	void *const gun_vt = g_gunrest && tick_type != 1 && tick_type != 2 ? (void *)(g_seg0 + (RS_WEAPON_VT - ELF_BASE)) : NULL;
	if (assist)
		as_begin(*(unsigned char **)(g_seg1 + GWORLD_OFFSET));
	/* the spawned-actor list (world +0x144 data, +0x148 num, +0x14C max) is emptied first */
	if (S32(w, 0x14C) >= 0) {
		S32(w, 0x148) = 0;
	} else {
		void *old = *(void **)(w + 0x144);
		S32(w, 0x148) = 0;
		S32(w, 0x14C) = 0;
		if (old) {
			void *gm = fdl_gmalloc();
			*(void **)(w + 0x144) = ((FdlReallocFn)VFN(gm, 0x14))(gm, old, 0, 8);
		}
	}
	for (int li = 0;; li++) {
		unsigned char *gw = *(unsigned char **)(g_seg1 + GWORLD_OFFSET);
		if (li >= S32(gw, 0x4C))
			break;
		wr_base += wr_num;
		wr_num = 0;
		for (int ai = 0;; ai++) {
			/* the game re-reads all of this before every actor, the level's skip test included */
			gw = *(unsigned char **)(g_seg1 + GWORLD_OFFSET);
			unsigned char *lvl = (*(unsigned char ***)(gw + 0x48))[li];
			if (S32(lvl, 0x340) != 0 && S32(g_seg1, FDL_TICKALL_SEG1) == 0)
				break;
			int n = S32(lvl, 0x2B0);
			if (ai >= n)
				break;
			unsigned char **actors = *(unsigned char ***)(lvl + 0x2AC);
			if (assist)
				as_step(li, ai);
			const SceUInt32 pos = wr_base + (SceUInt32)ai;
			wr_num = (SceUInt32)n;
			const int rests = wr && ai + FDL_AHEAD < n && actors[ai + FDL_AHEAD] && wr_rests(pos + FDL_AHEAD, actors[ai + FDL_AHEAD]);
			if (g_fdl_deep_now)
				fdl_prefetch_deep(actors, n, ai);
			else if (rests)
				FDL_PLD(actors[ai + FDL_AHEAD] + 0xA0);
			else if (ai + FDL_AHEAD < n && actors[ai + FDL_AHEAD])
				fdl_prefetch_actor(actors[ai + FDL_AHEAD]);
			if (inert && !rests && ai + FDL_AHEAD < n && actors[ai + FDL_AHEAD]) {
				FDL_PLD(actors[ai + FDL_AHEAD] + 0xC4);
				FDL_PLD(actors[ai + FDL_AHEAD] + 0xE8);
			}
			unsigned char *a = actors[ai];
			if (!a)
				continue;
			if (wr && wr_rests(pos, a) && wr_leave(pos, a, gw))
				continue;
			SceUInt32 bc = U32(a, 0xBC);
			if ((bc & 0x10) || (U32(a, 0xC) & 0x20000000u))
				continue;
			unsigned int g = *(a + 0xA5);
			if (g >= 1 && g <= 4) {
				if (gun_vt && *(void **)a == gun_vt)
					g_rs_gun_grouped++;
				if (census) {
					g_in_group_seen++;
					g_in_group_inert += in_idle(a, bc) != NULL;
				}
				fdl_add(&lists->group[g - 1][0], a);
				continue;
			}
			dt = frame_dt;
			if (gun_vt && *(void **)a == gun_vt && rs_gun(a, gw, &dt))
				continue;
			fdl_prefetch_components(a);
			const SceUInt32 idle0 = g_in_done;
			if (((bc >> 5) & 1) != U32(gw, 0x154) &&
			    (inert ? in_tick(a, bc, gw, tick_type, dt) : ((FdlActorTickFn)VFN(a, 0x20C))(a, tick_type, dt)) != 1)
				continue;
			if (tick_type == 1 && !((FdlActorBoolFn)VFN(a, 0x274))(a))
				continue;
			if (tick_type == 2 && !((FdlActorBoolFn)VFN(a, 0x278))(a))
				continue;
			int wanted = fdl_components(a, tick_type, lists, dt, 1);
			if (wr)
				wr_note(pos, a, g_in_done != idle0 && !wanted);
		}
	}
	dt = frame_dt;
	if (assist)
		as_end();
	/* actors spawned during the walk */
	if (S32(w, 0x158) == 1) {
		g_fdl_spawned_alt(w, lists);
		return;
	}
	for (int i = 0; i < S32(w, 0x148); i++) {
		unsigned char *a = (*(unsigned char ***)(w + 0x144))[i];
		if (!a)
			continue;
		SceUInt32 bc = U32(a, 0xBC);
		if (((bc >> 5) & 1) == U32(w, 0x154) || (bc & 0x10) || (U32(a, 0xC) & 0x20000000u))
			continue;
		if (((FdlActorTickFn)VFN(a, 0x20C))(a, tick_type, dt) != 1)
			continue;
		if (tick_type == 1 && !((FdlActorBoolFn)VFN(a, 0x274))(a))
			continue;
		if (tick_type == 2 && !((FdlActorBoolFn)VFN(a, 0x278))(a))
			continue;
		fdl_components(a, tick_type, lists, dt, 0);
	}
	S32(w, 0x148) = 0;
	if (S32(w, 0x14C) != 0) {
		void *old = *(void **)(w + 0x144);
		S32(w, 0x14C) = 0;
		if (old) {
			void *gm = fdl_gmalloc();
			*(void **)(w + 0x144) = ((FdlReallocFn)VFN(gm, 0x14))(gm, old, 0, 8);
		}
	}
}

static void call_original(void *world, int tick_type, TickLists *lists, float delta_seconds) {
	if (!g_fdl_fast) {
		call_original_game(world, tick_type, lists, delta_seconds);
		return;
	}
	SceUInt32 t0 = (SceUInt32)sceKernelGetProcessTimeWide();
	int ph = g_fdl_cycle ? (int)((t0 / 15000000u) & 1) : 1;
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref;
	/* with fdldeep the comparison is fdlfast (even phase) against fdldeep (odd), both through fill_fast */
	g_fdl_deep_now = g_fdl_deep && ph;
	if (g_partrest || g_gunrest)
		rs_frame(t0);
	if (g_lootrescue)
		lr_trail();
	g_inert_now = g_inert && (!g_inert_cycle || ((t0 / IN_CYCLE_US) & 1));
	rl_frame(t0);
	if (g_assist || g_cucskel_cycle || g_restcycle || g_inert_cycle || g_rl_cycle)
		as_frame(t0);
	if ((ph || g_fdl_deep) && !cur->next && lists && world) {
		fill_fast((unsigned char *)world, tick_type, lists, delta_seconds);
		g_fdl_ph_frames_fast++;
	} else {
		call_original_game(world, tick_type, lists, delta_seconds);
	}
	SceUInt32 walk = (SceUInt32)sceKernelGetProcessTimeWide() - t0;
	g_fdl_ph_us[ph] += walk;
	g_as_b[2] += walk;
	g_fdl_ph_calls[ph]++;
}

/* ---- lean mode (switch file "lean", ignored while a diagnostic switch is set) ----
 * Everyday play needs the throttles, the component skip, the no-wait flips and the HUD cuts, not the
 * measuring around them. Profile samples of 2026-11-11/12 put about 6% of the main thread inside this
 * plugin: the per-actor skip test of the component pass (needed), a wrapper around every actor and
 * component Tick (only three tick functions and the player controller need one), the actor scan, 19
 * frame hooks and the HUD walk hook. In lean mode only the classes that are throttled or identify the
 * player get a wrapper, the scan covers a sixteenth of the actors per frame, the frame hooks and the
 * HUD walk hook are not installed, and no CSV file is written: log.txt gets a few counters every 30 s. */
#ifdef BL2_RELEASE
enum { g_lean = 1 };
#else
static int g_lean;
#endif

/* ---- vtable shadowing ---- */

static int is_code_ptr(const void *p) {
	SceUInt32 v = (SceUInt32)p, lo = (SceUInt32)g_seg0;
	return v >= lo && v < lo + CODE_LIMIT;
}

static int is_shadowed(void **vptr) {
	SceUInt32 v = (SceUInt32)vptr, lo = (SceUInt32)g_pool;
	return g_pool && v >= lo && v < lo + POOL_SIZE;
}

static ShadowVt *shadow_of(const void *obj) {
	void **vptr = *(void ***)obj;
	if (!is_shadowed(vptr))
		return NULL;
	return (ShadowVt *)((char *)vptr - __builtin_offsetof(ShadowVt, entries));
}

/* A pointer read from a game field is only trusted if it is an actor we have shadowed as a
 * pawn: that also rules out a wrong field offset. */
static int is_pawn(const unsigned char *p) {
	if (!p || ((SceUInt32)p & 3) || (SceUInt32)p < 0x81000000u || (SceUInt32)p >= 0xE0000000u)
		return 0;
	ShadowVt *sv = shadow_of(p);
	return sv && sv->kind == KIND_PAWN;
}

static ThrottleSlot *slot_for(void *actor) {
	SceUInt32 h = ((SceUInt32)actor >> 4) * 2654435761u;
	for (int i = 0; i < 8; i++) {
		ThrottleSlot *s = &g_slots[(h + i) & (THROTTLE_SLOTS - 1)];
		if (s->actor == actor)
			return s;
		if (!s->actor) {
			s->actor = actor;
			s->skipped_dt = 0.0f;
			s->calls = ((SceUInt32)actor >> 6) & 1; /* spread actors over even/odd calls */
			s->warm = 0;
			s->still = 0;
			s->loc[0] = s->loc[1] = s->loc[2] = 0.0f;
			return s;
		}
	}
	return NULL; /* table crowded: tick normally */
}

static float dist_sq(const unsigned char *a, const unsigned char *b) {
	const float *p = (const float *)(a + ACTOR_LOC_OFFSET);
	const float *q = (const float *)(b + ACTOR_LOC_OFFSET);
	float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
	return dx * dx + dy * dy + dz * dz;
}

/* "skelobj" (2026-12-20): skeletal meshes of plain world objects get the same distance rules as NPC meshes.
 * Sanctuary census (benchmarks/2026-12-20-skelfar2): WillowInteractiveObject (chests, lockers, doors, switches)
 * owned 336k skeletal ticks, 88% of them on screen beyond 2500 uu, about 49 us each. "Plain" = an actor we
 * shadowed whose own Tick is the generic AActor::Tick: loot (own Tick, white-lines history), pawns, weapons
 * and anything with its own Tick are left alone. "skelobjcycle": 15 s phases, odd = on, for a test. */
#define VTABLE_LIMIT  0x0110DB84u    /* size of segment 0: code and read-only data */
#define GENERIC_TICK_ELF 0x811E338Fu
static TickFn g_generic_tick;
static int g_skelobj, g_skelobj_cycle;
static SceUInt32 g_skelobj_seen, g_skelobj_skipped;
static int is_plain_obj(const unsigned char *p) {
	if (!p || ((SceUInt32)p & 3) || (SceUInt32)p < 0x81000000u || (SceUInt32)p >= 0xE0000000u)
		return 0;
	void **vt = *(void ***)p;
	if (!is_shadowed(vt)) {
		/* Lean mode shadows only the classes it acts on, so until 2026-12-22 every plain object was refused
		 * here and skelobj did nothing in everyday play. The game's own vtable answers the same question. */
		SceUInt32 off = (SceUInt32)vt - (SceUInt32)g_seg0;
		return !(off & 3) && off < VTABLE_LIMIT && vt[TICK_SLOT] == (void *)g_generic_tick;
	}
	ShadowVt *sv = shadow_of(p);
	return sv->kind == KIND_OTHER && sv->orig_tick == g_generic_tick;
}

/* "worldidle" (2026-12-22): work for things that stand still. Census of benchmarks/2026-12-22-sanctuary-phases:
 * world objects' skeletal ticks 1.3 ms per frame, light environments 128 x 10.6 us = 1.35 ms.
 *  - A plain object's mesh on screen whose bones (LocalAtoms +0x2DC, SpaceBases +0x2D0, 32 bytes a bone) and whose
 *    owner's place did not change for IDLE_TICKS ticks ticks every 4th call within 1500 uu, every 8th within 5000,
 *    every 16th beyond. The first tick with a new pose, or a moved owner, brings it back to the normal rules.
 *    Meshes with cloth (+0x590, read by the tick before the cloth calls) or no pose always follow the normal rules.
 *  - Light environments: every 4th call, every 2nd for pawns, never the player's; time carried over (the tick
 *    divides the distance moved by it and takes everything else from the world clock).
 * "worldidlecycle": 4 s phases of the process clock, odd = on, with the main thread's run time per phase. */
#define IDLE_TICKS    16u
static int g_worldidle, g_worldidle_cycle, g_wi_now;
static SceUInt32 g_wi_same, g_wi_changed, g_wi_idle_seen, g_wi_idle_skipped, g_wi_light_seen, g_wi_light_skipped;
static SceUInt32 g_wi_ph_frames[2], g_wi_ph_run[2], g_wi_ph_wall[2], g_wi_ph_slow[2];

static SceUInt32 wi_hash(const SceUInt32 *w, int n, SceUInt32 h) {
	for (int i = 0; i < n; i++)
		h = (h ^ w[i]) * 16777619u;
	return h;
}
static SceUInt32 wi_place(const unsigned char *owner) {
	return wi_hash((const SceUInt32 *)(owner + 0x64), 6, 2166136261u);
}
/* 0 = no pose to compare */
static SceUInt32 wi_pose(const unsigned char *c) {
	SceUInt32 h = 2166136261u;
	for (int off = 0x2D0; off <= 0x2DC; off += 0xC) {
		const SceUInt32 *a = *(const SceUInt32 *const *)(c + off);
		int n = *(const int *)(c + off + 4);
		if (!a || ((SceUInt32)a & 3) || (SceUInt32)a < 0x81000000u || (SceUInt32)a >= 0xE0000000u || n < 1 || n > 64)
			return 0;
		h = wi_hash(a, n * 8, h);
	}
	return h | 1u;
}
/* after a tick that ran */
static void wi_after(const unsigned char *c, ThrottleSlot *s, const unsigned char *owner) {
	SceUInt32 pose = *(const SceUInt32 *)(c + 0x590) ? 0 : wi_pose(c), place = wi_place(owner);
	if (pose && pose == s->pose && place == s->place) {
		s->still++;
		g_wi_same++;
	} else {
		s->still = 0;
		g_wi_changed++;
	}
	s->pose = pose;
	s->place = place;
}
static int skelobj_on(void) {
	return g_skelobj && (!g_skelobj_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1));
}

static int lod_ptr_ok(const void *p) {
	return p && !((SceUInt32)p & 3) && (SceUInt32)p >= 0x81000000u && (SceUInt32)p < 0xE0000000u;
}
/* number of LODs of the component's mesh, 0 if unknown */
static int skel_lod_count(const unsigned char *c) {
	const unsigned char *m = *(const unsigned char *const *)(c + SKC_MESH);
	if (!lod_ptr_ok(m))
		return 0;
	int n = *(const int *)(m + SKM_LODNUM);
	return n >= 1 && n <= 8 && lod_ptr_ok(*(const void *const *)(m + SKM_LODS)) ? n : 0;
}
static int skel_lod_bones(const unsigned char *c, int lod) {
	const unsigned char *m = *(const unsigned char *const *)(c + SKC_MESH);
	const unsigned char *const *lods = *(const unsigned char *const *const *)(m + SKM_LODS);
	const unsigned char *l = lods[lod];
	return lod_ptr_ok(l) ? *(const int *)(l + LOD_REQBONES_N) : 0;
}
/* census after a tick that ran (measuring runs only) */
static void skel_lod_census(const unsigned char *c, int ph, int b, int vt) {
	int n = skel_lod_count(c);
	if (!n)
		return;
	SceUInt32 req = *(const SceUInt32 *)(c + SKC_REQBONES_N);
	SceUInt32 l0 = (SceUInt32)skel_lod_bones(c, 0), low = (SceUInt32)skel_lod_bones(c, n - 1);
	if (n > 1)
		g_ss_multi[ph][b]++;
	g_ss_pred[ph][b] += *(const SceUInt32 *)(c + SKC_PREDLOD);
	g_ss_req[ph][b] += req;
	g_ss_l0[ph][b] += l0;
	g_ss_low[ph][b] += low;
	if (vt >= 0) {
		if (n > 1)
			g_ss_vt_multi[vt]++;
		g_ss_vt_req[vt] += req;
		g_ss_vt_l0[vt] += l0;
		g_ss_vt_low[vt] += low;
	}
}
static int skellod_on(void) {
	return g_skellod && (!g_skellod_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1));
}
/* MinLodModel to use for this tick (0 = leave the game's choice), see "skellod" above */
static int skellod_want(const unsigned char *c) {
	if (!skellod_on() || !g_player_pawn || !g_time_ok || *(const float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f)
		return 0;   /* off screen: the game already uses the lowest LOD */
	unsigned char *owner = *(unsigned char **)(c + COMP_OWNER_OFFSET);
	if (!lod_ptr_ok(owner) || owner == g_player_pawn || !(is_pawn(owner) || (g_skelobj && is_plain_obj(owner))))
		return 0;
	g_skellod_seen++;
	int n = skel_lod_count(c);
	if (n < 2 || *(const int *)(c + SKC_FORCEDLOD) != 0 || *(const int *)(c + SKC_MINLOD) != 0)
		return 0;
	g_skellod_multi++;
	const unsigned char *ph = *(const unsigned char *const *)(c + SKC_PHYS);
	if (ph && (!lod_ptr_ok(ph) || (*(const int *)(ph + 8) != 0 && *(const int *)(ph + 0x34) != 2))) {
		g_skellod_phys++;
		return 0;
	}
	float d2 = dist_sq(owner, g_player_pawn);
	int want = d2 > SKELLOD_DIST2 * SKELLOD_DIST2 ? n - 1 : d2 > SKELLOD_DIST * SKELLOD_DIST ? 1 : 0;
	if (want)
		g_skellod_forced++;
	return want;
}

static int tick_wrapper(void *actor, float delta_seconds, int tick_type) {
	ShadowVt *sv = shadow_of(actor);
	ClassStats *cls = &g_classes[sv->idx];
	g_ticks_total++;

	if (sv->kind == KIND_PLAYERCTRL) {
		unsigned char *pawn = *(unsigned char **)((unsigned char *)actor + CTRL_PAWN_OFFSET);
		g_player_pawn = is_pawn(pawn) ? pawn : NULL;
		if (g_player_pawn)
			g_player_ticked = 1;
	} else if (sv->kind == KIND_LOOT) {
		/* Loot farther than LOOT_DIST that has not moved at all for LOOT_STILL ticks: every 4th tick,
		 * time carried over. Anything moving, near, or new ticks every time. */
		g_loot_ticks++;
		ThrottleSlot *s = (g_loot_throttle && g_player_pawn) ? slot_for(actor) : NULL;
		if (s) {
			const float *p = (const float *)((unsigned char *)actor + ACTOR_LOC_OFFSET);
			int moved = p[0] != s->loc[0] || p[1] != s->loc[1] || p[2] != s->loc[2];
			if (moved) {
				s->loc[0] = p[0]; s->loc[1] = p[1]; s->loc[2] = p[2];
				s->still = 0;
				g_loot_moving++;
			} else if (s->still < 0xFFFF) {
				s->still++;
			}
			int on = !g_loot_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1);
			if (on && !moved && s->still >= LOOT_STILL &&
			    dist_sq((unsigned char *)actor, g_player_pawn) > LOOT_DIST * LOOT_DIST) {
				g_loot_far_still++;
				if ((s->calls++ & 3) != 0) {
					s->skipped_dt += delta_seconds;
					g_loot_skipped++;
					return 0;
				}
			}
			delta_seconds += s->skipped_dt;
			s->skipped_dt = 0.0f;
		}
	} else if (g_throttle && g_player_pawn && (sv->kind == KIND_PAWN || sv->kind == KIND_AICTRL)) {
		unsigned char *body = actor;
		if (sv->kind == KIND_AICTRL) {
			body = *(unsigned char **)((unsigned char *)actor + CTRL_PAWN_OFFSET);
			if (!is_pawn(body))
				body = NULL; /* controller without a pawn: leave it alone */
		}
		float d2 = body && body != g_player_pawn ? dist_sq(body, g_player_pawn) : 0.0f;
		if (d2 > g_near_sq) {
			g_ticks_throttle_candidates++;
			SceUInt32 mask = 1;                 /* skip 1 of 2 calls */
			if (d2 > g_far_sq) {
				mask = 3;                       /* skip 3 of 4 calls */
				g_ticks_far++;
			}
			ThrottleSlot *s = slot_for(actor);
			if (s) {
				/* Count calls of THIS actor. Not global frame parity: the game's own NPC load
				 * balancer already ticks distant NPCs every other frame, and frame parity lined
				 * up with it so that every call was skipped (frozen NPCs). */
				if ((s->calls++ & mask) != 0) {
					s->skipped_dt += delta_seconds;
					g_ticks_skipped++;
					return 0; /* not ticked: components are skipped this frame too */
				}
				delta_seconds += s->skipped_dt;
				s->skipped_dt = 0.0f;
			}
		}
	}

	if (!g_timing) {
		cls->calls++;
		return sv->orig_tick(actor, delta_seconds, tick_type);
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int ret = sv->orig_tick(actor, delta_seconds, tick_type);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	cls->calls++;
	cls->total_us += us;
	if (us > cls->max_us)
		cls->max_us = us;
	return ret;
}

/* Components: timing (file "timing") and off-screen skeletal-mesh throttling (file
 * "skelthrottle"). A skeletal mesh counts as off screen with the game's own criterion
 * (USkeletalMeshComponent::Tick sets bRecentlyRendered the same way): LastRenderTime older
 * than TimeSeconds - 1 s. Off-screen meshes tick every 4th call with the skipped DeltaTime
 * carried over; the player pawn's meshes are never skipped. */
static int comp_tick_wrapper(void *component, float delta_time) {
	ShadowVt *sv = shadow_of(component);
	ClassStats *cls = &g_classes[sv->idx];
	CompTickFn fn = (CompTickFn)(void *)sv->orig_tick;

	int sb = -1, sph = 1, svt = -1;
	ThrottleSlot *wi_slot = NULL;           /* set: compare the pose after this tick */
	const unsigned char *wi_owner = NULL;
	if (sv->kind == KIND_SKELMESH) {
		unsigned char *c = component;
		g_skel_ticks++;
		if (g_skelfar && g_timing && g_player_pawn && g_time_ok) {   /* census only in measuring runs */
			unsigned char *ow = *(unsigned char **)(c + COMP_OWNER_OFFSET);
			int okp = ow && !((SceUInt32)ow & 3) && (SceUInt32)ow >= 0x81000000u && (SceUInt32)ow < 0xE0000000u;
			int kind = !okp ? 3 : ow == g_player_pawn ? 0 : is_pawn(ow) ? 1 : 2;
			int off = *(float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f;
			int band = 0;
			if (kind == 1 || kind == 2) {
				float d2 = dist_sq(ow, g_player_pawn);
				band = d2 < 1500.0f * 1500.0f ? 0 : d2 < SKELFAR_DIST * SKELFAR_DIST ? 1
				     : d2 < SKELFAR_DIST2 * SKELFAR_DIST2 ? 2 : 3;
			}
			sb = (kind * 2 + off) * 4 + band;
			if (g_skelfar_cycle || g_skellod_cycle || g_skelobj_cycle)
				sph = (int)((((SceUInt32)sceKernelGetProcessTimeWide()) / 15000000u) & 1);
			if (kind == 2 && !off) {
				void *vt = *(void **)ow;
				for (int i = 0; i < SS_VTS; i++) {
					if (g_ss_vt[i] == vt || !g_ss_vt[i]) {
						if (!g_ss_vt[i]) {
							/* first sight: the game's vtable and the class name (main thread, owner alive) */
							g_ss_vt_orig[i] = is_shadowed((void **)vt) ? g_classes[shadow_of(ow)->idx].orig_vt : vt;
							const unsigned char *cls = *(const unsigned char *const *)(ow + 0x38);   /* UObject::Class */
							if ((SceUInt32)cls >= (SceUInt32)g_seg1 && (SceUInt32)cls < 0x90000000u && !((SceUInt32)cls & 3))
								g_ss_vt_name[i] = *(const SceUInt32 *)(cls + 0x30);              /* its FName index */
						}
						g_ss_vt[i] = vt;
						svt = i;
						if (band >= 2)
							g_ss_vt_far[i]++;
						break;
					}
				}
			}
		}
		if (g_time_ok && *(float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f) {
			g_skel_offscreen++;
			unsigned char *owner = *(unsigned char **)(c + COMP_OWNER_OFFSET);
			/* the player's own body mesh is hidden in first person (so "off screen"): only
			 * throttle while the player is known and the mesh belongs to someone else */
			/* Since 2026-11-29 (two user reports of white stretched geometry from one point, the second where
			 * a robot boss had died): only meshes of living-looking NPC pawns (an actor we shadowed as a pawn),
			 * that have been drawn at least once, and only after 30 normal ticks. Gibs, corpses that
			 * became their own actors and meshes that appear behind the camera always tick. */
			float lrt = *(float *)(c + LAST_RENDER_OFFSET);
			int obj = 0;
			if (g_skel_throttle && g_player_pawn && owner != g_player_pawn && lrt > 0.0f && !is_pawn(owner) &&
			    skelobj_on() && is_plain_obj(owner) && dist_sq(owner, g_player_pawn) > 1500.0f * 1500.0f) {
				obj = 1; /* off-screen world object more than 15 m away: same rule as NPC meshes */
				g_skelobj_seen++;
			}
			if (g_skel_throttle && g_player_pawn && owner != g_player_pawn && lrt > 0.0f && (obj || is_pawn(owner))) {
				ThrottleSlot *s = slot_for(component);
				if (s && s->warm < 30) {
					s->warm++;
					s = NULL; /* warming up: tick normally */
				}
				if (s) {
					if ((s->calls++ & g_skel_mask) != 0) {
						s->skipped_dt += delta_time;
						g_skel_skipped++;
						if (obj)
							g_skelobj_skipped++;
						if (sb >= 0)
							g_ss_skip[sph][sb]++;
						return 0;
					}
					delta_time += s->skipped_dt;
					s->skipped_dt = 0.0f;
				}
			}
		} else if (g_skelfar && g_player_pawn && g_time_ok) {
			/* On screen but far away (switch "skelfar", 2026-11-30): NPC pawn meshes farther than SKELFAR_DIST
			 * animate every 2nd tick, time carried over, with the same safeguards as above (pawn owner, drawn
			 * before, 30 normal ticks first). "skelfarcycle": 15 s phases, odd = on, for a test. */
			unsigned char *owner = *(unsigned char **)(c + COMP_OWNER_OFFSET);
			int on = !g_skelfar_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1);
			int pawn = owner != g_player_pawn && is_pawn(owner);
			int obj = !pawn && owner != g_player_pawn && skelobj_on() && is_plain_obj(owner);
			if (obj) {
				on = 1; /* world objects follow their own switch and cycle */
				g_skelobj_seen++;
			}
			if (pawn || obj) {
				g_skelfar_seen++;
				float fd2 = dist_sq(owner, g_player_pawn);
				if (obj && g_worldidle && (wi_slot = slot_for(component)) != NULL) {
					wi_owner = owner;
					if (g_wi_now && wi_slot->still >= IDLE_TICKS && wi_slot->place == wi_place(owner)) {
						g_wi_idle_seen++;
						SceUInt32 imask = fd2 < 1500.0f * 1500.0f ? 3u : fd2 < SKELFAR_DIST2 * SKELFAR_DIST2 ? 7u : 15u;
						if ((wi_slot->calls++ & imask) != 0) {
							wi_slot->skipped_dt += delta_time;
							g_wi_idle_skipped++;
							if (sb >= 0)
								g_ss_skip[sph][sb]++;
							return 0;
						}
						delta_time += wi_slot->skipped_dt;
						wi_slot->skipped_dt = 0.0f;
						on = 0;         /* its turn: not the distance rule as well */
					}
				}
				if (on && fd2 > SKELFAR_DIST * SKELFAR_DIST) {
					ThrottleSlot *s = slot_for(component);
					if (s && s->warm < 30) {
						s->warm++;
						s = NULL;
					}
					if (s) {
						g_skelfar_far++;
						/* every 2nd tick beyond 2500 uu, every 4th beyond 5000 uu (time carried over) */
						SceUInt32 fmask = fd2 > SKELFAR_DIST2 * SKELFAR_DIST2 ? 3u : 1u;
						if ((s->calls++ & fmask) != 0) {
							s->skipped_dt += delta_time;
							g_skelfar_skipped++;
							if (obj)
								g_skelobj_skipped++;
							if (sb >= 0)
								g_ss_skip[sph][sb]++;
							return 0;
						}
						delta_time += s->skipped_dt;
						s->skipped_dt = 0.0f;
					}
				}
			}
		}
	}

	if (sv->kind == KIND_LIGHTENV && g_worldidle && g_player_pawn) {
		unsigned char *owner = *(unsigned char **)((unsigned char *)component + COMP_OWNER_OFFSET);
		g_wi_light_seen++;
		ThrottleSlot *s = owner != g_player_pawn ? slot_for(component) : NULL;
		if (s && s->warm < 30) {
			s->warm++;
			s = NULL;                       /* new: its first updates at full rate */
		}
		if (s && g_wi_now && (s->calls++ & (is_pawn(owner) ? 1u : 3u)) != 0) {
			s->skipped_dt += delta_time;
			g_wi_light_skipped++;
			return 0;
		}
		if (s) {
			delta_time += s->skipped_dt;
			s->skipped_dt = 0.0f;
		}
	}

	if (g_partrest && sv->kind == KIND_PARTICLE && rs_part(component, &delta_time))
		return 0;

	/* Particle systems out of view tick every 4th call; light environments of everything but
	 * the player's pawn every 2nd. Switch files "compthrottle" (always) or "compcycle" (test). */
	if (sv->kind == KIND_PARTICLE || sv->kind == KIND_LIGHTENV) {
		unsigned char *c = component;
		int is_particle = sv->kind == KIND_PARTICLE;
		SceUInt32 mask = 0;
		if (is_particle) {
			g_part_ticks++;
			if (g_time_ok && *(float *)(c + LAST_RENDER_OFFSET) < g_time_seconds - 1.0f) {
				g_part_offscreen++;
				mask = 3;
			}
		} else {
			g_light_ticks++;
			if (*(unsigned char **)(c + COMP_OWNER_OFFSET) != g_player_pawn)
				mask = 1;
		}
		if (mask && g_comp_throttle_now && g_player_pawn) {
			ThrottleSlot *s = slot_for(component);
			if (s) {
				if ((s->calls++ & mask) != 0) {
					s->skipped_dt += delta_time;
					if (is_particle)
						g_part_skipped++;
					else
						g_light_skipped++;
					return 0;
				}
				delta_time += s->skipped_dt;
				s->skipped_dt = 0.0f;
			}
		}
	}

	if (sb >= 0) {
		g_ss_calls[sph][sb]++;
		if (svt >= 0)
			g_ss_vt_calls[svt]++;
	}
	int lod_min = sv->kind == KIND_SKELMESH && g_skellod ? skellod_want(component) : 0;
	if (lod_min)
		*(int *)((unsigned char *)component + SKC_MINLOD) = lod_min;   /* was 0 (skellod_want checked) */
	if (!g_timing) {
		cls->calls++;
		int r = fn(component, delta_time);
		if (wi_slot)
			wi_after(component, wi_slot, wi_owner);
		if (lod_min)
			*(int *)((unsigned char *)component + SKC_MINLOD) = 0;
		return r;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int ret = fn(component, delta_time);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	if (wi_slot)
		wi_after(component, wi_slot, wi_owner);
	if (lod_min)
		*(int *)((unsigned char *)component + SKC_MINLOD) = 0;
	cls->calls++;
	cls->total_us += us;
	if (us > cls->max_us)
		cls->max_us = us;
	if (sb >= 0) {
		g_ss_us[sph][sb] += us;
		if (svt >= 0)
			g_ss_vt_us[svt] += us;
		skel_lod_census(component, sph, sb, svt);
	}
	return ret;
}

/* Returns the shadow vtable entries for `orig`, creating it on first use (NULL if not possible).
 * `slot` is the Tick slot to redirect to `wrapper`. */
static void **shadow_for(void **orig, SceUInt32 slot, void *wrapper) {
	for (SceUInt32 i = 0; i < g_class_count; i++)
		if (g_classes[i].orig_vt == orig)
			return g_classes[i].shadow ? g_classes[i].shadow->entries : NULL;
	if (g_class_count >= MAX_CLASSES) {
		g_shadow_fail++;
		return NULL;
	}

	/* the vtable ends at the first entry that is not a pointer into the code range */
	SceUInt32 n = 0;
	while (n < MAX_VT_ENTRIES && is_code_ptr(orig[n]))
		n++;

	ClassStats *cls = &g_classes[g_class_count];
	cls->orig_vt = orig;
	cls->entries = n;
	cls->shadow = NULL;
	SceUInt32 need = (SceUInt32)sizeof(ShadowVt) + n * 4;
	need = (need + 7) & ~7u;

	if (n <= slot || g_pool_used + need > POOL_SIZE) {
		g_shadow_fail++;          /* record the class anyway so we do not retry every frame */
		g_class_count++;
		return NULL;
	}

	ShadowVt *sv = (ShadowVt *)(g_pool + g_pool_used);
	g_pool_used += need;
	sv->orig_tick = (TickFn)orig[slot];
	sv->idx = (SceUInt16)g_class_count;
	sv->kind = slot == COMP_TICK_SLOT
	             ? ((void *)sv->orig_tick == (void *)g_skel_tick ? KIND_SKELMESH
	                : (void *)sv->orig_tick == (void *)g_particle_tick ? KIND_PARTICLE
	                : (void *)sv->orig_tick == (void *)g_lightenv_tick ? KIND_LIGHTENV
	                : KIND_COMPONENT)
	         : orig == g_playerctrl_vt ? KIND_PLAYERCTRL
	         : sv->orig_tick == g_pawn_tick ? KIND_PAWN
	         : sv->orig_tick == g_aictrl_tick ? KIND_AICTRL
	         : sv->orig_tick == g_loot_tick ? KIND_LOOT
	         : KIND_OTHER;
	sv->hdr[0] = ((SceUInt32 *)orig)[-2];
	sv->hdr[1] = ((SceUInt32 *)orig)[-1];
	sceClibMemcpy(sv->entries, orig, n * 4);
	sv->entries[slot] = wrapper;
	cls->shadow = sv;
	g_class_count++;
	return sv->entries;
}

static int g_rayprof;
static void note_class_name(void **shadow, unsigned char *obj);

/* lean mode: the classes whose Tick the plugin acts on (the same tests shadow_for uses for the kind) */
static int lean_actor_class(void **vptr) {
	void *tick = vptr[TICK_SLOT];
	return vptr == g_playerctrl_vt || tick == (void *)g_pawn_tick || tick == (void *)g_aictrl_tick ||
	       (g_loot_throttle && tick == (void *)g_loot_tick);
}

static int lean_comp_class(void **vptr) {
	void *tick = vptr[COMP_TICK_SLOT];
	return tick == (void *)g_skel_tick || (g_worldidle && tick == (void *)g_lightenv_tick) ||
	       (g_partrest && tick == (void *)g_particle_tick) ||
	       (g_comp_throttle && (tick == (void *)g_particle_tick || tick == (void *)g_lightenv_tick));
}

static void shadow_components(unsigned char *actor) {
	TArray *comps = (TArray *)(actor + ACTOR_COMPS);
	if (!comps->data || comps->num <= 0 || comps->num > 256)
		return;
	for (int c = 0; c < comps->num; c++) {
		void ***comp = ((void ****)comps->data)[c];
		if (!comp || ((SceUInt32)comp & 3))
			continue;
		void **vptr = *comp;
		if (is_shadowed(vptr) || !is_code_ptr(vptr[COMP_TICK_SLOT]))
			continue;
		if (g_lean && !lean_comp_class(vptr))
			continue;
		void **shadow = shadow_for(vptr, COMP_TICK_SLOT, (void *)comp_tick_wrapper);
		if (shadow)
			*comp = shadow;
	}
	for (int c = 0; g_rayprof && c < comps->num; c++) {
		void ***comp = ((void ****)comps->data)[c];
		if (comp && !((SceUInt32)comp & 3))
			note_class_name(*comp, (unsigned char *)comp);
	}
}

/* ---- class names (switch file "rayprof"): UObject::Class +0x38 (from the game's cast functions,
 * e.g. 0x81A06300), UObject::Name +0x30 (index into the name table at seg1 +0x6ABD0); a name entry
 * has flags at +0, wide if bit 0, and text at +8. ---- */
#define OBJ_CLASS_OFFSET 0x38
#define OBJ_NAME_OFFSET  0x30
#define NAMES_SEG1       0x6ABD0
#define NAME_CHARS       48
static char g_class_names[MAX_CLASSES][NAME_CHARS];

static void note_class_name(void **shadow, unsigned char *obj) {
	if (!g_rayprof || !is_shadowed(shadow))
		return;
	ShadowVt *sv = (ShadowVt *)((unsigned char *)shadow - __builtin_offsetof(ShadowVt, entries));
	char *out = g_class_names[sv->idx];
	if (out[0])
		return;
	unsigned char *cls = *(unsigned char **)(obj + OBJ_CLASS_OFFSET);
	TArray *names = (TArray *)(g_seg1 + NAMES_SEG1);
	/* game objects live above the module; refuse anything else rather than fault */
	if ((SceUInt32)cls < (SceUInt32)g_seg1 || (SceUInt32)cls >= 0x90000000u || ((SceUInt32)cls & 3) || !names->data)
		return;
	int index = *(int *)(cls + OBJ_NAME_OFFSET);
	if (index < 0 || index >= names->num)
		return;
	unsigned char *entry = ((unsigned char **)names->data)[index];
	if (!entry)
		return;
	int wide = *(SceUInt32 *)entry & 1, i = 0;
	for (; i < NAME_CHARS - 1; i++) {
		int ch = wide ? ((short *)(entry + 8))[i] : (entry + 8)[i];
		if (!ch)
			break;
		out[i] = (ch > 31 && ch < 127) ? (char)ch : '?';
	}
	out[i] = 0;
}

/* Point every actor in the loaded levels at its class's shadow vtable. Main thread only. */
static void shadow_actors(void) {
	if (!g_seg1 || !g_pool)
		return;
	unsigned char *world = *(unsigned char **)(g_seg1 + GWORLD_OFFSET);
	if (!world)
		return;
	TArray *levels = (TArray *)(world + 0x48);
	if (!levels->data || levels->num <= 0 || levels->num > 256)
		return;
	for (int i = 0; i < levels->num; i++) {
		unsigned char *level = ((unsigned char **)levels->data)[i];
		if (!level)
			continue;
		TArray *actors = (TArray *)(level + 0x2AC);
		if (!actors->data || actors->num <= 0 || actors->num > 100000)
			continue;
		/* an eighth of the actors per frame (a sixteenth in lean mode): scanning them all took 1.2 ms
		 * every frame, and a new actor can wait a few frames for its shadow */
		int stride = g_lean ? 16 : 8;
		for (int a = (int)(g_frame & (SceUInt32)(stride - 1)); a < actors->num; a += stride) {
			void ***actor = ((void ****)actors->data)[a];
			if (!actor)
				continue;
			void **vptr = *actor;
			if (!is_shadowed(vptr) && is_code_ptr(vptr[TICK_SLOT]) && (!g_lean || lean_actor_class(vptr))) {
				void **shadow = shadow_for(vptr, TICK_SLOT, (void *)tick_wrapper);
				if (shadow)
					*actor = shadow;
			}
			note_class_name(*actor, (unsigned char *)actor);
			if (g_skel_throttle || g_comp_throttle || (!g_lean && (g_timing || g_comp_cycle)))
				shadow_components((unsigned char *)actor);
		}
	}
}

/* WorldInfo.TimeSeconds, read the way the game's GetWorldInfo does: PersistentLevel->Actors[0]. */
static void read_time_seconds(void) {
	g_time_ok = 0;
	unsigned char *world = g_seg1 ? *(unsigned char **)(g_seg1 + GWORLD_OFFSET) : NULL;
	if (!world)
		return;
	unsigned char *level = *(unsigned char **)(world + WORLD_PLEVEL_OFFSET);
	if (!level)
		return;
	unsigned char **actors = *(unsigned char ***)(level + LEVEL_ACTORS_OFFSET);
	if (!actors || !actors[0])
		return;
	g_time_seconds = *(float *)(actors[0] + WI_TIME_OFFSET);
	g_time_ok = 1;
}

/* ---- post-tick component update pass ----
 * UWorld::Tick calls AActor::ConditionalUpdateComponents(actor, 0) for every actor in every
 * level, each frame. UpdateComponentsInternal then computes the actor's world matrix and calls
 * UActorComponent::UpdateComponent per component, which only works on components that are
 * unattached or flagged bNeedsReattach/bNeedsUpdateTransform, plus a virtual (+0x15C) that is an
 * empty stub for most classes. If that holds for all components, the call has no effect, so it
 * is skipped (switch file "compskip"). Anything else goes through unchanged: flag != 0, classes
 * overriding UpdateComponentsInternal, skeletal meshes (+0x15C updates attachments). */
#define CUC_OFFSET        0x142A34     /* AActor::ConditionalUpdateComponents */
#define UCI_ELF           0x810B10D5u  /* AActor::UpdateComponentsInternal (Thumb) */
#define UCI_ALT_ELF       0x815C2077u  /* override: time check, then the base */
#define STUB_ELF          0x8199B78Du  /* bx lr */
#define UCI_SLOT          (0x3D8 / 4)
#define COMP_FINISH_SLOT  (0x15C / 4)
#define ACTOR_COMPONENTS  0x4C         /* AActor::Components (used by UpdateComponentsInternal) */
#define COMP_FLAGS        0x58         /* bit 0 bAttached, 0x20 bNeedsReattach, 0x40 bNeedsUpdateTransform */

static const unsigned char cuc_signature[16] = {
	0x2D,0xE9,0xF0,0x47,0xD0,0xF8,0xBC,0x20,0x12,0xF0,0x10,0x02,0x17,0xD1,0xD0,0xE9,
};
static SceUID g_hook_cuc = -1;
static tai_hook_ref_t g_ref_cuc;
static int g_compskip;
/* "compskipcycle" (2026-12-21, test only, not a diagnostic switch): the skip on in odd 15 s phases of the
 * process clock, off (every call to the game, as without compskip) in even ones. The test had grown
 * (pose and dying checks) and cost more than the game's own update work in the last profile, so its net
 * value is measured again. Off means exactly the game's behaviour; on means the everyday rule. */
static int g_compskip_cycle, g_compskip_now;
static SceUInt32 g_cs_ph_calls[2], g_cs_ph_skipped[2];
static void *g_uci_fn, *g_uci_alt_fn, *g_stub_fn;
/* Since 2026-11-29: a skeletal mesh's +0x15C (0x812B3920, USkeletalMeshComponent::UpdateChildComponents,
 * work/decomp/skelfinish.c) only does work for the entries of its bone attachment list (+0x3A4 data,
 * +0x3A8 count); with the count 0 it returns at once. Such a component counts as a no-op, exactly like the
 * empty stub. "cucskel" turns this on; "cucskelcycle" cycles it in 15 s phases (odd = on) for a test.
 * Measured 2026-11-29 (benchmarks/2026-11-29-cucdiag): interactive objects, population points and skeletal
 * mesh actors ran their update only for this reason, 1.7 ms per frame in Thousand Cuts, 3.6 in Opportunity. */
#define SKEL_FINISH_ELF   0x812B3921u
#define SKEL_ATTACH_NUM   0x3A8
static void *g_skel_finish_fn;
static int g_cucskel, g_cucskel_cycle, g_cucskel_now;
static SceUInt32 g_cucskel_ph_calls[2], g_cucskel_ph_skipped[2];

static int finish_is_noop(void **cvt, const unsigned char *c) {
	void *fin = cvt[COMP_FINISH_SLOT];
	if (fin == g_stub_fn)
		return 1;
	return g_cucskel_now && fin == g_skel_finish_fn && *(const SceInt32 *)(c + SKEL_ATTACH_NUM) == 0;
}
static SceUInt32 g_cuc_calls, g_cuc_skipped;

/* why an actor's update is not a no-op; 0 means it can be skipped */
enum { CUC_R_UCI = 1, CUC_R_UNATTACHED = 2, CUC_R_DIRTY = 4, CUC_R_FINISH = 8 };

static int cuc_reasons(unsigned char *actor) {
	void **vp = *(void ***)actor;
	/* 0x815C2076 either returns early or runs the base, so it is a no-op under the same test */
	if (vp[UCI_SLOT] != g_uci_fn && vp[UCI_SLOT] != g_uci_alt_fn)
		return CUC_R_UCI;
	/* Loot is never skipped (2026-11-30): the white lines came back on dropped items with the pose check in
	 * place, so a dropped item's parts move while its actor Location does not (the item's physics body).
	 * About 6 loot actors a frame, a few microseconds each. */
	{
		void *tick = is_shadowed(vp) ? (void *)((ShadowVt *)((char *)vp - __builtin_offsetof(ShadowVt, entries)))->orig_tick
		                             : vp[TICK_SLOT];
		if (tick == (void *)g_loot_tick)
			return CUC_R_UCI;
	}
	TArray *comps = (TArray *)(actor + ACTOR_COMPONENTS);
	if (comps->num < 0 || comps->num > 256 || (comps->num && !comps->data))
		return CUC_R_UCI;
	int r = 0;
	for (int i = 0; i < comps->num; i++) {
		unsigned char *c = ((unsigned char **)comps->data)[i];
		if (!c)
			continue;
		SceUInt32 flags = *(SceUInt32 *)(c + COMP_FLAGS);
		if ((flags & 1) == 0)
			r |= CUC_R_UNATTACHED;
		if ((flags & 0x60) != 0)
			r |= CUC_R_DIRTY;
		if (!finish_is_noop(*(void ***)c, c))
			r |= CUC_R_FINISH;
	}
	return r;
}

/* per-class cost of the updates that do run, by the actor's vtable (with "cucdiag" only) */
#define CUC_CLASSES 256
static int g_cuc_diag;
typedef struct {
	void **vt;
	SceUInt32 calls, us, max_us, comps;
	SceUInt32 r_uci, r_unattached, r_dirty, r_finish;
	SceUInt32 cls_name;     /* FName index of the class (first actor seen), 0 = not read */
} CucStats;
static CucStats g_cuc_stats[CUC_CLASSES];
static SceUID g_fd_cuc = -1;

static CucStats *cuc_stats_for(void **vt) {
	SceUInt32 h = ((SceUInt32)vt >> 3) & (CUC_CLASSES - 1);
	for (int i = 0; i < CUC_CLASSES; i++) {
		CucStats *s = &g_cuc_stats[(h + i) & (CUC_CLASSES - 1)];
		if (s->vt == vt)
			return s;
		if (!s->vt) {
			s->vt = vt;
			return s;
		}
	}
	return NULL;
}

/* The vtable checks are what is slow (two extra cache misses per component) and they only change
 * when the actor's component list does, so their result is kept per actor. A list changed in place
 * without moving is possible; the table is cleared every 1024 frames.
 *
 * Since 2026-11-12 the "never" results are kept too: an actor whose class overrides
 * UpdateComponentsInternal, or that has a component with a real +0x15C function, cannot be skipped
 * while its component list is unchanged, and the slow check ran for about 229 such actors every
 * frame (1.4% of the main thread). A stale "never" only means an update that could have been
 * skipped is run. */
#define CUC_CACHE 4096
#define CUC_HASH(a) ((((SceUInt32)(a) >> 4) ^ ((SceUInt32)(a) >> 16)) & (CUC_CACHE - 1))
typedef struct {
	void *actor;
	void **vt;
	void *comps;
	SceInt16 num;
	SceUInt8 never, pad;
	SceUInt32 pose;         /* hash of Location and Rotation when last seen (see actor_pose) */
} CucCache;

/* Fixed 2026-11-30: the skip assumed that an actor that moves always flags its components
 * (bNeedsUpdateTransform). Loot thrown by an exploding enemy moves without that flag, and its components
 * kept a stale transform: white geometry stretched from one point (user reports 2026-11-12 and twice on
 * 2026-11-29, confirmed by switching compskip alone back on). Now an actor whose Location (+0x64) or the
 * three words after it (Rotation, +0x70) changed since the last pass always gets its update. Comparing
 * more words can only make the skip run more updates, never fewer. */
static SceUInt32 actor_pose(const unsigned char *actor) {
	const SceUInt32 *w = (const SceUInt32 *)(actor + ACTOR_LOC_OFFSET);
	SceUInt32 h = 2166136261u;
	for (int i = 0; i < 6; i++)
		h = (h ^ w[i]) * 16777619u;
	return h | 1; /* never 0, so a fresh entry always differs */
}
static SceUInt32 g_cuc_moved;
/* Two entries per slot (one 32-byte cache line). With one entry and about 900 actors in 4,096 slots a
 * fifth of the actors shared a slot with another and threw each other out every frame: the slow check
 * still ran about 180 times a frame (0.5% of the main thread) with the "never" results kept. With two
 * entries that needs three actors in one slot. */
typedef struct {
	CucCache way[2];
} CucSlot;
static CucSlot g_cuc_cache[CUC_CACHE] __attribute__((aligned(32)));
static SceUInt32 g_cuc_slow, g_cuc_evict;

/* The look-ahead further down is off unless "cucprefetch" exists: measured 2026-11-12, it brought
 * nothing on top of the kept "never" results. "cuccycle" cycles both in 15 s phases for a test
 * (bit 0 of the phase = keep the "never" results, bit 1 = look ahead). */
static int g_cuc_cycle, g_cuc_prefetch;
/* "cucpfcycle" (2026-12-21, test only): the look-ahead on in odd 15 s phases, off in even ones */
static int g_cucpf_cycle;
static SceUInt32 g_cucpf_ph_calls[2], g_cucpf_ph_skipped[2];
/* "corepincycle" (test only): 15 s phases, bit 0 = threads pinned (see pin_frame), bit 1 = look-ahead */
static int g_corepin_cycle;
static int g_cuc_neg_on = 1, g_cuc_pf_on, g_cuc_phase;
static SceUInt32 g_cuc_ph_calls[4], g_cuc_ph_skipped[4];

/* ---- quiet actors (switch file "cucquiet", needs "cucprefetch", 2026-12-22) ----
 * The test itself cost about 1.5 ms per frame with 1,370 level actors (benchmarks/2026-12-22-opportunity), nearly all of it
 * memory waits, and it grows with the actors a level collects. An actor whose update was a no-op CUC_QUIET times in a row
 * is tested only every 4th frame, spread by its place in the list; on the others its memory is not touched. Any change
 * found (moved, flag set, other component list) puts it back to every frame. A change can be noticed up to 3 frames late.
 * What belongs to the player (Instigator +0xE0, by name once known; +0xE4 is WorldInfo; or Base +0x104 is the player's pawn: the gun in hand) never counts as quiet.
 * The count sits in bits 2-7 of pad. */
#define CUC_QUIET      63
#define CUC_IS_QUIET(e)  ((e)->pad >> 2 >= CUC_QUIET)
static int g_cuc_quiet;
static SceUInt32 g_cuc_rested, g_cuc_woken;
static SceUInt8 g_cuc_rest[8];          /* for the look-ahead: is entry (index & 7) resting this frame */

static int cuc_resting(const void *actor, int idx) {
	if (!g_cuc_quiet || !(((SceUInt32)idx ^ g_frame) & 3u))
		return 0;
	const CucCache *b = g_cuc_cache[CUC_HASH(actor)].way;
	return (b[0].actor == actor && CUC_IS_QUIET(&b[0])) || (b[1].actor == actor && CUC_IS_QUIET(&b[1]));
}

/* "cucfast" (2026-12-25, needs "cucquiet"): the same rule, answered from a list in the order of the pass (place -> actor, if that
 * actor counts as quiet) by a short function in front of hook_cuc: no table look-up and no look-ahead work for the resting ones.
 * The look-ahead then runs over the entries that will be tested, four of them. */
#define CF_MAX 6144
static void *g_cf_rest[CF_MAX];
static int g_cf_base, g_cf_next;        /* place of the level's first actor; of the next level's */
static int g_cf_q[4], g_cf_qn, g_cf_scan;
static int g_cuc_last_quiet;            /* cuc_is_noop: the actor it said 1 for counts as quiet */

static inline int cf_rests(int idx, const void *actor) {
	return (((SceUInt32)idx ^ g_frame) & 3u) && (SceUInt32)(g_cf_base + idx) < CF_MAX && g_cf_rest[g_cf_base + idx] == actor;
}

static int cuc_wake(CucCache *e) {
	if (CUC_IS_QUIET(e))
		g_cuc_woken++;
	e->pad &= 3;
	return 0;
}

static int cuc_is_noop(unsigned char *actor) {
	TArray *comps = (TArray *)(actor + ACTOR_COMPONENTS);
	void **vt = *(void ***)actor;
	CucCache *b = g_cuc_cache[CUC_HASH(actor)].way;
	CucCache *e = b[0].actor == actor ? &b[0] : b[1].actor == actor ? &b[1] : NULL;
	/* pad: bit 0 = the "no-op" result relies on empty attachment lists (checked every call),
	 * bit 1 = the attachment rule was on when the entry was made (a change makes it stale) */
	SceUInt8 rule = (SceUInt8)(g_cucskel_now ? 2 : 0);
	if (e && !e->never && !(e->pad & 1) && (e->pad & 2) != rule)
		e->pad ^= 2;    /* a no-op without the attachment rule is one with it too: no new check, the count stays */
	if (!e || e->vt != vt || e->comps != comps->data || e->num != comps->num ||
	    (e->never && !g_cuc_neg_on) || (e->pad & 2) != rule) {
		g_cuc_slow++;
		int r = cuc_reasons(actor);
		int never = (r & (CUC_R_UCI | CUC_R_FINISH)) != 0;
		if (!never || g_cuc_neg_on) {
			SceUInt8 attach = 0;
			if (!never && g_cucskel_now)
				for (int i = 0; i < comps->num; i++) {
					unsigned char *c = ((unsigned char **)comps->data)[i];
					if (c && (*(void ***)c)[COMP_FINISH_SLOT] == g_skel_finish_fn)
						attach = 1;
				}
			if (!e) /* not in the slot yet: a free entry, or the two in turn */
				e = !b[0].actor ? &b[0] : !b[1].actor ? &b[1] : &b[g_cuc_evict++ & 1];
			e->actor = actor;
			e->vt = vt;
			e->comps = comps->data;
			e->num = (SceInt16)comps->num;
			e->never = (SceUInt8)never;
			e->pad = (SceUInt8)(attach | rule);
			e->pose = actor_pose(actor);
		}
		return 0; /* first sight or changed list: always run the update once */
	}
	if (e->never)
		return 0;
	{
		SceUInt32 pose = actor_pose(actor);
		if (pose != e->pose) { /* moved or turned since the last pass */
			e->pose = pose;
			g_cuc_moved++;
			return cuc_wake(e);
		}
	}
	int attach = e->pad & 1;
	for (int i = 0; i < comps->num; i++) {
		unsigned char *c = ((unsigned char **)comps->data)[i];
		if (!c)
			continue;
		SceUInt32 flags = *(SceUInt32 *)(c + COMP_FLAGS);
		if ((flags & 1) == 0 || (flags & 0x60) != 0)
			return cuc_wake(e);
		/* something was attached to a bone since: the update must run */
		if (attach && (*(void ***)c)[COMP_FINISH_SLOT] == g_skel_finish_fn && *(const SceInt32 *)(c + SKEL_ATTACH_NUM) != 0)
			return cuc_wake(e);
	}
	if (g_cuc_quiet) {
		if (*(void *const *)(actor + (g_inst_off ? g_inst_off : 0xE0u)) == (void *)g_player_pawn || *(void *const *)(actor + 0x104) == (void *)g_player_pawn)
			e->pad &= 3;
		else if (!CUC_IS_QUIET(e))
			e->pad += 4;
		g_cuc_last_quiet = CUC_IS_QUIET(e);
	}
	return 1;
}

/* ---- look-ahead for the skip test ----
 * What is left of the test is waiting for memory: per actor its own fields, its component array and
 * one flag word in each component, about 2,000 flag reads a frame. The pass (UWorld::Tick 0x810B4622,
 * while world +0x15C is 1) walks every level's actor array (+0x2AC data, +0x2B0 count) from entry 0
 * in order, skipping empty entries, so the hook can follow it and ask for the next actors' memory
 * before it is needed: the fields of the actor 3 entries ahead, the component array of the one 2
 * ahead, the flag words of the next one's components. Prefetches cannot fault; the few real reads
 * are of actors in the level's own list and of their component arrays, the same reads the test
 * itself makes a moment later. Nothing about which updates are skipped changes. */
#define LEVEL_TICK_ACTORS  0x2AC
#define WORLD_LEVELS       0x48
#define WORLD_IN_PASS      0x15C
static int plausible_object(const void *p);
static unsigned char *g_cuc_level;      /* level the pass is in; NULL at the start of every frame */
static int g_cuc_idx;                   /* entry of the actor it is at */
static SceUInt32 g_cuc_inorder, g_cuc_level_starts, g_cuc_stray, g_cuc_searches, g_cuc_miss_run;
static SceUInt32 g_cuc_search_budget;

static int cuc_level_array(const unsigned char *level, void ***data, int *num) {
	const TArray *arr = (const TArray *)(level + LEVEL_TICK_ACTORS);
	if (!arr->data || arr->num <= 0 || arr->num > 100000)
		return 0;
	*data = (void **)arr->data;
	*num = arr->num;
	return 1;
}

/* is the actor the first entry the pass visits in some level (or, with `anywhere`, any entry)? */
static int cuc_find(const unsigned char *world, void *actor, int anywhere, unsigned char **level_out, int *idx_out) {
	const TArray *levels = (const TArray *)(world + WORLD_LEVELS);
	if (!levels->data || levels->num <= 0 || levels->num > 256)
		return 0;
	for (int l = 0; l < levels->num; l++) {
		unsigned char *lv = ((unsigned char **)levels->data)[l];
		void **d;
		int n;
		if (!lv || !cuc_level_array(lv, &d, &n))
			continue;
		int j = 0;
		if (anywhere) {
			while (j < n && d[j] != actor)
				j++;
		} else {
			while (j < n && j < 256 && !d[j])
				j++;
		}
		if (j < n && d[j] == actor) {
			*level_out = lv;
			*idx_out = j;
			return 1;
		}
	}
	return 0;
}

/* look-ahead of "cucfast": the next four entries that are not resting, each one step nearer per call */
static void cf_ahead(void **data, int num, int idx) {
	int k = 0;
	while (k < g_cf_qn && g_cf_q[k] <= idx)
		k++;
	g_cf_qn -= k;
	if (g_cf_qn && g_cf_q[g_cf_qn - 1 + k] >= num) { /* the list became shorter */
		g_cf_qn = 0;
		g_cf_scan = 0;
	}
	for (int i = 0; i < g_cf_qn; i++)
		g_cf_q[i] = g_cf_q[i + k];
	if (g_cf_scan <= idx)
		g_cf_scan = idx + 1;
	for (int left = 48; g_cf_qn < 4 && g_cf_scan < num && left; left--, g_cf_scan++) {
		unsigned char *x = data[g_cf_scan];
		if (!x || cf_rests(g_cf_scan, x) || !plausible_object(x))
			continue;
		g_cf_q[g_cf_qn++] = g_cf_scan;
		__builtin_prefetch(x);
		__builtin_prefetch(x + ACTOR_COMPONENTS);
		__builtin_prefetch(x + 0xBC);
	}
	unsigned char *x;
	if (g_cf_qn > 2 && (x = data[g_cf_q[2]]) != NULL) {
		__builtin_prefetch(x + ACTOR_LOC_OFFSET);
		__builtin_prefetch(x + ACTOR_LOC_OFFSET + 0x17);
		__builtin_prefetch(&g_cuc_cache[CUC_HASH(x)]);
	}
	for (int s = 1; s >= 0; s--) {
		if (g_cf_qn <= s || (x = data[g_cf_q[s]]) == NULL)
			continue;
		const TArray *cs = (const TArray *)(x + ACTOR_COMPONENTS);
		if (cs->num <= 0 || cs->num > 256 || !plausible_object(cs->data))
			continue;
		if (s) {
			__builtin_prefetch(cs->data);
			continue;
		}
		int n = cs->num < 8 ? cs->num : 8;
		for (int i = 0; i < n; i++) {
			const unsigned char *c = ((const unsigned char *const *)cs->data)[i];
			if (c)
				__builtin_prefetch(c + COMP_FLAGS);
		}
	}
}

/* returns the actor's place in its level's list, or -1 */
static int cuc_prefetch(void *actor) {
	const unsigned char *world = *(unsigned char *const *)(g_seg1 + GWORLD_OFFSET);
	if (!world || *(const int *)(world + WORLD_IN_PASS) != 1)
		return -1; /* a call from somewhere else, not the pass */
	void **data = NULL;
	int num = 0, idx = -1;
	unsigned char *level = g_cuc_level;
	if (level && cuc_level_array(level, &data, &num)) {
		int j = g_cuc_idx + 1, limit = j + 256;
		while (j < num && j < limit && !data[j])
			j++;
		if (j < num && data[j] == actor)
			idx = j;
	}
	if (idx >= 0) {
		g_cuc_inorder++;
		g_cuc_miss_run = 0;
	} else {
		/* the first actor of the next level, a nested call (attached actors), or we lost track */
		unsigned char *lv;
		int at;
		if (cuc_find(world, actor, 0, &lv, &at)) {
			g_cuc_level_starts++;
		} else if (++g_cuc_miss_run >= 8 && g_cuc_search_budget && cuc_find(world, actor, 1, &lv, &at)) {
			g_cuc_search_budget--;
			g_cuc_searches++;
		} else {
			g_cuc_stray++;
			return -1; /* keep the place we had */
		}
		g_cuc_miss_run = 0;
		int other = lv != level;
		level = lv;
		idx = at;
		if (!cuc_level_array(level, &data, &num))
			return -1;
		g_cf_qn = 0;
		g_cf_scan = 0;
		if (other) {
			g_cf_base = g_cf_next;
			g_cf_next += num;
		}
	}
	g_cuc_level = level;
	g_cuc_idx = idx;
	if (g_cf_now) {
		cf_ahead(data, num, idx);
		return idx;
	}

	/* 2026-12-21: spread over four distances, and the pose words (Location/Rotation +0x64..+0x7B, read by
	 * actor_pose since 2026-11-30) are covered too; in sess093 they were a fifth of the test's waits. */
	void *x;
	if (idx + 12 < num)
		__builtin_prefetch(&data[idx + 12]);
	if (g_cuc_quiet && idx + 7 < num && (x = data[idx + 7]) != NULL)
		__builtin_prefetch(&g_cuc_cache[CUC_HASH(x)]);
	g_cuc_rest[(idx + 4) & 7] = idx + 4 < num && data[idx + 4] ? (SceUInt8)cuc_resting(data[idx + 4], idx + 4) : 0;
	if (idx + 4 < num && !g_cuc_rest[(idx + 4) & 7] && (x = data[idx + 4]) != NULL && plausible_object(x)) {
		__builtin_prefetch(x);                                        /* vtable, object flags +0x8/+0xC */
		__builtin_prefetch((unsigned char *)x + ACTOR_COMPONENTS);    /* components array header */
		__builtin_prefetch((unsigned char *)x + 0xBC);                /* bDeleteMe word */
	}
	if (idx + 3 < num && !g_cuc_rest[(idx + 3) & 7] && (x = data[idx + 3]) != NULL && plausible_object(x)) {
		__builtin_prefetch((unsigned char *)x + ACTOR_LOC_OFFSET);
		__builtin_prefetch((unsigned char *)x + ACTOR_LOC_OFFSET + 0x17);
		__builtin_prefetch(&g_cuc_cache[CUC_HASH(x)]);
	}
	if (idx + 2 < num && !g_cuc_rest[(idx + 2) & 7] && (x = data[idx + 2]) != NULL && plausible_object(x)) {
		const TArray *cs = (const TArray *)((unsigned char *)x + ACTOR_COMPONENTS);
		if (cs->num > 0 && cs->num <= 256 && plausible_object(cs->data)) {
			__builtin_prefetch(cs->data);
			if (cs->num > 8)
				__builtin_prefetch((unsigned char *)cs->data + 32);
		}
	}
	if (idx + 1 < num && !g_cuc_rest[(idx + 1) & 7] && (x = data[idx + 1]) != NULL && plausible_object(x)) {
		const TArray *cs = (const TArray *)((unsigned char *)x + ACTOR_COMPONENTS);
		if (cs->num > 0 && cs->num <= 256 && plausible_object(cs->data)) {
			int n = cs->num < 8 ? cs->num : 8;
			for (int i = 0; i < n; i++) {
				const unsigned char *c = ((const unsigned char *const *)cs->data)[i];
				if (c)
					__builtin_prefetch(c + COMP_FLAGS);
			}
		}
	}
	return idx;
}

/* once per frame, from the group 0 hook */
static void cuc_frame_begin(void) {
	g_cf_base = g_cf_next = g_cf_qn = g_cf_scan = 0;
	g_cuc_level = NULL; /* levels can be unloaded between frames: find the place again */
	g_cuc_miss_run = 0;
	g_cuc_search_budget = 4;
	g_cucskel_now = g_cucskel && (!g_cucskel_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / BT_CUC_US) & 1));
	g_compskip_now = g_compskip && (!g_compskip_cycle || (((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1));
	if (g_cucpf_cycle) {
		g_cuc_pf_on = (int)(((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 1);
		g_cuc_neg_on = 1;
	}
	if (g_corepin_cycle) {
		g_cuc_pf_on = (int)(((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) >> 1) & 1;
		g_cuc_neg_on = 1;
	}
	if (g_cuc_cycle) {
		g_cuc_phase = (int)(((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) & 3);
		g_cuc_neg_on = g_cuc_phase & 1;
		g_cuc_pf_on = (g_cuc_phase >> 1) & 1;
	}
}

/* Fixed 2026-12-20 (game died on "save and quit" with the main thread in cuc_reasons, sess081): the game's
 * ConditionalUpdateComponents (work/decomp/test.c) does nothing for an actor being destroyed (+0xBC bit
 * 0x10, object flags +0xC bit 0x20000000, +0x8 bits 0x600), but the skip test ran first and read such an
 * actor's components, which may already be freed. Those actors now go straight to the game. */
#define CUC_DYING(a) ((*(const SceUInt32 *)((const unsigned char *)(a) + 0xBC) & 0x10u) || \
                      (*(const SceUInt32 *)((const unsigned char *)(a) + 0x0C) & 0x20000000u) || \
                      (*(const SceUInt32 *)((const unsigned char *)(a) + 0x08) & 0x600u))
static SceUInt32 g_cuc_dying;

static __attribute__((noinline)) int hook_cuc(void *actor, int flag) {
	g_cuc_calls++;
	int looked = 0, place = -1;
	if (g_cuc_quiet && actor && flag == 0 && g_compskip_now && g_cuc_pf_on) {
		int idx = cuc_prefetch(actor);
		looked = 1;
		if (g_cf_now && idx >= 0 && (SceUInt32)(g_cf_base + idx) < CF_MAX)
			place = g_cf_base + idx;
		if (idx >= 0 && cuc_resting(actor, idx)) {
			if (place >= 0)
				g_cf_rest[place] = actor;
			g_cuc_rested++;
			g_cuc_skipped++;
			return 0;
		}
	}
	if (!actor || CUC_DYING(actor)) {
		g_cuc_dying++;
		return TAI_CONTINUE(int, g_ref_cuc, actor, flag);
	}
	if (!g_cuc_diag) {
		if (g_compskip_cycle && flag == 0)
			g_cs_ph_calls[g_compskip_now]++;
		if (g_compskip_now && flag == 0) {
			if (g_cuc_pf_on && !looked)
				cuc_prefetch(actor);
			if (g_cucpf_cycle)
				g_cucpf_ph_calls[g_cuc_pf_on & 1]++;
			if (g_cuc_cycle)
				g_cuc_ph_calls[g_cuc_phase]++;
			if (g_cucskel_cycle)
				g_cucskel_ph_calls[g_cucskel_now]++;
			g_cuc_last_quiet = 0;
			int noop = cuc_is_noop(actor);
			if (place >= 0)
				g_cf_rest[place] = noop && g_cuc_last_quiet ? actor : NULL;
			if (noop) {
				g_cuc_skipped++;
				if (g_compskip_cycle)
					g_cs_ph_skipped[1]++;
				if (g_cucpf_cycle)
					g_cucpf_ph_skipped[g_cuc_pf_on & 1]++;
				if (g_cuc_cycle)
					g_cuc_ph_skipped[g_cuc_phase]++;
				if (g_cucskel_cycle)
					g_cucskel_ph_skipped[g_cucskel_now]++;
				return 0;
			}
		}
		return TAI_CONTINUE(int, g_ref_cuc, actor, flag); /* integers only: no float promotion */
	}

	int reasons = cuc_reasons(actor);
	if (g_compskip_now && flag == 0 && reasons == 0 && cuc_is_noop(actor)) { /* same rule, moved actors included */
		g_cuc_skipped++;
		return 0;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int r = TAI_CONTINUE(int, g_ref_cuc, actor, flag);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	CucStats *s = cuc_stats_for(*(void ***)actor);
	if (s) {
		if (!s->cls_name) {
			const unsigned char *cls = *(const unsigned char *const *)((unsigned char *)actor + OBJ_CLASS_OFFSET);
			if (plausible_object(cls))
				s->cls_name = *(const SceUInt32 *)(cls + OBJ_NAME_OFFSET);
		}
		s->calls++;
		s->us += us;
		if (us > s->max_us)
			s->max_us = us;
		SceInt32 num = ((TArray *)((unsigned char *)actor + ACTOR_COMPONENTS))->num;
		if (num > 0)
			s->comps += (SceUInt32)num;
		s->r_uci += (reasons & CUC_R_UCI) != 0;
		s->r_unattached += (reasons & CUC_R_UNATTACHED) != 0;
		s->r_dirty += (reasons & CUC_R_DIRTY) != 0;
		s->r_finish += (reasons & CUC_R_FINISH) != 0;
	}
	return r;
}

/* in front of hook_cuc: a quiet actor that comes in its order in the pass */
static int hook_cuc_front(void *actor, int flag) {
	unsigned char *lv = g_cuc_level;
	if (g_cf_now && lv && flag == 0 && actor && g_compskip_now) {
		const unsigned char *world = *(unsigned char *const *)(g_seg1 + GWORLD_OFFSET);
		if (!world || *(const int *)(world + WORLD_IN_PASS) != 1)
			return hook_cuc(actor, flag);   /* not the pass: the level may be gone (sess158) */
		const TArray *arr = (const TArray *)(lv + LEVEL_TICK_ACTORS);
		void *const *data = (void *const *)arr->data;
		int j = g_cuc_idx + 1, n = arr->num;
		if (data) {
			while (j < n && !data[j])
				j++;
			if (j < n && data[j] == actor && cf_rests(j, actor)) {
				g_cuc_idx = j;
				g_cuc_miss_run = 0;
				g_cuc_calls++;
				g_cuc_rested++;
				g_cuc_skipped++;
				g_cf_hits++;
				return 0;
			}
		}
	}
	return hook_cuc(actor, flag);
}
/* ---- UI display (Scaleform GFx, seg0 0x95ABBE): walks a sprite's children and calls each one's
 * Display (vt +0x78), so it nests; the outermost call covers a whole movie. Always timed. With
 * switch file "hudtest" the modes cycle every HUD_CYCLE_US, only with a known player:
 * 0 normal, 1 nothing drawn, 2 drawn every other frame. One fight then compares all three. */
#define HUD_DISPLAY_OFFSET 0x95ABBE
#define HUD_CYCLE_US       15000000u
static const unsigned char hud_sig[16] = {
	0x2D,0xE9,0xF0,0x4F,0x8F,0xB0,0x46,0xF6,0x64,0x12,0xC8,0xF2,0xD2,0x12,0x12,0x68,
};
static const unsigned char hud_mask[16] = {
	0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF,
};
static SceUID g_hook_hud = -1, g_fd_hud = -1;
static tai_hook_ref_t g_ref_hud;
static int g_hudtest, g_hud_depth;
static SceUID g_main_tid;
static SceUInt32 g_hud_top_calls, g_hud_calls, g_hud_skipped;
static SceUInt64 g_hud_us;

static int hud_mode(void) {
	return (int)(((SceUInt32)sceKernelGetProcessTimeWide() / HUD_CYCLE_US) % 3);
}

static int hp_walk(void *children, void *context); /* the "hudprof" version, further down */

static int hook_hud(void *children, void *context) {
	g_hud_calls++;
	if (g_hudprof)
		return hp_walk(children, context);
	if (g_hud_depth > 0 || sceKernelGetThreadId() != g_main_tid)
		return TAI_CONTINUE(int, g_ref_hud, children, context); /* integers only */

	g_hud_top_calls++;
	if (g_hudtest && g_player_pawn) {
		int mode = hud_mode();
		if (mode == 1 || (mode == 2 && (g_frame & 1))) {
			g_hud_skipped++;
			return 0;
		}
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	g_hud_depth++;
	int r = TAI_CONTINUE(int, g_ref_hud, children, context);
	g_hud_depth--;
	g_hud_us += sceKernelGetProcessTimeWide() - t0;
	return r;
}

/* ---- resolution test (switch file "restest"): the live ScreenPercentage cycles with hud_mode()
 * while a player is known: 100, 75, 50. It is left alone unless it reads 100 the first time,
 * which also guards against a wrong address. Back to 100 without a player, so menus are normal. */
#define SCREEN_PCT_OFFSET 0xD7EAC   /* seg1 */
static int g_restest;               /* 0 off, 1 waiting for the check, 2 running, -1 check failed */

static void restest_frame(void) {
	static const float pct[3] = { 100.0f, 75.0f, 75.0f };
	volatile float *sp = (volatile float *)(g_seg1 + SCREEN_PCT_OFFSET);
	if (TESTS && g_restest == 1) {
		g_restest = *sp == 100.0f ? 2 : -1;
		log_line("restest start, ScreenPercentage bits", *(volatile SceUInt32 *)sp);
	}
	if (g_restest == 2)
		*sp = g_player_pawn ? pct[hud_mode()] : 100.0f;
}

/* ---- raycast profile (switch file "rayprof"): the top collision query entry reached from the
 * tree test 0x81774290 is seg0 0x72877C. Main thread calls are grouped by caller chain: the return
 * address plus the next code addresses found on the stack. Totals go to rays.csv every 5 s. */
#define RAY_OFFSET  0x72877C
#define RAY_CHAINS  48
#define RAY_DEPTH   6
#define RAY_SCAN    96          /* stack words searched for return addresses */
typedef struct {
	SceUInt32 chain[RAY_DEPTH];
	SceUInt32 calls;
	SceUInt64 us;
} RayChain;
static const unsigned char ray_sig[6] = { 0x2D,0xE9,0xF0,0x4F,0x89,0xB0 };
static SceUID g_hook_ray = -1, g_fd_rays = -1;
static tai_hook_ref_t g_ref_ray;
static RayChain g_ray_chains[RAY_CHAINS];
static SceUInt32 g_ray_other, g_ray_overflow;

typedef int (*RayFn)(int, int, int, int, float, float, float, float, int, int, int, int, int, int, int, int);

static int hook_ray(int r0, int r1, int r2, int r3, float s0, float s1, float s2, float s3,
                    int st0, int st1, int st2, int st3, int st4, int st5, int st6, int st7) {
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_ray;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	RayFn fn = (RayFn)(nx ? nx->func : cur->old);
	if (sceKernelGetThreadId() != g_main_tid) {
		g_ray_other++;
		return fn(r0, r1, r2, r3, s0, s1, s2, s3, st0, st1, st2, st3, st4, st5, st6, st7);
	}
	SceUInt32 ch[RAY_DEPTH];
	sceClibMemset(ch, 0, sizeof(ch));
	ch[0] = (SceUInt32)__builtin_return_address(0);
	SceUInt32 lo = (SceUInt32)g_seg0, hi = lo + CODE_LIMIT;
	/* the wrapper's own frame holds the stack arguments; older frames start after them */
	SceUInt32 *sp = (SceUInt32 *)__builtin_frame_address(0);
	int n = 1;
	for (int i = 0; i < RAY_SCAN && n < RAY_DEPTH; i++) {
		SceUInt32 v = sp[i];
		if ((v & 1) && v >= lo && v < hi && v != ch[n - 1] && v != ch[0])
			ch[n++] = v;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int r = fn(r0, r1, r2, r3, s0, s1, s2, s3, st0, st1, st2, st3, st4, st5, st6, st7);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	RayChain *slot = NULL;
	for (int i = 0; i < RAY_CHAINS; i++) {
		RayChain *c = &g_ray_chains[i];
		if (!c->calls) {
			sceClibMemcpy(c->chain, ch, sizeof(ch));
			slot = c;
			break;
		}
		if (sceClibMemcmp(c->chain, ch, sizeof(ch)) == 0) {
			slot = c;
			break;
		}
	}
	if (slot) {
		slot->calls++;
		slot->us += us;
	} else {
		g_ray_overflow++;
	}
	return r;
}

/* ---- hitch log (switch file "hitchlog"): FName string lookups (0x8104A208) dominate the 125 ms
 * group 0 hitches. Keeps the first and last lookups of each group 0 call with their callers, and
 * writes them to hitches.txt when the call took over HITCH_US. */
#define FNAME_OFFSET   0x04A208
#define HITCH_US       80000u
#define HITCH_NAMES    16
#define HITCH_CHARS    48
#define HITCH_RECS     64
typedef struct {
	SceUInt32 lr;
	char text[HITCH_CHARS];
} HitchName;
typedef struct {
	SceUInt32 t, us, lookups;
	HitchName names[HITCH_NAMES * 2];
} HitchRec;
static int g_hitchlog;
static SceUID g_hook_fname = -1, g_fd_hitch = -1;
static tai_hook_ref_t g_ref_fname;
static volatile SceUInt32 g_fname_n;
static HitchName g_fname_ring[HITCH_NAMES * 2];
static HitchRec g_hitches[HITCH_RECS];
static volatile SceUInt32 g_hitch_head;
static SceUInt32 g_hitch_tail;

static int hook_fname(void *self, const short *text, int number, int find_type, int split) {
	SceUInt32 n = g_fname_n++;
	HitchName *h = &g_fname_ring[n < HITCH_NAMES ? n : HITCH_NAMES + (n % HITCH_NAMES)];
	h->lr = (SceUInt32)__builtin_return_address(0);
	int i = 0;
	if (text)
		for (; i < HITCH_CHARS - 1 && text[i]; i++)
			h->text[i] = (text[i] > 31 && text[i] < 127) ? (char)text[i] : '?';
	h->text[i] = 0;
	return TAI_CONTINUE(int, g_ref_fname, self, text, number, find_type, split);
}

static void hitch_record(SceUInt64 t, SceUInt32 us) {
	SceUInt32 head = g_hitch_head;
	if (head - g_hitch_tail >= HITCH_RECS)
		return;
	HitchRec *r = &g_hitches[head % HITCH_RECS];
	r->t = (SceUInt32)t;
	r->us = us;
	r->lookups = g_fname_n;
	sceClibMemcpy(r->names, g_fname_ring, sizeof(r->names));
	__atomic_store_n(&g_hitch_head, head + 1, __ATOMIC_RELEASE);
}

/* ---- anatomy run (switch file "anatomy"): what the main thread's script time goes to ----
 * 1. UnrealScript functions. Every script function body runs through UObject::ProcessInternal
 *    (seg0 0xADFB2: r0 object, r1 FFrame, r2 result; FFrame::Node at +0x10 is the UFunction), whether
 *    it was called from native code or from script. The hook only keeps a stack of the functions
 *    that are running (no timers: sceKernelGetProcessTimeWide costs 0.7 us a call, and there are
 *    thousands of script calls per frame). A high-priority thread looks at that stack every
 *    millisecond: "self" = the function on top (its bytecode and the natives it calls), "incl" = every
 *    function on the stack. script.csv gets the counts every 5 s, with names.
 * 2. Names from strings. FName::Init (seg0 0x04A208) walks a 4096-bucket hash table of about 100,000
 *    names and unpacks every candidate before comparing (0x81045A40 -> 0x81009664), about 50-70 us a
 *    lookup. Counted and timed here, together with what a cache in front of it would do: hits, and
 *    mismatches against the real result (must stay 0 for the cache to be safe).
 * Name strings are packed: a byte of 0x80 or more stands for a two-letter entry of the table at
 * seg1 +0x11058 (127 char pointers). */
#define PI_OFFSET       0xADFB2
#define FRAME_NODE      0x10
#define NAME_DICT_SEG1  0x11058
#define SCRIPT_SLOTS    4096        /* power of 2 */
#define SCRIPT_DEPTH    128
#define FNC_SLOTS       2048        /* power of 2 */
#define FNC_CHARS       40
typedef struct {
	void *node;                     /* UFunction; NULL = free slot */
	SceUInt32 name, cls;            /* FName index of the function and of the first object's class */
	SceUInt32 calls, self, incl;    /* since the last write */
	SceUInt32 last_sample;          /* sample that last counted it as inclusive */
	SceUInt32 written;              /* its name row is in the file */
} ScriptFn;
typedef struct {
	SceUInt32 hash;
	SceUInt16 len, split;
	int number, out_index, out_number;
	short text[FNC_CHARS];
} FnCache;
static int g_anatomy;
static ScriptFn g_script[SCRIPT_SLOTS];
static ScriptFn *volatile g_sstack[SCRIPT_DEPTH];
static volatile int g_sdepth;
static SceUInt32 g_script_lost, g_samp_total, g_samp_script;
static FnCache g_fnc[FNC_SLOTS];
static SceUInt32 g_fn_calls, g_fn_us, g_fn_max, g_fn_hits, g_fn_hit_us, g_fn_mismatch, g_fn_stored;
static SceUID g_hook_pi = -1, g_fd_script = -1, g_scan = -1;
static tai_hook_ref_t g_ref_pi;

static int plausible_object(const void *p) {
	return (SceUInt32)p >= (SceUInt32)g_seg1 && (SceUInt32)p < 0x90000000u && !((SceUInt32)p & 3);
}

static int hook_pi(void *obj, unsigned char *stack, void *result) {
	if (sceKernelGetThreadId() != g_main_tid || !stack)
		return TAI_CONTINUE(int, g_ref_pi, obj, stack, result);
	unsigned char *node = *(unsigned char **)(stack + FRAME_NODE);
	int d = g_sdepth;
	ScriptFn *fn = NULL;
	if (plausible_object(node) && d < SCRIPT_DEPTH) {
		SceUInt32 name = *(SceUInt32 *)(node + OBJ_NAME_OFFSET);
		SceUInt32 h = (((SceUInt32)node >> 3) * 2654435761u) >> 20;
		for (int probe = 0; probe < 8; probe++) {
			ScriptFn *e = &g_script[(h + probe) & (SCRIPT_SLOTS - 1)];
			if (e->node == node) {
				if (e->name != name) { /* the object was freed and its address reused */
					e->name = name;
					e->cls = 0;
					e->written = 0;
				}
				fn = e;
				break;
			}
			if (!e->node) {
				e->name = name;
				e->node = node;
				fn = e;
				break;
			}
		}
		if (fn && !fn->cls && plausible_object(obj)) {
			unsigned char *cls = *(unsigned char **)((unsigned char *)obj + OBJ_CLASS_OFFSET);
			if (plausible_object(cls))
				fn->cls = *(SceUInt32 *)(cls + OBJ_NAME_OFFSET);
		}
	}
	if (!fn) {
		g_script_lost++;
		return TAI_CONTINUE(int, g_ref_pi, obj, stack, result);
	}
	fn->calls++;
	g_sstack[d] = fn;
	g_sdepth = d + 1;
	int r = TAI_CONTINUE(int, g_ref_pi, obj, stack, result);
	g_sdepth = d;
	return r;
}

/* runs above every game thread's priority, a few microseconds every millisecond */
static int script_sampler(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (g_running) {
		sceKernelDelayThread(1000);
		SceUInt32 id = ++g_samp_total;
		int d = g_sdepth;
		if (d <= 0 || d > SCRIPT_DEPTH)
			continue;
		g_samp_script++;
		for (int i = 0; i < d; i++) {
			ScriptFn *f = g_sstack[i];
			if (!f)
				continue;
			if (i == d - 1)
				f->self++;
			if (f->last_sample != id) {
				f->last_sample = id;
				f->incl++;
			}
		}
	}
	return 0;
}

static int hook_fname_anat(int *self, const short *text, int number, int find_type, int split) {
	if (!self || !text || sceKernelGetThreadId() != g_main_tid)
		return TAI_CONTINUE(int, g_ref_fname, self, text, number, find_type, split);
	SceUInt32 h = 2166136261u;
	int len = 0;
	for (; len < FNC_CHARS && text[len]; len++)
		h = (h ^ (SceUInt16)text[len]) * 16777619u;
	int fits = text[len] == 0;
	h = (h ^ (SceUInt32)number) * 16777619u;
	h = (h ^ (SceUInt32)split) * 16777619u;
	FnCache *e = &g_fnc[h & (FNC_SLOTS - 1)];
	int hit = fits && e->hash == h && e->len == len && e->number == number && e->split == split &&
	          sceClibMemcmp(e->text, text, (SceSize)len * 2) == 0;

	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int r = TAI_CONTINUE(int, g_ref_fname, self, text, number, find_type, split);
	SceUInt32 dt = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	g_fn_calls++;
	g_fn_us += dt;
	if (dt > g_fn_max)
		g_fn_max = dt;
	if (hit) {
		g_fn_hits++;
		g_fn_hit_us += dt;
		if (self[0] != e->out_index || self[1] != e->out_number)
			g_fn_mismatch++;
	} else if (fits && self[0] != 0) { /* a found or added name never changes; "not found" can */
		e->hash = h;
		e->len = (SceUInt16)len;
		e->split = (SceUInt16)split;
		e->number = number;
		e->out_index = self[0];
		e->out_number = self[1];
		sceClibMemcpy(e->text, text, (SceSize)len * 2);
		g_fn_stored++;
	}
	return r;
}

/* a name as text: wide entries as they are, packed ones through the two-letter table */
static void out_name(Out *o, SceUInt32 index) {
	TArray *names = (TArray *)(g_seg1 + NAMES_SEG1);
	const unsigned char *entry = NULL;
	if (names->data && index < (SceUInt32)names->num)
		entry = ((const unsigned char *const *)names->data)[index];
	if (!entry) {
		out_ch(o, '?');
		return;
	}
	if (*(const SceUInt32 *)entry & 1) {
		const short *w = (const short *)(entry + 8);
		for (int i = 0; i < 64 && w[i]; i++)
			out_ch(o, (w[i] > 32 && w[i] < 127 && w[i] != ',') ? (char)w[i] : '?');
		return;
	}
	const char *const *dict = (const char *const *)(g_seg1 + NAME_DICT_SEG1);
	const unsigned char *p = entry + 8;
	for (int i = 0; i < 64 && p[i]; i++) {
		unsigned char c = p[i];
		if (c & 0x80) {
			const char *d = (c & 0x7F) < 127 ? dict[c & 0x7F] : NULL;
			if ((SceUInt32)d >= (SceUInt32)g_seg0 && (SceUInt32)d < 0x90000000u) {
				out_ch(o, d[0]);
				if (d[1])
					out_ch(o, d[1]);
			} else {
				out_ch(o, '?');
			}
		} else {
			out_ch(o, (c > 32 && c < 127 && c != ',') ? (char)c : '?');
		}
	}
}

/* every 5 s: one "win" row, a "names" row, an "fn" row for each function not named yet, and an
 * "s" row for each function that ran or was sampled. The counters restart; the few counts that
 * arrive between reading and clearing are lost. */
static void write_script(void) {
	static char buf[8192];
	static SceUInt32 p_frame, p_total, p_script;
	if (g_fd_script < 0)
		return;
	Out o = { buf, 0, sizeof(buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	SceUInt32 frame = g_frame, total = g_samp_total, script = g_samp_script;
	out_str(&o, "win,"); out_u64(&o, now);
	out_ch(&o, ','); out_u64(&o, frame - p_frame);
	out_ch(&o, ','); out_u64(&o, total - p_total);
	out_ch(&o, ','); out_u64(&o, script - p_script);
	out_ch(&o, ','); out_u64(&o, g_script_lost);
	out_ch(&o, '\n');
	p_frame = frame; p_total = total; p_script = script;

	out_str(&o, "names,"); out_u64(&o, now);
	out_ch(&o, ','); out_u64(&o, g_fn_calls);
	out_ch(&o, ','); out_u64(&o, g_fn_us);
	out_ch(&o, ','); out_u64(&o, g_fn_max);
	out_ch(&o, ','); out_u64(&o, g_fn_hits);
	out_ch(&o, ','); out_u64(&o, g_fn_hit_us);
	out_ch(&o, ','); out_u64(&o, g_fn_mismatch);
	out_ch(&o, ','); out_u64(&o, g_fn_stored);
	out_ch(&o, '\n');
	g_fn_calls = g_fn_us = g_fn_max = g_fn_hits = g_fn_hit_us = g_fn_stored = 0; /* mismatches add up */

	for (int i = 0; i < SCRIPT_SLOTS; i++) {
		ScriptFn *e = &g_script[i];
		if (!e->node || !(e->calls | e->self | e->incl))
			continue;
		if (o.cap - o.len < 256) {
			sceIoWrite(g_fd_script, buf, o.len);
			o.len = 0;
		}
		if (!e->written) {
			e->written = 1;
			out_str(&o, "fn,"); out_hex(&o, (SceUInt32)e->node);
			out_ch(&o, ','); out_name(&o, e->cls);
			out_ch(&o, ','); out_name(&o, e->name);
			out_ch(&o, '\n');
		}
		SceUInt32 calls = e->calls, self = e->self, incl = e->incl;
		e->calls = e->self = e->incl = 0;
		out_str(&o, "s,"); out_u64(&o, now);
		out_ch(&o, ','); out_hex(&o, (SceUInt32)e->node);
		out_ch(&o, ','); out_u64(&o, calls);
		out_ch(&o, ','); out_u64(&o, self);
		out_ch(&o, ','); out_u64(&o, incl);
		out_ch(&o, '\n');
	}
	sceIoWrite(g_fd_script, buf, o.len);
}

/* ---- HUD breakdown and two cheap cuts (switch files "hudprof" and "hudcycle") ----
 * The HUD is Scaleform GFx, driven by UE3's FGFxEngine (global pointer GGFxEngine at seg1 +0x24964).
 * All of this runs on the main thread, after the world tick (work/decomp/gfxdisplay.c, gfxrender.c):
 *   FGFxEngine::Tick(this, float DeltaTime)     seg0 0x49518E, from the GFx interaction's tick inside
 *       UGameViewportClient::Tick. For every movie: pUMovie->vt[0x168](DeltaTime), then
 *       pView->Advance(now - LastTime, 2), then pUMovie->vt[0x13C](dt). LastTime is only set here, so a
 *       tick that is left out is made up by the next one (up to 2 extra timeline frames per call).
 *   FGFxEngine::RenderTextures(this)            seg0 0x49E81C: for every movie with a render texture,
 *       a "begin" render command, pView->Display(), an "end" command.
 *   FGFxEngine::RenderUI(...)                   seg0 0x49E138: the movies on screen, per priority group.
 *   GFxMovieRoot::Advance(this, float, uint)    seg0 0x8CB146 (vt +0x98)
 *   GFxMovieRoot::Display(this)                 seg0 0x8CDA7E (vt +0x9C): every level's sprite->Display()
 *   sprite Display 0x8DDCA0 -> display list walk 0x95ABBE(sprite + 0xC0, context), which nests.
 * FGFxEngine: OpenMovies TArray +0x10, one TArray per priority group at +0x50 + 12 * i (i < 4),
 *   TextureMovies +0x98, renderer +0xA4. FGFxMovie: pView +0x34, LastTime (double) +0x38, +0x40 playing,
 *   +0x44 visible, +0x48 update, +0x58 timing mode, pUMovie +0x5C (a UObject), render texture +0x60.
 * A sprite (GFx character): depth +0x14, colour transform +0x24 (8 floats), matrix +0x44 (6 floats:
 *   sx shx tx / shy sy ty, in twips), clip depth +0x74, flags +0x76, display list +0xC0 {data, count}.
 *
 * "hudprof": time per movie (Advance, Display) and per sprite down to a nesting depth (file content,
 *   one digit, default 3), with each sprite's parent, raw words +0x0C..+0x78 and, where it can be
 *   read, its instance name (name handle: a pointer in the sprite to {refcount, sprite, name node},
 *   name node -> text). Output hudprof.csv, report tools/bl2hud.ps1.
 * "hudcycle": 15 s phases while the game is live (player ticking, world clock running):
 *   0 normal; 1 FGFxEngine::Tick only every 2nd frame (time carried over);
 *   2 movies with a render texture redrawn only every 4th frame (the texture keeps its picture);
 *   3 both. */
#define GFX_TICK_OFFSET     0x49518E
#define GFX_RTEX_OFFSET     0x49E81C
#define GFX_ADVANCE_OFFSET  0x8CB146
#define GFX_DISPLAY_OFFSET  0x8CDA7E
#define GFX_SPRITE_DL       0xC0
#define GFX_ENG_OPEN        0x10
#define GFX_ENG_GROUPS      0x50
#define GFX_ENG_TEXTURE     0x98
#define GFX_MOVIE_VIEW      0x34
#define GFX_MOVIE_UMOVIE    0x5C
#define GFX_MOVIE_RT        0x60
#define HP_SPRITES          1024        /* power of 2 */
#define HP_MOVIES           16
#define HP_CENSUS           40
#define HP_WORDS            28          /* sprite words kept for the report: +0x0C .. +0x78 */
#define HP_WORDS_FROM       0x0C
#define HP_NAME             24
#define HP_SCAN_FROM        0x60        /* where a sprite may keep its name handle */
#define HP_SCAN_TO          0x1E0
#define MEM_RANGES          8

typedef struct {
	void *dl;                   /* the sprite's display list (sprite + 0xC0); NULL = free slot */
	void *view;                 /* movie that was being displayed */
	SceUInt16 parent;           /* slot + 1 of the walk it was called from; 0 = a movie's root */
	SceUInt8 depth, info;       /* info: 0 not read yet, 1 read, 2 written to the file */
	SceUInt32 calls, us, deep;  /* since the last write; deep = untimed walks below it */
	SceUInt32 children;
	SceUInt16 name_off;
	char name[HP_NAME];
	SceUInt32 words[HP_WORDS];
} HpSprite;
typedef struct {
	void *view;
	SceUInt32 adv_calls, adv_us, disp_calls, disp_us, walks, catchup;
} HpMovie;
typedef struct {
	char list;                  /* O open, 0-3 priority group, T texture */
	unsigned char index;
	void *movie, *view, *umovie, *rt;
	SceUInt32 cls_name, obj_name, obj_num, f40, f44, f48, f58;
} HpCensus;
typedef void (*GfxTickFn)(void *engine, float dt);
typedef float (*GfxAdvFn)(void *view, float dt, unsigned catchup);

static int g_hp_maxdepth = 3;
static HpSprite g_hp_sp[HP_SPRITES];
static HpSprite *g_hp_cur;              /* walk that is running (nearest timed one) */
static void *g_hp_cur_view;             /* movie whose Display is running */
static SceUInt32 g_hp_used, g_hp_lost, g_hp_wipes;
static volatile int g_hp_wipe_req;
static HpMovie g_hp_mv[HP_MOVIES];
static HpCensus g_hp_cs[HP_CENSUS];
static volatile SceUInt32 g_hp_cs_n, g_hp_cs_seq;   /* seq is odd while the list is being rewritten */
static SceUInt32 g_hp_cs_sig, g_rtex_sig;
static float g_hp_prev_time, g_gfx_dt_owed;
static SceUID g_hook_gtick = -1, g_hook_rtex = -1, g_hook_adv = -1, g_hook_disp = -1, g_fd_hp = -1;
static tai_hook_ref_t g_ref_gtick, g_ref_rtex, g_ref_adv, g_ref_disp;
static struct { SceUInt32 lo, hi; } g_mem_ok[MEM_RANGES];
static int g_mem_n, g_mem_probe;

/* the next link of a hook chain as a typed pointer (float arguments, see call_original) */
#define CHAIN_FN(type, ref) __extension__ ({                                      \
	struct _tai_hook_user *c_ = (struct _tai_hook_user *)(ref);                   \
	struct _tai_hook_user *n_ = (struct _tai_hook_user *)c_->next;                \
	(type)(n_ ? n_->func : c_->old); })

/* start of every engine tick: never inside a walk here */
static void hp_frame_begin(SceUInt64 t0) {
	if (!g_hudprof && !g_hudcycle)
		return;
	SceUInt32 t = (SceUInt32)t0;
	g_hp_phase = g_hudcycle ? (int)((t / HP_CYCLE_US) % HP_PHASES) : 0;
	/* g_hp_live is the frame before's: enough to keep menus, pauses and loading out of the totals */
	g_hp_count = g_hp_live && (t % HP_CYCLE_US) >= HP_SETTLE_US;
	if (g_hp_count)
		g_hp_ph[g_hp_phase].frames++;
	g_hud_depth = 0;
	g_hp_cur = NULL;
	g_hp_cur_view = NULL;
	if ((g_frame & 63) == 0)
		g_mem_n = 0; /* blocks can be freed: ask the kernel again now and then */
	if (g_hp_wipe_req) {
		sceClibMemset(g_hp_sp, 0, sizeof(g_hp_sp));
		g_hp_used = 0;
		g_hp_wipes++;
		g_hp_wipe_req = 0;
	}
}

/* May n bytes at p be read? Only addresses the kernel says are inside a mapped block. */
static int mem_readable(SceUInt32 p, SceUInt32 n) {
	static int next;
	if (!g_mem_probe || p < 0x81000000u || p >= 0xC0000000u)
		return 0;
	for (int i = 0; i < g_mem_n; i++)
		if (p >= g_mem_ok[i].lo && p + n <= g_mem_ok[i].hi)
			return 1;
	SceKernelMemBlockInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	if (sceKernelGetMemBlockInfoByRange((void *)p, n, &info) < 0 || !info.mappedBase)
		return 0;
	SceUInt32 lo = (SceUInt32)info.mappedBase, hi = lo + info.mappedSize;
	if (p < lo || p + n > hi)
		return 0;
	int slot = g_mem_n < MEM_RANGES ? g_mem_n++ : (next++ & (MEM_RANGES - 1));
	g_mem_ok[slot].lo = lo;
	g_mem_ok[slot].hi = hi;
	return 1;
}

/* a sprite's instance name through its name handle, if the layout is the expected one */
static void hp_name(const unsigned char *sprite, char *out, SceUInt16 *where) {
	out[0] = 0;
	*where = 0;
	if (!g_mem_probe)
		return;
	for (SceUInt32 off = HP_SCAN_FROM; off < HP_SCAN_TO; off += 4) {
		if (off >= GFX_SPRITE_DL && off < GFX_SPRITE_DL + 0x10)
			continue;
		SceUInt32 h = *(const SceUInt32 *)(sprite + off);
		if ((h & 3) || !mem_readable(h, 20))
			continue;
		const SceUInt32 *hw = (const SceUInt32 *)h;
		for (int k = 1; k <= 2; k++) {
			if (hw[k] != (SceUInt32)sprite)
				continue;
			SceUInt32 node = hw[k + 1];
			if ((node & 3) || !mem_readable(node, 8))
				continue;
			SceUInt32 str = *(const SceUInt32 *)node;
			if (!mem_readable(str, HP_NAME))
				continue;
			const unsigned char *c = (const unsigned char *)str;
			int i = 0;
			for (; i < HP_NAME - 1 && c[i]; i++) {
				if (c[i] < 0x21 || c[i] > 0x7E || c[i] == ',') {
					i = -1;
					break;
				}
				out[i] = (char)c[i];
			}
			if (i > 0 && !c[i]) {
				out[i] = 0;
				*where = (SceUInt16)off;
				return;
			}
			out[0] = 0;
		}
	}
}

static void hp_capture(HpSprite *e) {
	const unsigned char *sprite = (const unsigned char *)e->dl - GFX_SPRITE_DL;
	e->children = ((const SceUInt32 *)e->dl)[1];
	for (int i = 0; i < HP_WORDS; i++)
		e->words[i] = *(const SceUInt32 *)(sprite + HP_WORDS_FROM + 4 * i);
	hp_name(sprite, e->name, &e->name_off);
	e->info = 1;
}

static HpSprite *hp_sprite(void *dl, int depth, HpSprite *above) {
	SceUInt32 h = (((SceUInt32)dl >> 3) * 2654435761u) >> 22;
	SceUInt16 parent = above ? (SceUInt16)(above - g_hp_sp + 1) : 0;
	for (int probe = 0; probe < 8; probe++) {
		HpSprite *e = &g_hp_sp[(h + probe) & (HP_SPRITES - 1)];
		if (e->dl == dl) {
			if (e->parent != parent || e->depth != depth || e->view != g_hp_cur_view) {
				e->parent = parent; /* the address was reused, or the sprite moved in the tree */
				e->depth = (SceUInt8)depth;
				e->view = g_hp_cur_view;
				e->info = 0;
			}
			if (!e->info)
				hp_capture(e);
			return e;
		}
		if (!e->dl) {
			e->parent = parent;
			e->depth = (SceUInt8)depth;
			e->view = g_hp_cur_view;
			e->calls = e->us = e->deep = 0;
			e->info = 0;
			e->dl = dl;
			g_hp_used++;
			hp_capture(e);
			return e;
		}
	}
	g_hp_lost++;
	return NULL;
}

static HpMovie *hp_movie(void *view) {
	if (!view)
		return NULL;
	for (int i = 0; i < HP_MOVIES; i++) {
		if (g_hp_mv[i].view == view)
			return &g_hp_mv[i];
		if (!g_hp_mv[i].view) {
			g_hp_mv[i].view = view;
			return &g_hp_mv[i];
		}
	}
	return NULL;
}

/* the display list walk with "hudprof": every walk down to g_hp_maxdepth is timed per sprite */
static int hp_walk(void *children, void *context) {
	if (sceKernelGetThreadId() != g_main_tid)
		return TAI_CONTINUE(int, g_ref_hud, children, context);
	int depth = g_hud_depth;
	HpSprite *above = g_hp_cur, *s = NULL;
	int timed = depth <= g_hp_maxdepth;
	if (depth == 0)
		g_hud_top_calls++;
	if (timed)
		s = hp_sprite(children, depth, above);
	else if (above)
		above->deep++;
	SceUInt64 t0 = timed ? sceKernelGetProcessTimeWide() : 0;
	if (s)
		g_hp_cur = s;
	g_hud_depth = depth + 1;
	int r = TAI_CONTINUE(int, g_ref_hud, children, context);
	g_hud_depth = depth;
	g_hp_cur = above;
	if (timed) {
		SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
		if (depth == 0) {
			g_hud_us += us;
			if (g_hp_count)
				g_hp_ph[g_hp_phase].walk_us += us;
			HpMovie *m = hp_movie(g_hp_cur_view);
			if (m)
				m->walks++;
		}
		if (s) {
			s->calls++;
			s->us += us;
		}
	}
	return r;
}

static int hp_array(const unsigned char *eng, SceUInt32 off, void ***data) {
	const TArray *a = (const TArray *)(eng + off);
	if (!plausible_object(a->data) || a->num <= 0 || a->num > 32)
		return 0;
	*data = (void **)a->data;
	return a->num;
}

/* which movies exist, in which of the engine's lists: rewritten when a list changes */
static void hp_census(const unsigned char *eng) {
	static const SceUInt32 offs[6] = { GFX_ENG_OPEN, GFX_ENG_GROUPS, GFX_ENG_GROUPS + 12,
	                                   GFX_ENG_GROUPS + 24, GFX_ENG_GROUPS + 36, GFX_ENG_TEXTURE };
	static const char ids[6] = { 'O', '0', '1', '2', '3', 'T' };
	SceUInt32 sig = 2166136261u;
	for (int l = 0; l < 6; l++) {
		void **d = NULL;
		int n = hp_array(eng, offs[l], &d);
		sig = (sig ^ (SceUInt32)n) * 16777619u;
		for (int i = 0; i < n; i++)
			sig = (sig ^ (SceUInt32)d[i]) * 16777619u;
	}
	if (sig == g_hp_cs_sig)
		return;
	g_hp_cs_sig = sig;
	SceUInt32 seq = g_hp_cs_seq + 1;
	g_hp_cs_seq = seq;
	SceUInt32 k = 0;
	for (int l = 0; l < 6; l++) {
		void **d = NULL;
		int n = hp_array(eng, offs[l], &d);
		for (int i = 0; i < n && k < HP_CENSUS; i++) {
			const unsigned char *m = (const unsigned char *)d[i];
			if (!plausible_object(m))
				continue;
			HpCensus *c = &g_hp_cs[k++];
			sceClibMemset(c, 0, sizeof(*c));
			c->list = ids[l];
			c->index = (unsigned char)i;
			c->movie = (void *)m;
			c->view = *(void *const *)(m + GFX_MOVIE_VIEW);
			c->umovie = *(void *const *)(m + GFX_MOVIE_UMOVIE);
			c->rt = *(void *const *)(m + GFX_MOVIE_RT);
			c->f40 = *(const SceUInt32 *)(m + 0x40);
			c->f44 = *(const SceUInt32 *)(m + 0x44);
			c->f48 = *(const SceUInt32 *)(m + 0x48);
			c->f58 = *(const SceUInt32 *)(m + 0x58);
			const unsigned char *u = (const unsigned char *)c->umovie;
			if (plausible_object(u)) {
				c->obj_name = *(const SceUInt32 *)(u + OBJ_NAME_OFFSET);
				c->obj_num = *(const SceUInt32 *)(u + OBJ_NAME_OFFSET + 4);
				const unsigned char *cls = *(const unsigned char *const *)(u + OBJ_CLASS_OFFSET);
				if (plausible_object(cls))
					c->cls_name = *(const SceUInt32 *)(cls + OBJ_NAME_OFFSET);
			}
		}
	}
	g_hp_cs_n = k;
	g_hp_cs_seq = seq + 1;
}

/* The cuts apply with "hudlite" always, with "hudcycle" in their phases, and only while the game is
 * live. Fixed 2026-11-12: "live" was only refreshed by the group 0 hook, and which update to leave out
 * was decided by the world's frame counter. While a menu pauses the game the world tick does not run:
 * the flag stayed set, the counter stood still, and with the counter on an odd frame EVERY update of
 * the HUD was left out for the whole pause (seen in the log: 54, 268 and 192 left out in three pauses
 * of 54, 269 and 191 frames), so the inventory and pause menus never showed their UI. Now the world
 * tick must have run within the last 200 ms (as for the flips), and each hook counts its own calls,
 * so two updates in a row can never be left out. */
static SceUInt32 g_gfx_tick_n, g_rtex_n, g_gfx_skip_run, g_gfx_skip_run_max;

static int hp_world_fresh(void) {
	return g_hp_live && (SceUInt32)sceKernelGetProcessTimeWide() - g_fill_stamp < NOVSYNC_STALE_US;
}

static int hp_cut_update(void) {
	return (g_hudlite || (g_hudcycle && (g_hp_phase & 1))) && hp_world_fresh();
}

static int hp_cut_texture(void) {
	return (g_hudlite || (g_hudcycle && (g_hp_phase & 2))) && hp_world_fresh();
}

/* FGFxEngine::Tick: with the update cut only every 2nd frame, with the time of the frame left out */
static void hook_gfx_tick(void *engine, float dt) {
	GfxTickFn fn = CHAIN_FN(GfxTickFn, g_ref_gtick);
	if (sceKernelGetThreadId() != g_main_tid || !plausible_object(engine)) {
		fn(engine, dt);
		return;
	}
	HpPhase *ph = g_hp_count ? &g_hp_ph[g_hp_phase] : NULL;
	/* its own call counter: at most (update_every - 1) calls in a row are left out, whatever else happens */
	if ((++g_gfx_tick_n % g_hud_update_every) != 0 && g_gfx_skip_run + 1 < g_hud_update_every && hp_cut_update()) {
		g_gfx_dt_owed += dt;
		if (g_gfx_dt_owed > 0.1f)
			g_gfx_dt_owed = 0.1f; /* never hand the game's HUD code more than a tenth of a second extra */
		g_lite_ticks_skipped++;
		if (++g_gfx_skip_run > g_gfx_skip_run_max)
			g_gfx_skip_run_max = g_gfx_skip_run;
		if (ph)
			ph->gfx_skipped++;
		return;
	}
	g_gfx_skip_run = 0;
	dt += g_gfx_dt_owed;
	g_gfx_dt_owed = 0.0f;
	if (g_hudprof)
		hp_census((const unsigned char *)engine);
	if (!ph) {
		fn(engine, dt);
		return;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	fn(engine, dt);
	ph->gfx_calls++;
	ph->gfx_us += (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
}

/* FGFxEngine::RenderTextures: with the texture cut the list looks empty on 3 frames of 4, so nothing is
 * queued for those movies and their textures keep the last picture. A changed list is drawn at once. */
static int hook_gfx_rtex(void *engine) {
	if (sceKernelGetThreadId() != g_main_tid || !plausible_object(engine))
		return TAI_CONTINUE(int, g_ref_rtex, engine);
	TArray *list = (TArray *)((unsigned char *)engine + GFX_ENG_TEXTURE);
	int n = list->num;
	if (n <= 0 || n > 32 || !plausible_object(list->data))
		return TAI_CONTINUE(int, g_ref_rtex, engine);
	SceUInt32 sig = 2166136261u ^ (SceUInt32)n;
	for (int i = 0; i < n; i++)
		sig = (sig ^ (SceUInt32)((void **)list->data)[i]) * 16777619u;
	int same = sig == g_rtex_sig;
	g_rtex_sig = sig;
	HpPhase *ph = g_hp_count ? &g_hp_ph[g_hp_phase] : NULL;
	if (ph)
		ph->tex_listed += (SceUInt32)n;
	if (!((++g_rtex_n % g_hud_texture_every) != 0 && same && hp_cut_texture()))
		return TAI_CONTINUE(int, g_ref_rtex, engine);
	list->num = 0;
	int r = TAI_CONTINUE(int, g_ref_rtex, engine);
	list->num = n;
	g_lite_tex_held += (SceUInt32)n;
	if (ph)
		ph->tex_skipped += (SceUInt32)n;
	return r;
}

static float hook_gfx_advance(void *view, float dt, unsigned catchup) {
	GfxAdvFn fn = CHAIN_FN(GfxAdvFn, g_ref_adv);
	if (sceKernelGetThreadId() != g_main_tid)
		return fn(view, dt, catchup);
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	float r = fn(view, dt, catchup);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	HpMovie *m = hp_movie(view);
	if (m) {
		m->adv_calls++;
		m->adv_us += us;
		m->catchup = catchup;
	}
	if (g_hp_count)
		g_hp_ph[g_hp_phase].adv_us += us;
	return r;
}

static int hook_gfx_display(void *view) {
	if (sceKernelGetThreadId() != g_main_tid)
		return TAI_CONTINUE(int, g_ref_disp, view);
	void *outer = g_hp_cur_view;
	g_hp_cur_view = view;
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	int r = TAI_CONTINUE(int, g_ref_disp, view);
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	g_hp_cur_view = outer;
	HpMovie *m = hp_movie(view);
	if (m) {
		m->disp_calls++;
		m->disp_us += us;
	}
	if (g_hp_count) {
		g_hp_ph[g_hp_phase].disp_calls++;
		g_hp_ph[g_hp_phase].disp_us += us;
	}
	return r;
}

/* ---- the server's network tick while nobody is connected (switch file "netskip") ----
 * The game always runs as a listen server, so UWorld::Tick calls UWorld::TickNetServer (seg0 0x0B43F0,
 * world in r0, DeltaSeconds in s0) every frame, also in solo play (work/decomp/nettick.c). With no
 * client connection that function does one thing: it walks every net-relevant actor of every level
 * and clears its bNetDirty flag (actor +0xBC, bit 21), then ServerTickClients (0x810B2C86) returns at
 * once because NetDriver->ClientConnections (+0x48/+0x4C) is empty. Timed at 0.44-0.48 ms per frame:
 * about a thousand flag reads, each a wait for memory. The flag is set by the game's code when a
 * replicated value changes and read by the replication code, which only runs for a connection.
 * With "netskip", while the net driver has no client connection (and no demo recording), the call is
 * made only every 8th time, counted by this hook's own calls, so the flags are still cleared four
 * times a second. As soon as a connection exists every call goes through. */
#define NETSERVER_OFFSET   0x0B43F0
#define WORLD_NETDRIVER    0xDC
#define WORLD_DEMODRIVER   0x124
#define NETDRIVER_CLIENTS  0x48
#define NETSKIP_EVERY      8
typedef void (*NetTickFn)(void *world, float dt);
static int g_netskip;
static SceUID g_hook_net = -1;
static tai_hook_ref_t g_ref_net;
static SceUInt32 g_net_calls, g_net_left_out, g_net_with_clients;

static void hook_netserver(void *world, float dt) {
	NetTickFn fn = CHAIN_FN(NetTickFn, g_ref_net);
	g_net_calls++;
	if (plausible_object(world)) {
		const unsigned char *drv = *(unsigned char *const *)((unsigned char *)world + WORLD_NETDRIVER);
		const unsigned char *demo = *(unsigned char *const *)((unsigned char *)world + WORLD_DEMODRIVER);
		/* anything that cannot be read as expected counts as "someone is connected" */
		int clients = plausible_object(drv) ? ((const TArray *)(drv + NETDRIVER_CLIENTS))->num : 1;
		int demo_clients = !demo ? 0 : plausible_object(demo) ? ((const TArray *)(demo + NETDRIVER_CLIENTS))->num : 1;
		if (clients == 0 && demo_clients == 0) {
			if ((g_net_calls % NETSKIP_EVERY) != 0) {
				g_net_left_out++;
				return;
			}
		} else {
			g_net_with_clients++;
		}
	}
	fn(world, dt);
}

/* ---- texture streaming in smaller slices (switch file "streamslow") ----
 * UGameEngine::Tick updates resource streaming every frame (0x8117CD20 -> the texture streaming
 * manager's staged update, seg0 0x1819DC: this in r0, bProcessEverything in r1, DeltaTime in s0;
 * work/decomp/eng7cd20.c). The manager works in a cycle of NumTextureProcessingStages frames (+0x56C,
 * set to 5 by its constructor at 0x8117E28C; ProcessingStage +0x568): in each of the first N - 1 frames
 * it refreshes one slice of the streamed textures (FStreamingTexture::UpdateCachedInfo 0x8117DF3C and
 * friends, about 3% of the main thread in all), starts the sorting work in the last of them, and in
 * frame N requests the mips. The function reads the count at its start and writes it back at its end,
 * so a value put there before the call stays. With "streamslow" the count is doubled (or set to the
 * number in the file, 5-30) at the start of a cycle: a ninth of the textures per frame instead of a
 * quarter, and the detail of textures follows the camera in 10 frames instead of 5. */
#define STREAM_UPDATE_OFFSET  0x1819DC
#define STREAM_STAGE          0x568
#define STREAM_NUM_STAGES     0x56C
#define STREAM_LIMIT          0x570     /* most texture bytes in flight when mips are requested (0x81181306); only logged */
typedef int (*StreamFn)(void *mgr, int everything, float dt);
static int g_streamslow;
static SceUID g_hook_stream = -1;
static tai_hook_ref_t g_ref_stream;
static SceUInt32 g_stream_want;         /* from the file; 0 = twice the game's own count */
static SceUInt32 g_stream_limit;
/* Texture swaps in smaller bursts (switch file "streamcycle": modes 0 and 1 in turn, 5 s each (mode 2 cost FPS in sess106); or "streammode"
 * holding 1 or 2: that mode always). The request step (0x81181306) runs once per cycle and asks for textures until
 * the memory of swaps in flight (0x821EE430 + 0x821EE438) reaches manager +0x570, half of MemoryMargin: 3 MB, all in one
 * frame. That burst is the regular 55-130 ms frame (re/hot-code.md, 2026-12-22).
 *   mode 0: as before    mode 1: a quarter of the limit    mode 2: a quarter of the limit, and the game's own cycle of 5
 * The game tests the limit before each texture, so one always gets through while none are in flight. Loading
 * (bProcessEverything, or manager +0x5E4) keeps the game's limit. */
#define STREAM_FORCE_ALL      0x5E4
#define STREAM_FLIGHT_SEG1    0xE0430     /* 0x821EE430; the second part 8 bytes on */
#define STREAM_PHASE_US       5000000u
#define STREAM_SETTLE_US      700000u     /* after a change: the old cycle's swaps are still coming in */
static int g_stream_cyc, g_stream_mode, g_stream_ph;
static SceUInt32 g_stream_limit_game, g_stream_ph_t, g_stream_last_t;
static struct { SceUInt32 frames, ms45, ms55, us, requests, full, flight_max; } g_stream_st[3];

static SceUInt32 stream_flight(void) {
	const SceUInt32 *p = (const SceUInt32 *)(g_seg1 + STREAM_FLIGHT_SEG1);
	return p[0] + p[2];
}

/* once per streaming update (= per frame), before the game's function */
static void stream_burst(unsigned char *mgr, int everything, int stage) {
	SceUInt32 *limit = (SceUInt32 *)(mgr + STREAM_LIMIT);
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
	if (!g_stream_limit_game) {
		if (*limit < 0x80000u || *limit > 0x4000000u)
			return;                 /* not what the code says: leave it alone */
		g_stream_limit_game = *limit;
	}
	SceUInt32 dt = now - g_stream_last_t;
	g_stream_last_t = now;
	if (now - g_stream_ph_t >= STREAM_SETTLE_US && dt < 250000u) {
		g_stream_st[g_stream_ph].frames++;
		g_stream_st[g_stream_ph].us += dt;
		if (dt >= 45000u)
			g_stream_st[g_stream_ph].ms45++;
		if (dt >= 55000u)
			g_stream_st[g_stream_ph].ms55++;
		SceUInt32 f = stream_flight();
		if (f > g_stream_st[g_stream_ph].flight_max)
			g_stream_st[g_stream_ph].flight_max = f;
	}
	if (stage == 0) {                       /* the mode changes between cycles only */
		int ph = g_stream_cyc ? (int)(now / STREAM_PHASE_US % 2u) : g_stream_mode;
		if (ph != g_stream_ph) {
			g_stream_ph = ph;
			g_stream_ph_t = now;
		}
	}
	int all = everything || *(const int *)(mgr + STREAM_FORCE_ALL) != 0;
	*limit = (all || g_stream_ph == 0) ? g_stream_limit_game : g_stream_limit_game / 4;
}

static void stream_burst_log(void) {
	static const char *const n[3][7] = {
		{ "stream mode 0 frames", "stream mode 0 45 ms or more", "stream mode 0 55 ms or more", "stream mode 0 us", "stream mode 0 request steps", "stream mode 0 of those already full", "stream mode 0 most bytes in flight" },
		{ "stream mode 1 frames", "stream mode 1 45 ms or more", "stream mode 1 55 ms or more", "stream mode 1 us", "stream mode 1 request steps", "stream mode 1 of those already full", "stream mode 1 most bytes in flight" },
		{ "stream mode 2 frames", "stream mode 2 45 ms or more", "stream mode 2 55 ms or more", "stream mode 2 us", "stream mode 2 request steps", "stream mode 2 of those already full", "stream mode 2 most bytes in flight" },
	};
	log_line("stream: the game's limit", g_stream_limit_game);
	for (int p = 0; p < 3; p++) {
		if (!g_stream_cyc && p != g_stream_mode)
			continue;
		const SceUInt32 *s = (const SceUInt32 *)&g_stream_st[p];
		for (int k = 0; k < 7; k++)
			log_line(n[p][k], s[k]);
	}
}
static SceUInt32 g_stream_game, g_stream_now, g_stream_calls, g_stream_cycles, g_stream_everything;

static void frame_tick(void);     /* slowcalls.c */

static int hook_stream(void *mgr, int everything, float dt) {
	StreamFn fn = CHAIN_FN(StreamFn, g_ref_stream);
	if (sceKernelGetThreadId() == g_main_tid && plausible_object(mgr)) {
		int *stage = (int *)((unsigned char *)mgr + STREAM_STAGE);
		int *num = (int *)((unsigned char *)mgr + STREAM_NUM_STAGES);
		g_stream_calls++;
		frame_tick();
		if (g_stream_cyc || g_stream_mode)
			stream_burst((unsigned char *)mgr, everything, *stage);
		g_stream_limit = *(const SceUInt32 *)((const unsigned char *)mgr + STREAM_LIMIT);
		if (everything) {
			g_stream_everything++; /* loading: the game does the whole cycle at once, left alone */
		} else if (*stage == 0) {
			g_stream_cycles++;
			if (!g_stream_game && *num >= 2 && *num <= 16)
				g_stream_game = (SceUInt32)*num; /* the game's own count, seen once */
			if (g_stream_game) {
				SceUInt32 want = g_stream_want ? g_stream_want : g_stream_game * 2;
				if (g_gov_level)
					want = want * 3 / 2; /* the governor: half again as slow while frames run long */
				if (g_stream_ph == 2)
					want = g_stream_game;
				if ((SceUInt32)*num != want && *num >= 2 && *num <= 64)
					*num = (int)want; /* only between cycles */
				g_stream_now = (SceUInt32)*num;
			}
		}
		if ((g_stream_cyc || g_stream_mode) && !everything && *stage != 0) {
			SceUInt32 before = stream_flight();
			int r = fn(mgr, everything, dt);
			if (*stage == 0) {      /* back at the start: this call did the request step */
				g_stream_st[g_stream_ph].requests++;
				if (before >= g_stream_limit)
					g_stream_st[g_stream_ph].full++;
			}
			return r;
		}
	}
	return fn(mgr, everything, dt);
}

/* ---- garbage collection while the game is paused (switch file "gcmenu") ----
 * At the end of UWorld::Tick (work/decomp/frame.c lines 1132-1147) the game adds DeltaSeconds to
 * world +0x1B4 (TimeSinceLastPendingKillPurge) and, once it is above GEngine +0x498
 * (TimeBetweenPurgingPendingKillObjects, 180 s with our config), runs PerformGarbageCollection
 * (0x811E5570): a freeze of about 0.3 s, wherever the player is. When a menu pauses the game the world
 * tick goes on for a moment without ticking any actors. 0x8140D304 is called earlier in the same world
 * tick, so a hook there sees each world tick before the check: if group 0 has not run for 100 ms (paused),
 * the last group 0 pass was gameplay, and the timer is past half the interval, the timer is set just
 * above the interval and the game's own check runs the collection in that tick, inside the menu.
 * At most once a minute. Nothing else is changed; the game's own conditions (play begun, no purge
 * pending, the skip flag +0x1BC) still decide. */
#define GC_HOOK_OFFSET     0x40D304
#define GENGINE_SEG1       0x1D71C
#define WORLD_GC_TIMER     0x1B4
#define ENGINE_GC_INTERVAL 0x498
static int g_gcmenu;
static SceUID g_hook_gc = -1;
static tai_hook_ref_t g_ref_gc;
static SceUInt32 g_gc_moved, g_gc_in_pause, g_gc_in_play, g_gc_last_move;
static float g_gc_prev_timer;
static int g_gc_was_paused;

static int hook_gc_point(int a, int b, int c, int d) {
	if (sceKernelGetThreadId() == g_main_tid && g_seg1) {
		unsigned char *world = *(unsigned char **)(g_seg1 + GWORLD_OFFSET);
		const unsigned char *engine = *(const unsigned char *const *)(g_seg1 + GENGINE_SEG1);
		if (plausible_object(world) && plausible_object(engine)) {
			float *timer = (float *)(world + WORLD_GC_TIMER);
			float interval = *(const float *)(engine + ENGINE_GC_INTERVAL);
			SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
			int paused = now - g_fill_stamp > 100000u && g_gameplay;
			float t = *timer;
			if (t >= 0.0f && t < 100000.0f && interval >= 10.0f && interval <= 3600.0f) {
				if (t + 1.0f < g_gc_prev_timer) { /* the timer went back: a collection ran last tick */
					if (g_gc_was_paused)
						g_gc_in_pause++;
					else
						g_gc_in_play++;
				}
				g_gc_prev_timer = t;
				g_gc_was_paused = paused;
				if (g_gcmenu && paused && t > interval * 0.5f && t <= interval &&
				    (!g_gc_last_move || now - g_gc_last_move > 60000000u)) {
					*timer = interval + 0.5f;
					g_gc_prev_timer = *timer;
					g_gc_moved++;
					g_gc_last_move = now;
				}
			}
		}
	}
	return TAI_CONTINUE(int, g_ref_gc, a, b, c, d);
}

static void hp_flush(Out *o, SceSize need) {
	if (o->cap - o->len < need) {
		sceIoWrite(g_fd_hp, o->buf, o->len);
		o->len = 0;
	}
}

static void out_field(Out *o, SceUInt64 v) {
	out_ch(o, ',');
	out_u64(o, v);
}

/* every 5 s. Rows: win (window), ph (per-phase totals, they only grow), mv (per movie, this window),
 * movie (the engine's lists, when they change), spinfo (a sprite, once), sp (per sprite, this window). */
static void write_hudprof(void) {
	static char buf[8192];
	static SceUInt32 p_frame, p_cs_seq = 0xFFFFFFFFu;
	static HpCensus cs[HP_CENSUS];
	if (g_fd_hp < 0)
		return;
	Out o = { buf, 0, sizeof(buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	SceUInt32 frame = g_frame;
	out_str(&o, "win,"); out_u64(&o, now);
	out_field(&o, frame - p_frame);
	out_field(&o, (SceUInt32)g_hp_phase);
	out_field(&o, (SceUInt32)g_hp_live);
	out_field(&o, g_hp_used);
	out_field(&o, g_hp_lost);
	out_field(&o, g_hp_wipes);
	out_field(&o, (SceUInt32)g_hp_maxdepth);
	out_ch(&o, '\n');
	p_frame = frame;

	for (int p = 0; p < HP_PHASES; p++) {
		const HpPhase *ph = &g_hp_ph[p];
		hp_flush(&o, 700);
		out_str(&o, "ph,"); out_u64(&o, now);
		out_field(&o, (SceUInt32)p);
		out_field(&o, ph->frames);
		out_field(&o, ph->fill_us);
		out_field(&o, ph->gfx_calls);
		out_field(&o, ph->gfx_us);
		out_field(&o, ph->gfx_skipped);
		out_field(&o, ph->adv_us);
		out_field(&o, ph->disp_calls);
		out_field(&o, ph->disp_us);
		out_field(&o, ph->walk_us);
		out_field(&o, ph->tex_listed);
		out_field(&o, ph->tex_skipped);
		for (int k = 0; k < XH_COUNT; k++)
			out_field(&o, ph->x_us[k]);
		for (int g = 0; g < GAP_COUNT; g++)
			out_field(&o, ph->gap_us[g]);
		out_ch(&o, '\n');
	}

	for (int i = 0; i < HP_MOVIES; i++) {
		HpMovie *m = &g_hp_mv[i];
		if (!m->view)
			continue;
		SceUInt32 ac = m->adv_calls, au = m->adv_us, dc = m->disp_calls, du = m->disp_us, wk = m->walks;
		if (!(ac | dc | wk)) {
			m->view = NULL; /* closed, or not used in this window: free the entry */
			continue;
		}
		m->adv_calls = m->adv_us = m->disp_calls = m->disp_us = m->walks = 0;
		hp_flush(&o, 160);
		out_str(&o, "mv,"); out_u64(&o, now);
		out_ch(&o, ','); out_hex(&o, (SceUInt32)m->view);
		out_field(&o, ac);
		out_field(&o, au);
		out_field(&o, dc);
		out_field(&o, du);
		out_field(&o, wk);
		out_field(&o, m->catchup);
		out_ch(&o, '\n');
	}

	SceUInt32 seq = g_hp_cs_seq;
	if (!(seq & 1) && seq != p_cs_seq) {
		SceUInt32 n = g_hp_cs_n;
		if (n > HP_CENSUS)
			n = HP_CENSUS;
		sceClibMemcpy(cs, g_hp_cs, n * sizeof(HpCensus));
		if (g_hp_cs_seq == seq) {
			p_cs_seq = seq;
			out_str(&o, "movies,"); out_u64(&o, now); out_field(&o, n); out_ch(&o, '\n');
			for (SceUInt32 i = 0; i < n; i++) {
				const HpCensus *c = &cs[i];
				hp_flush(&o, 320);
				out_str(&o, "movie,"); out_u64(&o, now);
				out_ch(&o, ','); out_ch(&o, c->list);
				out_field(&o, c->index);
				out_ch(&o, ','); out_hex(&o, (SceUInt32)c->movie);
				out_ch(&o, ','); out_hex(&o, (SceUInt32)c->view);
				out_ch(&o, ','); out_hex(&o, (SceUInt32)c->umovie);
				out_ch(&o, ',');
				if (c->umovie) out_name(&o, c->cls_name); else out_ch(&o, '-');
				out_ch(&o, ',');
				if (c->umovie) out_name(&o, c->obj_name); else out_ch(&o, '-');
				out_field(&o, c->obj_num);
				out_field(&o, c->f40);
				out_field(&o, c->f44);
				out_field(&o, c->f48);
				out_field(&o, c->f58);
				out_ch(&o, ','); out_hex(&o, (SceUInt32)c->rt);
				out_ch(&o, '\n');
			}
		}
	}

	for (int i = 0; i < HP_SPRITES; i++) {
		HpSprite *e = &g_hp_sp[i];
		if (!e->dl)
			continue;
		if (e->info == 1) {
			e->info = 2;
			hp_flush(&o, 520);
			out_str(&o, "spinfo,"); out_u64(&o, now);
			out_field(&o, (SceUInt32)i);
			out_ch(&o, ','); out_hex(&o, (SceUInt32)e->dl);
			out_ch(&o, ','); out_hex(&o, (SceUInt32)e->view);
			out_field(&o, e->parent);
			out_field(&o, e->depth);
			out_field(&o, e->children);
			out_field(&o, e->name_off);
			out_ch(&o, ',');
			if (e->name[0]) {
				for (int k = 0; k < HP_NAME && e->name[k]; k++)
					out_ch(&o, e->name[k]);
			} else {
				out_ch(&o, '-');
			}
			for (int k = 0; k < HP_WORDS; k++) {
				out_ch(&o, ',');
				out_hex(&o, e->words[k]);
			}
			out_ch(&o, '\n');
		}
		SceUInt32 calls = e->calls, us = e->us, deep = e->deep;
		if (!(calls | deep))
			continue;
		e->calls = e->us = e->deep = 0;
		hp_flush(&o, 96);
		out_str(&o, "sp,"); out_u64(&o, now);
		out_field(&o, (SceUInt32)i);
		out_field(&o, calls);
		out_field(&o, us);
		out_field(&o, deep);
		out_ch(&o, '\n');
	}
	if (g_hp_used > HP_SPRITES * 3 / 4) {
		/* pop-ups come and go and leave dead entries: start again (done by the main thread) */
		g_hp_wipe_req = 1;
		hp_flush(&o, 64);
		out_str(&o, "wipe,"); out_u64(&o, now); out_ch(&o, '\n');
	}
	sceIoWrite(g_fd_hp, buf, o.len);
}

/* ---- load governor (switch file "governor"; test switch "govcycle") ----
 * Frames that take longer than 33 ms come in stretches: many enemies, effects and loot at once. While the
 * running average of the frame time (from one group 0 pass to the next) is above GOV_ENTER_MS, the cuts
 * that already run are tightened: distant NPCs and their AI tick at 0.6 times the distances, off-screen
 * skeletal meshes every 8th call instead of every 4th, the HUD every 3rd frame instead of every 2nd (with
 * "hudlite"), texture streaming half again as slow (with "streamslow"). Below GOV_EXIT_MS, after at least
 * GOV_HOLD frames, everything goes back. Only in gameplay; a gap of 200 ms (menu, loading) resets it.
 * File content "<enter ms> <exit ms>" changes the thresholds (20-60).
 * "govcycle": 15 s phases, the governor may act only in odd phases, for a same-fight comparison. */
#define GOV_ENTER_MS   31
#define GOV_EXIT_MS    27
#define GOV_HOLD       60
static int g_gov, g_govcycle;
static SceUInt32 g_gov_enter_us = GOV_ENTER_MS * 1000, g_gov_exit_us = GOV_EXIT_MS * 1000;
static SceUInt32 g_gov_last, g_gov_avg_us, g_gov_since;
static SceUInt32 g_gov_entries, g_gov_frames_on, g_gov_frames;
static SceUInt32 g_gov_ph_frames[2], g_gov_ph_on[2];
static SceUInt32 g_hud_update_base;

static void gov_apply(int level) {
	g_gov_level = level;
	if (level) {
		g_near_sq = g_near_sq_base * 0.36f; /* 0.6 times the distance */
		g_far_sq = g_far_sq_base * 0.36f;
		g_skel_mask = 7;
		if (g_hud_update_base == 2)
			g_hud_update_every = 3;
	} else {
		g_near_sq = g_near_sq_base;
		g_far_sq = g_far_sq_base;
		g_skel_mask = 3;
		if (g_hud_update_base)
			g_hud_update_every = g_hud_update_base;
	}
}

static void gov_frame(void) {
	if (!g_gov)
		return;
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
	SceUInt32 dt = g_gov_last ? now - g_gov_last : 0;
	g_gov_last = now;
	int phase = g_govcycle ? (int)((now / 15000000u) & 1) : 1;
	if (!dt || dt > 200000u || !g_gameplay) { /* first frame, menu, loading: start again */
		g_gov_avg_us = 0;
		if (g_gov_level)
			gov_apply(0);
		return;
	}
	g_gov_avg_us = g_gov_avg_us ? (g_gov_avg_us * 7 + dt) / 8 : dt; /* about the last 8 frames */
	g_gov_frames++;
	g_gov_since++;
	if (g_govcycle)
		g_gov_ph_frames[phase]++;
	if (!phase) {
		if (g_gov_level)
			gov_apply(0);
		return;
	}
	if (!g_gov_level && g_gov_avg_us > g_gov_enter_us) {
		gov_apply(1);
		g_gov_entries++;
		g_gov_since = 0;
	} else if (g_gov_level && g_gov_avg_us < g_gov_exit_us && g_gov_since >= GOV_HOLD) {
		gov_apply(0);
	}
	if (g_gov_level) {
		g_gov_frames_on++;
		if (g_govcycle)
			g_gov_ph_on[phase]++;
	}
}

/* ---- threads on their own cores (switch file "corepin"; test switch "corepincycle") ----
 * The game starts the main thread, the render thread and its helpers with affinity 0x70000 (any of the three
 * cores), and in sess094 the two big ones were on another core in more than half of the 1 s snapshots. Every
 * move means cold L1 and TLB. In gameplay: main on core 2, render on core 1, the listed helpers on core 0.
 * Every thread's own mask is read first and put back outside gameplay, in off phases, and by the worker when
 * the world has not ticked for PIN_STALL_US (loading). Threads that were given fewer cores are left alone. */
#define NID_sceKernelCreateThread  0xC5C11EE7
#define PIN_CORE_OTHERS  0x00010000
#define PIN_CORE_RENDER  0x00020000
#define PIN_CORE_MAIN    0x00040000
#define PIN_ALL_CORES    0x00070000
#define PIN_STALL_US     1500000u
#define PIN_MAX          64
typedef struct {
	volatile SceUID tid;    /* 0 = free entry, -1 = being filled in */
	int mask;               /* the core it gets */
	int saved;              /* its own mask while pinned, 0 = not pinned */
} PinRec;
static PinRec g_pin_recs[PIN_MAX];
static int g_corepin;
static volatile int g_pin_state, g_pin_busy;
static SceUID g_hook_mkthread = -1;
static tai_hook_ref_t g_ref_mkthread;
static SceUInt32 g_pin_switches, g_pin_errors, g_pin_full, g_pin_stalls, g_pin_last_err;
static SceUInt32 g_pin_ph_frames[4], g_pin_ph_us[4], g_pin_ph_slow[4], g_pin_last_frame;

static int str_same(const char *a, const char *b) {
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static SceUID hook_mkthread(const char *name, SceKernelThreadEntry entry, int prio, int stack, SceUInt attr,
                            int affinity, const SceKernelThreadOptParam *opt) {
	SceUID tid = TAI_CONTINUE(SceUID, g_ref_mkthread, name, entry, prio, stack, attr, affinity, opt);
	int mask = 0;
	if (tid > 0 && name) {
		if (str_same(name, "RenderingThread"))
			mask = PIN_CORE_RENDER;
		else if (str_same(name, "AsyncIOSystem") || str_same(name, "AK::EventManager") ||
		         str_same(name, "NxThread") || str_same(name, "PoolThread"))
			mask = PIN_CORE_OTHERS;
	}
	if (!mask)
		return tid;
	for (int i = 0; i < PIN_MAX; i++) {
		SceUID empty = 0;
		if (__atomic_compare_exchange_n(&g_pin_recs[i].tid, &empty, -1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			g_pin_recs[i].mask = mask;
			g_pin_recs[i].saved = 0;
			__atomic_store_n(&g_pin_recs[i].tid, tid, __ATOMIC_RELEASE);
			return tid;
		}
	}
	g_pin_full++;
	return tid;
}

/* 0 = fine or nothing to do, negative = the thread is gone or refused */
static int pin_one(SceUID tid, int mask, int *saved, int on) {
	if (on && !*saved) {
		int own = sceKernelGetThreadCpuAffinityMask(tid);
		if (own < 0)
			return own;
		if (own != 0 && (own & PIN_ALL_CORES) != PIN_ALL_CORES)
			return 0; /* the game chose a core for it */
		int r = sceKernelChangeThreadCpuAffinityMask(tid, mask);
		if (r >= 0)
			*saved = own ? own : PIN_ALL_CORES;
		return r;
	}
	if (!on && *saved) {
		int r = sceKernelChangeThreadCpuAffinityMask(tid, *saved);
		if (r >= 0)
			*saved = 0;
		return r;
	}
	return 0;
}

static int g_pin_main_saved;

static void pin_apply(int on) {
	if (__atomic_exchange_n(&g_pin_busy, 1, __ATOMIC_ACQUIRE))
		return; /* the other caller is at it: tried again next frame or second */
	int left = 0;
	int r = pin_one(g_main_tid, PIN_CORE_MAIN, &g_pin_main_saved, on);
	if (r < 0) {
		g_pin_errors++;
		g_pin_last_err = (SceUInt32)r;
		left = !on;
	}
	for (int i = 0; i < PIN_MAX; i++) {
		SceUID tid = __atomic_load_n(&g_pin_recs[i].tid, __ATOMIC_ACQUIRE);
		if (tid <= 0)
			continue;
		r = pin_one(tid, g_pin_recs[i].mask, &g_pin_recs[i].saved, on);
		if (r < 0) { /* ended (NxThread is made anew with every level): forget it */
			g_pin_errors++;
			g_pin_last_err = (SceUInt32)r;
			__atomic_store_n(&g_pin_recs[i].tid, 0, __ATOMIC_RELEASE);
		}
	}
	if (on != g_pin_state)
		g_pin_switches++;
	g_pin_state = on || left;
	__atomic_store_n(&g_pin_busy, 0, __ATOMIC_RELEASE);
}

/* main thread, once per frame; g_gameplay is still the frame before's */
static void pin_frame(void) {
	if (!g_corepin)
		return;
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
	int phase = g_corepin_cycle ? (int)((now / 15000000u) & 3) : 1;
	SceUInt32 dt = now - g_pin_last_frame;
	g_pin_last_frame = now;
	if (g_gameplay && dt < 200000u && now % 15000000u >= 2000000u) {
		g_pin_ph_frames[phase]++;
		g_pin_ph_us[phase] += dt;
		g_pin_ph_slow[phase] += dt >= 40000u;
	}
	int want = g_gameplay && (phase & 1);
	if (want != g_pin_state || (want && (g_frame & 63) == 0)) /* now and then: threads made since */
		pin_apply(want);
}

/* worker, once per second: no world tick (loading, a movie) means every thread gets its own mask back */
static void pin_watch(void) {
	if (g_pin_state && (SceUInt32)sceKernelGetProcessTimeWide() - g_fill_stamp > PIN_STALL_US) {
		g_pin_stalls++;
		pin_apply(0);
	}
}

static void pin_log(void) {
	log_line("corepin: pinned now", (SceUInt32)g_pin_state);
	log_line("corepin: times switched", g_pin_switches);
	log_line("corepin: released because the world stood still", g_pin_stalls);
	log_line("corepin: threads gone or refused", g_pin_errors);
	log_line("corepin: last error", g_pin_last_err);
	log_line("corepin: list full", g_pin_full);
	static const char *const pf[4] = { "corepin phase 0 (neither) frames", "corepin phase 1 (pinned) frames",
	                                   "corepin phase 2 (look-ahead) frames", "corepin phase 3 (both) frames" };
	static const char *const pu[4] = { "corepin phase 0 us", "corepin phase 1 us", "corepin phase 2 us", "corepin phase 3 us" };
	static const char *const ps[4] = { "corepin phase 0 slow", "corepin phase 1 slow", "corepin phase 2 slow", "corepin phase 3 slow" };
	for (int p = 0; p < 4; p++) {
		log_line(pf[p], g_pin_ph_frames[p]);
		log_line(pu[p], g_pin_ph_us[p]);
		log_line(ps[p], g_pin_ph_slow[p]);
	}
}

/* ---- CPU event counters (switch file "pmu", measurement only) ----
 * Sony's libperf gives every thread six Cortex-A9 event counters. The question is how many cycles the main and
 * the render thread stand still for memory (data cache, address translation) and for instructions. Once a second
 * the worker reads both threads' counters, writes a row to pmu.csv and moves on to the next group of events.
 * The library is found at run time, in the main menu, so a console without it only logs an error. If the
 * counters of another thread cannot be set, the main thread does its own (g_pmu_self) and render is left out. */
#define PMU_GROUPS       3
#define PMU_COUNTERS     6
#define PMU_START_TICK   20     /* seconds after the plugin's start: the main menu or the videos before it */
#define NID_LIB_PERF     0x447F047D
#define NID_SYSMODULE_LOAD 0x79A0160A
static const SceUInt8 g_pmu_events[PMU_GROUPS][PMU_COUNTERS] = {
	/* cycles, instructions, stalls: data cache, data main TLB, data micro TLB, instruction cache */
	{ 0x11, 0x68, 0x61, 0x83, 0x85, 0x60 },
	/* cycles, data cache misses, data micro TLB misses, instruction cache misses, mispredicts, write stalls */
	{ 0x11, 0x03, 0x05, 0x01, 0x10, 0x81 },
	/* cycles, stalls: instruction main TLB, instruction micro TLB, prefetch; main TLB (any), nothing dispatched */
	{ 0x11, 0x82, 0x84, 0x80, 0x62, 0x66 },
};
typedef int (*PmuThreadFn)(SceUID thid);
typedef int (*PmuSelectFn)(SceUID thid, SceUInt32 counter, SceUInt8 event);
typedef int (*PmuGetFn)(SceUID thid, SceUInt32 counter, SceUInt32 *value);
static PmuThreadFn g_pmu_reset, g_pmu_start, g_pmu_stop;
static PmuSelectFn g_pmu_select;
static PmuGetFn g_pmu_get;
typedef struct {
	SceUID tid;
	int group;              /* the group it is counting, -1 = none */
	SceUInt64 run;          /* its running time and the frame number when the group was set */
	SceUInt32 frame;
} PmuThread;
typedef struct {
	SceUInt32 t, run_us, frames, v[PMU_COUNTERS];
	int group, gameplay, err;
} PmuRow;
static PmuThread g_pmu_th[2] = { { 0, -1, 0, 0 }, { 0, -1, 0, 0 } }; /* main, render */
static int g_pmu, g_pmu_ready, g_pmu_said[2];
static volatile int g_pmu_self, g_pmu_row_full;
static PmuRow g_pmu_row;        /* self mode: filled by the main thread, written by the worker */
static SceUInt32 g_pmu_self_last;
static SceUID g_fd_pmu = -1;

static SceUInt64 pmu_run_clock(SceUID tid) {
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	return sceKernelGetThreadInfo(tid, &info) >= 0 ? info.runClocks : 0;
}

/* thid: the thread's id, or SELF when it is the caller */
static int pmu_program(PmuThread *p, SceUID thid, int group) {
	g_pmu_stop(thid); /* not running yet the first time: its result does not matter */
	p->group = -1;
	int r = g_pmu_reset(thid);
	if (r < 0)
		return r;
	for (SceUInt32 i = 0; i < PMU_COUNTERS; i++)
		if ((r = g_pmu_select(thid, i, g_pmu_events[group][i])) < 0)
			return r;
	p->run = pmu_run_clock(p->tid);
	p->frame = g_frame;
	if ((r = g_pmu_start(thid)) < 0)
		return r;
	p->group = group;
	return 0;
}

static void pmu_read(PmuThread *p, SceUID thid, PmuRow *row) {
	row->t = (SceUInt32)sceKernelGetProcessTimeWide();
	row->run_us = (SceUInt32)(pmu_run_clock(p->tid) - p->run);
	row->frames = g_frame - p->frame;
	row->group = p->group;
	row->gameplay = g_gameplay;
	row->err = 0;
	for (SceUInt32 i = 0; i < PMU_COUNTERS; i++) {
		row->v[i] = 0;
		int r = g_pmu_get(thid, i, &row->v[i]);
		if (r < 0)
			row->err = r;
	}
}

static void pmu_write(const char *who, const PmuRow *r) {
	char buf[192];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, r->t);
	out_ch(&o, ',');
	out_str(&o, who);
	out_ch(&o, ','); out_u64(&o, (SceUInt32)r->group);
	out_ch(&o, ','); out_u64(&o, (SceUInt32)r->gameplay);
	out_ch(&o, ','); out_u64(&o, r->frames);
	out_ch(&o, ','); out_u64(&o, r->run_us);
	for (int i = 0; i < PMU_COUNTERS; i++) {
		out_ch(&o, ',');
		out_u64(&o, r->v[i]);
	}
	out_ch(&o, ',');
	out_hex(&o, (SceUInt32)r->err);
	out_ch(&o, '\n');
	if (g_fd_pmu >= 0)
		sceIoWrite(g_fd_pmu, buf, o.len);
}

/* worker thread, once; every step is logged before the next one */
static void pmu_load(void) {
	uintptr_t load = 0, fn[5] = { 0 };
	static const SceUInt32 nids[5] = { 0x35151735, 0x63CBEA8B, 0xC9D969D5, 0xD1A40F54, 0x6132A497 };
	log_line("pmu: looking for the system module loader", 0);
	int r = taiGetModuleExportFunc("SceSysmodule", TAI_ANY_LIBRARY, NID_SYSMODULE_LOAD, &load);
	log_line("pmu: loader", (SceUInt32)r);
	if (r >= 0 && load) {
		r = ((int (*)(SceUInt16))load)(5); /* SCE_SYSMODULE_PERF */
		log_line("pmu: load libperf as a system module", (SceUInt32)r);
	}
	if (taiGetModuleExportFunc("ScePerf", NID_LIB_PERF, nids[0], &fn[0]) < 0) {
		int status = 0;
		r = sceKernelLoadStartModule("vs0:sys/external/libperf.suprx", 0, NULL, 0, NULL, &status);
		log_line("pmu: load libperf by path", (SceUInt32)r);
		log_line("pmu: its start result", (SceUInt32)status);
	}
	for (int i = 0; i < 5; i++) {
		r = taiGetModuleExportFunc("ScePerf", NID_LIB_PERF, nids[i], &fn[i]);
		if (r < 0 || !fn[i]) {
			log_line("pmu: counter function missing, OFF", (SceUInt32)r);
			g_pmu = 0;
			return;
		}
	}
	g_pmu_reset = (PmuThreadFn)fn[0];
	g_pmu_select = (PmuSelectFn)fn[1];
	g_pmu_start = (PmuThreadFn)fn[2];
	g_pmu_stop = (PmuThreadFn)fn[3];
	g_pmu_get = (PmuGetFn)fn[4];
	static const char header[] = "t_us,thread,group,gameplay,frames,run_us,c0,c1,c2,c3,c4,c5,err\n";
	g_fd_pmu = sceIoOpen(OUT_DIR "/pmu.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_pmu >= 0)
		sceIoWrite(g_fd_pmu, header, sizeof(header) - 1);
	log_line("pmu: functions found, pmu.csv", (SceUInt32)g_fd_pmu);
	g_pmu_ready = 1;
}

/* worker thread, once per second */
static void pmu_tick(SceUInt32 ticks) {
	if (!g_pmu_ready) {
		if (ticks >= PMU_START_TICK)
			pmu_load();
		return;
	}
	SceUID want[2] = { g_main_tid, 0 };
	for (int i = 0; i < PIN_MAX; i++) { /* the newest render thread; the game's first one ends early */
		SceUID tid = __atomic_load_n(&g_pin_recs[i].tid, __ATOMIC_ACQUIRE);
		if (tid > 0 && g_pin_recs[i].mask == PIN_CORE_RENDER)
			want[1] = tid;
	}
	for (int k = 0; k < 2; k++) {
		PmuThread *p = &g_pmu_th[k];
		if (k == 0 && g_pmu_self) {
			if (__atomic_load_n(&g_pmu_row_full, __ATOMIC_ACQUIRE)) {
				pmu_write("main", &g_pmu_row);
				__atomic_store_n(&g_pmu_row_full, 0, __ATOMIC_RELEASE);
			}
			continue;
		}
		if (want[k] <= 0 || g_pmu_said[k] < 0)
			continue;
		int next = 0;
		if (p->tid == want[k] && p->group >= 0) {
			PmuRow row;
			pmu_read(p, p->tid, &row);
			pmu_write(k ? "render" : "main", &row);
			next = (p->group + 1) % PMU_GROUPS;
		}
		p->tid = want[k];
		if (!g_pmu_said[k])
			log_line(k ? "pmu: setting the render thread's counters" : "pmu: setting the main thread's counters", (SceUInt32)p->tid);
		int r = pmu_program(p, p->tid, next);
		if (!g_pmu_said[k] || r < 0)
			log_line(k ? "pmu: render thread result" : "pmu: main thread result", (SceUInt32)r);
		g_pmu_said[k] = r < 0 ? -1 : 1;
		if (r < 0 && k == 0) {
			log_line("pmu: the main thread will do its own", 0);
			g_pmu_self = 1;
		}
	}
}

/* main thread, once per frame, only in self mode */
static void pmu_main_frame(void) {
	if (!g_pmu_self || g_pmu_self < 0 || __atomic_load_n(&g_pmu_row_full, __ATOMIC_ACQUIRE))
		return;
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide();
	if (g_pmu_self_last && now - g_pmu_self_last < 1000000u)
		return;
	PmuThread *p = &g_pmu_th[0];
	int next = 0;
	p->tid = g_main_tid;
	if (p->group >= 0) {
		pmu_read(p, SCE_KERNEL_THREAD_ID_SELF, &g_pmu_row);
		next = (p->group + 1) % PMU_GROUPS;
		__atomic_store_n(&g_pmu_row_full, 1, __ATOMIC_RELEASE);
	}
	int r = pmu_program(p, SCE_KERNEL_THREAD_ID_SELF, next);
	if (!g_pmu_self_last || r < 0)
		log_line("pmu: main thread's own result", (SceUInt32)r);
	if (r < 0)
		g_pmu_self = -1; /* refused here too */
	g_pmu_self_last = now | 1;
}

/* main thread, once per frame: the phase, and with the cycle the thread's own run time per phase */
static void wi_frame(void) {
	static SceUInt32 last_run, last_wall, since;
	if (!g_worldidle)
		return;
	if (!g_worldidle_cycle) {
		g_wi_now = 1;
		return;
	}
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide(), run = (SceUInt32)pmu_run_clock(g_main_tid);
	SceUInt32 wall = now - last_wall, used = run - last_run;
	int phase = (int)((now / 4000000u) & 1);
	if (phase == g_wi_now)
		since++;
	else
		since = 0;
	/* the frame just finished ran in phase g_wi_now; the first five after a switch are left out */
	if (since > 5 && g_gameplay && wall < 200000u) {
		g_wi_ph_frames[phase]++;
		g_wi_ph_run[phase] += used;
		g_wi_ph_wall[phase] += wall;
		g_wi_ph_slow[phase] += wall >= 40000u;
	}
	g_wi_now = phase;
	last_run = run;
	last_wall = now;
}

static void worldidle_log(void) {
	log_line("worldidle: object mesh ticks with the same pose", g_wi_same);
	log_line("worldidle: with a new pose", g_wi_changed);
	log_line("worldidle: calls for idle meshes", g_wi_idle_seen);
	log_line("worldidle: of those skipped", g_wi_idle_skipped);
	log_line("worldidle: light environment calls", g_wi_light_seen);
	log_line("worldidle: of those skipped (light)", g_wi_light_skipped);
	if (!g_worldidle_cycle)
		return;
	static const char *const pf[2] = { "worldidle off: frames", "worldidle on: frames" };
	static const char *const pr[2] = { "worldidle off: main run us", "worldidle on: main run us" };
	static const char *const pw[2] = { "worldidle off: wall us", "worldidle on: wall us" };
	static const char *const ps[2] = { "worldidle off: frames of 40 ms or more", "worldidle on: frames of 40 ms or more" };
	for (int p = 0; p < 2; p++) {
		log_line(pf[p], g_wi_ph_frames[p]);
		log_line(pr[p], g_wi_ph_run[p]);
		log_line(pw[p], g_wi_ph_wall[p]);
		log_line(ps[p], g_wi_ph_slow[p]);
	}
}

static void hook_fill(void *world, int tick_type, TickLists *lists, float delta_seconds) {
	g_main_tid = sceKernelGetThreadId();
	g_fname_n = 0;
	g_sdepth = 0; /* the world tick is never entered from script: resync point for the script stack */
	shadow_actors();
	read_time_seconds();
	if (g_comp_cycle)
		g_comp_throttle_now = hud_mode() != 0;
	if (g_restest > 0)
		restest_frame();
	g_frame++;
	if (g_hook_collect < 0 && !g_player_ticked)
		g_player_pawn = NULL;
	if (g_player_pawn)
		g_frames_with_player++;
	if ((g_frame & 1023) == 0) { /* forget dead actors now and then (costs at most one frame of dt) */
		sceClibMemset(g_slots, 0, sizeof(g_slots));
		sceClibMemset(g_cuc_cache, 0, sizeof(g_cuc_cache)), sceClibMemset(g_cf_rest, 0, sizeof(g_cf_rest));
	}
	cuc_frame_begin();
	gov_frame(); /* g_gameplay is still the frame before's here */
	pin_frame();
	pmu_main_frame();
	wi_frame();
	if (g_lean) { /* no timing, no counters: only what the flips and the HUD cuts need to know */
		g_player_ticked = 0;
		call_original(world, tick_type, lists, delta_seconds);
		g_gameplay = g_player_ticked;
		g_fill_stamp = (SceUInt32)sceKernelGetProcessTimeWide();
		g_hp_live = g_gameplay && g_time_ok && g_time_seconds != g_hp_prev_time;
		g_hp_prev_time = g_time_seconds;
		return;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	g_fill_enter = t0;
	phase_mark(XH_COUNT * 2, t0);
	g_player_ticked = 0;
	call_original(world, tick_type, lists, delta_seconds);
	g_fill_exit = sceKernelGetProcessTimeWide();
	phase_mark(XH_COUNT * 2 + 1, g_fill_exit);
	/* for hook_flip: was this a gameplay frame, and when */
	g_gameplay = g_player_ticked;
	g_fill_stamp = (SceUInt32)g_fill_exit;
	SceUInt32 us = (SceUInt32)(g_fill_exit - t0);
	/* for the HUD test: the player is ticking and the world clock moved since the last frame
	 * (it stands still while a menu pauses the game) */
	g_hp_live = g_gameplay && g_time_ok && g_time_seconds != g_hp_prev_time;
	g_hp_prev_time = g_time_seconds;
	if (g_hp_count)
		g_hp_ph[g_hp_phase].fill_us += us;
	if (g_hitchlog && us > HITCH_US)
		hitch_record(t0, us);

	Counters *c = &g_acc[g_cur & 1];
	c->calls++;
	c->fill_us += us;
	if (us > c->fill_us_max)
		c->fill_us_max = us;
	if (lists) {
		for (int g = 0; g < GROUPS; g++) {
			if (lists->group[g][0].num > 0)
				c->actors[g] += (SceUInt32)lists->group[g][0].num;
			if (lists->group[g][1].num > 0)
				c->comps[g] += (SceUInt32)lists->group[g][1].num;
		}
	}
	if ((g_frame & 31) == 0)
		c->level_actors = count_level_actors();
}

/* ---- worker: one CSV row per second ---- */

static SceUInt32 to_elf(const void *p) {
	return (SceUInt32)p - (SceUInt32)g_seg0 + 0x81000000u;
}

/* cumulative per-class totals, one block of rows every 5 s */
static void write_classes(void) {
	if (g_fd_classes < 0)
		return;
	static char buf[4096];
	Out o = { buf, 0, sizeof(buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	SceUInt32 count = g_class_count;
	for (SceUInt32 i = 0; i < count; i++) {
		ClassStats *c = &g_classes[i];
		if (o.cap - o.len < 128) {
			sceIoWrite(g_fd_classes, buf, o.len);
			o.len = 0;
		}
		out_u64(&o, now);                                       out_ch(&o, ',');
		out_u64(&o, i);                                         out_ch(&o, ',');
		out_ch(&o, c->shadow && c->shadow->kind >= KIND_COMPONENT ? 'C' : 'A'); out_ch(&o, ',');
		out_hex(&o, to_elf(c->orig_vt));                        out_ch(&o, ',');
		out_hex(&o, c->shadow ? to_elf((void *)c->shadow->orig_tick) : 0); out_ch(&o, ',');
		out_u64(&o, c->entries);                                out_ch(&o, ',');
		out_u64(&o, c->calls);                                  out_ch(&o, ',');
		out_u64(&o, c->total_us);                               out_ch(&o, ',');
		out_u64(&o, c->max_us);                                 out_ch(&o, '\n');
	}
	if (o.len)
		sceIoWrite(g_fd_classes, buf, o.len);
}

static SceUID g_fd_throttle = -1;

/* per-second frame breakdown: for each hook, calls / total us / max us in that second */
static void write_frame(void) {
	static SceUInt64 p_us[XH_COUNT];
	static SceUInt32 p_calls[XH_COUNT];
	if (g_fd_frame < 0)
		return;
	char buf[1024];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	for (int k = 0; k < XH_COUNT; k++) {
		SceUInt64 us = g_xus[k];
		SceUInt32 calls = g_xcalls[k], mx = g_xmax[k];
		g_xmax[k] = 0;
		out_ch(&o, ','); out_u64(&o, calls - p_calls[k]);
		out_ch(&o, ','); out_u64(&o, us - p_us[k]);
		out_ch(&o, ','); out_u64(&o, mx);
		p_us[k] = us;
		p_calls[k] = calls;
	}
	out_ch(&o, '\n');
	sceIoWrite(g_fd_frame, buf, o.len);

	/* gaps: per-second sum and worst case */
	static SceUInt64 p_gap[GAP_COUNT];
	if (g_fd_gaps < 0)
		return;
	o.len = 0;
	out_u64(&o, sceKernelGetProcessTimeWide());
	for (int g = 0; g < GAP_COUNT; g++) {
		SceUInt64 us = g_gap_us[g];
		SceUInt32 mx = g_gap_max[g];
		g_gap_max[g] = 0;
		out_ch(&o, ','); out_u64(&o, us - p_gap[g]);
		out_ch(&o, ','); out_u64(&o, mx);
		p_gap[g] = us;
	}
	out_ch(&o, '\n');
	sceIoWrite(g_fd_gaps, buf, o.len);
}

/* per-second: total actor ticks, throttle candidates, skipped ticks, frames with a known player */
static void write_throttle(void) {
	static SceUInt32 p_total, p_cand, p_skip, p_player, p_frame;
	if (g_fd_throttle < 0)
		return;
	static SceUInt32 p_far, p_sk, p_so, p_ss;
	SceUInt32 total = g_ticks_total, cand = g_ticks_throttle_candidates, skip = g_ticks_skipped;
	SceUInt32 player = g_frames_with_player, frame = g_frame, far = g_ticks_far;
	SceUInt32 sk = g_skel_ticks, so = g_skel_offscreen, ss = g_skel_skipped;
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide()); out_ch(&o, ',');
	out_u64(&o, frame - p_frame);               out_ch(&o, ',');
	out_u64(&o, total - p_total);               out_ch(&o, ',');
	out_u64(&o, cand - p_cand);                 out_ch(&o, ',');
	out_u64(&o, skip - p_skip);                 out_ch(&o, ',');
	out_u64(&o, player - p_player);             out_ch(&o, ',');
	out_u64(&o, far - p_far);                   out_ch(&o, ',');
	out_u64(&o, sk - p_sk);                     out_ch(&o, ',');
	out_u64(&o, so - p_so);                     out_ch(&o, ',');
	out_u64(&o, ss - p_ss);                     out_ch(&o, ',');
	{
		static SceUInt32 p_cc, p_cs;
		SceUInt32 cc = g_cuc_calls, cs = g_cuc_skipped;
		out_u64(&o, cc - p_cc);                 out_ch(&o, ',');
		out_u64(&o, cs - p_cs);                 out_ch(&o, '\n');
		p_cc = cc;
		p_cs = cs;
	}
	sceIoWrite(g_fd_throttle, buf, o.len);
	p_total = total; p_cand = cand; p_skip = skip; p_player = player; p_frame = frame; p_far = far;
	p_sk = sk; p_so = so; p_ss = ss;
}

static void write_phases(void) {
	if (g_fd_phases < 0)
		return;
	PhaseRec sync[2];
	sync[0].id = PHASE_SYNC_PROC;
	sync[0].t = (SceUInt32)sceKernelGetProcessTimeWide();
	sync[1].id = PHASE_SYNC_SYS;
	sync[1].t = (SceUInt32)sceKernelGetSystemTimeWide();
	sceIoWrite(g_fd_phases, sync, sizeof(sync));

	SceUInt32 old = g_phase_cur & 1;
	__atomic_store_n(&g_phase_cur, old ^ 1, __ATOMIC_RELEASE);
	sceKernelDelayThread(1000); /* a mark already running finishes in far less */
	sceIoWrite(g_fd_phases, g_phase_buf[old], g_phase_n[old] * sizeof(PhaseRec));
	g_phase_n[old] = 0;
}

/* cumulative per-class totals of the actor update pass, one block of rows every 5 s */
static void write_cuc(void) {
	if (g_fd_cuc < 0)
		return;
	static char buf[4096];
	Out o = { buf, 0, sizeof(buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	for (int i = 0; i < CUC_CLASSES; i++) {
		CucStats *s = &g_cuc_stats[i];
		if (!s->vt)
			continue;
		if (o.cap - o.len < 160) {
			sceIoWrite(g_fd_cuc, buf, o.len);
			o.len = 0;
		}
		void **vt = s->vt;
		void *tick = NULL;
		if ((unsigned char *)vt >= g_pool && (unsigned char *)vt < g_pool + POOL_SIZE) {
			ShadowVt *sh = (ShadowVt *)((unsigned char *)vt - __builtin_offsetof(ShadowVt, entries));
			tick = (void *)sh->orig_tick;
			vt = g_classes[sh->idx].orig_vt;
		}
		out_u64(&o, now);                      out_ch(&o, ',');
		out_hex(&o, to_elf(vt));               out_ch(&o, ',');
		out_hex(&o, tick ? to_elf(tick) : 0);  out_ch(&o, ',');
		out_hex(&o, to_elf(s->vt[UCI_SLOT]));  out_ch(&o, ',');
		out_u64(&o, s->calls);                 out_ch(&o, ',');
		out_u64(&o, s->us);                    out_ch(&o, ',');
		out_u64(&o, s->max_us);                out_ch(&o, ',');
		out_u64(&o, s->comps);                 out_ch(&o, ',');
		out_u64(&o, s->r_uci);                 out_ch(&o, ',');
		out_u64(&o, s->r_unattached);          out_ch(&o, ',');
		out_u64(&o, s->r_dirty);               out_ch(&o, ',');
		out_u64(&o, s->r_finish);              out_ch(&o, ',');
		if (s->cls_name) out_name(&o, s->cls_name); else out_ch(&o, '?');
		out_ch(&o, '\n');
	}
	if (o.len)
		sceIoWrite(g_fd_cuc, buf, o.len);
}

/* the engine's real virtuals: the static vtables guessed for +0x1F4 were never called */
static void log_engine(void) {
	unsigned char *e = g_engine_this;
	void ***vt = (void ***)e;
	log_line("engine vt", to_elf(*vt));
	log_line("engine +0x1C8", to_elf((*vt)[0x1C8 / 4]));
	log_line("engine +0x1D8", to_elf((*vt)[0x1D8 / 4]));
	log_line("engine +0x1F4", to_elf((*vt)[0x1F4 / 4]));
	void ***client = *(void ****)(e + 299 * 4);
	if (client) {
		log_line("client vt", to_elf(*client));
		log_line("client +0x1B8", to_elf((*client)[0x1B8 / 4]));
	}
	void ***vp = *(void ****)(e + 0xA1 * 4);
	if (vp) {
		log_line("engine[0xA1] vt", to_elf(*vp));
		log_line("engine[0xA1] +0x168", to_elf((*vp)[0x168 / 4]));
	}
	void ***o127 = *(void ****)(e + 0x127 * 4);
	if (o127) {
		log_line("engine[0x127] vt", to_elf(*o127));
		log_line("engine[0x127] +0x13C", to_elf((*o127)[0x13C / 4]));
	}
	void ****players = *(void *****)(e + 0x128 * 4);
	if (players && *(int *)(e + 0x129 * 4) > 0 && players[0]) {
		log_line("player0 vt", to_elf(*players[0]));
		log_line("player0 +0x168", to_elf((*players[0])[0x168 / 4]));
	}
}

/* per second: test mode, player known, outermost calls, all calls, skipped outermost, time */
static void write_hud(void) {
	static SceUInt32 p_top, p_calls, p_skip, p_frame;
	static SceUInt64 p_us;
	if (g_fd_hud < 0)
		return;
	SceUInt32 top = g_hud_top_calls, calls = g_hud_calls, skip = g_hud_skipped, frame = g_frame;
	SceUInt64 us = g_hud_us;
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());     out_ch(&o, ',');
	out_u64(&o, g_hudtest || g_restest || g_comp_cycle ? (SceUInt32)hud_mode() : 0); out_ch(&o, ',');
	out_u64(&o, g_player_pawn ? 1 : 0);             out_ch(&o, ',');
	out_u64(&o, frame - p_frame);                   out_ch(&o, ',');
	out_u64(&o, top - p_top);                       out_ch(&o, ',');
	out_u64(&o, calls - p_calls);                   out_ch(&o, ',');
	out_u64(&o, skip - p_skip);                     out_ch(&o, ',');
	out_u64(&o, us - p_us);                         out_ch(&o, '\n');
	sceIoWrite(g_fd_hud, buf, o.len);
	p_top = top; p_calls = calls; p_skip = skip; p_frame = frame; p_us = us;
}

/* per second: particle and light environment calls, skipped calls */
static void write_comp_throttle(void) {
	static SceUInt32 pp, po, ps, pl, pk;
	static SceUID fd = -1;
	if (!g_comp_throttle && !g_comp_cycle)
		return;
	if (fd < 0) {
		static const char h[] = "t_us,particle,offscreen,particle_skipped,light,light_skipped\n";
		fd = sceIoOpen(OUT_DIR "/compthrottle.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
		if (fd < 0)
			return;
		sceIoWrite(fd, h, sizeof(h) - 1);
	}
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	SceUInt32 a = g_part_ticks, b = g_part_offscreen, c = g_part_skipped, d = g_light_ticks, e = g_light_skipped;
	out_u64(&o, sceKernelGetProcessTimeWide()); out_ch(&o, ',');
	out_u64(&o, a - pp); out_ch(&o, ',');
	out_u64(&o, b - po); out_ch(&o, ',');
	out_u64(&o, c - ps); out_ch(&o, ',');
	out_u64(&o, d - pl); out_ch(&o, ',');
	out_u64(&o, e - pk); out_ch(&o, '\n');
	sceIoWrite(fd, buf, o.len);
	pp = a; po = b; ps = c; pl = d; pk = e;
}

/* cumulative raycast totals per caller chain, and the class names seen so far */
static void write_rays(void) {
	static char buf[2048];
	if (g_fd_rays < 0)
		return;
	Out o = { buf, 0, sizeof(buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	for (int i = 0; i < RAY_CHAINS; i++) {
		RayChain *c = &g_ray_chains[i];
		if (!c->calls)
			continue;
		if (o.cap - o.len < 160) {
			sceIoWrite(g_fd_rays, buf, o.len);
			o.len = 0;
		}
		out_str(&o, "ray,");
		out_u64(&o, now);      out_ch(&o, ',');
		out_u64(&o, c->calls); out_ch(&o, ',');
		out_u64(&o, c->us);
		for (int k = 0; k < RAY_DEPTH; k++) {
			out_ch(&o, ',');
			out_hex(&o, c->chain[k] ? to_elf((void *)c->chain[k]) : 0);
		}
		out_ch(&o, '\n');
	}
	out_str(&o, "other,"); out_u64(&o, now); out_ch(&o, ','); out_u64(&o, g_ray_other);
	out_ch(&o, ','); out_u64(&o, g_ray_overflow); out_ch(&o, '\n');
	for (SceUInt32 i = 0; i < g_class_count; i++) {
		if (!g_class_names[i][0] || !g_classes[i].orig_vt)
			continue;
		if (o.cap - o.len < 96) {
			sceIoWrite(g_fd_rays, buf, o.len);
			o.len = 0;
		}
		out_str(&o, "class,");
		out_hex(&o, to_elf(g_classes[i].orig_vt)); out_ch(&o, ',');
		out_str(&o, g_class_names[i]);             out_ch(&o, '\n');
	}
	sceIoWrite(g_fd_rays, buf, o.len);
}

static void write_hitches(void) {
	static char buf[4096];
	SceUInt32 head = __atomic_load_n(&g_hitch_head, __ATOMIC_ACQUIRE);
	while (g_fd_hitch >= 0 && g_hitch_tail != head) {
		const HitchRec *r = &g_hitches[g_hitch_tail % HITCH_RECS];
		Out o = { buf, 0, sizeof(buf) };
		out_str(&o, "hitch t_us "); out_u64(&o, r->t);
		out_str(&o, " us "); out_u64(&o, r->us);
		out_str(&o, " lookups "); out_u64(&o, r->lookups);
		out_ch(&o, '\n');
		for (int i = 0; i < HITCH_NAMES * 2 && (SceUInt32)i < r->lookups; i++) {
			if (o.cap - o.len < 96) {
				sceIoWrite(g_fd_hitch, buf, o.len);
				o.len = 0;
			}
			if (r->names[i].lr >= (SceUInt32)g_seg0 && r->names[i].lr < (SceUInt32)g_seg0 + 0x1200000u)
				out_hex(&o, to_elf((void *)r->names[i].lr));
			else
				out_hex(&o, r->names[i].lr);
			out_ch(&o, ' ');
			out_str(&o, r->names[i].text);
			out_ch(&o, '\n');
		}
		sceIoWrite(g_fd_hitch, buf, o.len);
		g_hitch_tail++;
	}
}

#include "farcull.c"
#include "bonefix.c"
#include "drawcap.c"
#include "fbfix.c"
#include "lootray.c"
#include "movers.c"
#include "slowcalls.c"
#include "rayfast.c"
#include "ahead.c"
#include "forget.c"

#ifndef BL2_RELEASE     /* it only writes logs */
static int worker(SceSize args, void *argp) {
	(void)args; (void)argp;
	SceUInt32 ticks = 0;
	int engine_logged = 0, engine_seen = 0;
	while (g_running) {
		sceKernelDelayThread(1000000);
		ticks++;
		if (!g_lean) {
			write_hitches();
			write_comp_throttle();
			write_throttle();
			write_frame();
			write_hud();
			write_phases();
			if (g_engine_this && !engine_logged && ++engine_seen == 10) { /* wait for it to settle */
				log_engine();
				engine_logged = 1;
			}
			if (ticks % 5 == 0) {
				write_classes();
				write_cuc();
				write_rays();
				write_script();
				write_hudprof();
				if (ticks == 30) {
					log_line("classes", g_class_count);
					log_line("pool bytes used", g_pool_used);
					log_line("shadow failures", g_shadow_fail);
				}
			}
		}
		if (g_pmu)
			pmu_tick(ticks);
		if (g_farcull && ticks % 30 == 0)
			farcull_log();
		if (g_bonefix)
			bonefix_write(ticks);
		if (g_drawcap && ticks % 15 == 0)
			drawcap_log();
		if (g_lootray && ticks % 15 == 0)
			lootray_log();
		if (g_rayfast && ticks % 15 == 0)
			rayfast_log();
		if (g_ahead)
			ahead_write(ticks);
		if (ticks % 15 == 0)
			forget_log();
		if (g_assist || g_cucskel_cycle || g_restcycle || g_inert_cycle || g_rl_cycle)
			as_log(ticks);
		if (g_inert && ticks % 15 == 0)
			in_log();
		if ((g_partrest || g_gunrest) && ticks % 15 == 0)
			rs_log();
		if (g_cuc_quiet && ticks % 15 == 0) {
			log_line("cucquiet: component update calls", g_cuc_calls);
			log_line("cucquiet: skipped in all", g_cuc_skipped);
			log_line("cucquiet: of those without a test", g_cuc_rested);
			log_line("cucquiet: quiet actors that changed", g_cuc_woken);
		}
		if (g_moverskip && ticks % 15 == 0)
			movers_log();
		if (g_slowcalls || g_load5s)
			slow_write(ticks);
		if (g_worldidle && ticks % 15 == 0)
			worldidle_log();
		if (g_corepin) {
			pin_watch();
			if (ticks % 30 == 0)
				pin_log();
		}
		if (g_novsync && ticks % 30 == 0) {
			log_line("novsync: immediate flips", g_flips_forced);
			log_line("novsync: waits skipped", g_waits_skipped);
			log_line("novsync: refused flips", g_flips_failed);
			log_line("novsync: last error", (SceUInt32)g_flip_last_err);
			log_line("novsync: stopped after errors", (SceUInt32)g_flip_broken);
		}
		if (g_hudlite && ticks % 30 == 0) {
			log_line("hudlite: HUD updates left out", g_lite_ticks_skipped);
			log_line("hudlite: HUD updates in all", g_gfx_tick_n);
			log_line("hudlite: most updates left out in a row", g_gfx_skip_run_max);
			log_line("hudlite: texture redraws held", g_lite_tex_held);
		}
		if (g_netskip && ticks % 30 == 0) {
			log_line("netskip: server network ticks", g_net_calls);
			log_line("netskip: left out", g_net_left_out);
			log_line("netskip: calls with someone connected", g_net_with_clients);
		}
		if (g_cucskel_cycle && ticks % 30 == 0) {
			log_line("cucskel phase off: calls", g_cucskel_ph_calls[0]);
			log_line("cucskel phase off: skipped", g_cucskel_ph_skipped[0]);
			log_line("cucskel phase on: calls", g_cucskel_ph_calls[1]);
			log_line("cucskel phase on: skipped", g_cucskel_ph_skipped[1]);
		}
		if (g_skelfar && ticks % 30 == 0) {
			log_line("skelfar: on-screen NPC mesh ticks", g_skelfar_seen);
			log_line("skelfar: of those far", g_skelfar_far);
			log_line("skelfar: skipped", g_skelfar_skipped);
			if (g_skelobj) {
				log_line("skelobj: world-object mesh ticks seen", g_skelobj_seen);
				log_line("skelobj: skipped", g_skelobj_skipped);
			}
			if (g_fdl_fast) {
				/* with fdldeep: phase 0 = fdlfast, phase 1 = fdldeep */
				log_line(g_fdl_deep ? "fdlfast: phase 0 (fdlfast) frames" : "fdlfast: game-walk frames", g_fdl_ph_calls[0]);
				log_line(g_fdl_deep ? "fdlfast: phase 0 (fdlfast) us" : "fdlfast: game-walk us", (SceUInt32)g_fdl_ph_us[0]);
				log_line(g_fdl_deep ? "fdlfast: phase 1 (fdldeep) frames" : "fdlfast: prefetch-phase frames", g_fdl_ph_calls[1]);
				log_line(g_fdl_deep ? "fdlfast: phase 1 (fdldeep) us" : "fdlfast: prefetch-phase us", (SceUInt32)g_fdl_ph_us[1]);
				log_line("fdlfast: frames walked by fill_fast", g_fdl_ph_frames_fast);
			}
			if (g_skellod) {
				log_line("skellod: on-screen mesh ticks looked at", g_skellod_seen);
				log_line("skellod: of those with several LODs", g_skellod_multi);
				log_line("skellod: left at LOD 0 for physics", g_skellod_phys);
				log_line("skellod: given a lower LOD", g_skellod_forced);
			}
			if (g_timing)
				skelstat_write();
		}
		if (g_loot_throttle && ticks % 30 == 0) {
			log_line("loot: ticks", g_loot_ticks);
			log_line("loot: ticks while moving", g_loot_moving);
			log_line("loot: ticks far and still", g_loot_far_still);
			log_line("loot: ticks skipped", g_loot_skipped);
		}
		if (g_gcmenu && ticks % 30 == 0) {
			log_line("gcmenu: collections moved into a pause", g_gc_moved);
			log_line("gcmenu: collections seen while paused", g_gc_in_pause);
			log_line("gcmenu: collections seen in play", g_gc_in_play);
		}
		if (g_gov && ticks % 30 == 0) {
			log_line("governor: gameplay frames", g_gov_frames);
			log_line("governor: frames tightened", g_gov_frames_on);
			log_line("governor: times it stepped in", g_gov_entries);
			if (g_govcycle) {
				log_line("governor: phase 0 frames (off)", g_gov_ph_frames[0]);
				log_line("governor: phase 1 frames (may act)", g_gov_ph_frames[1]);
				log_line("governor: phase 1 frames tightened", g_gov_ph_on[1]);
			}
		}
		if (g_streamslow && ticks % 30 == 0) {
			log_line("streamslow: stages of the game", g_stream_game);
			log_line("streamslow: stages now", g_stream_now);
			log_line("streamslow: request limit bytes", g_stream_limit);
			log_line("streamslow: update calls", g_stream_calls);
			log_line("streamslow: cycles started", g_stream_cycles);
			log_line("streamslow: whole-cycle calls (loading)", g_stream_everything);
		}
		if ((g_stream_cyc || g_stream_mode) && ticks % 15 == 0)
			stream_burst_log();
		if (g_compskip && ticks % 30 == 0)
			log_line("compskip: calls for actors being destroyed (passed to the game)", g_cuc_dying);
		if (g_cucpf_cycle && ticks % 30 == 0) {
			log_line("cucpfcycle phase off: calls", g_cucpf_ph_calls[0]);
			log_line("cucpfcycle phase off: skipped", g_cucpf_ph_skipped[0]);
			log_line("cucpfcycle phase on: calls", g_cucpf_ph_calls[1]);
			log_line("cucpfcycle phase on: skipped", g_cucpf_ph_skipped[1]);
			log_line("skip test: calls in list order", g_cuc_inorder);
			log_line("skip test: level starts found", g_cuc_level_starts);
			log_line("skip test: calls out of order", g_cuc_stray);
			log_line("skip test: full searches", g_cuc_searches);
		}
		if (g_compskip_cycle && ticks % 30 == 0) {
			log_line("compskipcycle phase off: calls", g_cs_ph_calls[0]);
			log_line("compskipcycle phase on: calls", g_cs_ph_calls[1]);
			log_line("compskipcycle phase on: skipped", g_cs_ph_skipped[1]);
		}
		if (g_lean) {
			/* the only record of a lean session: are the throttles still doing their work? */
			if (ticks % 30 == 0) {
				log_line("lean: frames", g_frame);
				log_line("lean: frames with the player known", g_frames_with_player);
				log_line("lean: classes with a wrapper", g_class_count);
				log_line("lean: far NPC ticks skipped", g_ticks_skipped);
				log_line("lean: off-screen skeletal ticks skipped", g_skel_skipped);
				log_line("lean: component update calls", g_cuc_calls);
				log_line("lean: component updates skipped", g_cuc_skipped);
				log_line("skip test: slow checks", g_cuc_slow);
				log_line("skip test: run because the actor moved", g_cuc_moved);
				log_line("skip test: calls in list order", g_cuc_inorder);
				log_line("skip test: level starts found", g_cuc_level_starts);
				log_line("skip test: calls out of order", g_cuc_stray);
				log_line("skip test: full searches", g_cuc_searches);
				if (g_cuc_cycle) {
					static const char *const pc[4] = { "cuc phase 0 calls", "cuc phase 1 calls", "cuc phase 2 calls", "cuc phase 3 calls" };
					static const char *const ps[4] = { "cuc phase 0 skipped", "cuc phase 1 skipped", "cuc phase 2 skipped", "cuc phase 3 skipped" };
					for (int p = 0; p < 4; p++) {
						log_line(pc[p], g_cuc_ph_calls[p]);
						log_line(ps[p], g_cuc_ph_skipped[p]);
					}
				}
			}
			continue;
		}

		SceUInt32 old = g_cur & 1;
		__atomic_store_n(&g_cur, old ^ 1, __ATOMIC_RELEASE);
		sceKernelDelayThread(2000); /* let a fill already running finish its update */
		Counters c = g_acc[old];
		sceClibMemset(&g_acc[old], 0, sizeof(Counters));

		char buf[256];
		Out o = { buf, 0, sizeof(buf) };
		out_u64(&o, sceKernelGetProcessTimeWide()); out_ch(&o, ',');
		out_u64(&o, c.calls);                       out_ch(&o, ',');
		out_u64(&o, c.fill_us);                     out_ch(&o, ',');
		out_u64(&o, c.fill_us_max);                 out_ch(&o, ',');
		out_u64(&o, c.level_actors);
		for (int g = 0; g < GROUPS; g++) { out_ch(&o, ','); out_u64(&o, c.actors[g]); }
		for (int g = 0; g < GROUPS; g++) { out_ch(&o, ','); out_u64(&o, c.comps[g]); }
		out_ch(&o, '\n');
		if (g_fd_csv >= 0)
			sceIoWrite(g_fd_csv, buf, o.len);
	}
	return 0;
}

#endif

/* ---- setup ---- */

#ifndef BL2_RELEASE
void _start() __attribute__((weak, alias("module_start")));
#endif
int module_start(SceSize argc, const void *args) {
	(void)argc; (void)args;

	sceIoMkdir("ux0:data", 0777);
	sceIoMkdir(OUT_DIR, 0777);
	/* file "plainonce": this start leaves the game as it is, nothing hooked; the file is used up (bl2prof has its own).
	 * A held button does not work: the pad gives nothing yet when the plugins load (sess112). */
	if (sceIoRemove(OUT_DIR "/plainonce") >= 0) {
		g_fd_log = sceIoOpen(OUT_DIR "/log-plain.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
		log_line("plain start: no hooks", 1);
		return SCE_KERNEL_START_SUCCESS;
	}
	sceIoRemove(OUT_DIR "/log-prev.txt");       /* the last session's log stays readable */
	sceIoRename(OUT_DIR "/log.txt", OUT_DIR "/log-prev.txt");
	g_fd_log = sceIoOpen(OUT_DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);

	bis_off("");
	if (g_bis_start == 6) {
		log_line("bisect: start without any hook", (SceUInt32)g_bis_start);
		return SCE_KERNEL_START_SUCCESS;
	}

	tai_module_info_t tinfo;
	tinfo.size = sizeof(tinfo);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &tinfo) < 0) {
		log_line("taiGetModuleInfo failed", 0);
		return SCE_KERNEL_START_SUCCESS;
	}
	SceKernelModuleInfo minfo;
	sceClibMemset(&minfo, 0, sizeof(minfo));
	minfo.size = sizeof(minfo);
	if (sceKernelGetModuleInfo(tinfo.modid, &minfo) < 0) {
		log_line("sceKernelGetModuleInfo failed", 0);
		return SCE_KERNEL_START_SUCCESS;
	}
	const unsigned char *code = (const unsigned char *)minfo.segments[0].vaddr;
	g_seg0 = (unsigned char *)minfo.segments[0].vaddr;
	g_seg1 = (unsigned char *)minfo.segments[1].vaddr;
	log_line("seg0", (SceUInt32)code);
	log_line("seg1", (SceUInt32)g_seg1);

	if (!code || sceClibMemcmp(code + FILL_OFFSET, fill_signature, sizeof(fill_signature)) != 0) {
		log_line("signature mismatch: not update 1.09, hook NOT installed", 0);
		return SCE_KERNEL_START_SUCCESS;
	}

	/* where this plugin's own code sits, to name its functions in bl2samp's samples
	 * (runtime address of a function - its address in the build's ELF + 0x81000000 = load base) */
	log_line("bl2tick module_start at", (SceUInt32)(void *)module_start);
	/* bl2samp stamps its samples with system time, everything else here uses process time */
	{
		SceUInt64 sys = sceKernelGetSystemTimeWide(), proc = sceKernelGetProcessTimeWide();
		log_line("system minus process time (low 32 bits)", (SceUInt32)(sys - proc));
	}

	/* lean mode: file "lean", unless a diagnostic switch asks for the measuring */
	SceIoStat st;
#ifndef BL2_RELEASE
	{
		static const char *const diag[] = {
			OUT_DIR "/timing", OUT_DIR "/rayprof", OUT_DIR "/hitchlog", OUT_DIR "/anatomy", OUT_DIR "/hudtest",
			OUT_DIR "/restest", OUT_DIR "/phases", OUT_DIR "/cucdiag", OUT_DIR "/hudprof", OUT_DIR "/hudcycle",
			OUT_DIR "/compcycle",
			/* bl2prof's test switches need this plugin's frame data too */
			"ux0:data/bl2prof/outlinecycle", "ux0:data/bl2prof/vsynccycle", "ux0:data/bl2prof/novsync",
			"ux0:data/bl2prof/pbsize", "ux0:data/bl2prof/gpu", "ux0:data/bl2prof/trace",
			"ux0:data/bl2prof/resscale", "ux0:data/bl2prof/quadfix",
		};
		int want = sceIoGetstat(OUT_DIR "/lean", &st) >= 0, any = 0;
		for (unsigned int i = 0; i < sizeof(diag) / sizeof(diag[0]); i++)
			if (sceIoGetstat(diag[i], &st) >= 0)
				any = 1;
		g_lean = want && !any;
		log_line("lean", (SceUInt32)g_lean);
		if (want && any)
			log_line("lean ignored: a diagnostic switch is set", 1);
	}
#endif

	static const char header[] =
		"t_us,calls,fill_us,fill_us_max,level_actors,a1,a2,a3,a4,c1,c2,c3,c4\n";
	if (!g_lean)
		g_fd_csv = sceIoOpen(OUT_DIR "/ticks.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_csv >= 0)
		sceIoWrite(g_fd_csv, header, sizeof(header) - 1);

	/* switches and runtime addresses for throttling */
	SW(g_timing, sceIoGetstat(OUT_DIR "/timing", &st) >= 0);

	/* "throttle" switch file; optional contents "<near> <far>" in Unreal units */
	SceUInt32 near = THROTTLE_NEAR_DEF, far = THROTTLE_FAR_DEF;
	SceUID tfd = sceIoOpen(OUT_DIR "/throttle", SCE_O_RDONLY, 0);
	g_throttle = tfd >= 0;
	if (tfd >= 0) {
		char txt[64];
		int n = sceIoRead(tfd, txt, sizeof(txt) - 1);
		sceIoClose(tfd);
		SceUInt32 vals[2] = { 0, 0 };
		int k = 0, in_num = 0;
		for (int i = 0; i < n && k < 2; i++) {
			if (txt[i] >= '0' && txt[i] <= '9') {
				vals[k] = vals[k] * 10 + (SceUInt32)(txt[i] - '0');
				in_num = 1;
			} else if (in_num) {
				k++;
				in_num = 0;
			}
		}
		if (in_num)
			k++;
		if (k >= 1 && vals[0] >= 500 && vals[0] <= 100000)
			near = vals[0];
		if (k >= 2 && vals[1] > near && vals[1] <= 200000)
			far = vals[1];
	}
	g_near_sq = (float)near * (float)near;
	g_near_sq_base = g_near_sq;
	g_far_sq = (float)far * (float)far;
	g_far_sq_base = g_far_sq;
	log_line("throttle near", near);
	log_line("throttle far", far);
	SW(g_skel_throttle, sceIoGetstat(OUT_DIR "/skelthrottle", &st) >= 0);
	SW(g_skelfar, sceIoGetstat(OUT_DIR "/skelfar", &st) >= 0);
	SW(g_skelfar_cycle, g_skelfar && sceIoGetstat(OUT_DIR "/skelfarcycle", &st) >= 0);
	log_line("skelfar", (SceUInt32)g_skelfar);
	log_line("skelfarcycle", (SceUInt32)g_skelfar_cycle);
	g_generic_tick = (TickFn)(g_seg0 + (GENERIC_TICK_ELF - ELF_BASE));
	SW(g_skelobj, g_skelfar && sceIoGetstat(OUT_DIR "/skelobj", &st) >= 0);   /* needs skelfar */
	SW(g_skelobj_cycle, g_skelobj && sceIoGetstat(OUT_DIR "/skelobjcycle", &st) >= 0);
	log_line("skelobj", (SceUInt32)g_skelobj);
	log_line("skelobjcycle", (SceUInt32)g_skelobj_cycle);
	SW(g_worldidle, g_skelobj && g_skel_throttle && sceIoGetstat(OUT_DIR "/worldidle", &st) >= 0);   /* needs skelobj */
	SW(g_worldidle_cycle, g_worldidle && sceIoGetstat(OUT_DIR "/worldidlecycle", &st) >= 0);
	log_line("worldidle", (SceUInt32)g_worldidle);
	log_line("worldidlecycle (4 s, odd = on)", (SceUInt32)g_worldidle_cycle);
	SW(g_skellod, sceIoGetstat(OUT_DIR "/skellod", &st) >= 0);
	SW(g_skellod_cycle, g_skellod && sceIoGetstat(OUT_DIR "/skellodcycle", &st) >= 0);
	log_line("skellod", (SceUInt32)g_skellod);
	log_line("skellodcycle", (SceUInt32)g_skellod_cycle);
	/* the game's helpers that fill_fast calls (all Thumb: the game reaches them with BL) */
	g_fdl_slack = (FdlSlackFn)(g_seg0 + ((FDL_CALC_SLACK_ELF | 1u) - ELF_BASE));
	g_fdl_place = (FdlPlaceFn)(g_seg0 + ((FDL_PLACE_ELF | 1u) - ELF_BASE));
	g_fdl_gm_init = (FdlVoidFn)(g_seg0 + ((FDL_GMALLOC_INIT | 1u) - ELF_BASE));
	g_fdl_cond_tick = (FdlCondTickFn)(g_seg0 + ((FDL_COND_TICK_ELF | 1u) - ELF_BASE));
	g_fdl_spawned_alt = (FdlAltFn)(g_seg0 + ((FDL_SPAWNED_ALT_ELF | 1u) - ELF_BASE));
	SW(g_fdl_fast, g_seg1 && sceIoGetstat(OUT_DIR "/fdlfast", &st) >= 0);
	SW(g_fdl_cycle, g_fdl_fast && sceIoGetstat(OUT_DIR "/fdlcycle", &st) >= 0);
	log_line("fdlfast", (SceUInt32)g_fdl_fast);
	log_line("fdlcycle", (SceUInt32)g_fdl_cycle);
	SW(g_fdl_deep, g_fdl_fast && sceIoGetstat(OUT_DIR "/fdldeep", &st) >= 0);
	log_line("fdldeep", (SceUInt32)g_fdl_deep);
	g_skel_tick = (CompTickFn)(g_seg0 + (SKEL_TICK_ELF - ELF_BASE));
	g_particle_tick = (CompTickFn)(g_seg0 + (PARTICLE_TICK_ELF - ELF_BASE));
	g_lightenv_tick = (CompTickFn)(g_seg0 + (LIGHTENV_TICK_ELF - ELF_BASE));
	g_loot_tick = (TickFn)(g_seg0 + (LOOT_TICK_ELF - ELF_BASE));
	SW(g_loot_throttle, sceIoGetstat(OUT_DIR "/lootthrottle", &st) >= 0);
	SW(g_loot_cycle, g_loot_throttle && sceIoGetstat(OUT_DIR "/lootcycle", &st) >= 0);
	log_line("lootthrottle", (SceUInt32)g_loot_throttle);
	log_line("lootcycle", (SceUInt32)g_loot_cycle);
	SW(g_comp_throttle, sceIoGetstat(OUT_DIR "/compthrottle", &st) >= 0);
	SW(g_comp_cycle, sceIoGetstat(OUT_DIR "/compcycle", &st) >= 0);
	g_comp_throttle_now = g_comp_throttle;
	log_line("compthrottle", (SceUInt32)g_comp_throttle);
	log_line("compcycle", (SceUInt32)g_comp_cycle);
	log_line("skelthrottle", (SceUInt32)g_skel_throttle);
	g_pawn_tick = (TickFn)(g_seg0 + (PAWN_TICK_ELF - ELF_BASE));
	g_aictrl_tick = (TickFn)(g_seg0 + (AICTRL_TICK_ELF - ELF_BASE));
	g_playerctrl_vt = (void **)(g_seg0 + (PLAYERCTRL_VT_ELF - ELF_BASE));
	log_line("throttle", (SceUInt32)g_throttle);
	log_line("timing", (SceUInt32)g_timing);

	farcull_init(tinfo.modid);
	bonefix_init(tinfo.modid);
	drawcap_init(tinfo.modid);
	fbfix_init(tinfo.modid);
	lootray_init(tinfo.modid);
	movers_init(tinfo.modid);
	rayfast_init(tinfo.modid);
	ahead_init(tinfo.modid);
	forget_init(tinfo.modid);
	slow_init();

	/* private pool for shadow vtables */
	SceUID blk = sceKernelAllocMemBlock("bl2tick_vt", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, POOL_SIZE, NULL);
	if (blk >= 0 && sceKernelGetMemBlockBase(blk, (void **)&g_pool) >= 0)
		log_line("vtable pool", (SceUInt32)g_pool);
	else
		log_line("vtable pool alloc FAILED (no per-class timing)", (SceUInt32)blk);

	/* timer overhead: the wrapper's two timer calls are included in every Tick measurement */
	SceUInt64 c0 = sceKernelGetProcessTimeWide();
	for (int i = 0; i < 1000; i++)
		(void)sceKernelGetProcessTimeWide();
	g_timer_overhead = (SceUInt32)(sceKernelGetProcessTimeWide() - c0); /* us per 1000 calls = ns per call */
	log_line("timer ns per call", g_timer_overhead);

	static const char theader[] =
		"t_us,frames,actor_ticks,candidates,skipped,frames_with_player,far,skel,skel_offscreen,skel_skipped,cuc_calls,cuc_skipped\n";
	if (!g_lean)
		g_fd_throttle = sceIoOpen(OUT_DIR "/throttle.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_throttle >= 0)
		sceIoWrite(g_fd_throttle, theader, sizeof(theader) - 1);

	static const char cheader[] = "t_us,idx,type,vtable,tick_fn,entries,calls,total_us,max_us\n";
	if (!g_lean)
		g_fd_classes = sceIoOpen(OUT_DIR "/classes.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_classes >= 0)
		sceIoWrite(g_fd_classes, cheader, sizeof(cheader) - 1);

	g_hook = taiHookFunctionOffset(&g_ref, tinfo.modid, 0, FILL_OFFSET, 1, hook_fill);
	log_line("hook tick gathering", (SceUInt32)g_hook);

	/* post-tick component update pass: counted always, skipped only with file "compskip" */
	SW(g_compskip, sceIoGetstat(OUT_DIR "/compskip", &st) >= 0);
	/* skip test: the look-ahead is off unless "cucprefetch" exists; "cuccycle" cycles it and the
	 * kept "never" results in 15 s phases (neither is a diagnostic switch: lean mode stays) */
	SW(g_cuc_cycle, sceIoGetstat(OUT_DIR "/cuccycle", &st) >= 0);
	SW(g_cuc_prefetch, sceIoGetstat(OUT_DIR "/cucprefetch", &st) >= 0);
	g_cuc_pf_on = g_cuc_prefetch;
	SW(g_cucpf_cycle, !g_cuc_cycle && sceIoGetstat(OUT_DIR "/cucpfcycle", &st) >= 0);
	if (g_cucpf_cycle)
		g_cuc_pf_on = 0;
	log_line("cucpfcycle", (SceUInt32)g_cucpf_cycle);
	log_line("cuccycle", (SceUInt32)g_cuc_cycle);
	log_line("cucprefetch", (SceUInt32)g_cuc_prefetch);
	SW(g_cuc_quiet, g_cuc_prefetch && !g_cuc_cycle && !g_cucpf_cycle && sceIoGetstat(OUT_DIR "/cucdiag", &st) < 0 &&
	                sceIoGetstat(OUT_DIR "/cucquiet", &st) >= 0);
	log_line("cucquiet", (SceUInt32)g_cuc_quiet);
	g_uci_fn = g_seg0 + (UCI_ELF - ELF_BASE);
	g_uci_alt_fn = g_seg0 + (UCI_ALT_ELF - ELF_BASE);
	g_stub_fn = g_seg0 + (STUB_ELF - ELF_BASE);
	g_skel_finish_fn = g_seg0 + (SKEL_FINISH_ELF - ELF_BASE);
	log_line("compskip", (SceUInt32)g_compskip);
	SW(g_compskip_cycle, g_compskip && sceIoGetstat(OUT_DIR "/compskipcycle", &st) >= 0);
	g_compskip_now = g_compskip && !g_compskip_cycle;
	log_line("compskipcycle", (SceUInt32)g_compskip_cycle);
	SW(g_cucskel, sceIoGetstat(OUT_DIR "/cucskel", &st) >= 0);
	SW(g_cucskel_cycle, g_cucskel && sceIoGetstat(OUT_DIR "/cucskelcycle", &st) >= 0);
	g_cucskel_now = g_cucskel && !g_cucskel_cycle;
	log_line("cucskel", (SceUInt32)g_cucskel);
	log_line("cucskelcycle", (SceUInt32)g_cucskel_cycle);
	SW(g_partrest, sceIoGetstat(OUT_DIR "/partrest", &st) >= 0);
	g_gunrest = g_fdl_fast && sceIoGetstat(OUT_DIR "/gunrest", &st) >= 0 &&
	            *(void **)(g_seg0 + (RS_WEAPON_VT - ELF_BASE) + 0x20C) == (void *)g_generic_tick;
	SW(g_restcycle, (g_partrest || g_gunrest) && sceIoGetstat(OUT_DIR "/restcycle", &st) >= 0);
	log_line("partrest", (SceUInt32)g_partrest);
	log_line("gunrest", (SceUInt32)g_gunrest);
	log_line("restcycle", (SceUInt32)g_restcycle);
	in_init(code);
	rl_init();
	{
		/* the rule rests on these bytes: "if (this->Attachments.Num != 0)" at the start of 0x812B3920 */
		static const unsigned char sf_sig[4] = { 0x2D, 0xE9, 0xF0, 0x4F };
		if (g_cucskel && sceClibMemcmp(code + (SKEL_FINISH_ELF - 1 - ELF_BASE), sf_sig, sizeof(sf_sig)) != 0) {
			g_cucskel = g_cucskel_now = 0;
			if (TESTS)
				g_cucskel_cycle = 0;
			log_line("cucskel: attachment function not as expected, rule OFF", 0);
		}
	}
	if (sceClibMemcmp(code + CUC_OFFSET, cuc_signature, sizeof(cuc_signature)) == 0) {
		g_hook_cuc = taiHookFunctionOffset(&g_ref_cuc, tinfo.modid, 0, CUC_OFFSET, 1, g_cucfast ? (void *)hook_cuc_front : (void *)hook_cuc);
		log_line("hook ConditionalUpdateComponents", (SceUInt32)g_hook_cuc);
	} else {
		log_line("ConditionalUpdateComponents signature mismatch, not hooked", 0);
	}

	/* raycast callers and class names */
	SW(g_rayprof, sceIoGetstat(OUT_DIR "/rayprof", &st) >= 0);
	log_line("rayprof", (SceUInt32)g_rayprof);
	if (g_rayprof) {
		if (sceClibMemcmp(code + RAY_OFFSET, ray_sig, sizeof(ray_sig)) == 0) {
			g_fd_rays = sceIoOpen(OUT_DIR "/rays.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
			g_hook_ray = taiHookFunctionOffset(&g_ref_ray, tinfo.modid, 0, RAY_OFFSET, 1, hook_ray);
		}
		log_line("hook raycast", (SceUInt32)g_hook_ray);
	}

	/* hitch log: FName lookups during slow group 0 calls */
	SW(g_hitchlog, sceIoGetstat(OUT_DIR "/hitchlog", &st) >= 0);
	log_line("hitchlog", (SceUInt32)g_hitchlog);
	if (g_hitchlog) {
		static const unsigned char fname_sig[8] = { 0x2D,0xE9,0xF0,0x47,0xAD,0xF6,0x98,0x4D };
		if (sceClibMemcmp(code + FNAME_OFFSET, fname_sig, sizeof(fname_sig)) == 0) {
			g_fd_hitch = sceIoOpen(OUT_DIR "/hitches.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
			g_hook_fname = taiHookFunctionOffset(&g_ref_fname, tinfo.modid, 0, FNAME_OFFSET, 1, hook_fname);
		}
		log_line("hook FName lookup", (SceUInt32)g_hook_fname);
	}

	/* anatomy run: script functions and name lookups */
	SW(g_anatomy, sceIoGetstat(OUT_DIR "/anatomy", &st) >= 0);
	log_line("anatomy", (SceUInt32)g_anatomy);
	if (g_anatomy) {
		static const unsigned char pi_sig[6] = { 0x2D,0xE9,0x70,0x4C,0x96,0xB0 };
		static const unsigned char fname_sig2[8] = { 0x2D,0xE9,0xF0,0x47,0xAD,0xF6,0x98,0x4D };
		if (sceClibMemcmp(code + PI_OFFSET, pi_sig, sizeof(pi_sig)) == 0) {
			g_fd_script = sceIoOpen(OUT_DIR "/script.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
			g_hook_pi = taiHookFunctionOffset(&g_ref_pi, tinfo.modid, 0, PI_OFFSET, 1, hook_pi);
		}
		log_line("hook ProcessInternal", (SceUInt32)g_hook_pi);
		if (g_hook_fname < 0 && sceClibMemcmp(code + FNAME_OFFSET, fname_sig2, sizeof(fname_sig2)) == 0)
			g_hook_fname = taiHookFunctionOffset(&g_ref_fname, tinfo.modid, 0, FNAME_OFFSET, 1, hook_fname_anat);
		log_line("hook FName lookup (anatomy)", (SceUInt32)g_hook_fname);
	}

	/* UI display: timed always, modes only with file "hudtest" */
	SW(g_hudtest, sceIoGetstat(OUT_DIR "/hudtest", &st) >= 0);
	log_line("hudtest", (SceUInt32)g_hudtest);
	SW(g_restest, sceIoGetstat(OUT_DIR "/restest", &st) >= 0 ? 1 : 0);
	log_line("restest", (SceUInt32)g_restest);
	if (!g_lean) { /* lean mode: the walk is not hooked at all (192 calls a frame) */
		int ok = 1;
		for (int i = 0; i < 16; i++)
			if ((code[HUD_DISPLAY_OFFSET + i] & hud_mask[i]) != (hud_sig[i] & hud_mask[i]))
				ok = 0;
		if (ok) {
			g_fd_hud = sceIoOpen(OUT_DIR "/hud.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
			static const char hheader[] = "t_us,mode,player,frames,top_calls,calls,skipped,us\n";
			if (g_fd_hud >= 0)
				sceIoWrite(g_fd_hud, hheader, sizeof(hheader) - 1);
			g_hook_hud = taiHookFunctionOffset(&g_ref_hud, tinfo.modid, 0, HUD_DISPLAY_OFFSET, 1, hook_hud);
		}
		log_line("hook UI display", (SceUInt32)g_hook_hud);
	}

	/* HUD breakdown ("hudprof", optional content: one digit = deepest nesting level timed) and the
	 * 15 s cycle of the two cheap cuts ("hudcycle") */
	{
		SceUID hfd = sceIoOpen(OUT_DIR "/hudprof", SCE_O_RDONLY, 0);
		SW(g_hudprof, hfd >= 0);
		if (hfd >= 0) {
			char d = 0;
			if (sceIoRead(hfd, &d, 1) == 1 && d >= '0' && d <= '9')
				g_hp_maxdepth = d - '0';
			sceIoClose(hfd);
		}
	}
	SW(g_hudcycle, sceIoGetstat(OUT_DIR "/hudcycle", &st) >= 0);
	log_line("hudprof", (SceUInt32)g_hudprof);
	log_line("hudcycle", (SceUInt32)g_hudcycle);
	/* both HUD cuts always on in gameplay; optional content "<update every> <texture every>" */
	{
		SceUID lfd = sceIoOpen(OUT_DIR "/hudlite", SCE_O_RDONLY, 0);
		g_hudlite = lfd >= 0;
		if (lfd >= 0) {
			char txt[32];
			int n = sceIoRead(lfd, txt, sizeof(txt) - 1);
			sceIoClose(lfd);
			SceUInt32 vals[2] = { 0, 0 };
			int k = 0, in_num = 0;
			for (int i = 0; i < n && k < 2; i++) {
				if (txt[i] >= '0' && txt[i] <= '9') {
					vals[k] = vals[k] * 10 + (SceUInt32)(txt[i] - '0');
					in_num = 1;
				} else if (in_num) {
					k++;
					in_num = 0;
				}
			}
			if (in_num)
				k++;
			if (k >= 1 && vals[0] >= 1 && vals[0] <= 3)
				g_hud_update_every = vals[0];
			if (k >= 2 && vals[1] >= 1 && vals[1] <= 16)
				g_hud_texture_every = vals[1];
		}
	}
	log_line("hudlite", (SceUInt32)g_hudlite);
	if (g_hudlite)
		g_hud_update_base = g_hud_update_every;
	/* load governor; optional content "<enter ms> <exit ms>" */
	{
		SceUID gfd = sceIoOpen(OUT_DIR "/governor", SCE_O_RDONLY, 0);
		g_gov = gfd >= 0;
		if (gfd >= 0) {
			char txt[32];
			int n = sceIoRead(gfd, txt, sizeof(txt) - 1);
			sceIoClose(gfd);
			SceUInt32 vals[2] = { 0, 0 };
			int k = 0, in_num = 0;
			for (int i = 0; i < n && k < 2; i++) {
				if (txt[i] >= '0' && txt[i] <= '9') {
					vals[k] = vals[k] * 10 + (SceUInt32)(txt[i] - '0');
					in_num = 1;
				} else if (in_num) {
					k++;
					in_num = 0;
				}
			}
			if (in_num)
				k++;
			if (k >= 2 && vals[0] >= 20 && vals[0] <= 60 && vals[1] >= 15 && vals[1] < vals[0]) {
				g_gov_enter_us = vals[0] * 1000;
				g_gov_exit_us = vals[1] * 1000;
			}
		}
		SW(g_govcycle, g_gov && sceIoGetstat(OUT_DIR "/govcycle", &st) >= 0);
		log_line("governor", (SceUInt32)g_gov);
		log_line("govcycle", (SceUInt32)g_govcycle);
		if (g_gov) {
			log_line("governor: enter above us", g_gov_enter_us);
			log_line("governor: leave below us", g_gov_exit_us);
		}
	}
	if (g_hudlite) {
		log_line("hudlite: update every", g_hud_update_every);
		log_line("hudlite: texture movies every", g_hud_texture_every);
	}
	if (g_hudprof || g_hudcycle || g_hudlite) {
		static const unsigned char gt_sig[16] = { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x08,0x8A,0x8F,0xB0,0x46,0xF6,0x64,0x11,0xC8,0xF2 };
		static const unsigned char rt_sig[16] = { 0x2D,0xE9,0xF0,0x41,0x96,0xB0,0x46,0xF6,0x64,0x18,0xC8,0xF2,0xD2,0x18,0xD8,0xF8 };
		static const unsigned char ad_sig[16] = { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x04,0x8A,0xAF,0xB0,0x46,0xF6,0x64,0x12,0xC8,0xF2 };
		static const unsigned char di_sig[16] = { 0x2D,0xE9,0xF0,0x47,0xEE,0xB0,0x46,0xF6,0x64,0x1A,0xC8,0xF2,0xD2,0x1A,0xDA,0xF8 };
		/* the canary address (movw/movt) is relocated: leave those bytes out */
		static const unsigned char m10[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0 };
		static const unsigned char m6[16]  = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF };
		int ok_gt = 1, ok_rt = 1, ok_ad = 1, ok_di = 1;
		for (int i = 0; i < 16; i++) {
			if ((code[GFX_TICK_OFFSET + i] & m10[i]) != (gt_sig[i] & m10[i])) ok_gt = 0;
			if ((code[GFX_RTEX_OFFSET + i] & m6[i]) != (rt_sig[i] & m6[i])) ok_rt = 0;
			if ((code[GFX_ADVANCE_OFFSET + i] & m10[i]) != (ad_sig[i] & m10[i])) ok_ad = 0;
			if ((code[GFX_DISPLAY_OFFSET + i] & m6[i]) != (di_sig[i] & m6[i])) ok_di = 0;
		}
		if (g_hudprof && g_pool) {
			/* may the kernel be asked whether an address is mapped? Checked on our own block and on an
			 * address nothing should be mapped at; names are only read if both answers are right */
			SceKernelMemBlockInfo in, out;
			sceClibMemset(&in, 0, sizeof(in));
			sceClibMemset(&out, 0, sizeof(out));
			in.size = sizeof(in);
			out.size = sizeof(out);
			unsigned char *probe = g_pool + 0x1234;
			int a = sceKernelGetMemBlockInfoByRange(probe, 16, &in);
			int b = sceKernelGetMemBlockInfoByRange((void *)0xBFF00000u, 16, &out);
			log_line("mem probe in our block", (SceUInt32)a);
			log_line("mem probe base", (SceUInt32)in.mappedBase);
			log_line("mem probe size", in.mappedSize);
			log_line("mem probe access", in.access);
			log_line("mem probe at 0xBFF00000", (SceUInt32)b);
			g_mem_probe = a >= 0 && b < 0 && in.mappedBase &&
			              (SceUInt32)in.mappedBase <= (SceUInt32)probe &&
			              (SceUInt32)in.mappedBase + in.mappedSize >= (SceUInt32)probe + 16;
			log_line("mem probe usable (sprite names)", (SceUInt32)g_mem_probe);
		}
		if (g_hudprof || g_hudcycle)
			g_fd_hp = sceIoOpen(OUT_DIR "/hudprof.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
		if (g_fd_hp >= 0) {
			char hdr[1024];
			Out h = { hdr, 0, sizeof(hdr) };
			out_str(&h, "cols,ph,t_us,phase,frames,fill_us,gfx_calls,gfx_us,gfx_skipped,adv_us,disp_calls,disp_us,"
			            "walk_us,tex_listed,tex_skipped");
			for (int k = 0; k < XH_COUNT; k++) { out_ch(&h, ','); out_str(&h, g_xdefs[k].name); }
			for (int g = 0; g < GAP_COUNT; g++) { out_ch(&h, ','); out_str(&h, g_gap_names[g]); }
			out_ch(&h, '\n');
			sceIoWrite(g_fd_hp, hdr, h.len);
		}
		if (ok_gt)
			g_hook_gtick = taiHookFunctionOffset(&g_ref_gtick, tinfo.modid, 0, GFX_TICK_OFFSET, 1, hook_gfx_tick);
		log_line("hook GFx engine tick", (SceUInt32)g_hook_gtick);
		if (ok_rt)
			g_hook_rtex = taiHookFunctionOffset(&g_ref_rtex, tinfo.modid, 0, GFX_RTEX_OFFSET, 1, hook_gfx_rtex);
		log_line("hook GFx render textures", (SceUInt32)g_hook_rtex);
		if (g_hudprof) {
			if (ok_ad)
				g_hook_adv = taiHookFunctionOffset(&g_ref_adv, tinfo.modid, 0, GFX_ADVANCE_OFFSET, 1, hook_gfx_advance);
			log_line("hook GFx movie advance", (SceUInt32)g_hook_adv);
			if (ok_di)
				g_hook_disp = taiHookFunctionOffset(&g_ref_disp, tinfo.modid, 0, GFX_DISPLAY_OFFSET, 1, hook_gfx_display);
			log_line("hook GFx movie display", (SceUInt32)g_hook_disp);
			log_line("hudprof depth", (SceUInt32)g_hp_maxdepth);
		}
	}

	/* the server's network tick only every 8th frame while nobody is connected */
	SW(g_netskip, sceIoGetstat(OUT_DIR "/netskip", &st) >= 0);
	log_line("netskip", (SceUInt32)g_netskip);
	if (g_netskip) {
		const unsigned char *p = code + NETSERVER_OFFSET;
		int ok = 1;
		for (int i = 0; i < 16; i++)
			if (p[i] != g_xdefs[XH_NET].sig[i])
				ok = 0;
		if (ok)
			g_hook_net = taiHookFunctionOffset(&g_ref_net, tinfo.modid, 0, NETSERVER_OFFSET, 1, hook_netserver);
		log_line("hook server network tick", (SceUInt32)g_hook_net);
	}

	/* garbage collection inside menus */
	SW(g_gcmenu, sceIoGetstat(OUT_DIR "/gcmenu", &st) >= 0);
	log_line("gcmenu", (SceUInt32)g_gcmenu);
	if (g_gcmenu) {
		const unsigned char *p = code + GC_HOOK_OFFSET;
		int ok = 1;
		for (int i = 0; i < 16; i++)
			if ((p[i] & g_xdefs[XH_POST_0D304].mask[i]) != (g_xdefs[XH_POST_0D304].sig[i] & g_xdefs[XH_POST_0D304].mask[i]))
				ok = 0;
		if (ok)
			g_hook_gc = taiHookFunctionOffset(&g_ref_gc, tinfo.modid, 0, GC_HOOK_OFFSET, 1, hook_gc_point);
		log_line("hook garbage collection point", (SceUInt32)g_hook_gc);
	}

	/* texture streaming in smaller slices; optional file content: the number of stages (5-30) */
	{
		SceUID sfd = sceIoOpen(OUT_DIR "/streamslow", SCE_O_RDONLY, 0);
		g_streamslow = sfd >= 0;
		if (sfd >= 0) {
			char txt[8];
			int n = sceIoRead(sfd, txt, sizeof(txt) - 1);
			sceIoClose(sfd);
			SceUInt32 v = 0;
			for (int i = 0; i < n && txt[i] >= '0' && txt[i] <= '9'; i++)
				v = v * 10 + (SceUInt32)(txt[i] - '0');
			if (v >= 5 && v <= 30)
				g_stream_want = v;
		}
	}
	log_line("streamslow", (SceUInt32)g_streamslow);
	if (g_streamslow) {
		static const unsigned char ss_sig[16] = { 0x2D,0xE9,0xF0,0x47,0x9A,0xB0,0x46,0xF6,0x64,0x1A,0xC8,0xF2,0xD2,0x1A,0xDA,0xF8 };
		static const unsigned char ss_mask[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF };
		const unsigned char *p = code + STREAM_UPDATE_OFFSET;
		int ok = 1;
		for (int i = 0; i < 16; i++)
			if ((p[i] & ss_mask[i]) != (ss_sig[i] & ss_mask[i]))
				ok = 0;
		if (ok)
			g_hook_stream = taiHookFunctionOffset(&g_ref_stream, tinfo.modid, 0, STREAM_UPDATE_OFFSET, 1, hook_stream);
		log_line("hook texture streaming update", (SceUInt32)g_hook_stream);
		log_line("streamslow: stages asked for (0 = twice the game's)", g_stream_want);
		if (g_hook_stream >= 0 && g_seg1) {
			SW(g_stream_cyc, sceIoGetstat(OUT_DIR "/streamcycle", &st) >= 0);
			SceUID mfd = sceIoOpen(OUT_DIR "/streammode", SCE_O_RDONLY, 0);
			if (mfd >= 0) {
				char ch = 0;
				if (sceIoRead(mfd, &ch, 1) == 1 && (ch == '1' || ch == '2') && !g_stream_cyc)
					g_stream_mode = ch - '0';
				sceIoClose(mfd);
			}
		}
		log_line("streamcycle", (SceUInt32)g_stream_cyc);
		log_line("streammode", (SceUInt32)g_stream_mode);
	}

	/* diagnostics: phase stream and per-class update pass timing */
	SW(g_phases, sceIoGetstat(OUT_DIR "/phases", &st) >= 0);
	log_line("phases", (SceUInt32)g_phases);
	if (g_phases)
		g_fd_phases = sceIoOpen(OUT_DIR "/phases.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	SW(g_cuc_diag, sceIoGetstat(OUT_DIR "/cucdiag", &st) >= 0);
	log_line("cucdiag", (SceUInt32)g_cuc_diag);
	if (g_cuc_diag) {
		g_fd_cuc = sceIoOpen(OUT_DIR "/cuc.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
		static const char uheader[] =
			"t_us,vtable,tick_fn,uci_fn,calls,us,max_us,comps,r_uci,r_unattached,r_dirty,r_finish,class\n";
		if (g_fd_cuc >= 0)
			sceIoWrite(g_fd_cuc, uheader, sizeof(uheader) - 1);
	}

	/* frame breakdown hooks, each only if its bytes match the 1.09 build; none in lean mode */
	if (!g_lean)
		g_fd_frame = sceIoOpen(OUT_DIR "/frame.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_frame >= 0) {
		char hdr[1024];
		Out h = { hdr, 0, sizeof(hdr) };
		out_str(&h, "t_us");
		for (int k = 0; k < XH_COUNT; k++) {
			out_ch(&h, ','); out_str(&h, g_xdefs[k].name); out_str(&h, "_calls");
			out_ch(&h, ','); out_str(&h, g_xdefs[k].name); out_str(&h, "_us");
			out_ch(&h, ','); out_str(&h, g_xdefs[k].name); out_str(&h, "_max");
		}
		out_ch(&h, '\n');
		sceIoWrite(g_fd_frame, hdr, h.len);
	}
	if (!g_lean)
		g_fd_gaps = sceIoOpen(OUT_DIR "/gaps.csv", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (g_fd_gaps >= 0) {
		char hdr[256];
		Out h = { hdr, 0, sizeof(hdr) };
		out_str(&h, "t_us");
		for (int g = 0; g < GAP_COUNT; g++) {
			out_ch(&h, ','); out_str(&h, g_gap_names[g]); out_str(&h, "_us");
			out_ch(&h, ','); out_str(&h, g_gap_names[g]); out_str(&h, "_max");
		}
		out_ch(&h, '\n');
		sceIoWrite(g_fd_gaps, hdr, h.len);
	}
	for (int k = 0; k < XH_COUNT; k++) {
		const unsigned char *p = code + g_xdefs[k].offset;
		int ok = !g_lean;
		for (int i = 0; i < 16; i++)
			if ((p[i] & g_xdefs[k].mask[i]) != (g_xdefs[k].sig[i] & g_xdefs[k].mask[i]))
				ok = 0;
		g_xhook[k] = ok ? taiHookFunctionOffset(&g_xref[k], tinfo.modid, 0, g_xdefs[k].offset, 1, g_xwraps[k])
		                : -1;
		if (!g_lean)
			log_line(g_xdefs[k].name, (SceUInt32)g_xhook[k]);
	}

	/* no refresh wait in gameplay: both hooks or none (an immediate flip with the wait still
	 * running would only add tearing) */
	SW(g_novsync, sceIoGetstat(OUT_DIR "/novsync", &st) >= 0);
	log_line("novsync", (SceUInt32)g_novsync);
	if (g_novsync) {
		g_hook_vblank = taiHookFunctionImport(&g_ref_vblank, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                      NID_sceDisplayWaitVblankStart, hook_vblank);
		log_line("hook sceDisplayWaitVblankStart", (SceUInt32)g_hook_vblank);
		if (g_hook_vblank >= 0) {
			g_hook_flip = taiHookFunctionImport(&g_ref_flip, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
			                                    NID_sceDisplaySetFrameBuf, hook_flip);
			log_line("hook sceDisplaySetFrameBuf", (SceUInt32)g_hook_flip);
		}
	}

	/* before the game makes its threads: the render thread's id is only seen here */
	SW(g_corepin, sceIoGetstat(OUT_DIR "/corepin", &st) >= 0);
	SW(g_corepin_cycle, g_corepin && !g_cuc_cycle && !g_cucpf_cycle && sceIoGetstat(OUT_DIR "/corepincycle", &st) >= 0);
	SW(g_pmu, sceIoGetstat(OUT_DIR "/pmu", &st) >= 0);
	log_line("pmu", (SceUInt32)g_pmu);
	if (TESTS && (g_corepin || g_pmu)) {
		g_hook_mkthread = taiHookFunctionImport(&g_ref_mkthread, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                        NID_sceKernelCreateThread, hook_mkthread);
		log_line("hook sceKernelCreateThread", (SceUInt32)g_hook_mkthread);
		if (g_hook_mkthread < 0)
			g_corepin = g_corepin_cycle = 0;
	}
	log_line("corepin", (SceUInt32)g_corepin);
	log_line("corepincycle", (SceUInt32)g_corepin_cycle);

	as_init();
	g_running = 1;
#ifndef BL2_RELEASE
	g_worker = sceKernelCreateThread("bl2tick_worker", worker, 0xBF, 0x4000, 0, 0, NULL);
	if (g_worker >= 0)
		sceKernelStartThread(g_worker, 0, NULL);
#endif
	if (g_anatomy && g_hook_pi >= 0) {
		/* above the game's threads (main 0xA0, audio 0x63): it must be able to look while they run */
		g_scan = sceKernelCreateThread("bl2tick_scan", script_sampler, 0x40, 0x1000, 0, 0, NULL);
		log_line("script sampler thread", (SceUInt32)g_scan);
		if (g_scan >= 0)
			sceKernelStartThread(g_scan, 0, NULL);
	}

	return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
	(void)argc; (void)args;
	g_running = 0;
	if (g_worker >= 0) {
		sceKernelWaitThreadEnd(g_worker, NULL, NULL);
		sceKernelDeleteThread(g_worker);
	}
	if (g_hook >= 0)
		taiHookRelease(g_hook, g_ref);
	if (g_hook_mkthread >= 0)
		taiHookRelease(g_hook_mkthread, g_ref_mkthread);
	for (int k = 0; k < XH_COUNT; k++)
		if (g_xhook[k] >= 0)
			taiHookRelease(g_xhook[k], g_xref[k]);
	if (g_hook_cuc >= 0)
		taiHookRelease(g_hook_cuc, g_ref_cuc);
	if (g_hook_hud >= 0)
		taiHookRelease(g_hook_hud, g_ref_hud);
	if (g_hook_fname >= 0)
		taiHookRelease(g_hook_fname, g_ref_fname);
	if (g_hook_ray >= 0)
		taiHookRelease(g_hook_ray, g_ref_ray);
	if (g_scan >= 0) {
		sceKernelWaitThreadEnd(g_scan, NULL, NULL);
		sceKernelDeleteThread(g_scan);
	}
	if (g_hook_pi >= 0)
		taiHookRelease(g_hook_pi, g_ref_pi);
	if (g_hook_vis >= 0)
		taiHookRelease(g_hook_vis, g_ref_vis);
	if (g_hook_net >= 0)
		taiHookRelease(g_hook_net, g_ref_net);
	if (g_hook_stream >= 0)
		taiHookRelease(g_hook_stream, g_ref_stream);
	if (g_hook_gc >= 0)
		taiHookRelease(g_hook_gc, g_ref_gc);
	if (g_hook_collect >= 0)
		taiHookRelease(g_hook_collect, g_ref_collect);
	if (g_hook_gtick >= 0)
		taiHookRelease(g_hook_gtick, g_ref_gtick);
	if (g_hook_rtex >= 0)
		taiHookRelease(g_hook_rtex, g_ref_rtex);
	if (g_hook_adv >= 0)
		taiHookRelease(g_hook_adv, g_ref_adv);
	if (g_hook_disp >= 0)
		taiHookRelease(g_hook_disp, g_ref_disp);
	if (g_hook_flip >= 0)
		taiHookRelease(g_hook_flip, g_ref_flip);
	if (g_hook_vblank >= 0)
		taiHookRelease(g_hook_vblank, g_ref_vblank);
	if (g_fd_frame >= 0)
		sceIoClose(g_fd_frame);
	if (g_fd_pmu >= 0)
		sceIoClose(g_fd_pmu);
	if (g_fd_csv >= 0)
		sceIoClose(g_fd_csv);
	if (g_fd_classes >= 0)
		sceIoClose(g_fd_classes);
	if (g_fd_log >= 0)
		sceIoClose(g_fd_log);
	return SCE_KERNEL_STOP_SUCCESS;
}
