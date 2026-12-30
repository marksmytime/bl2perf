/*
 * Frame generation, step 2: show an extra picture between two real ones, evenly (switch file "fgshow", needs "hudlive")
 *
 * Step 1 (2026-12-24, sess132; source in build/old-src-framegen-fgtest.c.txt) measured the pass: 1.75 ms of GPU time.
 * Here the extra picture is still a plain copy of the finished one, so motion looks no smoother; what is tested is the timing.
 * On from the start; L + R + SELECT switches it off and on again (a green or red square for 1.5 s, top left). 10 s blocks are for the log.
 * While on:
 *   render thread, at sceGxmDisplayQueueAddEntry: copy the finished picture (pass on the GPU) into one of our three pictures,
 *   display thread, in the game's display callback (hook_flip): real picture at the next refresh, ours one refresh later.
 * So 30 real + 30 extra pictures a second, or a real one held longer when the game is late. The callback runs for one to
 * two refreshes, and the render thread waits after AddEntry until the callback of the frame before has finished: with only
 * two display buffers the game would otherwise draw into a picture that is still to be shown.
 *
 * The display only takes physically contiguous memory (step 1: 0x80024003 for ordinary user memory) and the game takes all
 * of it at start, so 4 MB are reserved in module_start. The game's pools ask for 1 MB less until it fits (0x814A96FA).
 * (sess133: contiguous main memory was refused too, 0x80290002, so module_start now tries kinds of memory until the display takes one.)
 *
 * sess134: video memory is accepted and the timing is even (892 of 896 extra pictures up for exactly one refresh). An
 * immediate flip to a picture of another pitch is refused (0x80290006), so ours now have the game's pitch, 1024.
 *
 * Step 3 (2026-12-25): the extra picture for frame n is drawn when frame n + 1 begins its main scene, because its camera is
 * known then (matrix at 0x82205630, 7 to 12 ms after frame n was queued). In one scene of ours, with frame n's depth loaded:
 *   1. frame n without its HUD, not moved,
 *   2. the same moved half-way to the next camera (turning and zoom; walking is not in that matrix), but not where either the
 *      target or the source belongs to the weapon (mask below): the weapon stays still and leaves no copy of itself,
 *   3. in a second scene the HUD from the recorder (hudrec.c), and what the game drew after it (subtitles), not moved.
 * sess136 (first version): the HUD's shaders write 64 bits per pixel, so they need a surface set up for that (purple noise on
 * a 32-bit one); the weapon in the moved picture showed beside the real one; subtitles were missing in the extra pictures.
 * Weapon mask, made with the picture without HUD: the weapon has depths of its own (10 to 15 units, the world starts at 150).
 * Alpha 0 = weapon. 180x102 with 3 pixels more all round for its outline, then holes up to 64 pixels are closed (90x51), so
 * the glass of a sight and its red cross count as weapon.
  * The picture without the HUD: at the HUD's marker the game's scene is ended, copied and begun again (tested in sess135).
 * When something needed is missing (menu, no recording, draws after the HUD), it is a plain copy as in step 2.
 * "fgcap": on blocks record bursts of 3 frames to fg-cap3.bin: finished, without HUD, depth, extra picture.
  * One log line per block, see fg_log. Any error turns the test off for the session and is logged with its step.
 * All GXM and display calls here are this plugin's own imports, which are not hooked, so the shadow state in g_sh stays
 * the game's and rec_restore puts it back inside our scene.
 * Included from main.c after hudfast.c.
 */
#include "fgshaders.h"

#define FG_BLOCK_US   6000000u         /* 10 s until 2026-12-25 */
#define FG_CX         24
#define FG_CY         14
#define FG_VERTS      ((FG_CX + 1) * (FG_CY + 1))
#define FG_IDX        (FG_CX * FG_CY * 6)
/* the grid that moves: finer, each point by its own distance */
#define FG_GX         32
#define FG_GY         18
#define FG_GVERTS     ((FG_GX + 1) * (FG_GY + 1))
#define FG_GIDX       (FG_GX * FG_GY * 6)
#define FG_GSLOT      0x4000u
#define FG_POOL       (64 * 1024)
#define FG_BUF        (9 * FG_POOL)
#define FG_NOTIFS     8             /* passes in flight; two notifications each, from NOTIF_FIRST ("gpu" must be off) */
#define FG_GAP_US     200000u       /* longer between two frames: a pause, not counted */
#define FG_BLOCKS     8

typedef struct { float x, y, z, u, v; } FgVertex;
typedef struct {
	SceUInt32 id;                   /* process time / 6 s; 0 = unused */
	SceUInt32 frames, frame_us, main_us, render_us, passes, calls_us;           /* render thread */
	SceUInt32 throttle_us;
	SceUInt32 gpu_n, gpu_us, gpu_max;                                           /* poller */
	SceUInt32 real[4], extra[4];    /* display thread: pictures on screen for 1, 2, 3, 4 or more refreshes */
	SceUInt32 skipped;              /* extra pictures not ready one refresh after the real one */
	SceUInt32 moved, still, late_us, late_max;      /* moved by the camera / no usable camera; time from queueing to drawing */
	SceUInt32 no_clean, no_hud, no_cam, after, clean_us;    /* plain copies by reason; CPU time of the split at the HUD */
	SceUInt32 dep_own, dep_old, dep_none, move_us;  /* moved with the depth of this frame, of an older one, without; CPU time */
	SceUInt32 dt_n, dt_sum, dt_raw, dt_even;        /* the game's frame time: sum, change from one to the next as measured and as given, us (main thread) */
	SceUInt32 step_n, step_sum, step_diff;          /* while walking: length of the camera's steps and change from one to the next, 1/10 unit */
} FgBlock;
typedef struct {
	volatile int used;              /* render thread sets it last, poller clears it */
	SceUInt32 block, t_game, t_vert, t_pic, t_issue, n;
	SceGxmNotification game, vert, pic;
} FgPass;

/* "fgtime" (2026-12-25, needs "fgshow"): the timing test for extra pictures that never hold a real one back. In every other 6 s block the
 * extra picture is drawn as before but NOT shown; no frame waits, the game's frame time is left alone, the buttons do nothing. For every frame
 * of both kinds of block fgtime.bin gets an FgT: when it was queued, when the next frame's camera was known, when the graphics chip
 * was done with it and with the extra picture, when it was shown, and its camera (to try guessing the next one). */
typedef struct {
	SceUInt32 n;                    /* frame number + 1; written last */
	SceUInt32 block, t_add, t_cam, t_start, t_issue, t_game, t_vert, t_pic, t_flip, vcount;
	SceUInt32 flags;                /* 1 extra picture asked for, 2 it was moved, 4 cameras valid */
	float cam[16], view[16];
} FgT;
_Static_assert(sizeof(FgT) == 176, "fgtime.bin record");
#define FT_N 256u
static int g_ft;
static FgT g_ft_rec[FT_N];
static SceUID g_ft_fd = -1;
static SceUInt32 g_ft_lost;
static inline FgT *ft_at(SceUInt32 n) {         /* the record of frame n, if it is still there */
	FgT *r = &g_ft_rec[n % FT_N];
	return g_ft && __atomic_load_n(&r->n, __ATOMIC_ACQUIRE) == n + 1 ? r : NULL;
}

static int g_fg;                    /* switch "fgtest" */
static volatile int g_fg_state;     /* 0 not set up, 1 running, -1 off after an error */
static volatile int g_fg_err_step, g_fg_err;
static SceUInt32 g_fg_busy, g_fg_unknown_state;

/* one per sceGxmDisplayQueueAddEntry, in order; the display thread takes them in the same order */
typedef struct {
	const void *base;               /* the game's picture */
	int pic;                        /* our picture, -1 = none */
	volatile int ready;             /* 0 not drawn yet, 1 drawn ("done" tells when), -1 will not come */
	SceUInt32 queued;
	SceUInt32 block;
	SceGxmNotification game, done;
} FgShow;
#define FG_SHOWS 16
static FgShow g_fg_show[FG_SHOWS];
static volatile SceUInt32 g_fg_added, g_fg_taken, g_fg_finished;    /* entries queued / picked up / callback done */
static int g_fg_vcount_set;         /* display thread: refresh counter just after the last flip */
static int g_fg_vcount_on, g_fg_on_kind = -1;       /* when the picture on screen appeared; 0 real, 1 ours, -1 unknown */
static volatile int g_fg_skip_wait; /* display thread: hook_fg_vblank skips the game's wait after our flips */
static SceUInt32 g_fg_mismatch, g_fg_flip_errs, g_fg_timeouts, g_fg_again;
static volatile int g_fg_flip_err;
static SceUID g_hook_fgv = -1;
static tai_hook_ref_t g_ref_fgv;
static SceDisplayFrameBuf g_fg_disp;        /* the game's last flip */
static volatile int g_fg_disp_ok;
static int g_fg_w, g_fg_h, g_fg_pitch;      /* the game's picture */
static int g_fg_opitch;                     /* ours */
static FgBlock g_fg_blk[FG_BLOCKS];
static FgPass g_fg_pass[FG_NOTIFS];
static SceUInt32 g_fg_seq;
static SceGxmNotification g_fg_game_fn;     /* the fragment notification of the game's last EndScene */
static int g_fg_game_fn_ok;
static SceUInt32 g_fg_last_submit;
static SceUInt32 g_fg_main_run, g_fg_render_run, g_fg_cur_block;
static SceUID g_fg_poller = -1;

static SceUID g_fg_blk_pic = -1, g_fg_blk_buf = -1, g_fg_blk_vu = -1, g_fg_blk_fu = -1;
/* three: the picture made for frame n is on screen until frame n + 1 appears, and by the time frame n + 3 is made the
 * wait in fg_after_add has seen the callback of n + 1 finish, one refresh after that */
#define FG_PICS 3
static void *g_fg_mem, *g_fg_pic[FG_PICS], *g_fg_buf, *g_fg_vu, *g_fg_fu;
#define FG_CAPF 3               /* frames of a burst: finished, without HUD, depth, extra; in user memory, never shown */
#define FG_CAPS (FG_CAPF * 4)
#define FG_CLEAN FG_PICS        /* surface of the picture without HUD, in the same block of video memory */
#define FG_CAP1  (FG_PICS + 1)
static SceSize g_fg_mem_size;
static volatile int g_fg_noshow;            /* the display refused our pictures: only record */
static SceUID g_fg_blk_cap = -1;
static void *g_fg_capmem;
static SceSize g_fg_cap_bytes;
static unsigned int g_fg_vu_off, g_fg_fu_off;
static SceGxmRenderTarget *g_fg_rt;
static SceGxmColorSurface g_fg_surf[FG_CAP1 + FG_CAPS];
static SceUInt32 g_fg_picn;
static SceGxmShaderPatcher *g_fg_patcher;
static SceGxmVertexProgram *g_fg_vp;
static SceGxmFragmentProgram *g_fg_fp;
static const SceGxmProgramParameter *g_fg_wvp;
static FgVertex *g_fg_vtx, *g_fg_vtx_clean, *g_fg_vtx_dep, *g_fg_warp;     /* not moved, by texture; g_fg_warp: 8 grids in turn */
static void *g_fg_clean;
static SceGxmTexture g_fg_clean_tex;
static float g_fg_clean_us = 1.0f;          /* part of the texture's width that is picture; the same for the masks */
/* weapon mask: M 180x102, Q1 and Q2 90x51 */
#define FG_MW 180
#define FG_MH 102
#define FG_QW 90
#define FG_QH 51
#define FG_TAPS_M 25                        /* 5x5 samples of the picture per point of M */
#define FG_TAPS_Q 81                        /* 9x9: 4 points of 8 pixels to each side */
static SceGxmRenderTarget *g_fg_rt_m, *g_fg_rt_q;
static SceGxmColorSurface g_fg_surf_m, g_fg_surf_q1, g_fg_surf_q2, g_fg_surf64[FG_PICS];
static int g_fg_surf64_ok;                  /* 1: copies of the game's own surface (gamma, dither, 64-bit register) */
static SceGxmTexture g_fg_clean_pt, g_fg_tex_m, g_fg_tex_m_pt, g_fg_tex_q1, g_fg_tex_q2, g_fg_tex_one, g_fg_tex_zero;
static FgVertex *g_fg_taps;                 /* quads: M from the picture, Q1 from M, Q2 from Q1, one plain */
static SceUInt16 *g_fg_tap_ind;
static SceGxmFragmentProgram *g_fg_fp_a0, *g_fg_fp_arep, *g_fg_fp_amin, *g_fg_fp_amax, *g_fg_fp_dst;
static SceUInt16 *g_fg_ind, *g_fg_gind;
/* small copies of the depth for the CPU, 90x51 raw values, three in turn */
#define FG_MAPS 3
#define FG_MAP_PITCH 96
typedef struct { SceGxmNotification done; SceUInt32 frame; float cam[16], view[16]; } FgMap;
static FgMap g_fg_map[FG_MAPS];             /* frame: g_fg_added + 1 when it was drawn, 0 = never */
static SceUInt32 g_fg_mapn;
static SceGxmColorSurface g_fg_surf_map[FG_MAPS];
static void *g_fg_map_mem[FG_MAPS];
/* the same made ready by the poller thread: three in turn, g_fg_cpu_now is the newest */
typedef struct {
	SceUInt32 frame;
	float cam[16], view[16];
	float iz[90 * 51];                      /* 1 / distance */
	unsigned char still[90 * 51];           /* 0 world, 1 weapon, 3 a large sight's glass: stays where it is */
	unsigned char re[90 * 51], le[90 * 51]; /* where the weapon beside or around this cell ends to the right, begins to the left (column, 255 none) */
} FgCpu;
static FgCpu g_fg_cpu[3];
static int g_fg_cpu_now = -1;
static SceUInt32 g_fg_cpu_n, g_fg_prep_us;
static SceUInt16 g_fg_stack[90 * 51];
static unsigned char g_fg_heap[FG_POOL] __attribute__((aligned(16)));
static SceSize g_fg_heap_used;

/* ---- step 3: what the game's scenes tell ---- the matrix every draw is multiplied with: row vectors, world to clip space,
 * without the camera's position (last row 0 0 -9.99 0) */
#define FG_VP_SEG1   0xF7630
#define FG_NEAR      0.667f                 /* depth = 1 - 9.99 / distance: nearer than 30 units */
#define FG_BURSTS    4                      /* the first two only while climbing (stairs), the others as before */
#define FG_CAP_PITCH 768
typedef struct {
	SceUInt32 frame, moved, after, base, queued, drawn, zls, daddr;
	float a[16], b[16];                     /* camera of this frame and of the next */
	float va[16], vb[16];                   /* the same as view matrices, with the position */
} FgMeta;
static int g_fg_cap;                        /* switch "fgcap" */
static volatile int g_fg_capn = -1;         /* -1 idle, 0..FG_CAPF-1 frames of the burst taken, FG_CAPF: worker writes it */
static FgMeta g_fg_meta[FG_CAPF];
static SceUInt32 g_fg_bursts, g_fg_burst_block;
/* the scene the game has open, with copies of what it passed */
static int g_fg_open;
static SceUInt32 g_fg_barg[8], g_fg_bcol[12], g_fg_bdep[5], g_fg_breg[2];
static SceUInt32 g_fg_mdep[5];              /* depth surface of this frame's main scene, the one that keeps its depth */
static int g_fg_mdep_ok;
static float g_fg_cam[16];                  /* camera of this frame's main scene */
static int g_fg_cam_ok, g_fg_clean_ok, g_fg_hud_ok;
/* the game's view matrix (world to view, row vectors, translation in row 3): FSceneView +0x60; its projection is at +0xA0.
 * Position = -(row 3) x transposed rotation. Seen by 0x814AC2AE, which sets g_fg_cam's source (view, matrix, ..) */
#define FG_SETVIEW   0x4AC2AE
#define FG_VIEW_OFF  0x60
static float g_fg_view_last[16], g_fg_view[16];     /* of the last call; of this frame's main scene */
static SceUID g_hook_setview = -1;
static tai_hook_ref_t g_ref_setview;
static int hook_setview(const unsigned char *view, const float *m, int c, int d) {
	sceClibMemcpy(g_fg_view_last, view + FG_VIEW_OFF, 64);
	return TAI_CONTINUE(int, g_ref_setview, view, m, c, d);
}
/* The game measures the time between two frames and moves everything by it. The display is even, so an uneven measure shows
 * as uneven steps (about 20% from one to the next, sess139). While pictures are added: the running average instead, with what
 * is owed paid back over some frames, so the game's clock stays with the real one. 0x814D3728 = the engine's
 * appUpdateTimeAndHandleMaxTickRate; GDeltaTime (double) = 0x82115488. Main thread */
#define FG_TIME      0x4D3728
#define FG_DT_SEG1   0x7488
static SceUID g_hook_time = -1;
static tai_hook_ref_t g_ref_time;
static float fg_even(float m, int on) {
	static float avg, owed;
	if (!on || !(m > 0.012f && m < 0.1f) || avg == 0.0f) {
		avg = on && m > 0.012f && m < 0.1f ? m : 0.0f;
		owed = 0.0f;
		return m;
	}
	avg += (m - avg) * 0.1f;
	float out = avg + owed * 0.1f;
	out = out < 0.012f ? 0.012f : out > 0.1f ? 0.1f : out;
	owed += m - out;
	if (owed > 0.1f || owed < -0.1f) {
		owed = 0.0f;
		return m;
	}
	return out;
}
static int hook_time(void);
/* on or off, by the buttons (worker thread) */
static volatile int g_fg_want = 0;           /* off until the buttons: sess141, 30 + 30 drags where the game makes 54 by itself */
static volatile SceUInt32 g_fg_badge_t;     /* when it was switched last; 0 = never */
static void fg_toggle(void) {
	if (!g_fg || g_fg_state != 1 || g_ft)
		return;
	g_fg_want = !g_fg_want;
	SceUInt32 t = now32();
	__atomic_store_n(&g_fg_badge_t, t ? t : 1, __ATOMIC_RELEASE);
	log_line("fgshow: switched by the buttons, now", g_fg_want);
}
static int g_fg_live;                       /* this frame gets an extra picture (on block, all set up) */
static int g_fg_pend, g_fg_pend_cap;        /* the queued frame waits for its extra picture; its number in the burst or -1 */
static SceUInt32 g_fg_drawn, g_fg_after_n[8];       /* draws after the HUD and its tail in this frame; frames by draws in the tail */

#define CAPTURING() (g_fg_capn >= 0 && g_fg_capn < FG_CAPF)

static int fg_cam_good(const float *m) {
	const float e = m[14] + 9.99f;
	return e < 0.1f && e > -0.1f && m[12] < 1.0f && m[12] > -1.0f && m[13] < 1.0f && m[13] > -1.0f && m[15] < 1.0f && m[15] > -1.0f;
}

static void fg_extra(const float *next);
/* subtitles come in a scene of their own after the HUD's: the tail recording goes on there if it draws on the same surface */
static SceUInt32 g_fg_hcol[12];             /* the HUD scene's colour surface */
static int g_fg_resume;
static SceUInt32 g_fg_resumed, g_fg_other, g_fg_other_col[12];
static SceUInt32 g_fg_why[6];               /* frames that fell back: drawn outside, overflow, unmatched, unhandled, instanced, split */

/* from the BeginScene wrapper, render thread, before the call */
_Static_assert(sizeof(SceGxmColorSurface) == 48, "colour surface");
_Static_assert(sizeof(SceGxmDepthStencilSurface) == 20, "depth surface");
static void fg_note_begin(int a, int b, int c, int d, int e, int f, int g, int h) {
	sp_note_begin((const void *)g, (const void *)h);
	if (!g_fg || g_fg_state != 1)
		return;
	const int v[8] = { a, b, c, d, e, f, g, h };
	sceClibMemcpy(g_fg_barg, v, 32);
	if (d) sceClibMemcpy(g_fg_breg, (const void *)d, 8);
	if (g) sceClibMemcpy(g_fg_bcol, (const void *)g, 48);
	if (h) sceClibMemcpy(g_fg_bdep, (const void *)h, 20);
	if (g && h && (g_fg_bdep[0] & 4) && !g_fg_mdep_ok) {        /* the frame's main scene: the first that stores its depth */
		const float *m = (const float *)(g_seg1 + FG_VP_SEG1);
		int good = fg_cam_good(m);
		FgT *t = g_fg_added ? ft_at(g_fg_added - 1) : NULL;
		if (t)
			t->t_cam = now32();
		if (g_fg_pend)
			fg_extra(good ? m : NULL);      /* before this scene overwrites the depth of the frame before */
		sceClibMemcpy(g_fg_mdep, g_fg_bdep, 20);
		g_fg_mdep_ok = 1;
		sceClibMemcpy(g_fg_cam, m, 64);
		sceClibMemcpy(g_fg_view, g_fg_view_last, 64);
		g_fg_cam_ok = good;
	}
	g_fg_resume = 0;
	if (g && g_fg_clean_ok && g_fg_hud_ok && !g_rec_open && !g_rec_tailf.draws) {
		if (sceClibMemcmp(g_fg_bcol, g_fg_hcol, 48) == 0) {
			g_fg_resume = 1;
		} else if (!g_fg_other++) {
			sceClibMemcpy(g_fg_other_col, g_fg_bcol, 48);
		}
	}
	g_fg_open = 1;
}
/* after the call */
static void fg_tail_start(void);
static void fg_begin_done(int ret) {
	if (!g_fg_resume)
		return;
	g_fg_resume = 0;
	if (ret >= 0) {
		fg_tail_start();
		g_fg_resumed++;
	}
}

static void *fg_alloc(void *user, SceSize size) {
	(void)user;
	SceSize at = (g_fg_heap_used + 15u) & ~15u;
	if (at + size > sizeof(g_fg_heap))
		return NULL;
	g_fg_heap_used = at + size;
	return g_fg_heap + at;
}
static void fg_free(void *user, void *mem) { (void)user; (void)mem; }

static int fg_fail(int step, int err) {
	g_fg_err = err;
	g_fg_err_step = step;
	__atomic_store_n(&g_fg_state, -1, __ATOMIC_RELEASE);
	return -1;
}

static void *fg_block(const char *name, SceSize size, SceUID *id) {
	void *base = NULL;
	*id = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, NULL);
	if (*id < 0 || sceKernelGetMemBlockBase(*id, &base) < 0)
		return NULL;
	return base;
}

/* nothing moved */
static void fg_grid(FgVertex *to, float us, float vs) {
	for (int j = 0; j <= FG_CY; j++)
		for (int i = 0; i <= FG_CX; i++) {
			FgVertex *v = &to[j * (FG_CX + 1) + i];
			v->x = 2.0f * (float)i / FG_CX - 1.0f;
			v->y = 1.0f - 2.0f * (float)j / FG_CY;
			v->z = 0.5f;
			v->u = (float)i / FG_CX * us;
			v->v = (float)j / FG_CY * vs;
		}
}
static void fg_indices(void) {
	SceUInt16 *p = g_fg_ind;
	for (int j = 0; j < FG_CY; j++)
		for (int i = 0; i < FG_CX; i++) {
			SceUInt16 a = (SceUInt16)(j * (FG_CX + 1) + i), b = (SceUInt16)(a + FG_CX + 1);
			*p++ = a; *p++ = (SceUInt16)(a + 1); *p++ = b;
			*p++ = b; *p++ = (SceUInt16)(a + 1); *p++ = (SceUInt16)(b + 1);
		}
}

static void fg_gindices(void) {
	SceUInt16 *p = g_fg_gind;
	for (int j = 0; j < FG_GY; j++)
		for (int i = 0; i < FG_GX; i++) {
			SceUInt16 a = (SceUInt16)(j * (FG_GX + 1) + i), b = (SceUInt16)(a + FG_GX + 1);
			*p++ = a; *p++ = (SceUInt16)(a + 1); *p++ = b;
			*p++ = b; *p++ = (SceUInt16)(a + 1); *p++ = (SceUInt16)(b + 1);
		}
}

static void fg_pos(float *p, const float *v) {      /* camera position of a view matrix */
	for (int i = 0; i < 3; i++)
		p[i] = -(v[12] * v[i * 4] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]);
}

static int fg_inv(float *n, const float *m) {
	float d = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
	if (!(d > 0.01f || d < -0.01f))
		return 0;
	d = 1.0f / d;
	n[0] = (m[4] * m[8] - m[5] * m[7]) * d; n[1] = (m[2] * m[7] - m[1] * m[8]) * d; n[2] = (m[1] * m[5] - m[2] * m[4]) * d;
	n[3] = (m[5] * m[6] - m[3] * m[8]) * d; n[4] = (m[0] * m[8] - m[2] * m[6]) * d; n[5] = (m[2] * m[3] - m[0] * m[5]) * d;
	n[6] = (m[3] * m[7] - m[4] * m[6]) * d; n[7] = (m[1] * m[6] - m[0] * m[7]) * d; n[8] = (m[0] * m[4] - m[1] * m[3]) * d;
	return 1;
}
/* from a point of the target camera (inverse matrix n) to clip space of camera s, dp = target position - position of s:
 * clip = (x, y, 1) x h + t / distance */
typedef struct { float h[9], t[3]; } FgTo;
static void fg_to(FgTo *o, const float *n, const float *s, const float *dp) {
	for (int r = 0; r < 3; r++)
		for (int k = 0; k < 3; k++)
			o->h[r * 3 + k] = n[r * 3] * s[k] + n[r * 3 + 1] * s[3 + k] + n[r * 3 + 2] * s[6 + k];
	for (int k = 0; k < 3; k++)
		o->t[k] = dp[0] * s[k] + dp[1] * s[3 + k] + dp[2] * s[6 + k];
}
static inline int fg_at(const FgTo *o, float x, float y, float iz, float *u, float *v) {
	float w = x * o->h[2] + y * o->h[5] + o->h[8] + o->t[2] * iz;
	if (!(w > 0.2f))
		return 0;
	w = 1.0f / w;
	*u = (x * o->h[0] + y * o->h[3] + o->h[6] + o->t[0] * iz) * w;
	*v = (x * o->h[1] + y * o->h[4] + o->h[7] + o->t[1] * iz) * w;
	return 1;
}
static inline float fg_iz_at(const FgCpu *c, float u, float v) {
	int x = (int)((u * 0.5f + 0.5f) * 90.0f), y = (int)((0.5f - v * 0.5f) * 51.0f);
	x = x < 0 ? 0 : x > 89 ? 89 : x;
	y = y < 0 ? 0 : y > 50 ? 50 : y;
	return c->iz[y * 90 + x];
}

/* s comes in as 1 = weapon in this cell: what cannot be reached from the border without crossing it is glass. Small
 * glass is covered by the weapon mask (closed holes up to 64 pixels) and counts as weapon */
static void fg_glass(unsigned char *s) {
	int n = 0, glass = 0;
	for (int i = 0; i < 90 * 51; i++) {
		int x = i % 90, y = i / 90;
		if ((x == 0 || x == 89 || y == 0 || y == 50) && !s[i]) {
			s[i] = 2;
			g_fg_stack[n++] = (SceUInt16)i;
		}
	}
	while (n > 0) {
		int i = g_fg_stack[--n], x = i % 90, y = i / 90;
		if (x > 0 && !s[i - 1]) { s[i - 1] = 2; g_fg_stack[n++] = (SceUInt16)(i - 1); }
		if (x < 89 && !s[i + 1]) { s[i + 1] = 2; g_fg_stack[n++] = (SceUInt16)(i + 1); }
		if (y > 0 && !s[i - 90]) { s[i - 90] = 2; g_fg_stack[n++] = (SceUInt16)(i - 90); }
		if (y < 50 && !s[i + 90]) { s[i + 90] = 2; g_fg_stack[n++] = (SceUInt16)(i + 90); }
	}
	for (int i = 0; i < 90 * 51; i++)
		glass += s[i] == 0;
	for (int i = 0; i < 90 * 51; i++)
		s[i] = s[i] == 2 ? 0 : s[i] == 0 && glass > 64 ? 3 : 1;
}
static inline int fg_cell(const FgCpu *c, float x, float y) {
	int i = (int)x, j = (int)y;
	return c->still[(j < 0 ? 0 : j > 50 ? 50 : j) * 90 + (i < 0 ? 0 : i > 89 ? 89 : i)];
}
/* the weapon's ends in each row, seen from every cell */
static void fg_ends(FgCpu *c) {
	for (int y = 0; y < 51; y++) {
		unsigned char *s = &c->still[y * 90], *r = &c->re[y * 90], *l = &c->le[y * 90];
		int e = 255;
		for (int x = 0; x < 90; x++) {          /* from the weapon on the left: its end */
			if (s[x]) e = x + 1;
			r[x] = (unsigned char)e;
		}
		for (int x = 88; x >= 0; x--)           /* inside: the end of this run */
			if (s[x] && s[x + 1]) r[x] = r[x + 1];
		e = 255;
		for (int x = 89; x >= 0; x--) {
			if (s[x]) e = x;
			l[x] = (unsigned char)e;
		}
		for (int x = 1; x < 90; x++)
			if (s[x] && s[x - 1]) l[x] = l[x - 1];
	}
}
/* What should appear from behind the weapon is not in the picture. Beside the weapon the source keeps its height and slides
 * sideways out of it instead: as far from the weapon's end in its own row as the point is in its row, a little less. So the
 * steps of stairs stay straight (sess140: climbing bent them). 0: not beside it, or too far a slide: fg_share */
static int fg_slide(const FgCpu *c, float x, float y, float *dx, float dy) {
	float px = (x * 0.5f + 0.5f) * 90.0f, py = (0.5f - y * 0.5f) * 51.0f, ex = *dx * 45.0f, ey = dy * -25.5f;
	int i = (int)px, j = (int)py, k = (int)(py + ey);
	i = i > 89 ? 89 : i;
	j = j > 50 ? 50 : j;
	k = k < 0 ? 0 : k > 50 ? 50 : k;
	int at = j * 90 + i, to = k * 90 + i, r = c->re[at], l = c->le[at];
	if (c->still[at] == 3 || (r == 255 && l == 255))
		return 0;
	float qr = r == 255 ? 99.0f : px - (float)r, ql = l == 255 ? 99.0f : (float)l - px, sign = 1.0f, q;
	int right = c->still[at] ? qr > ql : qr < ql;   /* inside both are negative: the nearer end */
	if (!right)
		sign = -1.0f;
	q = right ? qr : ql;
	if (q > 24.0f || q < -4.0f)
		return 0;
	int e = right ? c->re[to] : c->le[to];
	if (e == 255)
		return 1;                       /* no weapon beside the source */
	float m = q - sign * (px + ex - (float)e);      /* how much nearer to the weapon the source is */
	if (m <= 0.0f || q >= 3.5f * m)
		return 1;                       /* the source is beside the weapon too: the whole move */
	float n = (float)e + sign * q * (2.5f / 3.5f) - px, push = n - ex, len = (ex < 0.0f ? -ex : ex) + (ey < 0.0f ? -ey : ey);
	if (push > 2.0f * len + 1.0f || -push > 2.0f * len + 1.0f)
		return 0;
	*dx = n * (1.0f / 45.0f);
	return 1;
}
/* how much of its move (dx, dy) a point makes. Less than all only where the weapon hides what should appear: in front of
 * it, seen along the move. Beside it and behind it the world moves right up to it (sess139: steps bent around the weapon) */
static float fg_share(const FgCpu *c, float x, float y, float dx, float dy) {
	float px = (x * 0.5f + 0.5f) * 90.0f, py = (0.5f - y * 0.5f) * 51.0f, ex = dx * 45.0f, ey = dy * -25.5f;
	int here = fg_cell(c, px, py);
	if (here == 3)
		return 0.0f;
	float len = ex * ex + ey * ey;
	__asm__("vsqrt.f32 %0, %1" : "=t"(len) : "t"(len));
	if (len < 0.02f)
		return 1.0f;
	ex /= len;
	ey /= len;
	if (here) {
		for (int k = 1; k <= 3; k++)
			if (!fg_cell(c, px - ex * (float)k, py - ey * (float)k))
				return 0.0f;
		return 1.0f;
	}
	float need = 2.5f * len + 0.5f;
	for (int k = 1; k <= 12 && (float)(k - 1) < need; k++)
		if (fg_cell(c, px + ex * (float)k, py + ey * (float)k))
			return (float)(k - 1) / need;
	return 1.0f;
}
/* a move out of the picture fades to nothing at its edge: a little stretching there instead of smeared border pixels */
static float fg_edge(float x, float d) {
	float room = d > 0.0f ? 1.0f - x : 1.0f + x, need = (d < 0.0f ? -d : d) * 2.5f + 0.1f;
	return room < need ? d * room / need : d;
}

/* poller thread: a finished small depth picture as 1 / distance; weapon points take the world beside them */
static void fg_prep(FgCpu *c, const unsigned char *src) {
	SceUInt32 row[90];
	for (int y = 0; y < 51; y++, src += FG_MAP_PITCH * 4) {
		float *o = &c->iz[y * 90], l = -1.0f;
		sceClibMemcpy(row, src, sizeof(row));
		int open = 0;
		for (int x = 0; x < 90; x++) {
			SceUInt32 z = row[x] & 0xFFFFFFu;
			c->still[y * 90 + x] = (row[x] >> 24) < 250u;  /* alpha: the weapon mask, see fg_make_map */
			if (z >= (SceUInt32)(FG_NEAR * 16777215.0f)) {
				float q = (float)(0xFFFFFFu - z) * (1.0f / 16777215.0f / 9.99f);
				l = q > 1.0f / 60.0f ? 1.0f / 60.0f : q;
			}
			o[x] = l;
			open |= l < 0.0f;
		}
		if (open) {                     /* weapon at the left edge: from the right, else from the row above */
			l = -1.0f;
			for (int x = 89; x >= 0; x--) {
				if (o[x] >= 0.0f) l = o[x];
				else o[x] = l >= 0.0f ? l : y ? o[x - 90] : 0.0f;
			}
		}
	}
	fg_glass(c->still);
	fg_ends(c);
}
static void fg_prep_poll(void) {
	static SceUInt32 last;
	int pick = -1;
	for (int i = 0; i < FG_MAPS; i++) {
		const FgMap *m = &g_fg_map[i];
		SceUInt32 fr = __atomic_load_n(&m->frame, __ATOMIC_ACQUIRE);
		if (fr && (int)(fr - last) > 0 && *m->done.address == m->done.value) {
			pick = i;
			last = fr;
		}
	}
	if (pick < 0)
		return;
	SceUInt32 t0 = now32();
	int to = (int)(g_fg_cpu_n % 3u);
	FgCpu *c = &g_fg_cpu[to];
	c->frame = last;
	sceClibMemcpy(c->cam, g_fg_map[pick].cam, 64);
	sceClibMemcpy(c->view, g_fg_map[pick].view, 64);
	fg_prep(c, (const unsigned char *)g_fg_map_mem[pick]);
	g_fg_cpu_n++;
	g_fg_prep_us += now32() - t0;
	__atomic_store_n(&g_fg_cpu_now, to, __ATOMIC_RELEASE);
}
/* render thread: the newest one. That of this frame is often not ready yet: on the recorded frames one frame older is
 * as good (tools/bl2fgwalk.cs) */
static const FgCpu *fg_map_load(void) {
	int i = __atomic_load_n(&g_fg_cpu_now, __ATOMIC_ACQUIRE);
	return i >= 0 && g_fg_added - g_fg_cpu[i].frame <= 2u ? &g_fg_cpu[i] : NULL;
}
/* target grid at the camera half-way between a (which drew the picture) and b: texture coordinates into the picture of a.
 * clip = direction x rows 0-2 (columns x y w), so a's clip = target clip x inverse(target) x a.
 * 0: not usable, or a jump of more than a quarter of the screen */
static int fg_move(FgVertex *to, const float *a, const float *b, const float *va, const float *vb, FgBlock *blk) {
	static const int col[3] = { 0, 1, 3 };
	static float last_step;
	float s[9], m[9], n[9], pa[3], pb[3], dp[3];
	for (int r = 0; r < 3; r++)
		for (int k = 0; k < 3; k++) {
			s[r * 3 + k] = a[r * 4 + col[k]];
			m[r * 3 + k] = b[r * 4 + col[k]];
		}
	/* leaving the sight: there is nothing to show around the picture, so a big step outwards waits for the next real one */
	for (int k = 0; k < 2; k++) {
		float zs = s[k] * s[k] + s[3 + k] * s[3 + k] + s[6 + k] * s[6 + k], zb = m[k] * m[k] + m[3 + k] * m[3 + k] + m[6 + k] * m[6 + k];
		if (zb * 1.3f < zs && zb > 0.01f) {      /* squares: more than 1.14 times in one frame; less is left to fg_edge */
			float q = zs / zb;
			__asm__("vsqrt.f32 %0, %1" : "=t"(q) : "t"(q));
			for (int r = 0; r < 3; r++)
				m[r * 3 + k] *= q;
		}
	}
	for (int r = 0; r < 9; r++)
		m[r] = (m[r] + s[r]) * 0.5f;
	if (!fg_inv(n, m))
		return 0;
	fg_pos(pa, va);
	fg_pos(pb, vb);
	float len = 0.0f;
	for (int k = 0; k < 3; k++) {
		dp[k] = (pb[k] - pa[k]) * 0.5f;
		len += dp[k] * dp[k];
	}
	__asm__("vsqrt.f32 %0, %1" : "=t"(len) : "t"(len));
	len *= 2.0f;
	if (len > 5.0f && len < 60.0f && last_step > 5.0f && last_step < 60.0f) {
		float d = len - last_step;
		blk->step_n++;
		blk->step_sum += (SceUInt32)(len * 10.0f);
		blk->step_diff += (SceUInt32)((d < 0.0f ? -d : d) * 10.0f);
	}
	last_step = len;
	/* no depth, or a jump (travel, respawn): by the turn alone */
	const FgCpu *map = len < 150.0f ? fg_map_load() : NULL;
	int older = map && map->frame != g_fg_added;
	FgTo t, o;
	fg_to(&t, n, s, dp);
	if (older) {
		float so[9], no[9], po[3];
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < 3; k++)
				so[r * 3 + k] = map->cam[r * 4 + col[k]];
		fg_pos(po, map->view);
		for (int k = 0; k < 3; k++)
			po[k] = pa[k] - po[k];
		if (fg_inv(no, s) && po[0] * po[0] + po[1] * po[1] + po[2] * po[2] < 90000.0f)
			fg_to(&o, no, so, po);
		else
			map = NULL;
	}
	for (int j = 0; j <= FG_GY; j++)
		for (int i = 0; i <= FG_GX; i++) {
			float x = 2.0f * (float)i / FG_GX - 1.0f, y = 1.0f - 2.0f * (float)j / FG_GY, u, w;
			if (!fg_at(&t, x, y, 0.0f, &u, &w) || !(u - x < 0.5f && x - u < 0.5f && w - y < 0.5f && y - w < 0.5f))
				return 0;
			if (map) do {
				float ou = u, ow = w, nu, nw;
				if (older && !fg_at(&o, u, w, fg_iz_at(map, u, w), &ou, &ow))
					break;
				if (!fg_at(&t, x, y, fg_iz_at(map, ou, ow), &nu, &nw) || !(nu - x < 0.5f && x - nu < 0.5f && nw - y < 0.5f && y - nw < 0.5f))
					break;
				u = nu;
				w = nw;
			} while (0);
			float du = fg_edge(x, u - x), dv = fg_edge(y, w - y);
			if (map && !fg_slide(map, x, y, &du, dv)) {
				float part = fg_share(map, x, y, du, dv);
				du *= part;
				dv *= part;
			}
			FgVertex *v = &to[j * (FG_GX + 1) + i];
			v->x = x;
			v->y = y;
			v->z = 0.5f;
			v->u = ((x + du) * 0.5f + 0.5f) * g_fg_clean_us;
			v->v = 0.5f - (y + dv) * 0.5f;
		}
	__asm__ volatile("dmb sy");
	if (!map) blk->dep_none++;
	else if (older) blk->dep_old++;
	else blk->dep_own++;
	return 1;
}

/* a texture over a linear picture of 32 bits per pixel, of exactly w x h, clamped at its edges */
static int fg_tex(SceGxmTexture *t, const void *data, unsigned int w, unsigned int h, unsigned int pitch, SceGxmTextureFilter filter) {
	int e = sceGxmTextureInitLinearStrided(t, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, w, h, pitch * 4u);
	if (e < 0) {                    /* the whole pitch then: 720 of 768, 180 of 192, 90 of 96 are the same part */
		if ((e = sceGxmTextureInitLinear(t, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, pitch, h, 0)) < 0)
			return e;
		if (w != pitch)
			g_fg_clean_us = (float)w / (float)pitch;
	}
	sceGxmTextureSetMinFilter(t, filter);
	sceGxmTextureSetMagFilter(t, filter);
	sceGxmTextureSetUAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
	sceGxmTextureSetVAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
	return 0;
}

/* a full-target quad whose texture coordinates are moved by du, dv */
static void fg_tap(int n, float du, float dv) {
	FgVertex *v = &g_fg_taps[n * 4];
	SceUInt16 *p = &g_fg_tap_ind[n * 6];
	for (int i = 0; i < 4; i++) {
		float x = (float)(i & 1), y = (float)(i >> 1);
		v[i].x = 2.0f * x - 1.0f;
		v[i].y = 1.0f - 2.0f * y;
		v[i].z = 0.5f;
		v[i].u = (x + du) * g_fg_clean_us;
		v[i].v = y + dv;
	}
	const SceUInt16 a = (SceUInt16)(n * 4);
	p[0] = a; p[1] = (SceUInt16)(a + 1); p[2] = (SceUInt16)(a + 2);
	p[3] = (SceUInt16)(a + 2); p[4] = (SceUInt16)(a + 1); p[5] = (SceUInt16)(a + 3);
}

static int fg_setup_mask(SceGxmShaderPatcherId fid, const SceGxmProgram *vg) {
	unsigned char *at = (unsigned char *)g_fg_buf + 3 * FG_POOL, *m = at, *q1 = at + 0x14000, *q2 = at + 0x19000, *one = at + 0x1E000, *zero = at + 0x1E400;
	int e;
	sceClibMemset(at, 0xFF, 2 * FG_POOL);
	sceClibMemset(zero, 0, 0x400);
	SceGxmRenderTargetParams rp;
	sceClibMemset(&rp, 0, sizeof(rp));
	rp.width = FG_MW;
	rp.height = FG_MH;
	rp.scenesPerFrame = 2;
	rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
	rp.driverMemBlock = -1;
	if ((e = sceGxmCreateRenderTarget(&rp, &g_fg_rt_m)) < 0)
		return fg_fail(40, e);
	rp.width = FG_QW;
	rp.height = FG_QH;
	rp.scenesPerFrame = 3;
	if ((e = sceGxmCreateRenderTarget(&rp, &g_fg_rt_q)) < 0)
		return fg_fail(41, e);
	if ((e = sceGxmColorSurfaceInit(&g_fg_surf_m, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
	                                SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, FG_MW, FG_MH, 192, m)) < 0 ||
	    (e = sceGxmColorSurfaceInit(&g_fg_surf_q1, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
	                                SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, FG_QW, FG_QH, 96, q1)) < 0 ||
	    (e = sceGxmColorSurfaceInit(&g_fg_surf_q2, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
	                                SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, FG_QW, FG_QH, 96, q2)) < 0)
		return fg_fail(42, e);
	for (int i = 0; i < FG_MAPS; i++) {
		g_fg_map_mem[i] = (unsigned char *)g_fg_buf + 5 * FG_POOL + 0x22000 + 0x5000 * i;
		if ((e = sceGxmColorSurfaceInit(&g_fg_surf_map[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
		                                SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, FG_QW, FG_QH, FG_MAP_PITCH, g_fg_map_mem[i])) < 0)
			return fg_fail(50, e);
	}
	/* the HUD's shaders write 64 bits per pixel, as the game's own surface is set up (sess135: last scene, register size 1) */
	for (int i = 0; i < FG_PICS; i++)
		if ((e = sceGxmColorSurfaceInit(&g_fg_surf64[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
		                                SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_64BIT, (unsigned int)g_fg_w,
		                                (unsigned int)g_fg_h, (unsigned int)g_fg_opitch, g_fg_pic[i])) < 0)
			return fg_fail(43, e);
		else
			sceGxmColorSurfaceSetGammaMode(&g_fg_surf64[i], SCE_GXM_COLOR_SURFACE_GAMMA_BGR);  /* until fg_hud_marker has the game's own */
	if ((e = fg_tex(&g_fg_clean_tex, g_fg_clean, (unsigned int)g_fg_w, (unsigned int)g_fg_h, FG_CAP_PITCH, SCE_GXM_TEXTURE_FILTER_LINEAR)) < 0 ||
	    (e = fg_tex(&g_fg_clean_pt, g_fg_clean, (unsigned int)g_fg_w, (unsigned int)g_fg_h, FG_CAP_PITCH, SCE_GXM_TEXTURE_FILTER_POINT)) < 0 ||
	    (e = fg_tex(&g_fg_tex_m, m, FG_MW, FG_MH, 192, SCE_GXM_TEXTURE_FILTER_LINEAR)) < 0 ||
	    (e = fg_tex(&g_fg_tex_m_pt, m, FG_MW, FG_MH, 192, SCE_GXM_TEXTURE_FILTER_POINT)) < 0 ||
	    (e = fg_tex(&g_fg_tex_q1, q1, FG_QW, FG_QH, 96, SCE_GXM_TEXTURE_FILTER_POINT)) < 0 ||
	    (e = fg_tex(&g_fg_tex_q2, q2, FG_QW, FG_QH, 96, SCE_GXM_TEXTURE_FILTER_LINEAR)) < 0 ||
	    (e = fg_tex(&g_fg_tex_one, one, 8, 8, 8, SCE_GXM_TEXTURE_FILTER_POINT)) < 0 ||
	    (e = fg_tex(&g_fg_tex_zero, zero, 8, 8, 8, SCE_GXM_TEXTURE_FILTER_POINT)) < 0)
		return fg_fail(44, e);
	static const struct { SceGxmFragmentProgram **to; SceGxmBlendInfo b; } bl[5] = {
		{ &g_fg_fp_a0, { SCE_GXM_COLOR_MASK_ALL, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE,
		                 SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ZERO } },
		{ &g_fg_fp_arep, { SCE_GXM_COLOR_MASK_A, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE,
		                   SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO } },
		{ &g_fg_fp_amin, { SCE_GXM_COLOR_MASK_A, SCE_GXM_BLEND_FUNC_MIN, SCE_GXM_BLEND_FUNC_MIN, SCE_GXM_BLEND_FACTOR_ONE,
		                   SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE } },
		{ &g_fg_fp_amax, { SCE_GXM_COLOR_MASK_A, SCE_GXM_BLEND_FUNC_MAX, SCE_GXM_BLEND_FUNC_MAX, SCE_GXM_BLEND_FACTOR_ONE,
		                   SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE } },
		{ &g_fg_fp_dst, { SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD,
		                  SCE_GXM_BLEND_FACTOR_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ZERO,
		                  SCE_GXM_BLEND_FACTOR_ONE } },
	};
	for (int i = 0; i < 5; i++)
		if ((e = sceGxmShaderPatcherCreateFragmentProgram(g_fg_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
		                                                  SCE_GXM_MULTISAMPLE_NONE, &bl[i].b, vg, bl[i].to)) < 0)
			return fg_fail(45 + i, e);
	/* which points are looked at; the same numbers as tried on the recorded frames (tools/bl2fgmask.cs) */
	static const signed char px[5] = { -3, -1, 1, 4, 6 };
	int n = 0;
	for (int j = 0; j < 5; j++)
		for (int i = 0; i < 5; i++)
			fg_tap(n++, ((float)px[i] - 1.5f) / (float)g_fg_w, ((float)px[j] - 1.5f) / (float)g_fg_h);
	for (int j = -4; j <= 4; j++)
		for (int i = -4; i <= 4; i++)
			fg_tap(n++, (2.0f * (float)i + 0.5f) / FG_MW, (2.0f * (float)j + 0.5f) / FG_MH);
	for (int j = -4; j <= 4; j++)
		for (int i = -4; i <= 4; i++)
			fg_tap(n++, (float)i / FG_QW, (float)j / FG_QH);
	fg_tap(n, 0.0f, 0.0f);
	return 0;
}

/* render thread, once, at the first frame with a HUD */
static int fg_setup(void) {
	int e;
	g_fg_w = (int)g_fg_disp.width;
	g_fg_h = (int)g_fg_disp.height;
	g_fg_pitch = (int)g_fg_disp.pitch;
	if (g_fg_disp.pixelformat != 0 || g_fg_w < 320 || g_fg_w > 960 || g_fg_h < 180 || g_fg_h > 544 ||
	    g_fg_pitch < g_fg_w || g_fg_pitch > 1024 || (g_fg_pitch & 7))
		return fg_fail(1, (g_fg_w << 16) | g_fg_pitch);
	SceSize bytes = ((SceSize)g_fg_opitch * (SceSize)g_fg_h * 4u + 0xFFFu) & ~0xFFFu;
	if (!g_fg_mem || g_fg_w > FG_CAP_PITCH || bytes * FG_PICS + FG_CAP_PITCH * 4u * (SceSize)g_fg_h > g_fg_mem_size)
		return fg_fail(16, (int)bytes);
	for (int i = 0; i < FG_PICS; i++)
		g_fg_pic[i] = (unsigned char *)g_fg_mem + bytes * (SceSize)i;
	g_fg_clean = (unsigned char *)g_fg_mem + bytes * FG_PICS;
	g_fg_cap_bytes = (FG_CAP_PITCH * (SceSize)g_fg_h * 4u + 0xFFFu) & ~0xFFFu;
	if (TESTS && g_fg_cap) {
		g_fg_capmem = fg_block("bl2fg_cap", g_fg_cap_bytes * FG_CAPS, &g_fg_blk_cap);
		if (!g_fg_capmem || (e = sceGxmMapMemory(g_fg_capmem, g_fg_cap_bytes * FG_CAPS, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0)
			g_fg_cap = 0;
	}
	g_fg_buf = fg_block("bl2fg_buf", FG_BUF, &g_fg_blk_buf);
	g_fg_vu = fg_block("bl2fg_vu", FG_POOL, &g_fg_blk_vu);
	g_fg_fu = fg_block("bl2fg_fu", FG_POOL, &g_fg_blk_fu);
	if (!g_fg_buf || !g_fg_vu || !g_fg_fu)
		return fg_fail(2, g_fg_blk_buf < 0 ? g_fg_blk_buf : g_fg_blk_vu < 0 ? g_fg_blk_vu : g_fg_blk_fu);
	if ((e = sceGxmMapMemory(g_fg_mem, g_fg_mem_size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0)
		return fg_fail(3, e);
	if ((e = sceGxmMapMemory(g_fg_buf, FG_BUF, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0)
		return fg_fail(4, e);
	if ((e = sceGxmMapVertexUsseMemory(g_fg_vu, FG_POOL, &g_fg_vu_off)) < 0)
		return fg_fail(5, e);
	if ((e = sceGxmMapFragmentUsseMemory(g_fg_fu, FG_POOL, &g_fg_fu_off)) < 0)
		return fg_fail(6, e);

	SceGxmRenderTargetParams rp;
	sceClibMemset(&rp, 0, sizeof(rp));
	rp.width = (uint16_t)g_fg_w;
	rp.height = (uint16_t)g_fg_h;
	rp.scenesPerFrame = 2;
	rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
	rp.driverMemBlock = -1;
	if ((e = sceGxmCreateRenderTarget(&rp, &g_fg_rt)) < 0) {
		rp.scenesPerFrame = 1;  /* as in the runs before */
		if ((e = sceGxmCreateRenderTarget(&rp, &g_fg_rt)) < 0)
			return fg_fail(7, e);
	}
	for (int i = 0; i < FG_CAP1 + (g_fg_cap ? FG_CAPS : 0); i++) {
		void *at = i < FG_PICS ? g_fg_pic[i] : i == FG_CLEAN ? g_fg_clean : (unsigned char *)g_fg_capmem + g_fg_cap_bytes * (SceSize)(i - FG_CAP1);
		if ((e = sceGxmColorSurfaceInit(&g_fg_surf[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
		                                SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, (unsigned int)g_fg_w,
		                                (unsigned int)g_fg_h, i < FG_PICS ? (unsigned int)g_fg_opitch : FG_CAP_PITCH, at)) < 0)
			return fg_fail(8, e);
	}
	SceGxmShaderPatcherParams pp;
	sceClibMemset(&pp, 0, sizeof(pp));
	pp.hostAllocCallback = fg_alloc;
	pp.hostFreeCallback = fg_free;
	pp.bufferMem = g_fg_buf;
	pp.bufferMemSize = FG_POOL;
	pp.vertexUsseMem = g_fg_vu;
	pp.vertexUsseMemSize = FG_POOL;
	pp.vertexUsseOffset = g_fg_vu_off;
	pp.fragmentUsseMem = g_fg_fu;
	pp.fragmentUsseMemSize = FG_POOL;
	pp.fragmentUsseOffset = g_fg_fu_off;
	if ((e = sceGxmShaderPatcherCreate(&pp, &g_fg_patcher)) < 0)
		return fg_fail(9, e);

	const SceGxmProgram *vg = (const SceGxmProgram *)fg_texture_v_gxp, *fg = (const SceGxmProgram *)fg_texture_f_gxp;
	SceGxmShaderPatcherId vid, fid;
	if ((e = sceGxmProgramCheck(vg)) < 0 || (e = sceGxmProgramCheck(fg)) < 0)
		return fg_fail(10, e);
	if ((e = sceGxmShaderPatcherRegisterProgram(g_fg_patcher, vg, &vid)) < 0)
		return fg_fail(11, e);
	if ((e = sceGxmShaderPatcherRegisterProgram(g_fg_patcher, fg, &fid)) < 0)
		return fg_fail(12, e);
	const SceGxmProgramParameter *pos = sceGxmProgramFindParameterByName(vg, "aPosition");
	const SceGxmProgramParameter *tex = sceGxmProgramFindParameterByName(vg, "aTexcoord");
	g_fg_wvp = sceGxmProgramFindParameterByName(vg, "wvp");
	if (!pos || !tex || !g_fg_wvp)
		return fg_fail(13, 0);
	SceGxmVertexAttribute at[2];
	SceGxmVertexStream st;
	sceClibMemset(at, 0, sizeof(at));
	at[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
	at[0].componentCount = 3;
	at[0].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(pos);
	at[1].offset = 12;
	at[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
	at[1].componentCount = 2;
	at[1].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(tex);
	st.stride = sizeof(FgVertex);
	st.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
	if ((e = sceGxmShaderPatcherCreateVertexProgram(g_fg_patcher, vid, at, 2, &st, 1, &g_fg_vp)) < 0)
		return fg_fail(14, e);
	if ((e = sceGxmShaderPatcherCreateFragmentProgram(g_fg_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
	                                                  SCE_GXM_MULTISAMPLE_NONE, NULL, vg, &g_fg_fp)) < 0)
		return fg_fail(15, e);

	g_fg_vtx = (FgVertex *)((unsigned char *)g_fg_buf + FG_POOL);
	g_fg_vtx_clean = (FgVertex *)((unsigned char *)g_fg_buf + FG_POOL + 0x2000);
	g_fg_vtx_dep = (FgVertex *)((unsigned char *)g_fg_buf + FG_POOL + 0x4000);
	g_fg_warp = (FgVertex *)((unsigned char *)g_fg_buf + 5 * FG_POOL);             /* 8 x 0x4000, the indices, the small depths */
	g_fg_gind = (SceUInt16 *)((unsigned char *)g_fg_buf + 5 * FG_POOL + 0x20000);
	_Static_assert(FG_GVERTS * sizeof(FgVertex) <= FG_GSLOT && FG_NOTIFS * FG_GSLOT <= 0x20000 && FG_GIDX * 2 <= 0x2000 &&
	               0x22000 + 0x5000 * FG_MAPS <= 4 * FG_POOL && FG_MAP_PITCH * FG_QH * 4 <= 0x5000, "room for the moved grids");
	g_fg_taps = (FgVertex *)((unsigned char *)g_fg_buf + FG_POOL + 0x6000);
	g_fg_tap_ind = (SceUInt16 *)((unsigned char *)g_fg_buf + FG_POOL + 0xD000);
	_Static_assert((FG_TAPS_M + 2 * FG_TAPS_Q + 1) * 4 * sizeof(FgVertex) <= 0x6000, "room for the taps");
	if (fg_setup_mask(fid, vg) < 0)
		return -1;
	fg_grid(g_fg_vtx_clean, g_fg_clean_us, 1.0f);
	fg_grid(g_fg_vtx_dep, (float)g_fg_w / FG_CAP_PITCH, 1.0f);
	g_fg_ind = (SceUInt16 *)((unsigned char *)g_fg_buf + FG_POOL + 0xC000);
	fg_grid(g_fg_vtx, (float)g_fg_w / (float)g_fg_pitch, 1.0f);
	fg_indices();
	fg_gindices();
	__asm__ volatile("dmb sy");
	__atomic_store_n(&g_fg_state, 1, __ATOMIC_RELEASE);
	return 0;
}

#define FG_NEED (SH_VPROG | SH_FPROG | SH_POLYF | SH_CULL | SH_DFUNC | SH_DWRITE | SH_STENF)

/* inside a scene of ours, first: the state for our layers. Changes GXM's state only: rec_restore puts the game's back */
static void fg_begin_layers(int w, int h) {
	SceGxmContext *ctx = g_rctx;
	sceGxmSetViewport(ctx, (float)w * 0.5f, (float)w * 0.5f, (float)h * 0.5f, (float)h * -0.5f, 0.5f, 0.5f);
	sceGxmSetVertexProgram(ctx, g_fg_vp);
	sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
	sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
	sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
	sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
	sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
	                          SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0xFF);
	if (g_sh.seen & SH_VTEN)        /* never seen: still off, as GXM starts */
		sceGxmSetFrontVisibilityTestEnable(ctx, SCE_GXM_VISIBILITY_TEST_DISABLED);
	if (g_sh.seen & SH_DBIAS)
		sceGxmSetFrontDepthBias(ctx, 0, 0);
}

/* one drawing over the target; *bad stays at the first failed step */
static void fg_layer(const SceGxmFragmentProgram *fp, const SceGxmTexture *tex, const FgVertex *vtx, const SceUInt16 *ind, unsigned int n, int *bad, int *err) {
	SceGxmContext *ctx = g_rctx;
	static const float one[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	void *ub = NULL;
	int step = 0, e;
	if (*bad)
		return;
	sceGxmSetFragmentProgram(ctx, fp);
	if ((e = sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub)) < 0) step = 22;
	else if ((e = sceGxmSetUniformDataF(ub, g_fg_wvp, 0, 16, one)) < 0) step = 23;
	else if ((e = sceGxmSetFragmentTexture(ctx, 0, tex)) < 0) step = 24;
	else if ((e = sceGxmSetVertexStream(ctx, 0, vtx)) < 0) step = 25;
	else if ((e = sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, ind, n)) < 0) step = 26;
	*bad = step;
	*err = e;
}

/* the whole picture filled from tex */
static int fg_fill(const SceGxmTexture *tex, const FgVertex *vtx, int *err) {
	int bad = 0;
	fg_begin_layers(g_fg_w, g_fg_h);
	fg_layer(g_fg_fp, tex, vtx, g_fg_ind, FG_IDX, &bad, err);
	return bad;
}

static int fg_state_known(void) {       /* what we change must be known, to put it back */
	if (g_rctx && (g_sh.seen & FG_NEED) == FG_NEED && g_sh.vpseen)
		return 1;
	g_fg_unknown_state++;
	return 0;
}

/* ends our scene with notifications and hands it to the poller; game: the notification of the frame's own last scene */
static int fg_end_pass(FgPass *ps, const SceGxmNotification *game, SceUInt32 block, int bad, int e, SceGxmNotification *done) {
	SceUInt32 val = g_fg_seq + 1, at = g_fg_seq % FG_NOTIFS;
	ps->game = *game;
	ps->vert.address = g_notif_region + NOTIF_FIRST + at * 2;
	ps->pic.address = g_notif_region + NOTIF_FIRST + at * 2 + 1;
	ps->vert.value = ps->pic.value = val;
	*ps->vert.address = *ps->pic.address = 0;
	int e2 = sceGxmEndScene(g_rctx, &ps->vert, &ps->pic);
	if (bad)
		return fg_fail(bad, e);
	if (e2 < 0)
		return fg_fail(27, e2);
	ps->block = block;
	ps->t_game = ps->t_vert = ps->t_pic = 0;
	ps->t_issue = now32();
	*done = ps->pic;
	__atomic_store_n(&ps->used, 1, __ATOMIC_RELEASE);
	g_fg_seq++;
	return 0;
}

static FgPass *fg_free_pass(void) {
	FgPass *ps = &g_fg_pass[g_fg_seq % FG_NOTIFS];
	if (!ps->used && g_notif_region)
		return ps;
	g_fg_busy++;
	return NULL;
}

/* plain copy of the finished picture into picture "which"; 0 = drawn, *done = its notification */
static int fg_draw(void *src, SceUInt32 block, int which, SceGxmNotification *done) {
	FgPass *ps;
	if (!fg_state_known() || !g_fg_game_fn_ok || !(ps = fg_free_pass()))
		return 1;
	SceGxmContext *ctx = g_rctx;
	SceGxmTexture tex;
	int e;
	if ((e = sceGxmTextureInitLinear(&tex, src, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, (unsigned int)g_fg_pitch, (unsigned int)g_fg_h, 0)) < 0)
		return fg_fail(20, e);
	sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	if ((e = sceGxmBeginScene(ctx, 0, g_fg_rt, NULL, NULL, NULL, &g_fg_surf[which], NULL)) < 0)
		return fg_fail(21, e);
	int bad = fg_fill(&tex, g_fg_vtx, &e);
	rec_restore();                  /* inside the scene, as the HUD replay does it */
	return fg_end_pass(ps, &g_fg_game_fn, block, bad, e, done);
}

static SceUInt32 fg_run_clock(SceUID tid) {
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	return tid > 0 && sceKernelGetThreadInfo(tid, &info) >= 0 ? (SceUInt32)info.runClocks : 0;
}

/* a linear picture of 32 bits per pixel copied as it is into surface "which" */
static int fg_copy(const void *data, unsigned int pitch, const FgVertex *v, int which) {
	SceGxmContext *ctx = g_rctx;
	SceGxmTexture tex;
	int e;
	if ((e = sceGxmTextureInitLinear(&tex, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, pitch, (unsigned int)g_fg_h, 0)) < 0)
		return e;
	sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	if ((e = sceGxmBeginScene(ctx, 0, g_fg_rt, NULL, NULL, NULL, &g_fg_surf[which], NULL)) < 0)
		return e;
	int bad = fg_fill(&tex, v, &e);
	rec_restore();
	int e2 = sceGxmEndScene(ctx, NULL, NULL);
	return bad ? e : e2;
}

/* fg_mask_scene and fg_make_clean leave GXM's state changed: fg_hud_marker puts it back in the game's scene */
/* a small scene: first the alpha everywhere from "start", then the quads from..from+n of g_fg_taps */
static int fg_mask_scene(SceGxmRenderTarget *rt, const SceGxmColorSurface *to, int w, int h, const SceGxmTexture *start,
                         const SceGxmFragmentProgram *fp, const SceGxmTexture *tex, int from, int n) {
	int bad = 0, e;
	const int plain = FG_TAPS_M + 2 * FG_TAPS_Q;
	if ((e = sceGxmBeginScene(g_rctx, 0, rt, NULL, NULL, NULL, to, NULL)) < 0)
		return e;
	fg_begin_layers(w, h);
	if (start)
		fg_layer(g_fg_fp_arep, start, g_fg_taps, g_fg_tap_ind + plain * 6, 6, &bad, &e);
	fg_layer(fp, tex, g_fg_taps, g_fg_tap_ind + from * 6, (unsigned int)n * 6, &bad, &e);
	int e2 = sceGxmEndScene(g_rctx, NULL, NULL);
	return bad ? e : e2;
}

/* the main scene's depth, one value of 8x8, where the CPU can read it */
static int fg_make_map(void) {
	int bad = 0, e;
	FgMap *m = &g_fg_map[g_fg_mapn % FG_MAPS];
	const SceGxmColorSurface *to = &g_fg_surf_map[g_fg_mapn % FG_MAPS];
	SceGxmTexture tex;
	if ((e = sceGxmTextureInitLinear(&tex, (const void *)g_fg_mdep[1], SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, FG_CAP_PITCH, (unsigned int)g_fg_h, 0)) < 0)
		return e;
	sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	m->frame = 0;
	m->done.address = g_notif_region + NOTIF_FIRST + FG_NOTIFS * 2 + g_fg_mapn % FG_MAPS;
	m->done.value = g_fg_mapn + 1;
	*m->done.address = 0;
	if ((e = sceGxmBeginScene(g_rctx, 0, g_fg_rt_q, NULL, NULL, NULL, to, NULL)) < 0)
		return e;
	fg_begin_layers(FG_QW, FG_QH);
	fg_layer(g_fg_fp, &tex, g_fg_vtx_dep, g_fg_ind, FG_IDX, &bad, &e);
	/* in place of the stencil: the average of 2x2 points of the mask as it is now, 255 only where there is no weapon at all */
	fg_layer(g_fg_fp_arep, &g_fg_tex_m, g_fg_taps, g_fg_tap_ind + (FG_TAPS_M + 2 * FG_TAPS_Q) * 6, 6, &bad, &e);
	int e2 = sceGxmEndScene(g_rctx, NULL, &m->done);
	if (bad || e2 < 0)
		return bad ? e : e2;
	sceClibMemcpy(m->cam, g_fg_cam, 64);
	sceClibMemcpy(m->view, g_fg_view, 64);
	__atomic_store_n(&m->frame, g_fg_added + 1, __ATOMIC_RELEASE);  /* what g_fg_added is when this frame's extra picture is made */
	g_fg_mapn++;
	return 0;
}

/* the picture without HUD: colours from the game's picture, alpha 255, or 0 where the depth is the weapon's; then the mask */
static int fg_make_clean(const void *data) {
	SceGxmContext *ctx = g_rctx;
	SceGxmTexture tex;
	SceGxmDepthStencilSurface dep;
	SceUInt32 dw[5];
	int e, bad = 0;
	if ((e = sceGxmTextureInitLinear(&tex, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, (unsigned int)g_fg_pitch, (unsigned int)g_fg_h, 0)) < 0)
		return e;
	sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
	sceClibMemcpy(dw, g_fg_mdep, 20);
	dw[0] = (dw[0] & ~4u) | 2u;     /* load it, do not store it */
	sceClibMemcpy(&dep, dw, 20);
	if ((e = sceGxmBeginScene(ctx, 0, g_fg_rt, NULL, NULL, NULL, &g_fg_surf[FG_CLEAN], &dep)) < 0)
		return e;
	fg_begin_layers(g_fg_w, g_fg_h);
	fg_layer(g_fg_fp_a0, &tex, g_fg_vtx, g_fg_ind, FG_IDX, &bad, &e);
	/* where FG_NEAR is LESS than what is stored: everything but the weapon */
	sceGxmSetViewport(ctx, (float)g_fg_w * 0.5f, (float)g_fg_w * 0.5f, (float)g_fg_h * 0.5f, (float)g_fg_h * -0.5f, FG_NEAR, 0.0f);
	sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_LESS);
	fg_layer(g_fg_fp_arep, &g_fg_tex_one, g_fg_taps, g_fg_tap_ind + (FG_TAPS_M + 2 * FG_TAPS_Q) * 6, 6, &bad, &e);
	int e2 = sceGxmEndScene(ctx, NULL, NULL);
	if (bad || e2 < 0)
		return bad ? e : e2;
	if ((e = fg_mask_scene(g_fg_rt_m, &g_fg_surf_m, FG_MW, FG_MH, &g_fg_tex_one, g_fg_fp_amin, &g_fg_clean_pt, 0, FG_TAPS_M)) < 0 ||
	    (e = fg_mask_scene(g_fg_rt_q, &g_fg_surf_q1, FG_QW, FG_QH, &g_fg_tex_one, g_fg_fp_amin, &g_fg_tex_m_pt, FG_TAPS_M, FG_TAPS_Q)) < 0 ||
	    (e = fg_mask_scene(g_fg_rt_q, &g_fg_surf_q2, FG_QW, FG_QH, &g_fg_tex_zero, g_fg_fp_amax, &g_fg_tex_q1, FG_TAPS_M + FG_TAPS_Q, FG_TAPS_Q)) < 0)
		return e;
	if ((e = fg_make_map()) < 0)
		return e;
	return fg_mask_scene(g_fg_rt_m, &g_fg_surf_m, FG_MW, FG_MH, NULL, g_fg_fp_amin, &g_fg_tex_q2, FG_TAPS_M + 2 * FG_TAPS_Q, 1);
}

/* what is drawn after the HUD (subtitles, one draw) goes into a recording of its own, closed at the end of the scene */
static void fg_tail_close(void) {
	if (!g_rec_tail)
		return;
	RecFrame *f = &g_rec_tailf;
	g_rec_open = 0;
	g_rec_tail = 0;
	f->done = !f->overflow && !f->unmatched && !f->unhandled && !f->instanced && !f->split && f->draws;
}
static void fg_tail_start(void) {
	static SceUInt32 n;
	RecFrame *f = &g_rec_tailf;
	f->ncmd = f->data_used = f->draws = f->nftex = 0;
	f->overflow = f->unmatched = f->unhandled = f->instanced = f->split = 0;
	f->slot = REC_SLOTS + n++ % REC_SLOTS;
	f->done = 0;
	g_rec_resv = g_rec_resf = NULL;
	g_rec_tail = 1;
	g_rec_open = 1;
	rec_snapshot();
}

/* from the HUD's start or replay marker (hudrec.c), render thread: nothing of the HUD is drawn yet */
/* no extra picture asked for, half made or on its way: the frame's end may go through the queue of gxmq.c */
static int fg_quiet(void) {
	return !g_fg || (g_fg_state && !g_fg_want && !g_fg_live && !g_fg_pend && !g_fg_clean_ok);
}

static void fg_hud_marker(void) {
	fg_tail_close();
	if (!g_fg || g_fg_state != 1 || !g_fg_live || g_fg_clean_ok || !g_fg_open || !g_fg_barg[6] || !g_fg_barg[7] || !g_fg_mdep_ok || !fg_state_known())
		return;
	SceUInt32 t0 = now32();
	SceGxmContext *ctx = g_rctx;
	SceGxmColorSurface col;
	SceGxmDepthStencilSurface dep;
	SceGxmValidRegion reg;
	SceUInt32 dw[5];
	sceClibMemcpy(&col, g_fg_bcol, 48);
	sceClibMemcpy(dw, g_fg_bdep, 20);
	sceClibMemcpy(&reg, g_fg_breg, 8);
	void *data = sceGxmColorSurfaceGetData(&col);
	if (!data || sceGxmColorSurfaceGetType(&col) != SCE_GXM_COLOR_SURFACE_LINEAR || sceGxmColorSurfaceGetFormat(&col) != SCE_GXM_COLOR_FORMAT_A8B8G8R8 ||
	    sceGxmColorSurfaceGetStrideInPixels(&col) != (unsigned int)g_fg_pitch)
		return;
	if (!g_fg_surf64_ok && g_fg_opitch == g_fg_pitch) {     /* same size and pitch: only the address differs */
		int good = 1;
		for (int i = 0; i < FG_PICS; i++) {
			SceGxmColorSurface own = col;
			good &= sceGxmColorSurfaceSetData(&own, g_fg_pic[i]) >= 0 && sceGxmColorSurfaceGetData(&own) == g_fg_pic[i];
			if (good)
				g_fg_surf64[i] = own;
		}
		g_fg_surf64_ok = good ? 1 : -1;
	}
	if (dw[0] & 4)
		dw[0] |= 2;             /* the part just ended stores the depth: the rest goes on from it */
	sceClibMemcpy(&dep, dw, 20);
	int e = sceGxmEndScene(ctx, NULL, NULL);
	if (e < 0) {
		fg_fail(30, e);
		return;
	}
	int c = fg_make_clean(data);
	if (g_fg_cap && CAPTURING() && c >= 0) {
		int n = g_fg_capn;
		fg_copy(g_fg_clean, FG_CAP_PITCH, g_fg_vtx_dep, FG_CAP1 + FG_CAPF + n);
		fg_copy((const void *)g_fg_mdep[1], FG_CAP_PITCH, g_fg_vtx_dep, FG_CAP1 + 2 * FG_CAPF + n);
	}
	e = sceGxmBeginScene(ctx, g_fg_barg[1], (const SceGxmRenderTarget *)g_fg_barg[2], g_fg_barg[3] ? &reg : NULL,
	                     (SceGxmSyncObject *)g_fg_barg[4], (SceGxmSyncObject *)g_fg_barg[5], &col, &dep);
	if (e < 0) {
		fg_fail(31, e);         /* this frame loses its HUD; never again */
		return;
	}
	rec_restore();
	if (c < 0) {
		fg_fail(32, c);
		return;
	}
	g_fg_clean_ok = 1;
	g_fg_blk[g_fg_cur_block % FG_BLOCKS].clean_us += now32() - t0;
}

/* from the HUD's end or replay marker, when the HUD is drawn */
static void fg_hud_done(void) {
	const RecFrame *f = rec_frame();
	g_fg_hud_ok = !g_rec_open && f->done && g_rec_mapped;
	g_fg_drawn = 0;
	if (g_fg_hud_ok && g_fg_clean_ok) {
		sceClibMemcpy(g_fg_hcol, g_fg_bcol, 48);
		fg_tail_start();
	}
}

/* from fg_note_begin: the extra picture of the frame queued last, now that the next camera is known (NULL: it is not) */
static void fg_extra(const float *next) {
	FgShow *s = &g_fg_show[(g_fg_added - 1) % FG_SHOWS];
	FgBlock *b = &g_fg_blk[s->block % FG_BLOCKS];
	const RecFrame *f = rec_frame();
	FgPass *ps;
	g_fg_pend = 0;
	if (s->pic < 0 || s->ready || g_rec_open || !f->done || !g_rec_mapped || !fg_state_known() || !(ps = fg_free_pass())) {
		s->ready = -1;
		return;
	}
	SceGxmContext *ctx = g_rctx;
	SceUInt32 t0 = now32(), dw[5];
	FgVertex *grid = (FgVertex *)((unsigned char *)g_fg_warp + FG_GSLOT * (g_fg_seq % FG_NOTIFS));
	int moved = next && fg_move(grid, g_fg_cam, next, g_fg_view, g_fg_view_last, b), e;
	b->move_us += now32() - t0;
	SceGxmDepthStencilSurface dep;
	sceClibMemcpy(dw, g_fg_mdep, 20);
	dw[0] = (dw[0] & ~4u) | 2u;     /* load it, do not store it */
	sceClibMemcpy(&dep, dw, 20);
	/* the world: alpha = 0 where the target or its source is weapon, then the moved picture by that alpha */
	int bad = 0, e2;
	if ((e = sceGxmBeginScene(ctx, 0, g_fg_rt, NULL, NULL, NULL, &g_fg_surf[s->pic], NULL)) < 0) {
		s->ready = -1;
		fg_fail(33, e);
		return;
	}
	fg_begin_layers(g_fg_w, g_fg_h);
	fg_layer(g_fg_fp, &g_fg_clean_tex, g_fg_vtx_clean, g_fg_ind, FG_IDX, &bad, &e);
	if (moved) {
		fg_layer(g_fg_fp_arep, &g_fg_tex_m, g_fg_vtx_clean, g_fg_ind, FG_IDX, &bad, &e);
		fg_layer(g_fg_fp_amin, &g_fg_tex_m, grid, g_fg_gind, FG_GIDX, &bad, &e);
		fg_layer(g_fg_fp_dst, &g_fg_clean_tex, grid, g_fg_gind, FG_GIDX, &bad, &e);
	}
	e2 = sceGxmEndScene(ctx, NULL, NULL);
	if (bad || e2 < 0) {
		rec_restore();
		s->ready = -1;
		fg_fail(bad ? bad : 34, bad ? e : e2);
		return;
	}
	/* the HUD on top, on the same memory as a 64-bit surface: what is there is loaded, as at the split */
	if ((e = sceGxmBeginScene(ctx, 0, g_fg_rt, NULL, NULL, NULL, &g_fg_surf64[s->pic], &dep)) < 0) {
		rec_restore();
		s->ready = -1;
		fg_fail(35, e);
		return;
	}
	rec_restore();
	rec_replay(f, 0);
	if (g_rec_tailf.done)
		rec_replay(&g_rec_tailf, 0);
	rec_restore();
	ps->n = g_fg_added - 1;
	FgT *ft = ft_at(ps->n);
	if (ft) {
		ft->flags |= moved ? 2u : 0u;
		ft->t_start = t0;
		ft->t_issue = now32();
	}
	if (fg_end_pass(ps, &s->game, s->block, bad, e, &s->done) < 0) {
		s->ready = -1;
		return;
	}
	__atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
	SceUInt32 t1 = now32(), late = t1 - s->queued;
	if (g_fg_pend_cap >= 0 && g_fg_cap) {
		FgMeta *m = &g_fg_meta[g_fg_pend_cap];
		m->moved = (SceUInt32)moved;
		m->drawn = t1;
		sceClibMemcpy(m->a, g_fg_cam, 64);
		if (next)
			sceClibMemcpy(m->b, next, 64);
		sceClibMemcpy(m->va, g_fg_view, 64);
		sceClibMemcpy(m->vb, g_fg_view_last, 64);
		fg_copy(g_fg_pic[s->pic], (unsigned int)g_fg_opitch, g_fg_opitch == g_fg_pitch ? g_fg_vtx : g_fg_vtx_dep, FG_CAP1 + 3 * FG_CAPF + g_fg_pend_cap);
	}
	if (b->id == s->block) {
		b->calls_us += t1 - t0;
		b->late_us += late;
		if (late > b->late_max)
			b->late_max = late;
		if (moved) b->moved++;
		else b->still++;
	}
}

/* from the EndScene wrapper, render thread */
static void fg_note_end(const SceGxmNotification *fn) {
	sp_note_end();
	fg_tail_close();
	g_fg_open = 0;
	if (fn) {
		g_fg_game_fn = *fn;
		g_fg_game_fn_ok = 1;
	} else {
		g_fg_game_fn_ok = 0;
	}
}

static int hook_time(void) {
	int r = TAI_CONTINUE(int, g_ref_time);
	static float lm, lo;
	volatile double *dt = (volatile double *)(g_seg1 + FG_DT_SEG1);
	SceUInt32 now = now32(), id = now / FG_BLOCK_US;
	int on = g_fg_state == 1 && g_fg_want && !g_ft && g_fg_last_submit && now - g_fg_last_submit < FG_GAP_US;
	float m = (float)*dt, o = fg_even(m, on);
	if (on) {
		FgBlock *b = &g_fg_blk[id % FG_BLOCKS];
		if (o != m)
			*dt = (double)o;
		if (b->id == id && lm > 0.0f) {
			float a = m - lm, c = o - lo;
			b->dt_n++;
			b->dt_sum += (SceUInt32)(m * 1e6f);
			b->dt_raw += (SceUInt32)((a < 0.0f ? -a : a) * 1e6f);
			b->dt_even += (SceUInt32)((c < 0.0f ? -c : c) * 1e6f);
		}
	}
	lm = on ? m : 0.0f;
	lo = o;
	return r;
}

/* sleeps in short steps until cond; gives up after `ms` */
#define FG_WAIT(cond, ms) do {                                                 \
	SceUInt32 t0_ = now32();                                               \
	while (!(cond)) {                                                      \
		if (now32() - t0_ > (ms) * 1000u) {                            \
			g_fg_timeouts++;                                       \
			break;                                                 \
		}                                                              \
		sceKernelDelayThread(300);                                     \
	}                                                                      \
} while (0)

/* render thread, a frame that will get a moved extra picture. Few bursts, 20 s apart and none in the first two minutes: the
 * copies and the writing (15 MB) disturb the picture. Starts when the camera's position moves (walking); without that, 7 s into
 * the block. Returns the frame's number in the burst or -1 */
static int fg_capture(void *src, SceUInt32 id, SceUInt32 now, SceUInt32 after) {
	static float last[3];
	static SceUInt32 first;
	if (!first)
		first = id;
	if (g_fg_capn < 0) {
		const float *v = g_fg_view;
		float d = 0.0f;
		for (int i = 0; i < 3; i++) {
			float x = -(v[12] * v[i * 4] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]), y = x - last[i];
			d += y < 0.0f ? -y : y;
			last[i] = x;
		}
		SceUInt32 in = now % FG_BLOCK_US;
		static SceUInt32 up, climbs, others;
		static float lz;
		float dz = last[2] - lz;
		lz = last[2];
		up = d < 200.0f && dz > 1.0f && dz < 20.0f ? up + 1u : 0u;
		int climb = up >= 8u && climbs < 2u;    /* a jump rises for about as long, but is rarer than stairs */
		if (g_fg_bursts >= FG_BURSTS || id < first + 2 || (g_fg_burst_block && id < g_fg_burst_block + 1) || in < 1500000u || in > 9000000u)
			return -1;
		if (climb)
			climbs++;
		else if (others >= 2u || id < first + 12 || id < g_fg_burst_block + 2 || (!(d > 8.0f && d < 200.0f) && in < 7000000u))
			return -1;
		else
			others++;
		g_fg_burst_block = id;
		sceClibMemset(g_fg_meta, 0, sizeof(g_fg_meta));
		g_fg_capn = 0;          /* from the next frame on: its parts come before this point */
		return -1;
	}
	if (g_fg_capn >= FG_CAPF)
		return -1;              /* being written */
	int n = g_fg_capn;
	FgMeta *m = &g_fg_meta[n];
	m->frame = g_fg_added;
	m->after = after;
	m->base = g_rec_tailf.draws;
	m->queued = now;
	m->zls = g_fg_mdep[0];
	m->daddr = g_fg_mdep[1];
	if (fg_copy(src, (unsigned int)g_fg_pitch, g_fg_vtx, FG_CAP1 + n) < 0) {
		g_fg_capn = -1;
		return -1;
	}
	__atomic_store_n(&g_fg_capn, n + 1, __ATOMIC_RELEASE);
	return n;
}

/* render thread, before the frame is queued: returns our picture's number or -1 */
static int fg_make(FgShow *s) {
	/* what this frame left behind; the next one starts clean */
	int clean = g_fg_clean_ok, hud = g_fg_hud_ok, dep = g_fg_mdep_ok, cam = g_fg_cam_ok && dep;
	SceUInt32 after = g_fg_drawn;
	g_fg_clean_ok = g_fg_hud_ok = g_fg_mdep_ok = g_fg_live = 0;
	if (g_fg_pend) {                /* the frame before never got its picture: no main scene since */
		g_fg_pend = 0;
		g_fg_show[(g_fg_added - 1) % FG_SHOWS].ready = -1;
	}
	if (g_fg_state < 0)
		return -1;
	SceUInt32 now = now32(), hd = g_hd_time, id = now / FG_BLOCK_US;
	if (!hd || (int)(now - hd) > (int)FG_GAP_US || !g_fg_disp_ok) {
		g_fg_last_submit = 0;
		return -1;
	}
	if (!g_notif_region)
		g_notif_region = sceGxmGetNotificationRegion();
	if (g_fg_state == 0 && fg_setup() < 0)
		return -1;

	FgBlock *b = &g_fg_blk[id % FG_BLOCKS];
	if (id != g_fg_cur_block) {     /* a new block: close the run times of the last one, if it went on until now */
		SceUInt32 m = fg_run_clock(g_main_tid), r = fg_run_clock(sceKernelGetThreadId());
		FgBlock *o = &g_fg_blk[g_fg_cur_block % FG_BLOCKS];
		if (g_fg_cur_block && id == g_fg_cur_block + 1 && o->id == g_fg_cur_block && g_fg_last_submit) {
			o->main_us = m - g_fg_main_run;
			o->render_us = r - g_fg_render_run;
		}
		g_fg_main_run = m;
		g_fg_render_run = r;
		sceClibMemset(b, 0, sizeof(*b));
		__atomic_store_n(&b->id, id, __ATOMIC_RELEASE);
		g_fg_cur_block = id;
		if (g_ft)
			g_fg_want = (int)(id & 1u);
	}
	if (g_fg_last_submit && now - g_fg_last_submit < FG_GAP_US) {
		b->frames++;
		b->frame_us += now - g_fg_last_submit;
	}
	g_fg_last_submit = now;
	s->block = id;
	const RecFrame *t = &g_rec_tailf;
	if (clean && hud)
		g_fg_after_n[t->draws < 7 ? t->draws : 7]++;
	if (!s->base || !g_fg_game_fn_ok)
		return -1;
	if (!g_fg_want || g_fg_noshow) {
		if (CAPTURING())
			g_fg_capn = -1;         /* a burst does not go on into an off block */
		return -1;
	}
	GQ_SYNC();                      /* from here on this thread talks to GXM itself (gxmq.c) */
	g_fg_live = 1;                  /* the next frame gets the split at its HUD */
	int which = (int)(g_fg_picn++ % FG_PICS);
	int tail = t->done || (!t->draws && !t->overflow && !t->instanced && !t->split);
	if (clean && hud && cam && !after && tail) {        /* drawn when the next frame's camera is known */
		s->ready = 0;
		s->queued = now;
		g_fg_pend_cap = g_fg_cap ? fg_capture((void *)s->base, id, now, after) : -1;
		g_fg_pend = 1;
		b->passes++;
		return which;
	}
	if (CAPTURING())
		g_fg_capn = -1;
	if (!clean) b->no_clean++;
	else if (!hud) b->no_hud++;
	else if (!cam) b->no_cam++;
	else {
		b->after++;
		g_fg_why[0] += after != 0;
		g_fg_why[1] += t->overflow != 0;
		g_fg_why[2] += t->unmatched != 0;
		g_fg_why[3] += t->unhandled != 0;
		g_fg_why[4] += t->instanced != 0;
		g_fg_why[5] += t->split != 0;
	}
	if (g_ft)                       /* a plain copy would tell nothing */
		return -1;
	if (fg_draw((void *)s->base, id, which, &s->done) != 0)
		return -1;
	s->ready = 1;
	b->passes++;
	b->calls_us += now32() - now;
	return which;
}

/* from hook_submit, render thread: before and after the game's AddEntry */
static void fg_before_add(const void *callback_data) {
	if (!g_fg || !callback_data)
		return;
	SceUInt32 n = g_fg_added;
	FgShow *s = &g_fg_show[n % FG_SHOWS];
	s->base = *(void *const *)callback_data;
	s->block = 0;
	s->game = g_fg_game_fn;
	s->ready = -1;
	FgT *t = NULL;
	if (g_ft) {
		t = &g_ft_rec[n % FT_N];
		int cams = g_fg_state == 1 && g_fg_mdep_ok && g_fg_cam_ok;
		__atomic_store_n(&t->n, 0, __ATOMIC_RELEASE);
		sceClibMemset((unsigned char *)t + 4, 0, sizeof(*t) - 4);
		t->t_add = now32();
		t->flags = cams ? 4u : 0u;
		if (cams) {
			sceClibMemcpy(t->cam, g_fg_cam, 64);
			sceClibMemcpy(t->view, g_fg_view, 64);
		}
	}
	s->pic = fg_make(s);
	if (t) {
		t->block = s->block;
		t->flags |= s->pic >= 0 ? 1u : 0u;
		__atomic_store_n(&t->n, n + 1, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&g_fg_added, n + 1, __ATOMIC_RELEASE);
}
static void fg_after_add(const void *callback_data) {
	if (!g_fg || !callback_data || g_ft)
		return;
	SceUInt32 n = g_fg_added;       /* the frame just queued is n - 1 */
	const FgShow *s = &g_fg_show[(n - 1) % FG_SHOWS];
	if (n < 2 || s->pic < 0 || (int)(__atomic_load_n(&g_fg_finished, __ATOMIC_ACQUIRE) - (n - 1)) >= 0)
		return;
	SceUInt32 t0 = now32();
	FG_WAIT((int)(__atomic_load_n(&g_fg_finished, __ATOMIC_ACQUIRE) - (n - 1)) >= 0, 60);
	g_fg_blk[s->block % FG_BLOCKS].throttle_us += now32() - t0;
}

/* display thread: a picture of this kind appears at refresh `at`; count how long the one before it was up */
static void fg_shown(int kind, int at, SceUInt32 block) {
	FgBlock *b = &g_fg_blk[block % FG_BLOCKS];
	int n = at - g_fg_vcount_on;
	if (block && b->id == block && g_fg_on_kind >= 0 && n >= 0) {
		int k = n < 1 ? 0 : n > 4 ? 3 : n - 1;
		if (g_fg_on_kind) b->extra[k]++;
		else b->real[k]++;
	}
	g_fg_vcount_on = at;
	g_fg_on_kind = kind;
}

/* for 1.5 s after the buttons: a square on the picture about to be shown, green = on, red = off */
static void fg_badge(const SceDisplayFrameBuf *fb) {
	SceUInt32 t = __atomic_load_n(&g_fg_badge_t, __ATOMIC_ACQUIRE);
	if (!t || now32() - t > 1500000u || !fb->base || fb->pixelformat != 0 || fb->width < 64 || fb->height < 64)
		return;
	for (int y = 12; y < 36; y++) {
		volatile SceUInt32 *p = (volatile SceUInt32 *)fb->base + (SceUInt32)y * fb->pitch + 12;
		for (int x = 0; x < 24; x++)
			p[x] = g_fg_want ? 0xFF00FF00u : 0xFF0000FFu;
	}
}

/* one flip at the next refresh; the counter is read after it: if a refresh slipped in between, we only wait one longer */
static int fg_flip(const SceDisplayFrameBuf *fb, int kind, SceUInt32 block) {
	int e = sceDisplaySetFrameBuf(fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
	g_fg_vcount_set = sceDisplayGetVcount();
	if (e < 0) {
		g_fg_flip_err = e;
		if (++g_fg_flip_errs >= 3)
			g_fg_noshow = 1;
	} else {
		fg_shown(kind, g_fg_vcount_set + 1, block);
	}
	return e;
}

/* from hook_flip, display thread, inside the game's display callback; 1 = shown here, do not call the game's flip */
static int fg_present(const SceDisplayFrameBuf *fb) {
	g_fg_skip_wait = 0;
	if (!g_fg || !fb)
		return 0;
	SceUInt32 n = g_fg_taken;
	if (n == __atomic_load_n(&g_fg_added, __ATOMIC_ACQUIRE))
		return 0;                       /* queued before this test was set up */
	const FgShow s = g_fg_show[n % FG_SHOWS];
	if (s.base != fb->base && n && g_fg_show[(n - 1) % FG_SHOWS].base == fb->base) {
		g_fg_again++;                   /* the same picture once more: bl2tick after a refused immediate flip */
		return 0;
	}
	g_fg_taken = n + 1;
	if (s.base != fb->base) {
		g_fg_mismatch++;
		if (g_fg_mismatch >= 3)
			g_fg_noshow = 1;
		return 0;
	}
	FgT *t = ft_at(n);
	if (t) {
		t->vcount = (SceUInt32)sceDisplayGetVcount();
		t->t_flip = now32();
	}
	if (s.pic < 0 || g_fg_state != 1 || g_ft) {     /* off: the game's own flip, at once in play */
		if (g_fg_state == 1)
			fg_badge(fb);
		fg_shown(0, sceDisplayGetVcount(), s.block);
		return 0;
	}
	FG_WAIT(*s.game.address >= s.game.value, 50);           /* the game's picture is drawn */
	fg_badge(fb);
	FG_WAIT(sceDisplayGetVcount() != g_fg_vcount_set, 40);  /* our last picture is up */
	if (fg_flip(fb, 0, s.block) < 0)
		return 0;
	FG_WAIT(sceDisplayGetVcount() != g_fg_vcount_set, 40);
	/* the extra picture is drawn when the next frame's camera is known, so look at the entry itself, not at the copy */
	const FgShow *q = &g_fg_show[n % FG_SHOWS];
	SceUInt32 t0 = now32();
	int r;
	while ((r = __atomic_load_n(&q->ready, __ATOMIC_ACQUIRE)) >= 0 && !(r == 1 && *q->done.address == q->done.value) && now32() - t0 < 11000u)
		sceKernelDelayThread(300);
	if (r == 1 && *q->done.address == q->done.value) {
		SceDisplayFrameBuf mine = *fb;
		mine.base = g_fg_pic[s.pic];
		mine.pitch = (unsigned int)g_fg_opitch;
		fg_badge(&mine);
		fg_flip(&mine, 1, s.block);
	} else {
		g_fg_blk[s.block % FG_BLOCKS].skipped++;
	}
	g_fg_skip_wait = 1;
	return 1;
}
/* from hook_flip, when it is done */
static void fg_present_end(void) {
	__atomic_store_n(&g_fg_finished, g_fg_taken, __ATOMIC_RELEASE);
}

static int hook_fg_vblank(void) {
	if (g_fg_skip_wait) {
		g_fg_skip_wait = 0;
		return 0;
	}
	return TAI_CONTINUE(int, g_ref_fgv);
}

/* notes when the graphics chip is done; high priority, wakes briefly */
static int fg_poller(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (g_running && g_fg_state >= 0) {
		int busy = 0;
		for (int i = 0; i < FG_NOTIFS; i++) {
			FgPass *p = &g_fg_pass[i];
			if (!__atomic_load_n(&p->used, __ATOMIC_ACQUIRE))
				continue;
			SceUInt32 now = now32();
			busy = 1;
			if (!p->t_game && *p->game.address >= p->game.value)    /* the game only counts it up */
				p->t_game = now;
			if (!p->t_vert && *p->vert.address == p->vert.value)
				p->t_vert = now;
			if (!p->t_pic && *p->pic.address == p->pic.value)
				p->t_pic = now;
			if (p->t_pic || now - p->t_issue > 1000000u) {
				FgBlock *b = &g_fg_blk[p->block % FG_BLOCKS];
				FgT *t = ft_at(p->n);
				if (t) {
					t->t_game = p->t_game;
					t->t_vert = p->t_vert;
					t->t_pic = p->t_pic;
				}
				if (p->t_pic && p->t_vert && p->t_game && b->id == p->block) {
					int late = (int)(p->t_vert - p->t_game);
					SceUInt32 us = p->t_pic - (late > 0 ? p->t_vert : p->t_game);
					b->gpu_n++;
					b->gpu_us += us;
					if (us > b->gpu_max)
						b->gpu_max = us;
				}
				__atomic_store_n(&p->used, 0, __ATOMIC_RELEASE);
			}
		}
		if (g_fg_state == 1)
			fg_prep_poll();
		sceKernelDelayThread(busy ? 300 : 2000);
	}
	return 0;
}

/* worker thread, once a second: records that nobody writes to any more */
static void ft_flush(void) {
	static FgT out[96];             /* a second has at most 60 */
	static SceUInt32 r, seconds;
	if (!g_ft || g_ft_fd < 0)
		return;
	SceUInt32 w = __atomic_load_n(&g_fg_added, __ATOMIC_ACQUIRE);
	w = w > 16u ? w - 16u : 0;
	if (w - r > FT_N - 64u) {
		g_ft_lost += w - r - 64u;
		r = w - 64u;
	}
	int k = 0;
	for (; r != w && k < 96; r++) {
		const FgT *t = ft_at(r);
		if (t && t->block)
			sceClibMemcpy(&out[k++], t, sizeof(*t));
	}
	if (k)
		sceIoWrite(g_ft_fd, out, (SceSize)k * sizeof(FgT));
	if (++seconds % 60 == 0)
		log_line("fgtime: frames not written", (int)g_ft_lost);
}

/* worker thread, once a second */
static void fg_log(void) {
	static SceUInt32 logged;
	static int told, told_err;
	if (!g_fg)
		return;
	ft_flush();
	if (g_fg_state == 1 && !told) {
		told = 1;
		log_line("fgshow: running, width", g_fg_w);
		log_line("fgshow: height", g_fg_h);
		log_line("fgshow: pitch", g_fg_pitch);
		log_line("fgshow: heap used", (int)g_fg_heap_used);
		log_line("fgshow: picture's part of its texture, percent", (int)(g_fg_clean_us * 100.0f));
		if (g_seg1) {   /* the game's GPU memory pools: size at +0xC, used at +0x10 of each */
			log_line("fgshow: game's contiguous pool, size", *(const int *)(g_seg1 + 0xF72F8 + 0x34));
			log_line("fgshow: game's contiguous pool, used", *(const int *)(g_seg1 + 0xF72F8 + 0x38));
			log_line("fgshow: game's video memory pool, size", *(const int *)(g_seg1 + 0xF72F8 + 0x10));
			log_line("fgshow: game's video memory pool, used", *(const int *)(g_seg1 + 0xF72F8 + 0x14));
		}
	}
	if (g_fg_state < 0 && !told_err) {
		told_err = 1;
		log_line("fgshow: OFF, failed at step", g_fg_err_step);
		log_line("fgshow: OFF, error", g_fg_err);
	}
	if (g_fg_capn == FG_CAPF) {
		static SceUID fd = -1;
		sceKernelDelayThread(100000);   /* the last copy is long done */
		if (fd < 0)
			fd = open_csv("fg-cap3.bin", NULL);
		SceUInt32 h[8] = { 0x33434746u, g_fg_burst_block, FG_CAP_PITCH, (SceUInt32)g_fg_h, FG_CAPF, (SceUInt32)g_fg_w, sizeof(FgMeta), FG_CAPS };
		int wrote = -1;
		if (fd >= 0) {
			sceIoWrite(fd, h, sizeof(h));
			sceIoWrite(fd, g_fg_meta, sizeof(g_fg_meta));
			wrote = 0;
			for (int i = 0; i < FG_CAPS; i++) {
				const unsigned char *p = (const unsigned char *)g_fg_capmem + g_fg_cap_bytes * (SceSize)i;
				wrote += sceIoWrite(fd, p, FG_CAP_PITCH * (SceSize)g_fg_h * 4u);
			}
		}
		log_line("fgcap: burst written, bytes", wrote);
		g_fg_bursts++;
		__atomic_store_n(&g_fg_capn, -1, __ATOMIC_RELEASE);
	}
	SceUInt32 cur = now32() / FG_BLOCK_US;
	for (SceUInt32 id = cur > FG_BLOCKS - 2 ? cur - (FG_BLOCKS - 2) : 1; id < cur; id++) {
		const FgBlock *b = &g_fg_blk[id % FG_BLOCKS];
		if (id <= logged || (id == cur - 1 && now32() % FG_BLOCK_US < 1500000u))
			continue;
		logged = id;
		if (__atomic_load_n(&b->id, __ATOMIC_ACQUIRE) != id || !b->frames)
			continue;
		static char line[1024];
		Out o = { line, 0, sizeof(line) };
		const SceUInt32 v[40] = { !b->passes ? 0 : b->passes * 100 >= b->frames * 98 ? 1 : 2,       /* 2: switched in this block */
		                          b->frames, b->frame_us, b->main_us, b->render_us, b->passes, b->calls_us,
		                          b->gpu_n, b->gpu_us, b->gpu_max, b->throttle_us, b->skipped, b->real[0], b->real[1], b->real[2],
		                          b->real[3], b->extra[0], b->extra[1], b->extra[2], b->extra[3],
		                          b->moved, b->still, b->no_clean, b->no_hud, b->no_cam, b->after, b->late_us, b->late_max, b->clean_us,
		                          b->dep_own, b->dep_old, b->dep_none, b->move_us, b->step_n, b->step_sum, b->step_diff,
		                          b->dt_n, b->dt_sum, b->dt_raw, b->dt_even };
		out_u64(&o, sceKernelGetProcessTimeWide());
		out_str(&o, " fgshow: on, frames, us, main, render, passes, calls, gpu n, us, max, throttle, skipped, real 1 2 3 4+, extra 1 2 3 4+, moved, still, no clean, no hud, no cam, after hud, late us, max, clean us; depth own, older, none, move us, steps, sum, change, time n, sum, change, change given:");
		for (int i = 0; i < 40; i++) {
			out_ch(&o, ' ');
			out_u64(&o, v[i]);
		}
		out_ch(&o, '\n');
		write_out(g_fd_log, &o);
	}
	static SceUInt32 busy, unknown;
	static SceUInt32 mism, tmo, ferr;
	if (g_fg_state == 1) {
		static SceUInt32 next;
		if (cur >= next) {
			next = cur + 5;
			busy = g_fg_busy;
			unknown = g_fg_unknown_state;
			mism = g_fg_mismatch;
			tmo = g_fg_timeouts;
			ferr = g_fg_flip_errs;
			for (int i = 0; i < 8; i++)
				if (g_fg_after_n[i]) {
					log_line("fgshow: draws after the HUD", i);
					log_line("fgshow:   in frames", (int)g_fg_after_n[i]);
				}
			for (int i = 0; i < 6; i++)
				if (g_fg_why[i]) {
					log_line("fgshow: plain copy, reason (0 outside 1 overflow 2 unmatched 3 unhandled 4 instanced 5 split)", i);
					log_line("fgshow:   frames", (int)g_fg_why[i]);
				}
			log_line("fgshow: scenes after the HUD's, same surface", (int)g_fg_resumed);
			log_line("fgshow: scenes after the HUD's, another surface", (int)g_fg_other);
			if (g_fg_other)
				for (int i = 0; i < 12; i++)
					log_line(i ? "fgshow:   that surface" : "fgshow:   that surface, 12 words", (int)g_fg_other_col[i]);
			log_line("fgshow: HUD replay errors", (int)g_rp_errors);
			log_line("fgshow: HUD surface copied from the game's", g_fg_surf64_ok);
			log_line("fgshow: depth maps made ready", (int)g_fg_cpu_n);
			log_line("fgshow:   time for them, us", (int)g_fg_prep_us);
			log_line("fgshow: pictures out of order", (int)mism);
			log_line("fgshow: pictures handed over twice", (int)g_fg_again);
			log_line("fgshow: waits given up", (int)tmo);
			log_line("fgshow: flip errors", (int)ferr);
			log_line("fgshow: last flip error", g_fg_flip_err);
			log_line("fgshow: passes left out, slot in use", (int)busy);
			log_line("fgshow: passes left out, state not known yet", (int)unknown);
		}
	}
}

static void fg_init(SceUID modid) {
	SceIoStat st;
	if (!TESTS)
		return;
	SW(g_fg, sceIoGetstat(ROOT_DIR "/fgshow", &st) >= 0 && g_rp_live && !g_gpu && g_hook_vblank < 0 && g_seg1);
	log_line("fgshow", g_fg);
	if (!g_fg)
		return;
	SW(g_ft, sceIoGetstat(ROOT_DIR "/fgtime", &st) >= 0);
	log_line("fgtime", g_ft);
	if (g_ft)
		g_ft_fd = open_csv("fgtime.bin", NULL);
	SW(g_fg_cap, !g_ft && sceIoGetstat(ROOT_DIR "/fgcap", &st) >= 0);
	log_line("fgcap", g_fg_cap);
	{
		static const unsigned char sig[8] = { 0x70, 0xb5, 0x90, 0xed, 0x3f, 0x0a, 0x44, 0xf2 };
		if (sceClibMemcmp((const void *)(g_code_base + FG_SETVIEW), sig, sizeof(sig)) == 0)
			g_hook_setview = taiHookFunctionOffset(&g_ref_setview, modid, 0, FG_SETVIEW, 1, hook_setview);
		log_line("fgshow: hook on the camera set-up", g_hook_setview);
		/* push {r4-r6, lr}; vpush {s16-s19}, then an address (movw, movt r0), which loading changes: sess140 compared it too, no hook */
		static const unsigned char sig2[6] = { 0x70, 0xb5, 0x2d, 0xed, 0x04, 0x8a }, sig3[8] = { 0x00, 0x68, 0x10, 0xf0, 0x01, 0x00, 0x21, 0xd1 };
		if (sceClibMemcmp((const void *)(g_code_base + FG_TIME), sig2, sizeof(sig2)) == 0 &&
		    sceClibMemcmp((const void *)(g_code_base + FG_TIME + 14), sig3, sizeof(sig3)) == 0)
			g_hook_time = taiHookFunctionOffset(&g_ref_time, modid, 0, FG_TIME, 1, hook_time);
		log_line("fgshow: hook on the frame time", g_hook_time);
	}
	/* before the game takes all of it. The display says at once whether it takes a picture from there (black until the
	 * game shows its first one). When none is accepted this early, go on with the first kind that could be had. */
	static const struct { SceUInt32 type; int pitch; SceSize size; } kinds[4] = {
		{ SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 1024, 6u << 20 }, { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 768, 5u << 20 },
		{ SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1024, 6u << 20 }, { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 1024, 6u << 20 } };
	for (int k = 0; k < 4; k++) {
		g_fg_mem = NULL;
		g_fg_blk_pic = sceKernelAllocMemBlock("bl2fg_pic", kinds[k].type, kinds[k].size, NULL);
		if (g_fg_blk_pic >= 0 && sceKernelGetMemBlockBase(g_fg_blk_pic, &g_fg_mem) < 0)
			g_fg_mem = NULL;
		log_line("fgshow: memory kind", k);
		log_line("fgshow: block", g_fg_blk_pic);
		log_line("fgshow: at", (int)g_fg_mem);
		if (!g_fg_mem)
			continue;
		g_fg_opitch = kinds[k].pitch;
		g_fg_mem_size = kinds[k].size;
		if (k == 3)
			break;
		sceClibMemset(g_fg_mem, 0, kinds[k].size);
		SceDisplayFrameBuf fb;
		sceClibMemset(&fb, 0, sizeof(fb));
		fb.size = sizeof(fb);
		fb.pitch = (unsigned int)kinds[k].pitch;
		fb.width = 720;
		fb.height = 408;
		int good = 0;
		for (int i = 0; i < FG_PICS; i++) {
			fb.base = (unsigned char *)g_fg_mem + (SceSize)kinds[k].pitch * 408u * 4u * (SceSize)i;
			int e = sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
			log_line("fgshow: display takes it", e);
			good += e >= 0;
		}
		if (good == FG_PICS)
			break;
		if (good)
			sceDisplaySetFrameBuf(NULL, SCE_DISPLAY_SETBUF_NEXTFRAME);
		sceKernelDelayThread(40000);
		sceKernelFreeMemBlock(g_fg_blk_pic);
	}
	g_hook_fgv = taiHookFunctionImport(&g_ref_fgv, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceDisplayWaitVblankStart, hook_fg_vblank);
	log_line("fgshow: hook sceDisplayWaitVblankStart", g_hook_fgv);
	if (!g_fg_mem || g_hook_fgv < 0) {
		g_fg = 0;
		return;
	}
	g_fg_poller = sceKernelCreateThread("bl2prof_fg", fg_poller, 0x40, 0x1000, 0, 0, NULL);
	log_line("fgshow: poller thread", g_fg_poller);
	if (g_fg_poller < 0)
		g_fg = 0;
}
