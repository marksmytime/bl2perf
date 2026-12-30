/*
 * HUD replay, stage 2b (switch file "hudrec", docs/HUDREPLAY.md): records exactly the HUD's GXM calls of every
 * frame and replays each recording once, invisibly, in the next frame. Changes nothing on screen.
 *
 * Exact bounds (2026-11-30): FGFxEngine::RenderUI (seg0 0x49E138) runs on the main thread and calls
 * GFxMovieRoot::Display (seg0 0x8CDA7E) for every movie on screen; Display only queues render commands into
 * the ring at seg1 +0xD6750 (0x8101234E reserves, 0x810123C0 commits). We hook Display and, for the HUD movie
 * (pUMovie of class WillowHUDGFxMovie), queue a marker command of our own before and after it, built like the
 * game's own 8-byte commands (vtable: dtor, deleting dtor, Execute returning the size, describe). On the render
 * thread the "start" marker opens a recording and the "end" marker closes it: everything in between is the HUD.
 *
 * A recording holds the render state in force at the start (shadow copies of every state call), then every
 * state call, uniform reserve and write, and draw, with the index, vertex and uniform data copied into a block
 * of our own that is mapped for the GPU (4 slots, so the GPU never reads a slot that is being rewritten).
 *
 * Invisible replay: at the end marker, the previous frame's recording is issued again through our own GXM
 * imports (not hooked, so the shadow state stays the game's) with the viewport collapsed to a point, so no
 * pixel is drawn; then every state the game had set is set again from the shadow copies, so the game's own
 * view of the GXM state is right again. Errors returned by GXM are counted.
 * sceGxmSetVisibilityBuffer is never replayed or restored: GXM only takes it outside a scene (0x805B0007,
 * WITHIN_SCENE, once per replay in the stage 2b run), and the game sets it before BeginScene.
 *
 * Stage 3 (switch file "hudreplay", implies "hudrec"): 15 s phases on the process clock, 0 = normal (no markers,
 * nothing recorded), 1 = replay. In phase 1 the HUD's Display is left out when all of these hold: at most 1 of
 * the HUD Displays right before it was left out (never more than 2 in a row), the last one less than 60 ms ago,
 * same movie as the last real one, GFxMovieRoot::Advance has not run for it since that real one (so its display
 * tree is unchanged: with bl2tick's hudlite at least every 2nd frame), and the recorder had no incomplete
 * recording or missed replay in the last 5 s. (First run: only 1 left out in a row was allowed.) Instead of Display a
 * "replay" marker is queued: on the render thread it issues the last recording (made by the real Display of the
 * frame before, closed by then since the ring runs in order) with its own viewport, then restores the state.
 * No invisible replays in this mode.
 */

enum {
	RC_VPROG = 1, RC_FPROG, RC_STREAM, RC_TEX, RC_POLYF, RC_POLYB, RC_STENF, RC_STENB, RC_REFF, RC_REFB,
	RC_CULL, RC_DBIAS, RC_DFUNC, RC_DWRITE, RC_VTEN, RC_VTIDX, RC_VTOP, RC_VISBUF, RC_RESV, RC_RESF, RC_UNI,
	RC_DRAW, RC_VIEWPORT,
};
typedef struct {
	SceUInt8 type, idx;
	SceUInt16 pad;
	SceUInt32 a, b, c, d, e, f;
} RecCmd;

#define REC_CMDS      8192          /* 3,340 seen at most (2026-11-30) */
#define REC_DATA      (1024 * 1024) /* 420,980 bytes seen at most */
#define REC_SLOTS     4             /* data slots: written at recording n % 4, read by the GPU one frame later */
#define REC_TAIL      (64 * 1024)   /* data slots of the recording after the HUD (framegen.c), as many as REC_SLOTS */
#define REC_BLOCK     (REC_SLOTS * (REC_DATA + REC_TAIL))
#define REC_TEX       64
#define REC_FTEX      32            /* distinct textures noted per recording */

typedef struct {
	const SceGxmTexture *ftex[REC_FTEX];   /* textures this recording used (pointers into its own commands) */
	SceUInt32 nftex;
	RecCmd cmd[REC_CMDS];
	SceUInt32 ncmd, data_used, draws, slot;
	SceUInt32 overflow, unmatched, unhandled, instanced, split;
	SceUInt32 sig;          /* hash of the draw and program sequence, to see how stable recordings are */
	int done;               /* closed by its end marker and complete: may be replayed */
} RecFrame;

/* g_rec and g_rec_open (a recording is open) are declared in hudcensus.c */
static RecFrame g_recf[2];
static RecFrame g_rec_tailf;            /* framegen.c: subtitles and the like, drawn after the HUD */
static int g_rec_tail;                  /* the open recording is that one */
static SceUInt32 g_rec_n;               /* recordings started; the open or last one is g_recf[g_rec_n & 1] */
static unsigned char *g_rec_data[2 * REC_SLOTS];
static SceUID g_rec_blk = -1;
static int g_rec_mapped;
static SceGxmContext *g_rctx;           /* the game's context, from its own calls */

/* shadow state, kept for every call outside and inside the HUD */
typedef struct {
	const void *vprog, *fprog;
	SceUInt32 polyf, polyb, stenf[6], stenb[6], reff, refb, cull, dbias[2], dfunc, dwrite, vten, vtidx, vtop, visbuf[2];
	SceUInt32 seen;     /* bit per field below */
	SceUInt32 tex[16][4];
	SceUInt32 texseen;
	SceUInt32 vp[6];
	int vpseen;
} RecShadow;
static RecShadow g_sh;
enum { SH_VPROG = 1, SH_FPROG = 2, SH_POLYF = 4, SH_POLYB = 8, SH_STENF = 16, SH_STENB = 32, SH_REFF = 64, SH_REFB = 128,
       SH_CULL = 256, SH_DBIAS = 512, SH_DFUNC = 1024, SH_DWRITE = 2048, SH_VTEN = 4096, SH_VTIDX = 8192, SH_VTOP = 16384,
       SH_VISBUF = 32768 };
static const void *g_rec_resv, *g_rec_resf;

/* totals for the log */
static SceUInt32 g_rt_frames, g_rt_complete, g_rt_overflow, g_rt_unmatched, g_rt_unhandled, g_rt_instanced, g_rt_split;
static SceUInt32 g_rt_data_max, g_rt_cmd_max, g_rt_same_sig, g_rt_sig_frames, g_rt_last_sig;
static SceUInt32 g_rt_unhandled_by[80];
static SceUInt32 g_rt_starts, g_rt_ends, g_rt_end_unopened, g_rt_flips;
static SceUInt32 g_rp_count, g_rp_skipped, g_rp_us, g_rp_us_max, g_rp_errors, g_rp_first_err, g_rp_first_err_type;
static SceUInt32 g_rp_draws, g_rp_calls, g_rp_err_by[32];
static volatile SceUInt32 g_mk_queued, g_mk_inline, g_mk_hud_found, g_mk_refused;
/* stage 3 */
static int g_rp_cycle;                      /* switch "hudreplay" */
static volatile SceUInt32 g_rt_bad;         /* render thread: incomplete recordings and missed replays */
static SceUInt32 g_pl_markers, g_pl_missed, g_pl_us, g_pl_us_max;
static SceUInt32 g_sk_real[2], g_sk_left[2], g_sk_adv, g_sk_gap, g_sk_held, g_sk_other_view;

/* textures seen in the HUD, for the worker's change check */
static struct { const void *data; SceUInt32 bytes, w, h, fmt, hash, checks, changes; } g_rtex[REC_TEX];
static SceUInt32 g_rtex_n;

static RecFrame *rec_frame(void) { return g_rec_tail ? &g_rec_tailf : &g_recf[g_rec_n & 1]; }

static RecCmd *rec_emit(int type) {
	RecFrame *f = rec_frame();
	if (f->ncmd >= REC_CMDS) {
		f->overflow++;
		return NULL;
	}
	RecCmd *c = &f->cmd[f->ncmd++];
	sceClibMemset(c, 0, sizeof(*c));
	c->type = (SceUInt8)type;
	f->sig = (f->sig ^ (SceUInt32)type) * 16777619u;
	return c;
}

/* copy n bytes into the recording's data slot; returns the offset or 0xFFFFFFFF */
static SceUInt32 rec_copy(const void *src, SceUInt32 n) {
	RecFrame *f = rec_frame();
	unsigned char *base = g_rec_data[f->slot];
	SceUInt32 off = (f->data_used + 15u) & ~15u;
	if (!src || !base || off + n > (f->slot < REC_SLOTS ? REC_DATA : REC_TAIL)) {
		f->overflow++;
		return 0xFFFFFFFFu;
	}
	sceClibMemcpy(base + off, src, n);
	f->data_used = off + n;
	return off;
}

static void rec_note_texture(const SceGxmTexture *t) {
	const void *data = sceGxmTextureGetData(t);
	for (SceUInt32 i = 0; i < g_rtex_n; i++)
		if (g_rtex[i].data == data)
			return;
	if (g_rtex_n >= REC_TEX)
		return;
	SceUInt32 w = sceGxmTextureGetWidth(t), h = sceGxmTextureGetHeight(t), fmt = (SceUInt32)sceGxmTextureGetFormat(t);
	SceUInt32 base = fmt & 0x9F000000u, bits;
	/* bits per pixel for the base formats seen in the HUD; anything else is not hashed */
	if (base == 0x80000000u) bits = 2;          /* PVRT 2bpp */
	else if (base == 0x81000000u) bits = 4;     /* PVRT 4bpp */
	else if (base == 0x00000000u) bits = 8;     /* U8 */
	else if (base == 0x0C000000u) bits = 32;    /* U8U8U8U8 */
	else bits = 0;
	SceUInt32 i = g_rtex_n;
	g_rtex[i].data = data;
	g_rtex[i].w = w;
	g_rtex[i].h = h;
	g_rtex[i].fmt = fmt;
	g_rtex[i].bytes = bits ? (w * h * bits) / 8 : 0;
	__atomic_store_n(&g_rtex_n, i + 1, __ATOMIC_RELEASE);
}

static void rec_snapshot(void) {
	RecCmd *c;
	if ((g_sh.seen & SH_VPROG) && (c = rec_emit(RC_VPROG))) c->a = (SceUInt32)g_sh.vprog;
	if ((g_sh.seen & SH_FPROG) && (c = rec_emit(RC_FPROG))) c->a = (SceUInt32)g_sh.fprog;
	if ((g_sh.seen & SH_POLYF) && (c = rec_emit(RC_POLYF))) c->a = g_sh.polyf;
	if ((g_sh.seen & SH_POLYB) && (c = rec_emit(RC_POLYB))) c->a = g_sh.polyb;
	if ((g_sh.seen & SH_STENF) && (c = rec_emit(RC_STENF))) sceClibMemcpy(&c->a, g_sh.stenf, 24);
	if ((g_sh.seen & SH_STENB) && (c = rec_emit(RC_STENB))) sceClibMemcpy(&c->a, g_sh.stenb, 24);
	if ((g_sh.seen & SH_REFF) && (c = rec_emit(RC_REFF))) c->a = g_sh.reff;
	if ((g_sh.seen & SH_REFB) && (c = rec_emit(RC_REFB))) c->a = g_sh.refb;
	if ((g_sh.seen & SH_CULL) && (c = rec_emit(RC_CULL))) c->a = g_sh.cull;
	if ((g_sh.seen & SH_DBIAS) && (c = rec_emit(RC_DBIAS))) { c->a = g_sh.dbias[0]; c->b = g_sh.dbias[1]; }
	if ((g_sh.seen & SH_DFUNC) && (c = rec_emit(RC_DFUNC))) c->a = g_sh.dfunc;
	if ((g_sh.seen & SH_DWRITE) && (c = rec_emit(RC_DWRITE))) c->a = g_sh.dwrite;
	if ((g_sh.seen & SH_VTEN) && (c = rec_emit(RC_VTEN))) c->a = g_sh.vten;
	if ((g_sh.seen & SH_VTIDX) && (c = rec_emit(RC_VTIDX))) c->a = g_sh.vtidx;
	if ((g_sh.seen & SH_VTOP) && (c = rec_emit(RC_VTOP))) c->a = g_sh.vtop;
	if ((g_sh.seen & SH_VISBUF) && (c = rec_emit(RC_VISBUF))) { c->a = g_sh.visbuf[0]; c->b = g_sh.visbuf[1]; }
	for (int i = 0; i < 16; i++)
		if ((g_sh.texseen & (1u << i)) && (c = rec_emit(RC_TEX))) {
			c->idx = (SceUInt8)i;
			sceClibMemcpy(&c->a, g_sh.tex[i], 16);
			/* not noted for the texture check: slots the HUD does not set itself are not read by its draws */
		}
	if (g_sh.vpseen && (c = rec_emit(RC_VIEWPORT)))
		sceClibMemcpy(&c->a, g_sh.vp, 24);
}

/* every viewport call: shadow copy, and recorded while a recording is open */
static void rec_viewport(const float *v) {
	sceClibMemcpy(g_sh.vp, v, 24);
	g_sh.vpseen = 1;
	RecCmd *c;
	if (g_rec_open && (c = rec_emit(RC_VIEWPORT)))
		sceClibMemcpy(&c->a, v, 24);
}

static int rec_benign(int k) {
	return (k >= 1 && k <= 4) || k == 16 || (k >= 18 && k <= 28) || k == 51 || k == 52 || (k >= 59 && k <= 64);
}

/* largest index of a 16-bit index list. The lists sit in uncached memory, where every load is slow: 32 bytes
 * at a time instead of 2 (the simple loop was 0.7 ms per frame in Sanctuary) */
static SceUInt32 rec_max16(const SceUInt16 *p, unsigned int n) {
	SceUInt32 m = 0;
	if (g_fast_scan && n >= 16) {
		uint16x8_t a = vdupq_n_u16(0), b = a;
		for (; n >= 16; n -= 16, p += 16) {
			uint16x8x2_t v = { { vld1q_u16(p), vld1q_u16(p + 8) } };
			a = vmaxq_u16(a, v.val[0]);
			b = vmaxq_u16(b, v.val[1]);
		}
		a = vmaxq_u16(a, b);
		uint16x4_t c = vmax_u16(vget_low_u16(a), vget_high_u16(a));
		c = vpmax_u16(c, c);
		c = vpmax_u16(c, c);
		m = vget_lane_u16(c, 0);
	}
	for (; n; n--, p++)
		if (*p > m)
			m = *p;
	return m;
}

/* before the real call: shadow state, and while a recording is open, record */
static void rec_before(int k, int a, int b, int c, int d, int e, int f, int g) {
	RecCmd *r;
	int on = g_rec_open;
	switch (k) {
	case 47: g_rctx = (SceGxmContext *)a;
	         g_sh.vprog = (const void *)b; g_sh.seen |= SH_VPROG; if (on && (r = rec_emit(RC_VPROG))) r->a = (SceUInt32)b; break;
	case 35: g_sh.fprog = (const void *)b; g_sh.seen |= SH_FPROG; if (on && (r = rec_emit(RC_FPROG))) r->a = (SceUInt32)b; break;
	case 40: g_sh.polyf = (SceUInt32)b; g_sh.seen |= SH_POLYF; if (on && (r = rec_emit(RC_POLYF))) r->a = (SceUInt32)b; break;
	case 31: g_sh.polyb = (SceUInt32)b; g_sh.seen |= SH_POLYB; if (on && (r = rec_emit(RC_POLYB))) r->a = (SceUInt32)b; break;
	case 41: case 32: {
		SceUInt32 v[6] = { (SceUInt32)b, (SceUInt32)c, (SceUInt32)d, (SceUInt32)e, (SceUInt32)f, (SceUInt32)g };
		if (k == 41) { sceClibMemcpy(g_sh.stenf, v, 24); g_sh.seen |= SH_STENF; }
		else { sceClibMemcpy(g_sh.stenb, v, 24); g_sh.seen |= SH_STENB; }
		if (on && (r = rec_emit(k == 41 ? RC_STENF : RC_STENB))) sceClibMemcpy(&r->a, v, 24);
		break;
	}
	case 42: g_sh.reff = (SceUInt32)b; g_sh.seen |= SH_REFF; if (on && (r = rec_emit(RC_REFF))) r->a = (SceUInt32)b; break;
	case 33: g_sh.refb = (SceUInt32)b; g_sh.seen |= SH_REFB; if (on && (r = rec_emit(RC_REFB))) r->a = (SceUInt32)b; break;
	case 34: g_sh.cull = (SceUInt32)b; g_sh.seen |= SH_CULL; if (on && (r = rec_emit(RC_CULL))) r->a = (SceUInt32)b; break;
	case 37: g_sh.dbias[0] = (SceUInt32)b; g_sh.dbias[1] = (SceUInt32)c; g_sh.seen |= SH_DBIAS;
	         if (on && (r = rec_emit(RC_DBIAS))) { r->a = (SceUInt32)b; r->b = (SceUInt32)c; } break;
	case 38: g_sh.dfunc = (SceUInt32)b; g_sh.seen |= SH_DFUNC; if (on && (r = rec_emit(RC_DFUNC))) r->a = (SceUInt32)b; break;
	case 39: g_sh.dwrite = (SceUInt32)b; g_sh.seen |= SH_DWRITE; if (on && (r = rec_emit(RC_DWRITE))) r->a = (SceUInt32)b; break;
	case 43: g_sh.vten = (SceUInt32)b; g_sh.seen |= SH_VTEN; if (on && (r = rec_emit(RC_VTEN))) r->a = (SceUInt32)b; break;
	case 44: g_sh.vtidx = (SceUInt32)b; g_sh.seen |= SH_VTIDX; if (on && (r = rec_emit(RC_VTIDX))) r->a = (SceUInt32)b; break;
	case 45: g_sh.vtop = (SceUInt32)b; g_sh.seen |= SH_VTOP; if (on && (r = rec_emit(RC_VTOP))) r->a = (SceUInt32)b; break;
	case 49: g_sh.visbuf[0] = (SceUInt32)b; g_sh.visbuf[1] = (SceUInt32)c; g_sh.seen |= SH_VISBUF;
	         if (on && (r = rec_emit(RC_VISBUF))) { r->a = (SceUInt32)b; r->b = (SceUInt32)c; } break;
	case 36:
		if ((unsigned int)b < 16 && c) {
			sceClibMemcpy(g_sh.tex[b], (const void *)c, 16);
			g_sh.texseen |= 1u << b;
			if (on && (r = rec_emit(RC_TEX))) {
				r->idx = (SceUInt8)b;
				sceClibMemcpy(&r->a, (const void *)c, 16);
				RecFrame *fr = rec_frame();
				if (fr->nftex < REC_FTEX)
					fr->ftex[fr->nftex++] = (const SceGxmTexture *)&r->a;
			}
		}
		break;
	case 46:    /* SetUniformDataF(buffer, parameter, offset, count, data) */
		if (on) {
			int kind = (const void *)a == g_rec_resv ? 1 : (const void *)a == g_rec_resf ? 2 : 0;
			if (!kind) { rec_frame()->unmatched++; break; }
			SceUInt32 off = rec_copy((const void *)e, (SceUInt32)d * 4u);
			if ((r = rec_emit(RC_UNI))) { r->idx = (SceUInt8)kind; r->a = (SceUInt32)b; r->b = (SceUInt32)c; r->c = (SceUInt32)d; r->d = off; }
		}
		break;
	case 12:    /* Draw(ctx, prim, index type, index data, count): copy what it reads */
		g_rctx = (SceGxmContext *)a;
		if (on) {
			RecFrame *fr = rec_frame();
			unsigned int count = (unsigned int)e, isz = ((SceUInt32)c & 0x1000000u) ? 4 : 2;
			const void *idx = (const void *)d;
			SceUInt32 maxi = 0;
			if (idx && count <= 65536) {
				if (isz == 2) maxi = rec_max16(idx, count);
				else { const SceUInt32 *p = idx; for (unsigned int q = 0; q < count; q++) if (p[q] > maxi) maxi = p[q]; }
			} else {
				fr->overflow++;
				break;
			}
			int v = vprog_find(g_sh.vprog);
			if (v < 0) { fr->overflow++; break; }
			for (int s = 0; s < g_vprog[v].streams && s < 4; s++) {
				if (!g_cs_stream[s] || !g_vprog[v].stride[s])
					continue;
				SceUInt32 soff = rec_copy(g_cs_stream[s], (maxi + 1) * g_vprog[v].stride[s]);
				if ((r = rec_emit(RC_STREAM))) { r->idx = (SceUInt8)s; r->a = soff; }
			}
			SceUInt32 ioff = rec_copy(idx, count * isz);
			if ((r = rec_emit(RC_DRAW))) { r->a = (SceUInt32)b; r->b = (SceUInt32)c; r->c = ioff; r->d = count; }
			fr->draws++;
			fr->sig = (fr->sig ^ (SceUInt32)g_sh.fprog) * 16777619u;
		}
		break;
	case 13: if (on) rec_frame()->instanced++; break;
	case 29: case 30: case 48: case 0: case 14: break;   /* handled after the call, by the census, or scene bounds */
	default:
		if (on && !rec_benign(k)) {
			rec_frame()->unhandled++;
			g_rt_unhandled_by[k]++;
		}
		break;
	}
}

/* after the real call: the reserved uniform buffers */
static void rec_after(int k, int a, int b, int ret) {
	(void)a;
	if (ret < 0 || !b)
		return;
	if (k == 30) {
		g_rec_resv = *(void *const *)b;
		RecCmd *r;
		if (g_rec_open && (r = rec_emit(RC_RESV))) r->a = 0;
	} else if (k == 29) {
		g_rec_resf = *(void *const *)b;
		RecCmd *r;
		if (g_rec_open && (r = rec_emit(RC_RESF))) r->a = 0;
	}
}

/* ---- render thread: the markers ---- */

static void rec_close(void) {
	RecFrame *f = rec_frame();
	g_rec_open = 0;
	g_rt_frames++;
	g_rt_overflow += f->overflow != 0;
	g_rt_unmatched += f->unmatched != 0;
	g_rt_unhandled += f->unhandled != 0;
	g_rt_instanced += f->instanced != 0;
	g_rt_split += f->split != 0;
	f->done = !f->overflow && !f->unmatched && !f->unhandled && !f->instanced && !f->split && f->draws;
	if (!f->done)
		__atomic_add_fetch(&g_rt_bad, 1, __ATOMIC_RELEASE);
	if (f->done) {
		g_rt_complete++;
		for (SceUInt32 i = 0; i < f->nftex; i++)
			rec_note_texture(f->ftex[i]);
	}
	if (f->data_used > g_rt_data_max) g_rt_data_max = f->data_used;
	if (f->ncmd > g_rt_cmd_max) g_rt_cmd_max = f->ncmd;
	if (g_rt_sig_frames++ && f->sig == g_rt_last_sig)
		g_rt_same_sig++;
	g_rt_last_sig = f->sig;
}

/* BeginScene or EndScene while a recording is open: the HUD never spans scenes, so it is not replayable */
static void rec_scene_edge(void) {
	if (!g_rec_open)
		return;
	rec_frame()->split++;
	rec_close();
}

static void rec_start(void) {
	g_rt_starts++;
	if (g_rec_open) {           /* the last one never got its end marker */
		rec_frame()->split++;
		rec_close();
	}
	g_rec_n++;
	RecFrame *f = rec_frame();
	f->ncmd = f->data_used = f->draws = f->nftex = 0;
	f->overflow = f->unmatched = f->unhandled = f->instanced = f->split = 0;
	f->slot = g_rec_n % REC_SLOTS;
	f->sig = 2166136261u;
	f->done = 0;
	g_rec_open = 1;
	rec_snapshot();
}

#define RP_CHECK(call, type) do { int e_ = (call); g_rp_calls++;                       \
	if (e_ < 0) { g_rp_err_by[(type) & 31]++;                                            \
		if (!g_rp_errors++) { g_rp_first_err = (SceUInt32)e_; g_rp_first_err_type = (type); } } } while (0)

static float rec_f(SceUInt32 bits) {
	union { SceUInt32 u; float f; } x;
	x.u = bits;
	return x.f;
}

/* issue a finished recording again; invisible: the viewport stays collapsed to a point */
static void rec_replay(const RecFrame *f, int invisible) {
	SceGxmContext *ctx = g_rctx;
	const unsigned char *data = g_rec_data[f->slot];
	void *ubv = NULL, *ubf = NULL;
	if (invisible)
		sceGxmSetViewport(ctx, 0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f);
	for (SceUInt32 i = 0; i < f->ncmd; i++) {
		const RecCmd *c = &f->cmd[i];
		switch (c->type) {
		case RC_VPROG: sceGxmSetVertexProgram(ctx, (const SceGxmVertexProgram *)c->a); break;
		case RC_FPROG: sceGxmSetFragmentProgram(ctx, (const SceGxmFragmentProgram *)c->a); break;
		case RC_STREAM: RP_CHECK(sceGxmSetVertexStream(ctx, c->idx, data + c->a), RC_STREAM); break;
		case RC_TEX: RP_CHECK(sceGxmSetFragmentTexture(ctx, c->idx, (const SceGxmTexture *)&c->a), RC_TEX); break;
		case RC_POLYF: sceGxmSetFrontPolygonMode(ctx, (SceGxmPolygonMode)c->a); break;
		case RC_POLYB: sceGxmSetBackPolygonMode(ctx, (SceGxmPolygonMode)c->a); break;
		case RC_STENF: sceGxmSetFrontStencilFunc(ctx, (SceGxmStencilFunc)c->a, (SceGxmStencilOp)c->b, (SceGxmStencilOp)c->c,
		                                         (SceGxmStencilOp)c->d, (unsigned char)c->e, (unsigned char)c->f); break;
		case RC_STENB: sceGxmSetBackStencilFunc(ctx, (SceGxmStencilFunc)c->a, (SceGxmStencilOp)c->b, (SceGxmStencilOp)c->c,
		                                        (SceGxmStencilOp)c->d, (unsigned char)c->e, (unsigned char)c->f); break;
		case RC_REFF: sceGxmSetFrontStencilRef(ctx, c->a); break;
		case RC_REFB: sceGxmSetBackStencilRef(ctx, c->a); break;
		case RC_CULL: sceGxmSetCullMode(ctx, (SceGxmCullMode)c->a); break;
		case RC_DBIAS: sceGxmSetFrontDepthBias(ctx, (int)c->a, (int)c->b); break;
		case RC_DFUNC: sceGxmSetFrontDepthFunc(ctx, (SceGxmDepthFunc)c->a); break;
		case RC_DWRITE: sceGxmSetFrontDepthWriteEnable(ctx, (SceGxmDepthWriteMode)c->a); break;
		case RC_VTEN: sceGxmSetFrontVisibilityTestEnable(ctx, (SceGxmVisibilityTestMode)c->a); break;
		case RC_VTIDX: sceGxmSetFrontVisibilityTestIndex(ctx, c->a); break;
		case RC_VTOP: sceGxmSetFrontVisibilityTestOp(ctx, (SceGxmVisibilityTestOp)c->a); break;
		case RC_VISBUF: break;     /* outside a scene only (see the top of the file) */
		case RC_RESV: RP_CHECK(sceGxmReserveVertexDefaultUniformBuffer(ctx, &ubv), RC_RESV); break;
		case RC_RESF: RP_CHECK(sceGxmReserveFragmentDefaultUniformBuffer(ctx, &ubf), RC_RESF); break;
		case RC_UNI: {
			void *ub = c->idx == 1 ? ubv : ubf;
			if (!ub) { g_rp_err_by[RC_UNI]++; if (!g_rp_errors++) { g_rp_first_err = 0; g_rp_first_err_type = RC_UNI; } break; }
			RP_CHECK(sceGxmSetUniformDataF(ub, (const SceGxmProgramParameter *)c->a, c->b, c->c,
			                               (const float *)(data + c->d)), RC_UNI);
			break;
		}
		case RC_DRAW:
			RP_CHECK(sceGxmDraw(ctx, (SceGxmPrimitiveType)c->a, (SceGxmIndexFormat)c->b, data + c->c, c->d), RC_DRAW);
			g_rp_draws++;
			break;
		case RC_VIEWPORT:
			if (!invisible)
				sceGxmSetViewport(ctx, rec_f(c->a), rec_f(c->b), rec_f(c->c), rec_f(c->d), rec_f(c->e), rec_f(c->f));
			break;
		default: break;
		}
	}
}

/* set again every state the game had set, so GXM agrees with what the game believes is bound */
static void rec_restore_from(const RecShadow *sh, const void *const *streams) {
	SceGxmContext *ctx = g_rctx;
	if (sh->seen & SH_VPROG) sceGxmSetVertexProgram(ctx, (const SceGxmVertexProgram *)sh->vprog);
	if (sh->seen & SH_FPROG) sceGxmSetFragmentProgram(ctx, (const SceGxmFragmentProgram *)sh->fprog);
	if (sh->seen & SH_POLYF) sceGxmSetFrontPolygonMode(ctx, (SceGxmPolygonMode)sh->polyf);
	if (sh->seen & SH_POLYB) sceGxmSetBackPolygonMode(ctx, (SceGxmPolygonMode)sh->polyb);
	if (sh->seen & SH_STENF)
		sceGxmSetFrontStencilFunc(ctx, (SceGxmStencilFunc)sh->stenf[0], (SceGxmStencilOp)sh->stenf[1], (SceGxmStencilOp)sh->stenf[2],
		                          (SceGxmStencilOp)sh->stenf[3], (unsigned char)sh->stenf[4], (unsigned char)sh->stenf[5]);
	if (sh->seen & SH_STENB)
		sceGxmSetBackStencilFunc(ctx, (SceGxmStencilFunc)sh->stenb[0], (SceGxmStencilOp)sh->stenb[1], (SceGxmStencilOp)sh->stenb[2],
		                         (SceGxmStencilOp)sh->stenb[3], (unsigned char)sh->stenb[4], (unsigned char)sh->stenb[5]);
	if (sh->seen & SH_REFF) sceGxmSetFrontStencilRef(ctx, sh->reff);
	if (sh->seen & SH_REFB) sceGxmSetBackStencilRef(ctx, sh->refb);
	if (sh->seen & SH_CULL) sceGxmSetCullMode(ctx, (SceGxmCullMode)sh->cull);
	if (sh->seen & SH_DBIAS) sceGxmSetFrontDepthBias(ctx, (int)sh->dbias[0], (int)sh->dbias[1]);
	if (sh->seen & SH_DFUNC) sceGxmSetFrontDepthFunc(ctx, (SceGxmDepthFunc)sh->dfunc);
	if (sh->seen & SH_DWRITE) sceGxmSetFrontDepthWriteEnable(ctx, (SceGxmDepthWriteMode)sh->dwrite);
	if (sh->seen & SH_VTEN) sceGxmSetFrontVisibilityTestEnable(ctx, (SceGxmVisibilityTestMode)sh->vten);
	if (sh->seen & SH_VTIDX) sceGxmSetFrontVisibilityTestIndex(ctx, sh->vtidx);
	if (sh->seen & SH_VTOP) sceGxmSetFrontVisibilityTestOp(ctx, (SceGxmVisibilityTestOp)sh->vtop);
	for (int i = 0; i < 16; i++)
		if (sh->texseen & (1u << i))
			sceGxmSetFragmentTexture(ctx, i, (const SceGxmTexture *)sh->tex[i]);
	for (int s = 0; s < 4; s++)
		if (streams[s])
			sceGxmSetVertexStream(ctx, s, streams[s]);
	if (sh->vpseen)
		sceGxmSetViewport(ctx, rec_f(sh->vp[0]), rec_f(sh->vp[1]), rec_f(sh->vp[2]), rec_f(sh->vp[3]),
		                  rec_f(sh->vp[4]), rec_f(sh->vp[5]));
}

static void rec_restore(void) {
	rec_restore_from(&g_sh, g_cs_stream);
	g_fv = g_fvt = g_fvs = 0;   /* fast path: trust nothing until the game sets it again */
}

/* the replay as one command of gxmq.c: what the restore needs is copied when it is queued (render thread), then whoever
 * empties the queue issues it. The recording itself is not touched before the next frame's marker, which empties the queue. */
static struct { const RecFrame *f; RecShadow sh; const void *stream[4]; int sharp; } g_late;
static void rec_replay_late(void) {
	if (g_late.sharp) {
		sp_draw();
		rec_restore_from(&g_late.sh, g_late.stream);
	}
	rec_replay(g_late.f, 0);
	rec_restore_from(&g_late.sh, g_late.stream);
}
static void rec_end(void) {
	g_rt_ends++;
	if (!g_rec_open) {
		g_rt_end_unopened++;
		return;
	}
	rec_close();
	if (g_rp_cycle)
		return;     /* stage 3: replays come from replay markers only */
	/* the invisible replay of the frame before, as stage 3 would issue it one frame late */
	const RecFrame *prev = &g_recf[(g_rec_n - 1) & 1];
	if (g_rec_n < 2 || !prev->done || !g_rec_mapped || !g_rctx) {
		g_rp_skipped++;
		return;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	rec_replay(prev, 1);
	rec_restore();
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	g_rp_count++;
	g_rp_us += us;
	if (us > g_rp_us_max)
		g_rp_us_max = us;
}

/* ---- main thread: marker commands in the game's render command ring ---- */

#define MK_START  1
#define MK_END    2
#define MK_REPLAY 3

/* stage 3, render thread: draw the last recording in place of the HUD's own commands */
static void rec_play(int late) {
	g_pl_markers++;
	const RecFrame *f = rec_frame();
	if (g_rec_open || !f->done || !g_rec_mapped || !g_rctx) {
		g_pl_missed++;
		__atomic_add_fetch(&g_rt_bad, 1, __ATOMIC_RELEASE);
		return;
	}
	if (late) {
		g_late.f = f;
		g_late.sharp = sp_want();
		sceClibMemcpy(&g_late.sh, &g_sh, sizeof(g_sh));
		for (int i = 0; i < 4; i++)
			g_late.stream[i] = g_cs_stream[i];
		g_fv = g_fvt = g_fvs = 0;
		gq_queue_replay();
		return;
	}
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	rec_replay(f, 0);
	rec_restore();
	SceUInt32 us = (SceUInt32)(sceKernelGetProcessTimeWide() - t0);
	g_pl_us += us;
	if (us > g_pl_us_max)
		g_pl_us_max = us;
}
#define GFX_ENGINE_SEG1   0x24964   /* GGFxEngine */
#define RING_SEG1         0xD6750   /* render command ring (0x821E4750) */
#define RING_MT_SEG1      0xD6798   /* threaded rendering on */
#define NAMES_SEG1        0x6ABD0
#define NAME_DICT_SEG1    0x11058
#define MOVIE_DISPLAY_OFF 0x8CDA7E  /* GFxMovieRoot::Display */
#define RC_RESERVE_OFF    0x01234E
#define RC_FLUSH_OFF      0x0123AA
#define RC_COMMIT_OFF     0x0123C0
#define RC_PAD_OFF        0x9F61C4
#define RC_DTOR_OFF       0x9F10EC
#define RC_DDTOR_OFF      0x9FB918
#define RC_DESCR_OFF      0x4A28E2

typedef struct { const void *const *vt; SceUInt32 kind; } RecMarker;
typedef struct { void *data; int num, max; } RecTArray;
typedef int *(*RcReserveFn)(int *ctx, void *ring, int size);
typedef void (*RcCtxFn)(int *ctx);
typedef void (*RcPadFn)(void *at, int size);
static RcReserveFn g_rc_reserve;
static RcCtxFn g_rc_flush, g_rc_commit;
static RcPadFn g_rc_pad;
static const void *g_mk_vt[4];
static int g_mk_ok;
static SceUID g_hook_mdisp = -1;
static tai_hook_ref_t g_ref_mdisp;
static const void *g_hud_cls, *g_not_hud[8];
static SceUInt32 g_not_hud_n;

/* Execute of our marker command, on the render thread; returns the bytes to step over, as the game's do */
static SceUInt32 mk_execute(RecMarker *m) {
	/* a second replay in one frame finds g_gq_hud set: it empties the queue first, as there is only one g_late */
	int late = m->kind == MK_REPLAY && gq_may_queue_replay();
	if (!late)
		GQ_SYNC();      /* what follows talks to GXM directly */
	if (m->kind != MK_END)
		fg_hud_marker();
	if (!late && m->kind != MK_END && !g_rec_open && sp_want()) {   /* late: with the replay, in rec_replay_late */
		sp_draw();
		rec_restore();
	}
	if (m->kind == MK_START)
		rec_start();
	else if (m->kind == MK_END)
		rec_end();
	else if (m->kind == MK_REPLAY)
		rec_play(late);
	if (m->kind != MK_START) {
		fg_hud_done();
		gq_hud_drawn();
	}
	return sizeof(RecMarker);
}

static void mk_put(void *at, SceUInt32 kind) {
	RecMarker *m = (RecMarker *)at;
	m->vt = g_mk_vt;
	m->kind = kind;
}

/* the same steps as the game's own enqueue (FGFxEngine::RenderUI, work/decomp/gfxrender.c) */
static void mk_enqueue(SceUInt32 kind) {
	if (!*(const int *)(g_seg1 + RING_MT_SEG1)) {
		RecMarker m;
		mk_put(&m, kind);
		mk_execute(&m);
		g_mk_inline++;
		return;
	}
	void *ring = (void *)(g_seg1 + RING_SEG1);
	int a[3], b[3];
	g_rc_reserve(a, ring, sizeof(RecMarker));
	if ((SceUInt32)(a[2] - a[1]) < sizeof(RecMarker)) {
		if (a[1])
			g_rc_pad((void *)a[1], a[2] - a[1]);
		g_rc_flush(a);
		int *c = g_rc_reserve(b, ring, sizeof(RecMarker));
		if (c[1])
			mk_put((void *)c[1], kind);
		g_rc_commit(b);
	} else if (a[1]) {
		mk_put((void *)a[1], kind);
	}
	g_rc_commit(a);
	g_mk_queued++;
}

static int rec_obj(const void *p) {
	SceUInt32 v = (SceUInt32)p;
	return v >= (SceUInt32)g_seg1 && v < 0x90000000u && !(v & 3);
}

/* does FName index name the text want? (names are packed: bytes of 0x80 or more stand for a two-letter
 * entry of the table at seg1 +0x11058, as in bl2tick's out_name) */
static int rec_name_is(SceUInt32 index, const char *want) {
	const RecTArray *names = (const RecTArray *)(g_seg1 + NAMES_SEG1);
	if (!rec_obj(names->data) || index >= (SceUInt32)names->num)
		return 0;
	const unsigned char *entry = ((const unsigned char *const *)names->data)[index];
	if (!rec_obj(entry))
		return 0;
	int k = 0;
	if (*(const SceUInt32 *)entry & 1) {
		const short *w = (const short *)(entry + 8);
		for (int i = 0; i < 64 && w[i]; i++)
			if (!want[k] || w[i] != want[k++])
				return 0;
		return want[k] == 0;
	}
	const char *const *dict = (const char *const *)(g_seg1 + NAME_DICT_SEG1);
	const unsigned char *p = entry + 8;
	for (int i = 0; i < 64 && p[i]; i++) {
		unsigned char ch = p[i];
		if (ch & 0x80) {
			if ((ch & 0x7F) >= 127)
				return 0;
			const char *d = dict[ch & 0x7F];
			if ((SceUInt32)d < g_code_base || (SceUInt32)d >= 0x90000000u)
				return 0;
			if (!want[k] || d[0] != want[k++])
				return 0;
			if (d[1] && (!want[k] || d[1] != want[k++]))
				return 0;
		} else if (!want[k] || ch != (unsigned char)want[k++]) {
			return 0;
		}
	}
	return want[k] == 0;
}

/* is this GFx view the HUD? Its FGFxMovie in GGFxEngine's open movies, pUMovie's class WillowHUDGFxMovie */
static int rec_is_hud(const void *view) {
	const unsigned char *eng = *(const unsigned char *const *)(g_seg1 + GFX_ENGINE_SEG1);
	if (!rec_obj(eng))
		return 0;
	const RecTArray *open = (const RecTArray *)(eng + 0x10);
	if (!rec_obj(open->data) || open->num <= 0 || open->num > 32)
		return 0;
	for (int i = 0; i < open->num; i++) {
		const unsigned char *m = ((const unsigned char *const *)open->data)[i];
		if (!rec_obj(m) || *(const void *const *)(m + 0x34) != view)
			continue;
		const unsigned char *um = *(const unsigned char *const *)(m + 0x5C);
		if (!rec_obj(um))
			return 0;
		const unsigned char *cls = *(const unsigned char *const *)(um + 0x38);
		if (!rec_obj(cls))
			return 0;
		if (cls == g_hud_cls)
			return 1;
		for (int j = 0; j < 8; j++)
			if (g_not_hud[j] == cls)
				return 0;
		if (rec_name_is(*(const SceUInt32 *)(cls + 0x30), "WillowHUDGFxMovie")) {
			g_hud_cls = cls;
			g_mk_hud_found++;
			return 1;
		}
		g_not_hud[g_not_hud_n++ & 7] = cls;
		return 0;
	}
	return 0;
}

/* stage 3, main thread: the last HUD Display done for real */
static const void *g_hd_view;               /* HUD view of the last real Display */
static SceUInt32 g_hd_time;                 /* last HUD Display, real or left out (process clock, us); 0 = none to build on */
static int g_hd_left;                       /* HUD Displays left out in a row since the last real one */
static volatile int g_hd_advanced;          /* GFxMovieRoot::Advance ran for g_hd_view since its last real Display */
static volatile SceUInt32 g_hd_adv_n;       /* Advance calls for g_hd_view since the last HUD Display of any kind */
static SceUInt32 g_hd_bad_seen, g_hd_hold_until;
static SceUInt32 g_sk_adv_hist[4], g_sk_run2;
#define HD_LEFT_MAX 2                       /* hudlite never leaves out more than 1 GFx tick in a row at "every 2" */

/* GFxMovieRoot::Advance(this, float dt, unsigned catchup): float argument, so the chain is called typed */
#define MOVIE_ADVANCE_OFF 0x8CB146
typedef float (*RecAdvFn)(void *view, float dt, unsigned catchup);
static SceUID g_hook_madv = -1;
static tai_hook_ref_t g_ref_madv;
static float hook_movie_advance(void *view, float dt, unsigned catchup) {
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_madv;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	RecAdvFn fn = (RecAdvFn)(nx ? nx->func : cur->old);
	if (view == g_hd_view) {
		g_hd_advanced = 1;
		g_hd_adv_n++;
	}
	return fn(view, dt, catchup);
}

/* GFxMovieRoot::Display(this): main thread, from FGFxEngine::RenderUI and RenderTextures */
static int hook_movie_display(void *view) {
	if (!g_mk_ok || !g_main_tid || sceKernelGetThreadId() != g_main_tid || !rec_is_hud(view))
		return TAI_CONTINUE(int, g_ref_mdisp, view);
	if (!g_rp_cycle) {          /* stage 2b: record every frame */
		mk_enqueue(MK_START);
		int r = TAI_CONTINUE(int, g_ref_mdisp, view);
		mk_enqueue(MK_END);
		return r;
	}
	SceUInt32 now = now32();
	int phase = g_rp_live ? 1 : (int)((now / 15000000u) % 2);
	if (phase == 0) {           /* normal: nothing queued, nothing recorded */
		g_hd_time = 0;
		g_sk_real[0]++;
		return TAI_CONTINUE(int, g_ref_mdisp, view);
	}
	SceUInt32 bad = __atomic_load_n(&g_rt_bad, __ATOMIC_ACQUIRE);
	if (bad != g_hd_bad_seen) {
		g_hd_bad_seen = bad;
		g_hd_hold_until = now + 5000000u;
	}
	int held = (SceInt32)(g_hd_hold_until - now) > 0;
	if (g_hd_time) {
		SceUInt32 n = g_hd_adv_n;
		g_sk_adv_hist[n < 3 ? n : 3]++;
	}
	g_hd_adv_n = 0;
	int leave = g_hd_time && g_hd_left < HD_LEFT_MAX && view == g_hd_view && !g_hd_advanced &&
	            now - g_hd_time < 60000u && !held;
	if (leave) {
		mk_enqueue(MK_REPLAY);
		g_hd_left++;
		g_hd_time = now;
		g_sk_left[1]++;
		return 0;
	}
	if (g_hd_time) {            /* why this Display was not left out */
		if (g_hd_left >= HD_LEFT_MAX) g_sk_run2++;
		else if (view != g_hd_view) g_sk_other_view++;
		else if (held) g_sk_held++;
		else if (g_hd_advanced) g_sk_adv++;
		else g_sk_gap++;
	}
	mk_enqueue(MK_START);
	int r = TAI_CONTINUE(int, g_ref_mdisp, view);
	mk_enqueue(MK_END);
	g_hd_view = view;
	g_hd_time = now;
	g_hd_left = 0;
	g_hd_advanced = 0;
	g_sk_real[1]++;
	return r;
}

/* ---- set-up, worker, log ---- */

/* from census_frame_end (sceGxmDisplayQueueAddEntry) */
static void rec_frame_end(void) {
	if (g_rec)
		g_rt_flips++;
}

/* sparse hash: every 8th 32-byte block */
static SceUInt32 rec_hash(const unsigned char *p, SceUInt32 n) {
	SceUInt32 h = 2166136261u;
	for (SceUInt32 o = 0; o + 32 <= n; o += 256)
		for (int k = 0; k < 32; k += 4)
			h = (h ^ *(const SceUInt32 *)(p + o + k)) * 16777619u;
	return h;
}

/* from the worker, every second: do any of the HUD's textures change? */
static void rec_check_textures(void) {
	if (!g_rec || g_rp_live)
		return;
	SceUInt32 n = __atomic_load_n(&g_rtex_n, __ATOMIC_ACQUIRE);
	for (SceUInt32 i = 0; i < n; i++) {
		if (!g_rtex[i].bytes || g_rtex[i].bytes > 4 * 1024 * 1024)
			continue;
		/* only memory the kernel says is mapped as a whole: a texture freed at a level change must not be read */
		SceKernelMemBlockInfo info;
		sceClibMemset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetMemBlockInfoByRange((void *)g_rtex[i].data, g_rtex[i].bytes, &info) < 0)
			continue;
		SceUInt32 h = rec_hash((const unsigned char *)g_rtex[i].data, g_rtex[i].bytes);
		if (g_rtex[i].checks++ && h != g_rtex[i].hash)
			g_rtex[i].changes++;
		g_rtex[i].hash = h;
	}
}

static int rec_bytes_are(SceUInt32 off, const unsigned char *sig, const unsigned char *mask, int n) {
	const unsigned char *p = (const unsigned char *)(g_code_base + off);
	for (int i = 0; i < n; i++)
		if ((p[i] & mask[i]) != (sig[i] & mask[i]))
			return 0;
	return 1;
}

static void rec_install(void) {
	SceIoStat st;
	SW(g_rp_live, sceIoGetstat(ROOT_DIR "/hudlive", &st) >= 0);
	SW(g_rp_cycle, g_rp_live || sceIoGetstat(ROOT_DIR "/hudreplay", &st) >= 0);
	SW(g_rec, g_rp_cycle || sceIoGetstat(ROOT_DIR "/hudrec", &st) >= 0);
	log_line("hudrec", g_rec);
	log_line("hudreplay (stage 3, 15 s off / 15 s on)", g_rp_cycle && !g_rp_live);
	log_line("hudlive (HUD replay always on)", g_rp_live);
	if (!g_rec)
		return;
	g_rec_blk = sceKernelAllocMemBlock("bl2hudrec", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, REC_BLOCK, NULL);
	void *base = NULL;
	if (g_rec_blk >= 0 && sceKernelGetMemBlockBase(g_rec_blk, &base) >= 0 && base) {
		for (int i = 0; i < REC_SLOTS; i++)
			g_rec_data[i] = (unsigned char *)base + i * REC_DATA, g_rec_data[REC_SLOTS + i] = (unsigned char *)base + REC_SLOTS * REC_DATA + i * REC_TAIL;
		/* needs GXM to be initialised: retried from the worker if this early call fails */
		int m = sceGxmMapMemory(base, REC_BLOCK, SCE_GXM_MEMORY_ATTRIB_READ);
		g_rec_mapped = m >= 0;
		log_line("hudrec: data block", (int)base);
		log_line("hudrec: map for the GPU at start", m);
	} else {
		log_line("hudrec: data block alloc FAILED", g_rec_blk);
	}

	/* the game functions the markers use: their bytes must be the ones studied (movw/movt immediates masked) */
	static const unsigned char ff[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
	static const unsigned char s_res[8] = { 0x70,0xB5,0x04,0x1C,0x21,0x60,0x15,0x1C };
	static const unsigned char s_flu[8] = { 0x41,0x68,0x39,0xB1,0xBF,0xF3,0x4F,0x8F };
	static const unsigned char s_com[8] = { 0x10,0xB5,0x04,0x1C,0x60,0x68,0x21,0x68 };
	static const unsigned char s_pad[16] = { 0x4E,0xF2,0x08,0x32,0x41,0x60,0xC8,0xF2,0xF6,0x12,0x12,0xF1,0x08,0x01,0x01,0x60 };
	static const unsigned char m_pad[16] = { 0xF0,0xFB,0x00,0x8F,0xFF,0xFF,0xF0,0xFB,0x00,0x8F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
	static const unsigned char s_dtor[12] = { 0x4E,0xF2,0xF0,0x21,0xC8,0xF2,0xF6,0x11,0x08,0x31,0x01,0x60 };
	static const unsigned char m_dtor[12] = { 0xF0,0xFB,0x00,0x8F,0xF0,0xFB,0x00,0x8F,0xFF,0xFF,0xFF,0xFF };
	static const unsigned char s_disp[16] = { 0x2D,0xE9,0xF0,0x47,0xEE,0xB0,0x46,0xF6,0x64,0x1A,0xC8,0xF2,0xD2,0x1A,0xDA,0xF8 };
	static const unsigned char m_disp[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0xFF,0xFF };
	int ok = g_code_base && g_seg1 &&
	         rec_bytes_are(RC_RESERVE_OFF, s_res, ff, 8) && rec_bytes_are(RC_FLUSH_OFF, s_flu, ff, 8) &&
	         rec_bytes_are(RC_COMMIT_OFF, s_com, ff, 8) && rec_bytes_are(RC_PAD_OFF, s_pad, m_pad, 16) &&
	         rec_bytes_are(RC_DTOR_OFF, s_dtor, m_dtor, 12) && rec_bytes_are(MOVIE_DISPLAY_OFF, s_disp, m_disp, 16);
	log_line("hudrec: game functions as expected", ok);
	if (!ok)
		return;
	g_rc_reserve = (RcReserveFn)(g_code_base + RC_RESERVE_OFF + 1);
	g_rc_flush = (RcCtxFn)(g_code_base + RC_FLUSH_OFF + 1);
	g_rc_commit = (RcCtxFn)(g_code_base + RC_COMMIT_OFF + 1);
	g_rc_pad = (RcPadFn)(g_code_base + RC_PAD_OFF + 1);
	g_mk_vt[0] = (const void *)(g_code_base + RC_DTOR_OFF + 1);
	g_mk_vt[1] = (const void *)(g_code_base + RC_DDTOR_OFF + 1);
	g_mk_vt[2] = (const void *)mk_execute;
	g_mk_vt[3] = (const void *)(g_code_base + RC_DESCR_OFF + 1);
	tai_module_info_t tinfo;
	tinfo.size = sizeof(tinfo);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &tinfo) < 0)
		return;
	if (g_rp_cycle) {
		/* Advance first: stage 3 must know when the HUD changed; without the hook, no replay at all */
		static const unsigned char s_adv[16] = { 0x2D,0xE9,0xF0,0x4F,0x2D,0xED,0x04,0x8A,0xAF,0xB0,0x46,0xF6,0x64,0x12,0xC8,0xF2 };
		static const unsigned char m_adv[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0 };
		if (rec_bytes_are(MOVIE_ADVANCE_OFF, s_adv, m_adv, 16))
			g_hook_madv = taiHookFunctionOffset(&g_ref_madv, tinfo.modid, 0, MOVIE_ADVANCE_OFF, 1, hook_movie_advance);
		log_line("hudreplay: hook GFx movie advance", g_hook_madv);
		if (g_hook_madv < 0)
			return;
	}
	g_hook_mdisp = taiHookFunctionOffset(&g_ref_mdisp, tinfo.modid, 0, MOVIE_DISPLAY_OFF, 1, hook_movie_display);
	log_line("hudrec: hook GFx movie display", g_hook_mdisp);
	g_mk_ok = g_hook_mdisp >= 0;
}

static void rec_retry_map(void) {
	if (!g_rec || g_rec_mapped || !g_rec_data[0])
		return;
	int m = sceGxmMapMemory(g_rec_data[0], REC_BLOCK, SCE_GXM_MEMORY_ATTRIB_READ);
	g_rec_mapped = m >= 0;
	log_line("hudrec: map for the GPU (retry)", m);
}

static void rec_release(void) {
	if (g_hook_mdisp >= 0)
		taiHookRelease(g_hook_mdisp, g_ref_mdisp);
	if (g_hook_madv >= 0)
		taiHookRelease(g_hook_madv, g_ref_madv);
	if (g_rec_mapped && g_rec_data[0])
		sceGxmUnmapMemory(g_rec_data[0]);
	if (g_rec_blk >= 0)
		sceKernelFreeMemBlock(g_rec_blk);
}

/* "hudlive" in lean mode: a few lines once a minute */
static void rec_log_live(void) {
	if (!g_rp_live)
		return;
	log_line("hudlive: HUD replayed", (int)g_sk_left[1]);
	log_line("hudlive: HUD drawn for real", (int)g_sk_real[1]);
	log_line("hudlive: recordings not complete", (int)(g_rt_frames - g_rt_complete));
	log_line("hudlive: replays with nothing to draw", (int)g_pl_missed);
	log_line("hudlive: replay errors", (int)g_rp_errors);
	log_line("hudlive: mapped for the GPU", g_rec_mapped);
}

static void rec_log(void) {
	if (!g_rec)
		return;
	log_line("hudrec: HUD movie identified", (int)g_mk_hud_found);
	log_line("hudrec: markers queued", (int)g_mk_queued);
	log_line("hudrec: markers run inline", (int)g_mk_inline);
	log_line("hudrec: start markers run", (int)g_rt_starts);
	log_line("hudrec: end markers run", (int)g_rt_ends);
	log_line("hudrec: end markers without a start", (int)g_rt_end_unopened);
	log_line("hudrec: frames shown", (int)g_rt_flips);
	log_line("hudrec: recordings closed", (int)g_rt_frames);
	log_line("hudrec: recordings complete", (int)g_rt_complete);
	log_line("hudrec: recordings with overflow", (int)g_rt_overflow);
	log_line("hudrec: recordings with unmatched uniform writes", (int)g_rt_unmatched);
	log_line("hudrec: recordings with unhandled calls", (int)g_rt_unhandled);
	log_line("hudrec: recordings with instanced draws", (int)g_rt_instanced);
	log_line("hudrec: recordings split by a scene edge", (int)g_rt_split);
	log_line("hudrec: largest data per recording", (int)g_rt_data_max);
	log_line("hudrec: most commands per recording", (int)g_rt_cmd_max);
	log_line("hudrec: recordings with the same sequence as the one before", (int)g_rt_same_sig);
	log_line("hudrec: mapped for the GPU", g_rec_mapped);
	log_line("hudrec: invisible replays", (int)g_rp_count);
	log_line("hudrec: replays left out (no complete recording before)", (int)g_rp_skipped);
	log_line("hudrec: replayed draws", (int)g_rp_draws);
	log_line("hudrec: replay calls checked", (int)g_rp_calls);
	log_line("hudrec: replay errors", (int)g_rp_errors);
	if (g_rp_errors) {
		log_line("hudrec: first replay error code", (int)g_rp_first_err);
		log_line("hudrec: first replay error command", (int)g_rp_first_err_type);
	}
	log_line("hudrec: replay us per replay", g_rp_count ? (int)(g_rp_us / g_rp_count) : 0);
	log_line("hudrec: replay us max", (int)g_rp_us_max);
	for (int k = 0; k < 32; k++)
		if (g_rp_err_by[k]) {
			char msg[64];
			Out o = { msg, 0, sizeof(msg) - 1 };
			out_str(&o, "hudrec: replay errors, command ");
			out_u64(&o, (SceUInt64)k);
			msg[o.len] = 0;
			log_line(msg, (int)g_rp_err_by[k]);
		}
	if (g_rp_cycle) {
		log_line("hudreplay: HUD drawn for real, normal phase", (int)g_sk_real[0]);
		log_line("hudreplay: HUD drawn for real, replay phase", (int)g_sk_real[1]);
		log_line("hudreplay: HUD Display left out (replayed)", (int)g_sk_left[1]);
		log_line("hudreplay: drawn for real: HUD advanced", (int)g_sk_adv);
		log_line("hudreplay: drawn for real: 60 ms gap", (int)g_sk_gap);
		log_line("hudreplay: drawn for real: held after a fault", (int)g_sk_held);
		log_line("hudreplay: drawn for real: other movie", (int)g_sk_other_view);
		log_line("hudreplay: drawn for real: already 2 left out in a row", (int)g_sk_run2);
		log_line("hudreplay: HUD Displays after 0 Advance calls", (int)g_sk_adv_hist[0]);
		log_line("hudreplay: HUD Displays after 1 Advance call", (int)g_sk_adv_hist[1]);
		log_line("hudreplay: HUD Displays after 2 Advance calls", (int)g_sk_adv_hist[2]);
		log_line("hudreplay: HUD Displays after 3+ Advance calls", (int)g_sk_adv_hist[3]);
		log_line("hudreplay: replay markers run", (int)g_pl_markers);
		log_line("hudreplay: replay markers with nothing to draw", (int)g_pl_missed);
		log_line("hudreplay: replay us per replay", g_pl_markers > g_pl_missed ? (int)(g_pl_us / (g_pl_markers - g_pl_missed)) : 0);
		log_line("hudreplay: replay us max", (int)g_pl_us_max);
	}
	for (int k = 0; k < 80; k++)
		if (g_rt_unhandled_by[k]) {
			char msg[96];
			Out o = { msg, 0, sizeof(msg) - 1 };
			out_str(&o, "hudrec unhandled: ");
			out_str(&o, k == CIMP_COUNT ? "SetViewport" : g_cimp[k].name);
			msg[o.len] = 0;
			log_line(msg, (int)g_rt_unhandled_by[k]);
		}
	SceUInt32 n = __atomic_load_n(&g_rtex_n, __ATOMIC_ACQUIRE);
	log_line("hudrec: HUD textures seen", (int)n);
	for (SceUInt32 i = 0; i < n; i++) {
		char msg[96];
		Out o = { msg, 0, sizeof(msg) - 1 };
		out_str(&o, "hudrec texture ");
		out_u64(&o, g_rtex[i].w); out_ch(&o, 'x'); out_u64(&o, g_rtex[i].h);
		out_str(&o, " fmt "); out_hex32(&o, g_rtex[i].fmt);
		out_str(&o, " checks/changes");
		msg[o.len] = 0;
		log_line(msg, (int)((g_rtex[i].checks << 16) | (g_rtex[i].changes & 0xFFFF)));
	}
}
