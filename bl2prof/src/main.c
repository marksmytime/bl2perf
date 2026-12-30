/*
 * bl2prof: frame and thread profiler for Borderlands 2 (PS Vita).
 *
 * Hooks (main module imports only, so no game-specific offsets are needed):
 *   sceGxmDisplayQueueAddEntry - render thread finished submitting a frame
 *   sceDisplaySetFrameBuf      - frame flipped (called from the game's display
 *                                queue callback once the GPU is done with it)
 *   sceKernelCreateThread      - records game thread ids/names for CPU sampling
 *
 * A low-priority worker thread flushes everything to CSV once per second:
 *   ux0:data/bl2prof/sessNNN/frames.csv
 *   ux0:data/bl2prof/sessNNN/threads.csv
 *   ux0:data/bl2prof/sessNNN/log.txt
 *
 * With the bl2samp kernel plugin loaded, the worker also starts PC sampling of the
 * game's main thread (the thread that creates the engine threads) and writes
 *   ux0:data/bl2prof/sessNNN/samples.csv
 * The sampler is always started from the worker, never from a game thread: a thread
 * must not be sampled while it is inside a bl2samp syscall.
 *
 * L + R + SELECT starts a new segment (benchmark route checkpoint).
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/ctrl.h>
#include <taihen.h>
#include <arm_neon.h>

#include "nids.h"
#include "../../bl2samp/include/bl2samp.h"

#define ROOT_DIR        "ux0:data/bl2prof"
#define BIS_DIR ROOT_DIR
#ifdef BL2_RELEASE
#include "../../bl2perf/src/release.h"
/* no kernel plugin in the release */
#define bl2samp_start(...) (-1)
#define bl2samp_read(...)  (0)
#define bl2samp_stats(...) (-1)
#define bl2samp_stop()     (0)
#else
#include "bisect.h"
#endif
#define SAMPLE_HZ       250
#define SAMPLE_BATCH    128
#define FRAME_RING      4096        /* > 1 s of frames at 60 fps, power of 2 */
#define SUBMIT_RING     16          /* outstanding display-queue entries */
#define MAX_THREADS     64
#define POLL_US         50000       /* input poll period */
#define FLUSH_TICKS     20          /* flush every 20 polls = 1 s */
#define OUTBUF_SIZE     16384

#define MARKER_BUTTONS  (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT)

typedef struct {
	SceUInt32 frame;
	SceUInt32 segment;
	SceUInt64 t_flip;           /* process time, us */
	SceUInt32 dt;               /* flip-to-flip, us */
	SceUInt32 submit_to_flip;   /* us, 0 if unknown */
} FrameRec;

typedef struct {
	SceUID tid;                 /* 0 = slot not yet published */
	char name[32];
	SceUInt64 last_run;         /* runClocks at previous sample, us */
} ThreadRec;

/* ---- shared state ---- */

static FrameRec g_frames[FRAME_RING];
static SceUInt32 g_frame_head;  /* written by flip hook */
static SceUInt32 g_frame_tail;  /* written by worker */
static SceUInt32 g_frame_drops;

static SceUInt64 g_submits[SUBMIT_RING];
static SceUInt32 g_submit_head; /* written by render thread hook */
static SceUInt32 g_submit_tail; /* written by flip hook */
static SceUInt32 g_submit_drops;

static ThreadRec g_threads[MAX_THREADS];
static SceUInt32 g_thread_count;

static SceUInt32 g_segment;
static SceUInt32 g_frame_index;
static SceUInt64 g_last_flip;
static volatile int g_running;

static SceUID g_hook_flip = -1, g_hook_submit = -1, g_hook_thread = -1;
static tai_hook_ref_t g_ref_flip, g_ref_submit, g_ref_thread;

static SceUID g_worker = -1;
static SceUID g_fd_frames = -1, g_fd_threads = -1, g_fd_log = -1, g_fd_samples = -1;
static char g_session[64];

static SceUID g_main_tid;       /* first thread seen creating threads = game main thread */
static int g_sampling;

/* Lean mode (switch file "lean", ignored while a diagnostic switch of bl2prof or bl2tick is set):
 * for everyday play. No kernel sampler (it suspends the game's main thread 250 times a second), no
 * threads.csv, no frames.csv: log.txt gets one line every 5 s with the number of frames, the frames of
 * 40 ms or more and the longest frame. The segment marker (L + R + SELECT) still works. */
#ifdef BL2_RELEASE
enum { g_lean = 1 };
#else
static int g_lean;
#endif
static volatile SceUInt32 g_lean_frames, g_lean_slow, g_lean_max_us;
static const char *const g_diag_switches[] = {
	"ux0:data/bl2prof/outlinecycle", "ux0:data/bl2prof/vsynccycle", "ux0:data/bl2prof/novsync",
	"ux0:data/bl2prof/pbsize", "ux0:data/bl2prof/gpu", "ux0:data/bl2prof/trace",
	"ux0:data/bl2prof/resscale", "ux0:data/bl2prof/quadfix", "ux0:data/bl2prof/hudcensus", "ux0:data/bl2prof/hudrec", "ux0:data/bl2prof/hudreplay", "ux0:data/bl2prof/gxmdup",
	"ux0:data/bl2tick/timing", "ux0:data/bl2tick/rayprof", "ux0:data/bl2tick/hitchlog",
	"ux0:data/bl2tick/anatomy", "ux0:data/bl2tick/hudtest", "ux0:data/bl2tick/restest",
	"ux0:data/bl2tick/phases", "ux0:data/bl2tick/cucdiag", "ux0:data/bl2tick/hudprof",
	"ux0:data/bl2tick/hudcycle", "ux0:data/bl2tick/compcycle",
};
static SceUInt32 g_code_base, g_code_size;  /* runtime seg0 of the game module */

/* "deepsample" (2026-12-25): the main thread's whole call chains, 250 a second, with lean mode and every cut left as
 * in everyday play. samples.bin = Bl2SampDeep records, flips.bin = system time (32 bits) of every flip.
 * Needs the bl2samp kernel plugin of the same day or later (an older one refuses to start). */
static int g_deep;
#define DEEP_FLIPS 1024u                        /* power of 2 */
static SceUInt32 g_flip_t[DEEP_FLIPS], g_flip_w, g_flip_r;
static SceUID g_fd_flips = -1;

/* ---- tiny string helpers (no libc) ---- */

typedef struct {
	char *buf;
	SceSize len, cap;
} Out;

static void out_str(Out *o, const char *s) {
	while (*s && o->len < o->cap)
		o->buf[o->len++] = *s++;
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

static void out_ch(Out *o, char c) {
	if (o->len < o->cap)
		o->buf[o->len++] = c;
}

static void out_csv_name(Out *o, const char *s) {
	/* thread names are free-form; keep the CSV parseable */
	for (int i = 0; i < 32 && s[i]; i++)
		out_ch(o, (s[i] == ',' || s[i] == '\n' || s[i] == '\r') ? '_' : s[i]);
}

static void str_copy(char *dst, const char *src, SceSize cap) {
	SceSize i = 0;
	if (src)
		for (; i + 1 < cap && src[i]; i++)
			dst[i] = src[i];
	dst[i] = '\0';
}

static void write_out(SceUID fd, Out *o) {
	if (fd >= 0 && o->len)
		sceIoWrite(fd, o->buf, o->len);
	o->len = 0;
}

static void log_line(const char *msg, int value) {
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	out_str(&o, " ");
	out_str(&o, msg);
	out_str(&o, " 0x");
	for (int s = 28; s >= 0; s -= 4)
		out_ch(&o, "0123456789ABCDEF"[((SceUInt32)value >> s) & 0xF]);
	out_ch(&o, '\n');
	write_out(g_fd_log, &o);
}

static void out_hex32(Out *o, SceUInt32 v) {
	out_str(o, "0x");
	for (int s = 28; s >= 0; s -= 4)
		out_ch(o, "0123456789ABCDEF"[(v >> s) & 0xF]);
}

/* "<time> thread <kind> <name> prio 0x.. mask 0x.." */
static void log_thread(const char *kind, const char *name, int prio, int mask) {
	char buf[128];
	Out o = { buf, 0, sizeof(buf) };
	out_u64(&o, sceKernelGetProcessTimeWide());
	out_str(&o, " thread ");
	out_str(&o, kind);
	out_ch(&o, ' ');
	out_csv_name(&o, name ? name : "?");
	out_str(&o, " prio ");
	out_hex32(&o, (SceUInt32)prio);
	out_str(&o, " mask ");
	out_hex32(&o, (SceUInt32)mask);
	out_ch(&o, '\n');
	write_out(g_fd_log, &o);
}

/* ---- GPU timing, only with switch file ux0:data/bl2prof/gpu ----
 * Every GXM scene, display queue entry and GPU wait goes to scenes.bin (process time, low 32 bits).
 * A scene without notifications from the game gets ours, in the top of the notification region;
 * a polling thread notes when the GPU wrote them, so done times are about 1 ms late at worst. */
#define SCENE_RING    8192          /* power of 2 */
#define NOTIF_FIRST   384           /* of 512; the game's own are logged to check for overlap */
#define NOTIF_SCENES  64            /* in flight; two notifications each */
#define POLL_GPU_US   1000
#define DONE_TIMEOUT  1000000       /* us; a scene not done by then keeps done time 0 */

enum { REC_SCENE, REC_QUEUE, REC_FINISH, REC_NOTIF_WAIT };

typedef struct {
	SceUInt32 kind;
	SceUInt32 t_begin0, t_begin1;   /* sceGxmBeginScene enter/exit */
	SceUInt32 t_end0, t_end1;       /* sceGxmEndScene enter/exit; other kinds: the call's enter/exit */
	SceUInt32 t_vdone, t_fdone;     /* GPU finished vertex / fragment work */
	SceUInt32 own;                  /* bit 0 vertex notification ours, bit 1 fragment */
	volatile unsigned int *vaddr, *faddr;
	SceUInt32 vval, fval;
} SceneRec;

static int g_gpu;
static SceneRec g_scenes[SCENE_RING];
static SceUInt32 g_scene_head, g_scene_poll, g_scene_written, g_scene_drops;
static SceUInt32 g_begin0, g_begin1;
static SceGxmNotification g_notif[NOTIF_SCENES][2];
static volatile unsigned int *g_notif_region;
static SceUInt32 g_notif_seq, g_game_vnotif, g_game_fnotif, g_notif_overlap;
static SceUID g_hook_begin = -1, g_hook_end = -1, g_hook_finish = -1, g_hook_nwait = -1;
static tai_hook_ref_t g_ref_begin, g_ref_end, g_ref_finish, g_ref_nwait;
static SceUID g_gpu_poller = -1, g_fd_scenes = -1;

static SceUInt32 now32(void) {
	return (SceUInt32)sceKernelGetProcessTimeWide();
}

/* the slot is reserved here and published in order: scenes come from one thread at a time */
static void scene_publish(const SceneRec *r) {
	SceUInt32 head = __atomic_load_n(&g_scene_head, __ATOMIC_RELAXED);
	SceUInt32 written = __atomic_load_n(&g_scene_written, __ATOMIC_ACQUIRE);
	if (head - written >= SCENE_RING) {
		g_scene_drops++;
		return;
	}
	g_scenes[head & (SCENE_RING - 1)] = *r;
	__atomic_store_n(&g_scene_head, head + 1, __ATOMIC_RELEASE);
}

static void record_call(SceUInt32 kind, SceUInt32 t0, SceUInt32 t1) {
	SceneRec r;
	sceClibMemset(&r, 0, sizeof(r));
	r.kind = kind;
	r.t_end0 = t0;
	r.t_end1 = t1;
	scene_publish(&r);
}

static int notif_is_ours(const SceGxmNotification *n) {
	return g_notif_region && n->address >= g_notif_region + NOTIF_FIRST && n->address < g_notif_region + 512;
}

/* ---- draw trace, only with switch files gpu and trace: every GXM state change and the engine's
 * full-screen quads go to trace.bin for 120 ms out of every 5 s; surfaces and targets always. ---- */
#define TRACE_RECS       16384
#define TRACE_PERIOD_US  5000000u
#define TRACE_WINDOW_US  120000u
#define QUAD_OFFSET      0x3531DC   /* seg0: DrawDenormalizedQuad */

enum { TR_BEGIN = 1, TR_END, TR_VIEWPORT, TR_DRAW, TR_FRAGPROG, TR_TEXTURE, TR_SURFACE, TR_TARGET, TR_QUAD, TR_QUAD_INTS, TR_QUEUE,
       TR_VDATA, TR_VUNI, TR_FUNI };

typedef struct {
	SceUInt32 kind, t, a[8];
} TraceRec;

static int g_trace;
static volatile int g_trace_on;
static TraceRec g_trace_buf[TRACE_RECS];
static SceUInt32 g_trace_n, g_trace_lost;
static SceUID g_fd_trace = -1;
static SceUID g_hook_vp = -1, g_hook_draw = -1, g_hook_fp = -1, g_hook_tex = -1, g_hook_surf = -1, g_hook_rt = -1, g_hook_quad = -1;
static tai_hook_ref_t g_ref_vp, g_ref_draw, g_ref_fp, g_ref_tex, g_ref_surf, g_ref_rt, g_ref_quad;

static void trace(SceUInt32 kind, SceUInt32 a0, SceUInt32 a1, SceUInt32 a2, SceUInt32 a3,
                  SceUInt32 a4, SceUInt32 a5, SceUInt32 a6, SceUInt32 a7) {
	SceUInt32 i = __atomic_fetch_add(&g_trace_n, 1, __ATOMIC_RELAXED);
	if (i >= TRACE_RECS) {
		g_trace_lost++;
		return;
	}
	TraceRec *r = &g_trace_buf[i];
	r->t = now32();
	r->a[0] = a0; r->a[1] = a1; r->a[2] = a2; r->a[3] = a3;
	r->a[4] = a4; r->a[5] = a5; r->a[6] = a6; r->a[7] = a7;
	r->kind = kind;
}

static SceUInt32 fbits(float f) {
	union { float f; SceUInt32 u; } v;
	v.f = f;
	return v.u;
}

/* ---- resolution scaling, switch file ux0:data/bl2prof/resscale ----
 * The game draws straight into the display buffer, so below 100% the 3D image sits in its top left
 * and the rest of the buffer keeps stale pixels. The display hardware can scan out and stretch a
 * smaller area: show only that corner, and shrink the later full-screen viewports (HUD, effects)
 * so they land inside it. The display supports 480x272, 640x368, 720x408 and 960x544. */
#define SCREEN_PCT_SEG1  0xD7EAC    /* live ScreenPercentage */
static int g_resscale;
static int g_quadfix;               /* switch file "quadfix": the target-size change below, no visible effect so far */
static int g_nooutline, g_outlinecycle;
static volatile float *g_screen_pct;
static volatile int g_flip_err;

static float res_scale(void) {
	return g_resscale && g_screen_pct ? *g_screen_pct * 0.01f : 1.0f;
}

/* ---- refresh-wait test, switch files "vsynccycle" (15 s normal, 15 s without the wait) and
 * "novsync" (always without it); both only after the first segment marker, so menus, videos and
 * loading keep the wait ----
 * The game's display callback (0x814AF9F8) calls sceDisplaySetFrameBuf(fb, sync) and, when sync
 * is 1, sceDisplayWaitVblankStart(). With only two display buffers the GPU cannot start the next
 * frame's picture until that wait is over (re/hot-code.md, 2026-11-11). Without the wait: flip at
 * once (sync 0, the picture tears) and skip the wait, which releases the other buffer immediately.
 * Nothing in the game's memory is written; bUseVSync is only read for the log. */
#define USE_VSYNC_SEG1   0xD7EA8    /* GSystemSettings.bUseVSync */
#define SCREEN_W_SEG1    0x24A94    /* screen width; height follows */
static int g_vsynccycle, g_novsync;
static const char *g_seg1;
static volatile int g_skip_wait;        /* display thread: the last flip was forced immediate */
static volatile int g_force_broken;     /* forced flips kept failing: stop forcing */
static SceUInt32 g_sync_seen[2];        /* flips by the game's own sync argument */
static SceUInt32 g_forced, g_forced_err, g_wait_calls, g_wait_skipped;
static int g_last_force_err;
static SceUID g_hook_vblank = -1;
static tai_hook_ref_t g_ref_vblank;

static int wait_off_now(void) {
	if (g_force_broken || !(g_vsynccycle || g_novsync))
		return 0;
	if (__atomic_load_n(&g_segment, __ATOMIC_RELAXED) == 0)
		return 0;
	return g_novsync || ((SceUInt32)sceKernelGetProcessTimeWide() / 15000000u) % 2 == 1;
}

static int hook_vblank(void) {
	g_wait_calls++;
	if (g_skip_wait) {
		g_skip_wait = 0;
		g_wait_skipped++;
		return 0;
	}
	return TAI_CONTINUE(int, g_ref_vblank);
}

/* ---- parameter buffer size, switch file "pbsize" with a number of MB (16..96) ----
 * The game initialises GXM with a 13 MB parameter buffer (0x814AA758). In GPU-bound frames the
 * vertex stage of the next frame finishes only after the previous frame's fragment work is done
 * (re/hot-code.md, 2026-11-11); a full parameter buffer would explain that. This hook asks for a
 * larger one and falls back to the game's own size if GXM refuses, so the game always starts.
 * Free memory before and after is logged: it shows which pool the buffer comes from. */
static SceUInt32 g_pb_mb;
static SceUID g_hook_gxminit = -1;
static tai_hook_ref_t g_ref_gxminit;

static void log_free_memory(void) {
	SceKernelFreeMemorySizeInfo fm;
	sceClibMemset(&fm, 0, sizeof(fm));
	fm.size = sizeof(fm);
	if (sceKernelGetFreeMemorySize(&fm) >= 0) {
		log_line("free memory user", fm.size_user);
		log_line("free memory cdram", fm.size_cdram);
		log_line("free memory phycont", fm.size_phycont);
	}
}

static int hook_gxm_init(const SceGxmInitializeParams *params) {
	if (!params)
		return TAI_CONTINUE(int, g_ref_gxminit, params);
	log_line("gxm init: flags", (int)params->flags);
	log_line("gxm init: display queue max pending", (int)params->displayQueueMaxPendingCount);
	log_line("gxm init: callback data size", (int)params->displayQueueCallbackDataSize);
	log_line("gxm init: parameter buffer size", (int)params->parameterBufferSize);
	log_free_memory();

	SceKernelFreeMemorySizeInfo before, after;
	sceClibMemset(&before, 0, sizeof(before));
	before.size = sizeof(before);
	sceKernelGetFreeMemorySize(&before);

	int res = -1;
	if (g_pb_mb) {
		SceGxmInitializeParams q = *params;
		q.parameterBufferSize = g_pb_mb << 20;
		log_line("gxm init: asking for parameter buffer size", (int)q.parameterBufferSize);
		res = TAI_CONTINUE(int, g_ref_gxminit, &q);
		log_line("gxm init: result with the larger buffer", res);
		if (res >= 0) {
			/* keep it only if it came out of user memory: video memory is fully used by the game
			 * later (0 free in gameplay), so a buffer taken from there would starve it */
			sceClibMemset(&after, 0, sizeof(after));
			after.size = sizeof(after);
			sceKernelGetFreeMemorySize(&after);
			int half = (int)(q.parameterBufferSize / 2);
			if (before.size_cdram - after.size_cdram >= half || before.size_phycont - after.size_phycont >= half) {
				log_line("gxm init: larger buffer came from video memory, undone; terminate result", sceGxmTerminate());
				res = -1;
			}
		}
	}
	if (res < 0) {
		res = TAI_CONTINUE(int, g_ref_gxminit, params);
		log_line("gxm init: result with the game's own size", res);
	}
	sceClibMemset(&after, 0, sizeof(after));
	after.size = sizeof(after);
	sceKernelGetFreeMemorySize(&after);
	log_line("gxm init: user memory taken", before.size_user - after.size_user);
	log_line("gxm init: cdram taken", before.size_cdram - after.size_cdram);
	log_line("gxm init: phycont taken", before.size_phycont - after.size_phycont);
	log_free_memory();
	return res;
}

/* float arguments: typed call of the next link, see the TAI_CONTINUE note in bl2tick */
typedef void (*ViewportFn)(SceGxmContext *, float, float, float, float, float, float);
static void hook_viewport(SceGxmContext *c, float xo, float xs, float yo, float ys, float zo, float zs) {
	if (g_trace_on)
		trace(TR_VIEWPORT, fbits(xo), fbits(xs), fbits(yo), fbits(ys), fbits(zo), fbits(zs), 0, 0);
	float f = res_scale();
	if (f < 1.0f) {
		float axs = xs < 0 ? -xs : xs, ays = ys < 0 ? -ys : ys;
		/* only a viewport over the whole 960x544 buffer; the 3D view already has its smaller one */
		if (xo - axs < 1.0f && xo + axs > 959.0f && xo + axs < 962.0f && yo + ays > 543.0f && yo + ays < 546.0f) {
			xo *= f;
			xs *= f;
			yo *= f;
			ys *= f;
		}
	}
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_vp;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	((ViewportFn)(nx ? nx->func : cur->old))(c, xo, xs, yo, ys, zo, zs);
}

/* last vertex stream 0 and default uniform buffers, so small draws (full-screen passes) can be
 * dumped: 16 words of each, in two records */
static const SceUInt32 *g_stream0, *g_vuni, *g_funi;
static SceUID g_hook_vs = -1, g_hook_rvu = -1, g_hook_rfu = -1;
static tai_hook_ref_t g_ref_vs, g_ref_rvu, g_ref_rfu;

static int hook_vstream(SceGxmContext *c, unsigned int index, const void *data) {
	if (index == 0)
		g_stream0 = data;
	return TAI_CONTINUE(int, g_ref_vs, c, index, data);
}

static int hook_rvuni(SceGxmContext *c, void **buf) {
	int r = TAI_CONTINUE(int, g_ref_rvu, c, buf);
	g_vuni = (r >= 0 && buf) ? *buf : NULL;
	return r;
}

static int hook_rfuni(SceGxmContext *c, void **buf) {
	int r = TAI_CONTINUE(int, g_ref_rfu, c, buf);
	g_funi = (r >= 0 && buf) ? *buf : NULL;
	return r;
}

static void dump16(SceUInt32 kind, const SceUInt32 *p) {
	if (!p)
		return;
	trace(kind, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
	trace(kind, p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
}

static int hook_draw(SceGxmContext *c, SceGxmPrimitiveType prim, SceGxmIndexFormat fmt, const void *idx, unsigned int count) {
	if (g_trace_on) {
		trace(TR_DRAW, (SceUInt32)prim, count, 0, 0, 0, 0, 0, 0);
		if (count <= 6) {
			dump16(TR_VDATA, g_stream0);
			dump16(TR_VUNI, g_vuni);
			dump16(TR_FUNI, g_funi);
		}
	}
	return TAI_CONTINUE(int, g_ref_draw, c, prim, fmt, idx, count);
}

static void hook_fragprog(SceGxmContext *c, const SceGxmFragmentProgram *p) {
	if (g_trace_on)
		trace(TR_FRAGPROG, (SceUInt32)p, 0, 0, 0, 0, 0, 0, 0);
	TAI_CONTINUE(int, g_ref_fp, c, p);
}

static int hook_fragtex(SceGxmContext *c, unsigned int index, const SceGxmTexture *tex) {
	if (g_trace_on && tex)
		trace(TR_TEXTURE, index, (SceUInt32)sceGxmTextureGetData(tex), sceGxmTextureGetWidth(tex),
		      sceGxmTextureGetHeight(tex), (SceUInt32)sceGxmTextureGetFormat(tex), 0, 0, 0);
	return TAI_CONTINUE(int, g_ref_tex, c, index, tex);
}

static int hook_surface(SceGxmColorSurface *s, SceGxmColorFormat fmt, SceGxmColorSurfaceType type,
                        SceGxmColorSurfaceScaleMode scale, SceGxmOutputRegisterSize reg, unsigned int w,
                        unsigned int h, unsigned int stride, void *data) {
	trace(TR_SURFACE, (SceUInt32)s, (SceUInt32)fmt, (SceUInt32)type, (SceUInt32)scale, w, h, stride, (SceUInt32)data);
	return TAI_CONTINUE(int, g_ref_surf, s, fmt, type, scale, reg, w, h, stride, data);
}

static int hook_target(const SceGxmRenderTargetParams *p, SceGxmRenderTarget **rt) {
	int res = TAI_CONTINUE(int, g_ref_rt, p, rt);
	trace(TR_TARGET, p->width, p->height, p->scenesPerFrame, p->multisampleMode, p->flags,
	      rt ? (SceUInt32)*rt : 0, (SceUInt32)res, 0);
	return res;
}

/* DrawDenormalizedQuad: positions and UVs in s0-s7, sizes in the integer registers and on the stack */
static void hook_quad(int r0, int r1, int r2, int r3, float x, float y, float w, float h, float u, float v,
                      float su, float sv, float s8, float s9, float s10, float s11, float s12, float s13,
                      float s14, float s15, int st0, int st1, int st2, int st3) {
	if (g_trace_on) {
		trace(TR_QUAD, fbits(x), fbits(y), fbits(w), fbits(h), fbits(u), fbits(v), fbits(su), fbits(sv));
		trace(TR_QUAD_INTS, (SceUInt32)r0, (SceUInt32)r1, (SceUInt32)r2, (SceUInt32)r3, (SceUInt32)st0,
		      (SceUInt32)st1, fbits(s8), fbits(s9));
	}
	/* The view-sized quad (outlines) runs in the small viewport but gives the full buffer as its
	 * target, so its full-screen triangle reaches only 2 instead of 3 in clip space (trace, 2026-11-05)
	 * and the outlines cover 75% of the view. r2/r3 are the target size (r0/r1, the texture size,
	 * were tried first and changed nothing). Make the target the viewport's size. */
	/* Second trace: r2/r3 changed the UVs (1.5 -> 2), so r0/r1 set the position. Test cycle with
	 * the same 15 s clock as bl2tick's restest: phase 1 fixes the position (r0/r1), phase 2 skips
	 * this quad entirely, to see whether the offset outlines come from this pass at all. */
	/* Outline pass on/off (switch files "nooutline": always off, "outlinecycle": 15 s on, 15 s off).
	 * Identified by its last stack argument 53 and the view size; skipping it removes the outlines
	 * (2026-11-05). */
	if ((g_nooutline || g_outlinecycle) && st1 == 53 && r0 == 960 && r1 == 544 &&
	    w == 960.0f * res_scale() && h == 544.0f * res_scale()) {
		if (g_nooutline || (now32() / 15000000u) % 2 == 1)
			return;
	}
	float scale = res_scale();
	if (g_quadfix && scale < 1.0f && r0 == 960 && r1 == 544 && w == 960.0f * scale && h == 544.0f * scale) {
		SceUInt32 phase = (now32() / 15000000u) % 3;
		if (phase == 2) {
			if (g_trace_on)
				trace(TR_QUAD_INTS, 0xDEAD, 0, 0, 0, 0, 0, 0, 0);
			return;
		}
		r0 = (int)w;
		r1 = (int)h;
	}
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_quad;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	((void (*)(int, int, int, int, float, float, float, float, float, float, float, float, float, float,
	           float, float, float, float, float, float, int, int, int, int))(nx ? nx->func : cur->old))(
		r0, r1, r2, r3, x, y, w, h, u, v, su, sv, s8, s9, s10, s11, s12, s13, s14, s15, st0, st1, st2, st3);
}

static void flush_trace(void) {
	if (g_fd_trace < 0 || (now32() % TRACE_PERIOD_US) < TRACE_WINDOW_US + 200000u)
		return;
	SceUInt32 n = __atomic_load_n(&g_trace_n, __ATOMIC_ACQUIRE);
	if (n > TRACE_RECS)
		n = TRACE_RECS;
	if (n) {
		sceIoWrite(g_fd_trace, g_trace_buf, n * sizeof(TraceRec));
		__atomic_store_n(&g_trace_n, 0, __ATOMIC_RELEASE);
	}
}

static int hook_begin(SceGxmContext *context, unsigned int flags, const SceGxmRenderTarget *renderTarget,
                      const SceGxmValidRegion *validRegion, SceGxmSyncObject *vertexSync,
                      SceGxmSyncObject *fragmentSync, const SceGxmColorSurface *colorSurface,
                      const SceGxmDepthStencilSurface *depthStencil) {
	if (g_trace_on)
		trace(TR_BEGIN, flags, (SceUInt32)renderTarget, (SceUInt32)colorSurface,
		      colorSurface ? (SceUInt32)sceGxmColorSurfaceGetData(colorSurface) : 0,
		      (SceUInt32)depthStencil, 0, 0, 0);
	g_begin0 = now32();
	int res = TAI_CONTINUE(int, g_ref_begin, context, flags, renderTarget, validRegion, vertexSync,
	                       fragmentSync, colorSurface, depthStencil);
	g_begin1 = now32();
	return res;
}

static int hook_end(SceGxmContext *context, const SceGxmNotification *vn, const SceGxmNotification *fn) {
	SceneRec r;
	sceClibMemset(&r, 0, sizeof(r));
	r.kind = REC_SCENE;
	r.t_begin0 = g_begin0;
	r.t_begin1 = g_begin1;

	if (!g_notif_region) /* here, not at load: the game has initialized GXM by its first scene */
		g_notif_region = sceGxmGetNotificationRegion();

	SceUInt32 seq = g_notif_seq++;
	SceGxmNotification *mine = g_notif[seq % NOTIF_SCENES];
	unsigned int val = seq + 1;
	if (vn) {
		g_game_vnotif++;
		if (notif_is_ours(vn))
			g_notif_overlap++;
		r.vaddr = vn->address;
		r.vval = vn->value;
	} else if (g_notif_region) {
		mine[0].address = g_notif_region + NOTIF_FIRST + (seq % NOTIF_SCENES) * 2;
		mine[0].value = val;
		*mine[0].address = 0;
		vn = &mine[0];
		r.vaddr = mine[0].address;
		r.vval = val;
		r.own |= 1;
	}
	if (fn) {
		g_game_fnotif++;
		if (notif_is_ours(fn))
			g_notif_overlap++;
		r.faddr = fn->address;
		r.fval = fn->value;
	} else if (g_notif_region) {
		mine[1].address = g_notif_region + NOTIF_FIRST + (seq % NOTIF_SCENES) * 2 + 1;
		mine[1].value = val;
		*mine[1].address = 0;
		fn = &mine[1];
		r.faddr = mine[1].address;
		r.fval = val;
		r.own |= 2;
	}

	if (g_trace_on)
		trace(TR_END, 0, 0, 0, 0, 0, 0, 0, 0);
	r.t_end0 = now32();
	int res = TAI_CONTINUE(int, g_ref_end, context, vn, fn);
	r.t_end1 = now32();
	scene_publish(&r);
	return res;
}

static int hook_finish(SceGxmContext *context) {
	SceUInt32 t0 = now32();
	int res = TAI_CONTINUE(int, g_ref_finish, context);
	record_call(REC_FINISH, t0, now32());
	return res;
}

static int hook_nwait(const SceGxmNotification *n) {
	SceUInt32 t0 = now32();
	int res = TAI_CONTINUE(int, g_ref_nwait, n);
	record_call(REC_NOTIF_WAIT, t0, now32());
	return res;
}

/* notes GPU completion; records stop being touched once g_scene_poll has passed them */
static int gpu_poller(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (g_running) {
		sceKernelDelayThread(POLL_GPU_US);
		SceUInt32 now = now32();
		g_trace_on = g_trace && (now % TRACE_PERIOD_US) < TRACE_WINDOW_US;
		SceUInt32 head = __atomic_load_n(&g_scene_head, __ATOMIC_ACQUIRE);
		SceUInt32 tail = g_scene_poll;
		int contiguous = 1;
		for (SceUInt32 i = tail; i != head; i++) {
			SceneRec *r = &g_scenes[i & (SCENE_RING - 1)];
			if (r->kind == REC_SCENE) {
				if (!r->t_vdone && r->vaddr && *r->vaddr == r->vval)
					r->t_vdone = now;
				if (!r->t_fdone && r->faddr && *r->faddr == r->fval)
					r->t_fdone = now;
				if ((!r->t_fdone && r->faddr) && now - r->t_end1 < DONE_TIMEOUT)
					contiguous = 0;
			}
			if (contiguous)
				tail = i + 1;
		}
		__atomic_store_n(&g_scene_poll, tail, __ATOMIC_RELEASE);
	}
	return 0;
}

static void flush_scenes(void) {
	if (g_fd_scenes < 0)
		return;
	SceUInt32 w = g_scene_written;
	SceUInt32 p = __atomic_load_n(&g_scene_poll, __ATOMIC_ACQUIRE);
	while (w != p) {
		SceUInt32 at = w & (SCENE_RING - 1), n = p - w;
		if (n > SCENE_RING - at)
			n = SCENE_RING - at;
		sceIoWrite(g_fd_scenes, &g_scenes[at], n * sizeof(SceneRec));
		w += n;
	}
	__atomic_store_n(&g_scene_written, w, __ATOMIC_RELEASE);
}

#include "hudcensus.c"
#include "hudrec.c"
#include "unifast.c"
#include "gxmq.c"
#include "hudfast.c"
static SceUID open_csv(const char *file, const char *header);
#include "framegen.c"
#include "sharp.c"

/* ---- hooks ---- */

static int hook_submit(SceGxmSyncObject *oldBuffer, SceGxmSyncObject *newBuffer, const void *callbackData) {
	int late = g_gq_hud && g_lean && callbackData && gq_late();
	if (!late)
		GQ_SYNC();
	if (g_census)
		census_frame_end();
	fu_frame();
	sp_frame();     /* before gq_frame: it may empty the queue */
	gq_frame();
	fg_before_add(callbackData);
	if (late && fg_quiet()) {       /* the helper queues the frame for the display, after its EndScene */
		g_go[GQ_SUBMIT] = fast_next(g_ref_submit);
		gq_submit(oldBuffer, newBuffer, callbackData);
		return 0;
	}
	if (late)
		GQ_SYNC();
	if (g_lean) {
		int r = TAI_CONTINUE(int, g_ref_submit, oldBuffer, newBuffer, callbackData);
		fg_after_add(callbackData);
		return r;
	}
	SceUInt32 head = __atomic_load_n(&g_submit_head, __ATOMIC_RELAXED);
	SceUInt32 tail = __atomic_load_n(&g_submit_tail, __ATOMIC_ACQUIRE);
	if (head - tail < SUBMIT_RING) {
		g_submits[head % SUBMIT_RING] = sceKernelGetProcessTimeWide();
		__atomic_store_n(&g_submit_head, head + 1, __ATOMIC_RELEASE);
	} else {
		__atomic_add_fetch(&g_submit_drops, 1, __ATOMIC_RELAXED);
	}
	if (!g_gpu) {
		int r = TAI_CONTINUE(int, g_ref_submit, oldBuffer, newBuffer, callbackData);
		fg_after_add(callbackData);
		return r;
	}
	if (g_trace_on)
		trace(TR_QUEUE, 0, 0, 0, 0, 0, 0, 0, 0);
	SceUInt32 t0 = now32();
	int res = TAI_CONTINUE(int, g_ref_submit, oldBuffer, newBuffer, callbackData);
	record_call(REC_QUEUE, t0, now32());
	return res;
}

static int flip_inner(const SceDisplayFrameBuf *pParam, SceDisplaySetBufSync sync);
static int hook_flip(const SceDisplayFrameBuf *pParam, SceDisplaySetBufSync sync) {
	if (!g_fg)
		return flip_inner(pParam, sync);
	int r = flip_inner(pParam, sync);
	fg_present_end();
	return r;
}

static int flip_inner(const SceDisplayFrameBuf *pParam, SceDisplaySetBufSync sync) {
	SceUInt64 now = sceKernelGetProcessTimeWide();

	if (g_fg && pParam) {
		if (g_fg_state == 0)
			g_fg_disp = *pParam;    /* until the test starts: the intro may use another size */
		__atomic_store_n(&g_fg_disp_ok, 1, __ATOMIC_RELEASE);
	}
	if (g_deep) {
		SceUInt32 fw = g_flip_w;
		if (fw - __atomic_load_n(&g_flip_r, __ATOMIC_ACQUIRE) < DEEP_FLIPS) {
			g_flip_t[fw & (DEEP_FLIPS - 1)] = (SceUInt32)sceKernelGetSystemTimeWide();
			__atomic_store_n(&g_flip_w, fw + 1, __ATOMIC_RELEASE);
		}
	}
	if (g_lean) { /* three counters for the 5 s line in log.txt, nothing else */
		SceUInt32 dt = g_last_flip ? (SceUInt32)(now - g_last_flip) : 0;
		g_last_flip = now;
		g_frame_index++;
		g_lean_frames++;
		if (dt >= 40000)
			g_lean_slow++;
		if (dt > g_lean_max_us)
			g_lean_max_us = dt;
		if (fg_present(pParam))
			return 0;
		return TAI_CONTINUE(int, g_ref_flip, pParam, sync);
	}

	/* pair with the oldest outstanding submit (display queue is FIFO) */
	SceUInt32 s2f = 0;
	SceUInt32 stail = __atomic_load_n(&g_submit_tail, __ATOMIC_RELAXED);
	SceUInt32 shead = __atomic_load_n(&g_submit_head, __ATOMIC_ACQUIRE);
	if (stail != shead) {
		SceUInt64 t = g_submits[stail % SUBMIT_RING];
		s2f = (now > t) ? (SceUInt32)(now - t) : 0;
		__atomic_store_n(&g_submit_tail, stail + 1, __ATOMIC_RELEASE);
	}

	SceUInt32 head = __atomic_load_n(&g_frame_head, __ATOMIC_RELAXED);
	SceUInt32 tail = __atomic_load_n(&g_frame_tail, __ATOMIC_ACQUIRE);
	if (head - tail < FRAME_RING) {
		FrameRec *r = &g_frames[head % FRAME_RING];
		r->frame = g_frame_index;
		r->segment = __atomic_load_n(&g_segment, __ATOMIC_RELAXED);
		r->t_flip = now;
		r->dt = g_last_flip ? (SceUInt32)(now - g_last_flip) : 0;
		r->submit_to_flip = s2f;
		__atomic_store_n(&g_frame_head, head + 1, __ATOMIC_RELEASE);
	} else {
		__atomic_add_fetch(&g_frame_drops, 1, __ATOMIC_RELAXED);
	}
	g_frame_index++;
	g_last_flip = now;
	if ((unsigned int)sync < 2)
		g_sync_seen[sync]++;

	if (fg_present(pParam))
		return 0;
	const SceDisplayFrameBuf *use = pParam;
	SceDisplayFrameBuf fb;
	float f = res_scale();
	if (f < 1.0f && pParam) {
		fb = *pParam;
		if (f == 0.75f) {
			fb.width = 720;
			fb.height = 408;
		} else if (f == 0.5f) {
			fb.width = 480;
			fb.height = 272;
		}
		use = &fb;
	}

	/* refresh-wait test: flip at once and let hook_vblank skip the wait that follows */
	if (sync != SCE_DISPLAY_SETBUF_IMMEDIATE && wait_off_now()) {
		int res = TAI_CONTINUE(int, g_ref_flip, use, SCE_DISPLAY_SETBUF_IMMEDIATE);
		if (res >= 0) {
			g_forced++;
			g_skip_wait = 1;
			return res;
		}
		/* not accepted: show the frame the game's way, and give up after a few of these */
		g_last_force_err = res;
		if (++g_forced_err >= 8)
			g_force_broken = 1;
	}

	int res = TAI_CONTINUE(int, g_ref_flip, use, sync);
	if (res < 0 && use != pParam)
		g_flip_err = res;
	return res;
}

static void track_thread(SceUID tid, const char *name) {
	SceUInt32 slot = __atomic_fetch_add(&g_thread_count, 1, __ATOMIC_RELAXED);
	if (slot < MAX_THREADS) {
		ThreadRec *t = &g_threads[slot];
		str_copy(t->name, name, sizeof(t->name));
		t->last_run = 0;
		__atomic_store_n(&t->tid, tid, __ATOMIC_RELEASE);
	}
}

static int is_tracked(SceUID tid) {
	SceUInt32 count = __atomic_load_n(&g_thread_count, __ATOMIC_ACQUIRE);
	if (count > MAX_THREADS)
		count = MAX_THREADS;
	for (SceUInt32 i = 0; i < count; i++)
		if (__atomic_load_n(&g_threads[i].tid, __ATOMIC_ACQUIRE) == tid)
			return 1;
	return 0;
}

static SceUID hook_create_thread(const char *name, SceKernelThreadEntry entry, int initPriority,
                                 int stackSize, SceUInt attr, int cpuAffinityMask,
                                 const SceKernelThreadOptParam *option) {
	/* The UE3 game thread is the process main thread, created before this plugin
	 * loaded; it shows up here as the caller that spawns the engine's threads. */
	SceUID caller = sceKernelGetThreadId();
	if (caller > 0 && !__atomic_load_n(&g_main_tid, __ATOMIC_RELAXED))
		__atomic_store_n(&g_main_tid, caller, __ATOMIC_RELEASE);
	if (caller > 0 && !is_tracked(caller)) {
		SceKernelThreadInfo info;
		sceClibMemset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		track_thread(caller, sceKernelGetThreadInfo(caller, &info) >= 0 ? info.name : "caller");
	}

	SceUID tid = TAI_CONTINUE(SceUID, g_ref_thread, name, entry, initPriority, stackSize,
	                          attr, cpuAffinityMask, option);
	if (tid >= 0) {
		track_thread(tid, name);
		log_thread("new", name, initPriority, cpuAffinityMask);
	}
	return tid;
}

/* ---- worker ---- */

static void flush_frames(Out *o) {
	SceUInt32 tail = __atomic_load_n(&g_frame_tail, __ATOMIC_RELAXED);
	SceUInt32 head = __atomic_load_n(&g_frame_head, __ATOMIC_ACQUIRE);
	while (tail != head) {
		const FrameRec *r = &g_frames[tail % FRAME_RING];
		if (o->cap - o->len < 96)
			write_out(g_fd_frames, o);
		out_u64(o, r->frame);          out_ch(o, ',');
		out_u64(o, r->segment);        out_ch(o, ',');
		out_u64(o, r->t_flip);         out_ch(o, ',');
		out_u64(o, r->dt);             out_ch(o, ',');
		out_u64(o, r->submit_to_flip); out_ch(o, '\n');
		tail++;
	}
	__atomic_store_n(&g_frame_tail, tail, __ATOMIC_RELEASE);
	write_out(g_fd_frames, o);
}

static void flush_threads(Out *o, SceUInt64 now, SceUInt64 interval) {
	SceUInt32 count = __atomic_load_n(&g_thread_count, __ATOMIC_RELAXED);
	if (count > MAX_THREADS)
		count = MAX_THREADS;
	SceUInt32 seg = __atomic_load_n(&g_segment, __ATOMIC_RELAXED);

	for (SceUInt32 i = 0; i < count; i++) {
		ThreadRec *t = &g_threads[i];
		SceUID tid = __atomic_load_n(&t->tid, __ATOMIC_ACQUIRE);
		if (tid <= 0)
			continue;

		SceKernelThreadInfo info;
		sceClibMemset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetThreadInfo(tid, &info) < 0)
			continue; /* exited */

		SceUInt64 run = info.runClocks;
		SceUInt64 delta = (t->last_run && run >= t->last_run) ? run - t->last_run : 0;
		t->last_run = run;

		if (o->cap - o->len < 128)
			write_out(g_fd_threads, o);
		out_u64(o, seg);                         out_ch(o, ',');
		out_u64(o, now);                         out_ch(o, ',');
		out_u64(o, interval);                    out_ch(o, ',');
		out_u64(o, (SceUInt32)tid);              out_ch(o, ',');
		out_csv_name(o, t->name);                out_ch(o, ',');
		out_u64(o, (SceUInt32)info.currentCpuId); out_ch(o, ',');
		out_u64(o, (SceUInt32)info.currentPriority); out_ch(o, ',');
		out_u64(o, delta);                       out_ch(o, '\n');
	}
	write_out(g_fd_threads, o);
}

/* "samplert": sample the render thread instead of the main thread. The game creates a RenderingThread
 * twice during start-up (the first one exits); the newest one alive after 900 frames is taken. */
static int g_sample_rt;

static SceUID find_render_thread(void) {
	SceUInt32 count = __atomic_load_n(&g_thread_count, __ATOMIC_ACQUIRE);
	if (count > MAX_THREADS)
		count = MAX_THREADS;
	for (int i = (int)count - 1; i >= 0; i--) {
		SceUID tid = __atomic_load_n(&g_threads[i].tid, __ATOMIC_ACQUIRE);
		const char *n = g_threads[i].name;
		static const char want[] = "RenderingThread";
		int same = 1;
		for (int k = 0; k < (int)sizeof(want); k++)
			if (n[k] != want[k]) { same = 0; break; }
		if (tid <= 0 || !same)
			continue;
		SceKernelThreadInfo info;
		sceClibMemset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetThreadInfo(tid, &info) >= 0)
			return tid;
	}
	return 0;
}

/* Starts kernel sampling of the main thread (or the render thread) once it is known. Runs on the worker. */
static void sampling_poll(void) {
	if (g_sampling || g_fd_samples < 0)
		return;
	SceUID main_tid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
	if (g_sample_rt) {
		if (g_frame_index < 900)
			return;
		main_tid = find_render_thread();
		log_line("samplert: render thread", main_tid);
	}
	if (main_tid <= 0 || g_frame_index < 60) /* leave boot and early loading alone */
		return;
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	if (sceKernelGetThreadInfo(main_tid, &info) >= 0)
		log_thread("main", info.name, info.currentPriority, info.currentCpuAffinityMask);

	static Bl2SampRanges ranges;
	if (g_deep) {
		ranges.lo[0] = g_code_base;
		ranges.hi[0] = g_code_base + g_code_size;
		SceUID ids[128];
		SceSize count = 128;
		if (sceKernelGetModuleList(0xFF, ids, &count) >= 0)
			for (SceSize i = 0; i < count && i < 128; i++) {
				SceKernelModuleInfo mi;
				sceClibMemset(&mi, 0, sizeof(mi));
				mi.size = sizeof(mi);
				if (sceKernelGetModuleInfo(ids[i], &mi) < 0)
					continue;
				for (int k = 0; k < 4; k++)
					if (mi.segments[k].memsz) {
						char line[96];
						int len = sceClibSnprintf(line, sizeof(line), "module %s seg%d %08X %08X\n", mi.module_name, k,
						                          (unsigned int)mi.segments[k].vaddr, (unsigned int)mi.segments[k].memsz);
						sceIoWrite(g_fd_log, line, (SceSize)len);
					}
				if (sceClibStrncmp(mi.module_name, "bl2tick", 8) != 0)
					continue;
				ranges.lo[1] = (SceUInt32)mi.segments[0].vaddr;
				ranges.hi[1] = ranges.lo[1] + mi.segments[0].memsz;
			}
		log_line("deepsample: bl2tick at", ranges.lo[1]);
		log_line("deepsample: bl2tick end", ranges.hi[1]);
	}
	int res = g_deep ? bl2samp_start(main_tid, SAMPLE_HZ | BL2SAMP_DEEP, (unsigned int)&ranges, sizeof(ranges))
	                 : bl2samp_start(main_tid, SAMPLE_HZ, g_code_base, g_code_size);
	log_line("bl2samp_start main thread", res);
	g_sampling = res >= 0 ? 1 : -1; /* -1: failed, don't retry */
}

static void flush_samples(Out *o) {
	if (g_sampling != 1)
		return;
	if (g_deep) {
		static Bl2SampDeep deep[SAMPLE_BATCH];
		int got;
		while ((got = bl2samp_read((Bl2SampSample *)deep, SAMPLE_BATCH)) > 0) {
			sceIoWrite(g_fd_samples, deep, (SceSize)got * sizeof(deep[0]));
			if (got < SAMPLE_BATCH)
				break;
		}
		SceUInt32 w = __atomic_load_n(&g_flip_w, __ATOMIC_ACQUIRE);
		while (g_flip_r != w) {
			SceUInt32 at = g_flip_r & (DEEP_FLIPS - 1), n = w - g_flip_r;
			if (n > DEEP_FLIPS - at)
				n = DEEP_FLIPS - at;
			sceIoWrite(g_fd_flips, &g_flip_t[at], n * 4);
			__atomic_store_n(&g_flip_r, g_flip_r + n, __ATOMIC_RELEASE);
		}
		return;
	}
	static Bl2SampSample batch[SAMPLE_BATCH];
	SceUInt32 seg = __atomic_load_n(&g_segment, __ATOMIC_RELAXED);
	int n;
	while ((n = bl2samp_read(batch, SAMPLE_BATCH)) > 0) {
		for (int i = 0; i < n; i++) {
			if (o->cap - o->len < 160)
				write_out(g_fd_samples, o);
			out_u64(o, seg);              out_ch(o, ',');
			out_u64(o, batch[i].t_us);    out_ch(o, ',');
			out_u64(o, batch[i].pc);      out_ch(o, ',');
			out_u64(o, batch[i].lr);      out_ch(o, ',');
			out_u64(o, batch[i].flags);
			for (int k = 0; k < BL2SAMP_STACK; k++) {
				out_ch(o, ',');
				out_u64(o, batch[i].stack[k]);
			}
			out_ch(o, '\n');
		}
		if (n < SAMPLE_BATCH)
			break;
	}
	write_out(g_fd_samples, o);
}

static void log_sampler_stats(void) {
	if (g_sampling != 1)
		return;
	Bl2SampStats st;
	sceClibMemset(&st, 0, sizeof(st));
	if (bl2samp_stats(&st) < 0)
		return;
	log_line("bl2samp samples", (int)st.samples);
	log_line("bl2samp waits", (int)st.waits);
	log_line("bl2samp dropped", (int)st.dropped);
	log_line("bl2samp suspend_fail", (int)st.suspend_fail);
	log_line("bl2samp read_fail", (int)st.read_fail);
	log_line("bl2samp resume_fail", (int)st.resume_fail);
	log_line("bl2samp found_suspended", (int)st.found_suspended);
	log_line("bl2samp recovered", (int)st.recovered);
	log_line("bl2samp stack_fail", (int)st.stack_fail);
	log_line("bl2samp running", (int)st.running);
}

/* display settings, how the game flips, the refresh-wait test counters and free memory */
static void log_display_state(void) {
	if (g_seg1) {
		log_line("bUseVSync", *(const int *)(g_seg1 + USE_VSYNC_SEG1));
		log_line("screen width", *(const int *)(g_seg1 + SCREEN_W_SEG1));
		log_line("screen height", *(const int *)(g_seg1 + SCREEN_W_SEG1 + 4));
	}
	log_line("flips with the game's sync 0", (int)g_sync_seen[0]);
	log_line("flips with the game's sync 1", (int)g_sync_seen[1]);
	if (g_vsynccycle || g_novsync) {
		log_line("wait off: forced flips", (int)g_forced);
		log_line("wait off: forced flip errors", (int)g_forced_err);
		log_line("wait off: last error", g_last_force_err);
		log_line("wait off: stopped after errors", g_force_broken);
		log_line("vblank wait calls", (int)g_wait_calls);
		log_line("vblank waits skipped", (int)g_wait_skipped);
	}
	log_free_memory();
}

#ifdef BL2_RELEASE
/* what can only be done once the game has started the graphics: memory for the helper and the HUD copies */
static int worker(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (g_running) {
		sceKernelDelayThread(1000000);
		gq_log();
		sp_log();
		rec_retry_map();
	}
	return 0;
}
#else
static int worker(SceSize args, void *argp) {
	(void)args; (void)argp;
	static char buf[OUTBUF_SIZE];
	static char sbuf[OUTBUF_SIZE];
	Out o = { buf, 0, sizeof(buf) };
	Out so = { sbuf, 0, sizeof(sbuf) };
	SceUInt32 prev_buttons = 0, tick = 0, stat_ticks = 0;
	SceUInt64 last_flush = sceKernelGetProcessTimeWide();
	SceUInt32 reported_fdrops = 0, reported_sdrops = 0;

	while (g_running) {
		if (g_deep && g_sampling == 1)      /* close to the end if the game dies */
			for (int i = 0; i < 4; i++) {
				sceKernelDelayThread(POLL_US / 5);
				flush_samples(&so);
			}
		sceKernelDelayThread(g_deep && g_sampling == 1 ? POLL_US / 5 : POLL_US);

		SceCtrlData pad;
		if (sceCtrlPeekBufferPositive(0, &pad, 1) > 0) {
			SceUInt32 combo = pad.buttons & MARKER_BUTTONS;
			if (combo == MARKER_BUTTONS && (prev_buttons & MARKER_BUTTONS) != MARKER_BUTTONS) {
				SceUInt32 seg = __atomic_add_fetch(&g_segment, 1, __ATOMIC_RELAXED);
				log_line("segment", (int)seg);
				fg_toggle();
				sp_toggle();
			}
			prev_buttons = pad.buttons;
		}

		fast_poll();
		sampling_poll();
		flush_samples(&so);

		if (++tick < FLUSH_TICKS)
			continue;
		tick = 0;
		fu_log();
		gq_log();
		sp_log();

		if (g_lean) {
			/* "<time> frames5s <frames> <frames of 40 ms or more> <longest frame, us>" every 5 s */
			if (++stat_ticks % 5 == 0) {
				SceUInt32 fr = g_lean_frames, slow = g_lean_slow, mx = g_lean_max_us;
				g_lean_frames = 0;
				g_lean_slow = 0;
				g_lean_max_us = 0;
				char line[96];
				Out lo = { line, 0, sizeof(line) };
				out_u64(&lo, sceKernelGetProcessTimeWide());
				out_str(&lo, " frames5s ");
				out_u64(&lo, fr);   out_ch(&lo, ' ');
				out_u64(&lo, slow); out_ch(&lo, ' ');
				out_u64(&lo, mx);   out_ch(&lo, '\n');
				write_out(g_fd_log, &lo);
			}
			if (stat_ticks == 10 || stat_ticks % 60 == 0) {
				if (g_deep)
					log_sampler_stats();
				log_display_state();
				rec_log_live();
				fast_log();
			}
			fg_log();
			rec_retry_map();    /* "hudlive": the GPU mapping only works once GXM is up */
			continue;
		}

		/* after 10 s, then once a minute */
		if (++stat_ticks == 10 || stat_ticks % 60 == 0)
			log_sampler_stats();
		/* after 10 s, then every 30 s */
		if (stat_ticks == 10 || stat_ticks % 30 == 0) {
			log_display_state();
			census_log();
			rec_log();
			fast_log();
		}
		rec_retry_map();
		rec_check_textures();

		SceUInt64 now = sceKernelGetProcessTimeWide();
		flush_frames(&o);
		flush_threads(&o, now, now - last_flush);
		flush_scenes();
		flush_trace();
		last_flush = now;
		if (g_flip_err) {
			log_line("sceDisplaySetFrameBuf error with a smaller size", g_flip_err);
			g_flip_err = 0;
		}
		if (g_gpu && (stat_ticks == 10 || stat_ticks % 60 == 0)) {
			log_line("gxm scenes", (int)g_scene_head);
			log_line("gxm scene drops", (int)g_scene_drops);
			log_line("gxm scenes with game vertex notification", (int)g_game_vnotif);
			log_line("gxm scenes with game fragment notification", (int)g_game_fnotif);
			log_line("gxm notification overlap", (int)g_notif_overlap);
		}

		SceUInt32 fd = __atomic_load_n(&g_frame_drops, __ATOMIC_RELAXED);
		SceUInt32 sd = __atomic_load_n(&g_submit_drops, __ATOMIC_RELAXED);
		if (fd != reported_fdrops) { log_line("frame ring drops", (int)fd); reported_fdrops = fd; }
		if (sd != reported_sdrops) { log_line("submit ring drops (s2f unreliable)", (int)sd); reported_sdrops = sd; }
	}

	flush_frames(&o);
	flush_samples(&so);
	if (g_sampling == 1) {
		bl2samp_stop();
		log_sampler_stats();
	}
	return 0;
}
#endif

/* ---- setup ---- */

#ifdef BL2_RELEASE
static SceUID open_csv(const char *file, const char *header) {
	(void)header;
	return __builtin_strcmp(file, "log.txt") == 0 ? rel_log_open() : -1;
}
#else
static SceUID open_csv(const char *file, const char *header) {
	char path[96];
	Out o = { path, 0, sizeof(path) - 1 };
	out_str(&o, g_session);
	out_ch(&o, '/');
	out_str(&o, file);
	path[o.len] = '\0';

	SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd >= 0 && header) {
		SceSize len = 0;
		while (header[len])
			len++;
		sceIoWrite(fd, header, len);
	}
	return fd;
}
#endif

#ifdef BL2_RELEASE
static void make_session_dir(void) {}
#else
static void make_session_dir(void) {
	sceIoMkdir("ux0:data", 0777);
	sceIoMkdir(ROOT_DIR, 0777);
	for (SceUInt32 n = 0; n < 1000; n++) {
		Out o = { g_session, 0, sizeof(g_session) - 1 };
		out_str(&o, ROOT_DIR "/sess");
		out_ch(&o, '0' + (char)(n / 100));
		out_ch(&o, '0' + (char)(n / 10 % 10));
		out_ch(&o, '0' + (char)(n % 10));
		g_session[o.len] = '\0';

		SceIoStat st;
		if (sceIoGetstat(g_session, &st) < 0) {
			sceIoMkdir(g_session, 0777);
			return;
		}
	}
	/* 1000 sessions already: overwrite the last one */
}
#endif

#ifndef BL2_RELEASE
void _start() __attribute__((weak, alias("module_start")));
#endif
int module_start(SceSize argc, const void *args) {
	(void)argc; (void)args;

	if (sceIoRemove(ROOT_DIR "/plainonce") >= 0)
		return SCE_KERNEL_START_SUCCESS;        /* one start without hooks, see bl2tick */

	make_session_dir();
	g_fd_log = open_csv("log.txt", NULL);
	SceIoStat lst_dummy;
	{
		SceIoStat lst;
#ifndef BL2_RELEASE
		int want = sceIoGetstat(ROOT_DIR "/lean", &lst) >= 0, any = 0;
		for (unsigned int i = 0; i < sizeof(g_diag_switches) / sizeof(g_diag_switches[0]); i++)
			if (sceIoGetstat(g_diag_switches[i], &lst) >= 0)
				any = 1;
		g_lean = want && !any;
		log_line("lean", g_lean);
		if (want && any)
			log_line("lean ignored: a diagnostic switch is set", 1);
#endif
	}
	SW(g_sample_rt, sceIoGetstat(ROOT_DIR "/samplert", &lst_dummy) >= 0);
	log_line("samplert", g_sample_rt);
	SW(g_deep, g_lean && !g_sample_rt && sceIoGetstat(ROOT_DIR "/deepsample", &lst_dummy) >= 0);
	log_line("deepsample", g_deep);
	log_line("bisect: start", g_bis_start);
	if (g_deep) {
		g_fd_samples = open_csv("samples.bin", NULL);
		g_fd_flips = open_csv("flips.bin", NULL);
	}
	if (!g_lean) {
		g_fd_frames = open_csv("frames.csv", "frame,segment,t_us,dt_us,submit_to_flip_us\n");
		g_fd_threads = open_csv("threads.csv", "segment,t_us,interval_us,tid,name,cpu,priority,run_us\n");
		g_fd_samples = open_csv("samples.csv", "segment,t_us,pc,lr,flags,s0,s1,s2,s3,s4,s5\n");
	}

	/* runtime placement of the game module, to map sampled PCs back to the ELF */
	tai_module_info_t tinfo;
	tinfo.size = sizeof(tinfo);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &tinfo) >= 0) {
		SceKernelModuleInfo minfo;
		sceClibMemset(&minfo, 0, sizeof(minfo));
		minfo.size = sizeof(minfo);
		if (sceKernelGetModuleInfo(tinfo.modid, &minfo) >= 0) {
			g_code_base = (SceUInt32)minfo.segments[0].vaddr;
			g_code_size = minfo.segments[0].memsz;
			log_line("module seg0 vaddr", (int)minfo.segments[0].vaddr);
			log_line("module seg0 memsz", (int)minfo.segments[0].memsz);
			log_line("module seg1 vaddr", (int)minfo.segments[1].vaddr);
			g_screen_pct = (volatile float *)((char *)minfo.segments[1].vaddr + SCREEN_PCT_SEG1);
			g_seg1 = (const char *)minfo.segments[1].vaddr;
		}
	}

	g_hook_thread = taiHookFunctionImport(&g_ref_thread, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
	                                      NID_sceKernelCreateThread, hook_create_thread);
	log_line("hook sceKernelCreateThread", g_hook_thread);

	g_hook_submit = taiHookFunctionImport(&g_ref_submit, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
	                                      NID_sceGxmDisplayQueueAddEntry, hook_submit);
	log_line("hook sceGxmDisplayQueueAddEntry", g_hook_submit);

#ifndef BL2_RELEASE     /* counts frames for the log; the release has no use for it */
	g_hook_flip = taiHookFunctionImport(&g_ref_flip, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
	                                    NID_sceDisplaySetFrameBuf, hook_flip);
#endif
	log_line("hook sceDisplaySetFrameBuf", g_hook_flip);

	census_install();

	SceIoStat gst;
	SW(g_resscale, sceIoGetstat(ROOT_DIR "/resscale", &gst) >= 0);
	log_line("resolution scaling", g_resscale);
	SW(g_quadfix, sceIoGetstat(ROOT_DIR "/quadfix", &gst) >= 0);
	SW(g_nooutline, sceIoGetstat(ROOT_DIR "/nooutline", &gst) >= 0);
	SW(g_outlinecycle, sceIoGetstat(ROOT_DIR "/outlinecycle", &gst) >= 0);
	log_line("nooutline", g_nooutline);
	log_line("outlinecycle", g_outlinecycle);
	SW(g_vsynccycle, sceIoGetstat(ROOT_DIR "/vsynccycle", &gst) >= 0);
	SW(g_novsync, sceIoGetstat(ROOT_DIR "/novsync", &gst) >= 0);
	log_line("vsynccycle", g_vsynccycle);
	log_line("novsync", g_novsync);
	if (g_vsynccycle || g_novsync) {
		g_hook_vblank = taiHookFunctionImport(&g_ref_vblank, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                      NID_sceDisplayWaitVblankStart, hook_vblank);
		log_line("hook sceDisplayWaitVblankStart", g_hook_vblank);
		if (g_hook_vblank < 0)
			g_force_broken = 1; /* never flip at once while the wait still runs */
	}

	/* "pbsize": parameter buffer size in MB; the hook must be in place before the game's GXM init */
	SceUID pfd = sceIoOpen(ROOT_DIR "/pbsize", SCE_O_RDONLY, 0);
	if (pfd >= 0) {
		char txt[16];
		int n = sceIoRead(pfd, txt, sizeof(txt) - 1);
		sceIoClose(pfd);
		SceUInt32 mb = 0;
		for (int i = 0; i < n && txt[i] >= '0' && txt[i] <= '9'; i++)
			mb = mb * 10 + (SceUInt32)(txt[i] - '0');
		g_pb_mb = (mb >= 16 && mb <= 96) ? mb : 0;
		log_line("pbsize MB", (int)g_pb_mb);
		g_hook_gxminit = taiHookFunctionImport(&g_ref_gxminit, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                       NID_sceGxmInitialize, hook_gxm_init);
		log_line("hook sceGxmInitialize", g_hook_gxminit);
	}
	SW(g_gpu, sceIoGetstat(ROOT_DIR "/gpu", &gst) >= 0);
	log_line("gpu timing", g_gpu);
	if (g_resscale || (g_gpu && sceIoGetstat(ROOT_DIR "/trace", &gst) >= 0)) {
		g_hook_vp = taiHookFunctionImport(&g_ref_vp, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmSetViewport, hook_viewport);
		log_line("hook sceGxmSetViewport", g_hook_vp);
	}
	if (g_gpu) {
		g_fd_scenes = open_csv("scenes.bin", NULL);
		g_hook_begin = taiHookFunctionImport(&g_ref_begin, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                     NID_sceGxmBeginScene, hook_begin);
		log_line("hook sceGxmBeginScene", g_hook_begin);
		g_hook_end = taiHookFunctionImport(&g_ref_end, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                   NID_sceGxmEndScene, hook_end);
		log_line("hook sceGxmEndScene", g_hook_end);
		g_hook_finish = taiHookFunctionImport(&g_ref_finish, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                      NID_sceGxmFinish, hook_finish);
		log_line("hook sceGxmFinish", g_hook_finish);
		g_hook_nwait = taiHookFunctionImport(&g_ref_nwait, TAI_MAIN_MODULE, TAI_ANY_LIBRARY,
		                                     NID_sceGxmNotificationWait, hook_nwait);
		log_line("hook sceGxmNotificationWait", g_hook_nwait);

		SW(g_trace, sceIoGetstat(ROOT_DIR "/trace", &gst) >= 0);
		log_line("draw trace", g_trace);
		if (g_trace) {
			g_fd_trace = open_csv("trace.bin", NULL);
			g_hook_draw = taiHookFunctionImport(&g_ref_draw, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmDraw, hook_draw);
			log_line("hook sceGxmDraw", g_hook_draw);
			g_hook_fp = taiHookFunctionImport(&g_ref_fp, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmSetFragmentProgram, hook_fragprog);
			log_line("hook sceGxmSetFragmentProgram", g_hook_fp);
			g_hook_tex = taiHookFunctionImport(&g_ref_tex, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmSetFragmentTexture, hook_fragtex);
			log_line("hook sceGxmSetFragmentTexture", g_hook_tex);
			g_hook_surf = taiHookFunctionImport(&g_ref_surf, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmColorSurfaceInit, hook_surface);
			log_line("hook sceGxmColorSurfaceInit", g_hook_surf);
			g_hook_rt = taiHookFunctionImport(&g_ref_rt, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmCreateRenderTarget, hook_target);
			log_line("hook sceGxmCreateRenderTarget", g_hook_rt);
			g_hook_vs = taiHookFunctionImport(&g_ref_vs, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmSetVertexStream, hook_vstream);
			log_line("hook sceGxmSetVertexStream", g_hook_vs);
			g_hook_rvu = taiHookFunctionImport(&g_ref_rvu, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmReserveVertexDefaultUniformBuffer, hook_rvuni);
			log_line("hook sceGxmReserveVertexDefaultUniformBuffer", g_hook_rvu);
			g_hook_rfu = taiHookFunctionImport(&g_ref_rfu, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmReserveFragmentDefaultUniformBuffer, hook_rfuni);
			log_line("hook sceGxmReserveFragmentDefaultUniformBuffer", g_hook_rfu);
		}
	}
	if (g_resscale || g_trace || g_nooutline || g_outlinecycle) {
		static const unsigned char quad_sig[8] = { 0x2D,0xE9,0xE0,0x41,0x2D,0xED,0x0A,0x8A };
		if (g_code_base && sceClibMemcmp((void *)(g_code_base + QUAD_OFFSET), quad_sig, sizeof(quad_sig)) == 0) {
			g_hook_quad = taiHookFunctionOffset(&g_ref_quad, tinfo.modid, 0, QUAD_OFFSET, 1, hook_quad);
			log_line("hook DrawDenormalizedQuad", g_hook_quad);
		} else {
			log_line("DrawDenormalizedQuad signature mismatch", 0);
		}
	}

	fg_init(tinfo.modid);
	sp_init();

	g_running = 1;
	gq_start();
	if (g_fg)
		sceKernelStartThread(g_fg_poller, 0, NULL);
	/* 0xBF = lowest user priority; never compete with game threads */
	g_worker = sceKernelCreateThread("bl2prof_worker", worker, 0xBF, 0x4000, 0, 0, NULL);
	log_line("worker thread", g_worker);
	if (g_worker >= 0)
		sceKernelStartThread(g_worker, 0, NULL);
	if (TESTS && g_gpu) {
		/* high priority so busy game threads do not delay the done times; it wakes briefly */
		g_gpu_poller = sceKernelCreateThread("bl2prof_gpu", gpu_poller, 0x40, 0x1000, 0, 0, NULL);
		log_line("gpu poller thread", g_gpu_poller);
		if (g_gpu_poller >= 0)
			sceKernelStartThread(g_gpu_poller, 0, NULL);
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

	gq_stop();
	if (g_fg_poller >= 0) {
		sceKernelWaitThreadEnd(g_fg_poller, NULL, NULL);
		sceKernelDeleteThread(g_fg_poller);
	}
	if (g_gpu_poller >= 0) {
		sceKernelWaitThreadEnd(g_gpu_poller, NULL, NULL);
		sceKernelDeleteThread(g_gpu_poller);
	}
	if (g_hook_vs >= 0)     taiHookRelease(g_hook_vs, g_ref_vs);
	if (g_hook_rvu >= 0)    taiHookRelease(g_hook_rvu, g_ref_rvu);
	if (g_hook_rfu >= 0)    taiHookRelease(g_hook_rfu, g_ref_rfu);
	if (g_hook_quad >= 0)   taiHookRelease(g_hook_quad, g_ref_quad);
	if (g_hook_rt >= 0)     taiHookRelease(g_hook_rt, g_ref_rt);
	if (g_hook_surf >= 0)   taiHookRelease(g_hook_surf, g_ref_surf);
	if (g_hook_tex >= 0)    taiHookRelease(g_hook_tex, g_ref_tex);
	if (g_hook_fp >= 0)     taiHookRelease(g_hook_fp, g_ref_fp);
	if (g_hook_draw >= 0)   taiHookRelease(g_hook_draw, g_ref_draw);
	if (g_hook_vp >= 0)     taiHookRelease(g_hook_vp, g_ref_vp);
	if (g_hook_begin >= 0)  taiHookRelease(g_hook_begin, g_ref_begin);
	if (g_hook_end >= 0)    taiHookRelease(g_hook_end, g_ref_end);
	if (g_hook_finish >= 0) taiHookRelease(g_hook_finish, g_ref_finish);
	if (g_hook_nwait >= 0)  taiHookRelease(g_hook_nwait, g_ref_nwait);
	if (g_hook_setview >= 0) taiHookRelease(g_hook_setview, g_ref_setview);
	if (g_hook_time >= 0)   taiHookRelease(g_hook_time, g_ref_time);
	if (g_hook_fgv >= 0)    taiHookRelease(g_hook_fgv, g_ref_fgv);
	if (g_hook_vblank >= 0) taiHookRelease(g_hook_vblank, g_ref_vblank);
	if (g_hook_gxminit >= 0) taiHookRelease(g_hook_gxminit, g_ref_gxminit);
	if (g_fd_scenes >= 0)   sceIoClose(g_fd_scenes);
	if (g_hook_pad >= 0)    taiHookRelease(g_hook_pad, g_ref_pad);
	if (g_hook_flip >= 0)   taiHookRelease(g_hook_flip, g_ref_flip);
	if (g_hook_submit >= 0) taiHookRelease(g_hook_submit, g_ref_submit);
	if (g_hook_thread >= 0) taiHookRelease(g_hook_thread, g_ref_thread);
	census_release();
	rec_release();

	if (g_fd_frames >= 0)  sceIoClose(g_fd_frames);
	if (g_fd_threads >= 0) sceIoClose(g_fd_threads);
	if (g_fd_samples >= 0) sceIoClose(g_fd_samples);
	if (g_fd_flips >= 0)   sceIoClose(g_fd_flips);
	if (g_ft_fd >= 0)      sceIoClose(g_ft_fd);
	if (g_fd_log >= 0)     sceIoClose(g_fd_log);

	return SCE_KERNEL_STOP_SUCCESS;
}
