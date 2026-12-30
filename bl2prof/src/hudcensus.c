/*
 * HUD replay, stage 1 (switch file "hudcensus", docs/HUDREPLAY.md): counts every GXM call the game makes and
 * which of them fall into the HUD segment of a frame. Changes nothing the game does.
 *
 * HUD segment: in the last scene of a frame (the scene before sceGxmDisplayQueueAddEntry), from the first
 * full-buffer viewport that comes after at least one draw of that scene, to its sceGxmEndScene
 * (benchmarks/2026-11-01-trace: outline quad and world effects first, then the viewport reset, then GFx).
 * The calls of the current scene are kept in a candidate bucket; at the frame's end the last scene's bucket
 * is the HUD.
 *
 * Every hooked function only takes integer and pointer arguments (sceGxmSetViewport, the one with floats,
 * has its own typed hook), so one forwarder passes r0-r3 and 8 stack words through unchanged.
 * Included from main.c (shares its helpers).
 */

typedef struct {
	const char *name;
	SceUInt32 nid;
} CensusImport;

/* every SceGxm import of the game (tools/bl2imports.ps1 -Library SceGxm) except sceGxmSetViewport,
 * sceGxmDisplayQueueAddEntry (hooked by hook_submit) and sceGxmShaderPatcherCreateVertexProgram (typed) */
static const CensusImport g_cimp[] = {
	{ "BeginScene", 0x8734FF4E }, { "ColorSurfaceGetData", 0x2DB6026C }, { "ColorSurfaceGetFormat", 0xF3C1C6C6 },
	{ "ColorSurfaceGetStrideInPixels", 0xF33D9980 }, { "ColorSurfaceGetType", 0x52FDE962 },
	{ "ColorSurfaceInit", 0xED0F6E25 }, { "ColorSurfaceSetGammaMode", 0xF5C89643 },
	{ "CreateRenderTarget", 0x207AF96B }, { "DepthStencilSurfaceInit", 0xCA9D41D1 },
	{ "DepthStencilSurfaceSetForceLoadMode", 0x0C44ACD7 }, { "DepthStencilSurfaceSetForceStoreMode", 0x12AAA7AF },
	{ "DestroyRenderTarget", 0x0B94C50A }, { "Draw", 0xBC059AFC }, { "DrawInstanced", 0x14C4E7D3 },
	{ "EndScene", 0xFE300E2F }, { "Finish", 0x0733D8AE }, { "GetNotificationRegion", 0x8BDE825A },
	{ "GetRenderTargetMemSize", 0xB291C959 }, { "MapFragmentUsseMemory", 0x008402C6 }, { "MapMemory", 0xC61E34FC },
	{ "MapVertexUsseMemory", 0xFA437510 }, { "NotificationWait", 0x9F448E79 },
	{ "ProgramFindParameterByName", 0x277794C4 }, { "ProgramGetParameter", 0x06FF9151 },
	{ "ProgramGetParameterCount", 0xD5D5FCCD }, { "ProgramParameterGetCategory", 0x1997DC17 },
	{ "ProgramParameterGetResourceIndex", 0x5C79D59A }, { "ProgramParameterGetSemantic", 0xE6D9C4CE },
	{ "ProgramParameterGetSemanticIndex", 0xB85CC13E }, { "ReserveFragmentDefaultUniformBuffer", 0x7B1FABB6 },
	{ "ReserveVertexDefaultUniformBuffer", 0x97118913 }, { "SetBackPolygonMode", 0xF66EC6FE },
	{ "SetBackStencilFunc", 0x1A68C8D2 }, { "SetBackStencilRef", 0x866A0517 }, { "SetCullMode", 0xE1CA72AE },
	{ "SetFragmentProgram", 0xAD2F48D9 }, { "SetFragmentTexture", 0x29C34DF5 }, { "SetFrontDepthBias", 0xAAA97F81 },
	{ "SetFrontDepthFunc", 0x14BD831F }, { "SetFrontDepthWriteEnable", 0xF32CBF34 },
	{ "SetFrontPolygonMode", 0xFD93209D }, { "SetFrontStencilFunc", 0xB8645A9A }, { "SetFrontStencilRef", 0x8FA6FE44 },
	{ "SetFrontVisibilityTestEnable", 0x30459117 }, { "SetFrontVisibilityTestIndex", 0x12625C34 },
	{ "SetFrontVisibilityTestOp", 0xD0E3CD9A }, { "SetUniformDataF", 0x65DD0C84 }, { "SetVertexProgram", 0x31FF8ABD },
	{ "SetVertexStream", 0x895DF2E9 }, { "SetVisibilityBuffer", 0x7767EC49 }, { "ShaderPatcherCreate", 0x05032658 },
	{ "ShaderPatcherCreateFragmentProgram", 0x4ED2E49D }, { "ShaderPatcherRegisterProgram", 0x2B528462 },
	{ "SyncObjectCreate", 0x6A6013E1 }, { "TextureInitCube", 0x11DC8DC9 }, { "TextureInitLinear", 0x4811AECB },
	{ "TextureInitLinearStrided", 0x6679BEF0 }, { "TextureInitSwizzled", 0xD572D547 },
	{ "TextureInitSwizzledArbitrary", 0x5DBFBA2C }, { "TextureSetGammaMode", 0xA6D9F4DA },
	{ "TextureSetMagFilter", 0xFA695FD7 }, { "TextureSetMinFilter", 0x416764E3 }, { "TextureSetMipFilter", 0x1CA9FE0B },
	{ "TextureSetUAddrMode", 0x4281763E }, { "TextureSetVAddrMode", 0x126CDAA3 }, { "TransferCopy", 0x62312BF8 },
	{ "TransferFinish", 0x45229C39 }, { "UnmapFragmentUsseMemory", 0x80CCEDBB }, { "UnmapMemory", 0x828C68E8 },
	{ "UnmapVertexUsseMemory", 0x099134F5 }, { "WaitEvent", 0x8BD94593 }, { "InitializeCensus", 0 },
};
#define CIMP_COUNT ((int)(sizeof(g_cimp) / sizeof(g_cimp[0])) - 1)   /* the last entry is a placeholder */
#define CI_DRAW            12
#define CI_BEGIN           0
#define CI_END             14
#define CI_SETVPROG        47
#define CI_SETSTREAM       48
/* sceGxmTransferCopy takes 20 arguments, more than the generic 12-word forwarder passes on (every other
 * hooked import takes 9 or fewer, checked against psp2/gxm.h). The forwarder only worked while GCC compiled
 * it as a tail call that left the caller's stack arguments in place (69 of 72 wrappers in B3F6D53C); the
 * gxmdup build (2026-12-20) turned every wrapper into a real call that passes only 12 words, and the game
 * died at the main menu, about 33 s in, even with the counter off (benchmarks/2026-12-20-gxmdup-crash).
 * It now has its own hook with the full prototype. Never add an import with more than 12 words to CWRAP. */
#define CI_TRANSFERCOPY    65

static int g_census;
static SceUID g_ch[80];
static tai_hook_ref_t g_cref[80];
static SceUInt32 g_c_total[80], g_c_hud[80], g_c_cand[80];
static SceUID g_hook_cvp = -1, g_hook_cvprog = -1;
static tai_hook_ref_t g_ref_cvp, g_ref_cvprog;

/* render-thread state of the frame being built */
static int g_cs_draws;              /* draws in the current scene */
static int g_cs_in_hud;             /* the viewport reset came: counting into the candidate bucket */
static SceUInt32 g_cs_cand_draws, g_cs_cand_idx_bytes, g_cs_cand_vtx_bytes, g_cs_cand_unknown;
static SceUInt32 g_cs_hud_frames, g_cs_frames, g_cs_hud_draws, g_cs_hud_idx_bytes, g_cs_hud_vtx_bytes, g_cs_hud_unknown;
static SceUInt32 g_cs_max_hud_vtx, g_cs_max_hud_idx;
static const void *g_cs_vprog;      /* last vertex program set */
static float g_cs_screen_w = 960.0f;

/* vertex program -> stride of stream 0 and number of streams (from sceGxmShaderPatcherCreateVertexProgram) */
#define VPROG_SLOTS 256
static struct { const void *vp; SceUInt16 stride[4]; SceUInt16 streams; } g_vprog[VPROG_SLOTS];
static SceUInt32 g_vprog_n, g_vprog_full;
static const void *g_cs_stream[4];

static int vprog_find(const void *vp) {
	SceUInt32 n = g_vprog_n < VPROG_SLOTS ? g_vprog_n : VPROG_SLOTS;
	for (SceUInt32 i = 0; i < n; i++)
		if (g_vprog[i].vp == vp)
			return (int)i;
	return -1;
}

static int hook_cvprog(void *patcher, void *id, const SceGxmVertexAttribute *attr, unsigned int nattr,
                       const SceGxmVertexStream *streams, unsigned int nstreams, SceGxmVertexProgram **out) {
	int r = TAI_CONTINUE(int, g_ref_cvprog, patcher, id, attr, nattr, streams, nstreams, out);
	if (r >= 0 && out && *out && vprog_find(*out) < 0) {
		if (g_vprog_n < VPROG_SLOTS) {
			SceUInt32 i = g_vprog_n++;
			g_vprog[i].vp = *out;
			g_vprog[i].streams = (SceUInt16)nstreams;
			for (unsigned int k = 0; k < 4; k++)
				g_vprog[i].stride[k] = (k < nstreams && streams) ? streams[k].stride : 0;
		} else {
			g_vprog_full++;
		}
	}
	return r;
}

static void census_note(int i) {
	g_c_total[i]++;
	if (g_cs_in_hud)
		g_c_cand[i]++;
}

/* a draw in the HUD segment: what a replay would have to copy */
static void census_draw(int prim, int idx_type, const void *idx, unsigned int count) {
	(void)prim;
	g_cs_draws++;
	if (!g_cs_in_hud)
		return;
	g_cs_cand_draws++;
	unsigned int isz = (idx_type & 0x1000000) ? 4 : 2;   /* SCE_GXM_INDEX_FORMAT_U32 = 0x01000000 */
	g_cs_cand_idx_bytes += count * isz;
	SceUInt32 maxi = 0;
	if (idx && count <= 65536) {
		if (isz == 2) {
			const SceUInt16 *p = (const SceUInt16 *)idx;
			for (unsigned int k = 0; k < count; k++)
				if (p[k] > maxi)
					maxi = p[k];
		} else {
			const SceUInt32 *p = (const SceUInt32 *)idx;
			for (unsigned int k = 0; k < count; k++)
				if (p[k] > maxi)
					maxi = p[k];
		}
	}
	int v = vprog_find(g_cs_vprog);
	if (v < 0) {
		g_cs_cand_unknown++;
		return;
	}
	for (int k = 0; k < g_vprog[v].streams && k < 4; k++)
		if (g_cs_stream[k])
			g_cs_cand_vtx_bytes += (maxi + 1) * g_vprog[v].stride[k];
}

/* ---- "gxmdup" (2026-12-20): render-thread GXM census. For every hooked function: calls, time inside the
 * call (timer cost subtracted) and, for the state setters, how many calls set exactly the value already set
 * since the scene began (what a filter could leave out). State is forgotten at every BeginScene, so the first
 * call of a kind in a scene never counts as a repeat. Rows go to gxmdup.csv every 30 s (running totals).
 * Changes nothing the game does. Indexes are positions in g_cimp. */
static int g_dup;
static SceUInt32 g_dup_calls[80], g_dup_rep[80];
static SceUInt64 g_dup_ns[80];          /* time inside the call, ns, before the timer cost is taken off */
static SceUInt32 g_dup_timer_ns;        /* one timer pair, ns */
static SceUID g_fd_dup = -1;
/* last values in this scene; valid flags per slot */
static int g_dl_valid[80];
static int g_dl_v[80][6];
static SceUInt8 g_dl_tex[16][16];
static int g_dl_tex_valid[16];
static int g_dl_stream[16];
static int g_dl_stream_valid[16];
static float g_dl_vp[6];
static int g_dl_vp_valid;

static int dup_same(int k, int n, const int *v) {
	int same = g_dl_valid[k];
	for (int i = 0; i < n; i++) {
		if (g_dl_v[k][i] != v[i])
			same = 0;
		g_dl_v[k][i] = v[i];
	}
	g_dl_valid[k] = 1;
	return same;
}

/* is this call a repeat of the current state? updates the state either way */
static int dup_check(int k, int b, int c, int d, int e, int f, int g) {
	int v[6] = { b, c, d, e, f, g };
	switch (k) {
	case 0: /* BeginScene: forget everything */
		sceClibMemset(g_dl_valid, 0, sizeof(g_dl_valid));
		sceClibMemset(g_dl_tex_valid, 0, sizeof(g_dl_tex_valid));
		sceClibMemset(g_dl_stream_valid, 0, sizeof(g_dl_stream_valid));
		g_dl_vp_valid = 0;
		return 0;
	case 31: case 33: case 34: case 35: case 38: case 39: case 40: case 42: case 43: case 44: case 45: case 47:
		return dup_same(k, 1, v);                 /* one value after the context */
	case 37:
		return dup_same(k, 2, v);                 /* depth bias: factor, units */
	case 32: case 41:
		return dup_same(k, 6, v);                 /* stencil func: func, 3 ops, two masks */
	case 36: {                                    /* fragment texture: index, contents of the 16-byte texture */
		if ((unsigned int)b >= 16 || !c)
			return 0;
		const SceUInt8 *t = (const SceUInt8 *)c;
		int same = g_dl_tex_valid[b];
		for (int i = 0; i < 16; i++) {
			if (g_dl_tex[b][i] != t[i])
				same = 0;
			g_dl_tex[b][i] = t[i];
		}
		g_dl_tex_valid[b] = 1;
		return same;
	}
	case 48: {                                    /* vertex stream: index, pointer */
		if ((unsigned int)b >= 16)
			return 0;
		int same = g_dl_stream_valid[b] && g_dl_stream[b] == c;
		g_dl_stream[b] = c;
		g_dl_stream_valid[b] = 1;
		return same;
	}
	default:
		return 0;
	}
}

static void dup_viewport(const float *v) {   /* from hook_cvp: index CIMP_COUNT */
	int same = g_dl_vp_valid;
	for (int i = 0; i < 6; i++) {
		if (g_dl_vp[i] != v[i])
			same = 0;
		g_dl_vp[i] = v[i];
	}
	g_dl_vp_valid = 1;
	if (same)
		g_dup_rep[CIMP_COUNT]++;
}

static SceUID open_csv(const char *file, const char *header);
static char g_dup_buf[8192];
static void dup_log(void) {
	if (!g_dup)
		return;
	if (g_fd_dup < 0)
		g_fd_dup = open_csv("gxmdup.csv", "t_us,frames,func,calls,repeats,us_net\n");
	if (g_fd_dup < 0)
		return;
	Out o = { g_dup_buf, 0, sizeof(g_dup_buf) };
	SceUInt64 now = sceKernelGetProcessTimeWide();
	for (int i = 0; i <= CIMP_COUNT; i++) {
		if (!g_dup_calls[i])
			continue;
		SceUInt64 cost = (SceUInt64)g_dup_calls[i] * g_dup_timer_ns;
		SceUInt64 net = g_dup_ns[i] > cost ? g_dup_ns[i] - cost : 0;
		out_u64(&o, now); out_ch(&o, ',');
		out_u64(&o, g_cs_frames); out_ch(&o, ',');
		out_str(&o, i == CIMP_COUNT ? "SetViewport" : g_cimp[i].name); out_ch(&o, ',');
		out_u64(&o, g_dup_calls[i]); out_ch(&o, ',');
		out_u64(&o, g_dup_rep[i]); out_ch(&o, ',');
		out_u64(&o, net / 1000); out_ch(&o, '\n');
	}
	write_out(g_fd_dup, &o);
}

static void dup_calibrate(void) {
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	volatile SceUInt64 x = 0;
	for (int i = 0; i < 1000; i++)
		x += sceKernelGetProcessTimeWide();
	SceUInt64 t1 = sceKernelGetProcessTimeWide();
	(void)x;
	g_dup_timer_ns = (SceUInt32)(t1 - t0);   /* us for 1000 calls = ns per call; one pair inside the wrapper */
	log_line("gxmdup: timer ns per call", (int)g_dup_timer_ns);
}

/* stage 2 recorder (hudrec.c, included after this file) */
static int g_rec;
static int g_rec_open;
/* fast path (hudfast.c): in use; NEON index scan; which shadow values are known to be in force */
static int g_fast, g_fast_scan;
static SceUInt32 g_fv, g_fvt, g_fvs;
static int g_rp_live;       /* switch "hudlive": HUD replay always on, for everyday play (hudrec.c) */
static void rec_before(int k, int a, int b, int c, int d, int e, int f, int g);
static void rec_after(int k, int a, int b, int ret);
static void rec_scene_edge(void);
static void fg_note_end(const SceGxmNotification *fn);  /* framegen.c */
static void fg_note_begin(int a, int b, int c, int d, int e, int f, int g, int h);
static void fg_begin_done(int ret);
static void sp_note_begin(const void *col, const void *dep);     /* sharp.c */
static void sp_note_end(void);
static int sp_want(void);
static void sp_draw(void);
static void fg_hud_marker(void);
static void fg_hud_done(void);
static SceUInt32 g_fg_drawn;
static void rec_viewport(const float *v);
/* gxmq.c: inside a scene whose calls go through the queue; every call that is not queued empties it first */
static int g_gq_in;
static void gq_sync(void);
static void gq_begin_done(int ctx, int ret);
static int gq_may_queue_replay(void);
static void gq_queue_replay(void);
static void gq_hud_drawn(void);
#define GQ_SYNC() do { if (__builtin_expect(g_gq_in, 0)) gq_sync(); } while (0)

typedef int (*GenFn12)(int, int, int, int, int, int, int, int, int, int, int, int);
#define CWRAP(k)                                                                                    \
	static int cwrap_##k(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, int l, int m) { \
		struct _tai_hook_user *cur_ = (struct _tai_hook_user *)g_cref[k];                          \
		struct _tai_hook_user *nx_ = (struct _tai_hook_user *)cur_->next;                          \
		GenFn12 fn_ = (GenFn12)(nx_ ? nx_->func : cur_->old);                                      \
		GQ_SYNC();                                                                                 \
		if ((k) == CI_BEGIN || (k) == CI_END) g_gq_in = 0;                                         \
		if ((k) == CI_BEGIN) {                                                                     \
			fg_note_begin(a, b, c, d, e, f, g, h);                                                 \
			g_cs_draws = 0; g_cs_in_hud = 0;                                                       \
			g_fv = g_fvt = g_fvs = 0;                                                              \
			g_cs_cand_draws = g_cs_cand_idx_bytes = g_cs_cand_vtx_bytes = g_cs_cand_unknown = 0;    \
			sceClibMemset(g_c_cand, 0, sizeof(g_c_cand));                                          \
			if (g_rec_open) rec_scene_edge();                                                      \
		} else if ((k) == CI_END) {                                                                \
			fg_note_end((const SceGxmNotification *)c);                                            \
		} else if ((k) == CI_DRAW) {                                                               \
			census_draw(b, c, (const void *)d, (unsigned int)e);                                   \
		} else if ((k) == CI_SETVPROG) {                                                           \
			g_cs_vprog = (const void *)b;                                                          \
		} else if ((k) == CI_SETSTREAM) {                                                          \
			if ((unsigned int)b < 4) g_cs_stream[b] = (const void *)c;                             \
		}                                                                                          \
		census_note(k);                                                                            \
		if (g_rec) rec_before(k, a, b, c, d, e, f, g);                                             \
		SceUInt64 dt0_ = 0;                                                                        \
		if (g_dup) {                                                                               \
			if (dup_check(k, b, c, d, e, f, g)) g_dup_rep[k]++;                                    \
			dt0_ = sceKernelGetProcessTimeWide();                                                  \
		}                                                                                          \
		int r_ = fn_(a, b, c, d, e, f, g, h, i, j, l, m);                                          \
		if (g_dup) {                                                                               \
			g_dup_ns[k] += (sceKernelGetProcessTimeWide() - dt0_) * 1000u;                         \
			g_dup_calls[k]++;                                                                      \
		}                                                                                          \
		if (g_rec) rec_after(k, a, b, r_);                                                         \
		if ((k) == CI_BEGIN) { fg_begin_done(r_); gq_begin_done(a, r_); }                          \
		if ((k) == CI_END) {                                                                       \
			g_cs_in_hud = 0;                                                                       \
			if (g_rec_open) rec_scene_edge();                                                      \
		}                                                                                          \
		return r_;                                                                                 \
	}
CWRAP(0) CWRAP(1) CWRAP(2) CWRAP(3) CWRAP(4) CWRAP(5) CWRAP(6) CWRAP(7) CWRAP(8) CWRAP(9)
CWRAP(10) CWRAP(11) CWRAP(12) CWRAP(13) CWRAP(14) CWRAP(15) CWRAP(16) CWRAP(17) CWRAP(18) CWRAP(19)
CWRAP(20) CWRAP(21) CWRAP(22) CWRAP(23) CWRAP(24) CWRAP(25) CWRAP(26) CWRAP(27) CWRAP(28) CWRAP(29)
CWRAP(30) CWRAP(31) CWRAP(32) CWRAP(33) CWRAP(34) CWRAP(35) CWRAP(36) CWRAP(37) CWRAP(38) CWRAP(39)
CWRAP(40) CWRAP(41) CWRAP(42) CWRAP(43) CWRAP(44) CWRAP(45) CWRAP(46) CWRAP(47) CWRAP(48) CWRAP(49)
CWRAP(50) CWRAP(51) CWRAP(52) CWRAP(53) CWRAP(54) CWRAP(55) CWRAP(56) CWRAP(57) CWRAP(58) CWRAP(59)
CWRAP(60) CWRAP(61) CWRAP(62) CWRAP(63) CWRAP(64) CWRAP(65) CWRAP(66) CWRAP(67) CWRAP(68) CWRAP(69)
CWRAP(70) CWRAP(71)
static void *const g_cwraps[] = {
	cwrap_0, cwrap_1, cwrap_2, cwrap_3, cwrap_4, cwrap_5, cwrap_6, cwrap_7, cwrap_8, cwrap_9,
	cwrap_10, cwrap_11, cwrap_12, cwrap_13, cwrap_14, cwrap_15, cwrap_16, cwrap_17, cwrap_18, cwrap_19,
	cwrap_20, cwrap_21, cwrap_22, cwrap_23, cwrap_24, cwrap_25, cwrap_26, cwrap_27, cwrap_28, cwrap_29,
	cwrap_30, cwrap_31, cwrap_32, cwrap_33, cwrap_34, cwrap_35, cwrap_36, cwrap_37, cwrap_38, cwrap_39,
	cwrap_40, cwrap_41, cwrap_42, cwrap_43, cwrap_44, cwrap_45, cwrap_46, cwrap_47, cwrap_48, cwrap_49,
	cwrap_50, cwrap_51, cwrap_52, cwrap_53, cwrap_54, cwrap_55, cwrap_56, cwrap_57, cwrap_58, cwrap_59,
	cwrap_60, cwrap_61, cwrap_62, cwrap_63, cwrap_64, cwrap_65, cwrap_66, cwrap_67, cwrap_68, cwrap_69,
	cwrap_70, cwrap_71,
};

/* viewport: full buffer after a draw of this scene starts the HUD segment */
static void hook_cvp(SceGxmContext *ctx, float xo, float xs, float yo, float ys, float zo, float zs) {
	typedef void (*VpFn)(SceGxmContext *, float, float, float, float, float, float);
	struct _tai_hook_user *cur = (struct _tai_hook_user *)g_ref_cvp;
	struct _tai_hook_user *nx = (struct _tai_hook_user *)cur->next;
	VpFn fn = (VpFn)(nx ? nx->func : cur->old);
	g_c_total[CIMP_COUNT]++;
	if (g_seg1) { /* read each time: VitaGrafix may patch the size after this plugin started */
		int w = *(const int *)(g_seg1 + SCREEN_W_SEG1);
		if (w >= 320 && w <= 960)
			g_cs_screen_w = (float)w;
	}
	/* x from xo - xs to xo + xs: full width when it starts at 0 and spans the screen width */
	float left = xo - xs, width = 2.0f * xs;
	const float v[6] = { xo, xs, yo, ys, zo, zs };
	GQ_SYNC();
	if (g_rec)
		rec_viewport(v);    /* shadow copy; recorded if a segment is open */
	if (!g_rp_live && g_cs_draws > 0 && !g_cs_in_hud && left > -1.0f && left < 1.0f && width >= g_cs_screen_w * 0.9f)
		g_cs_in_hud = 1;    /* census only; the recorder uses exact markers (hudrec.c) */
	if (g_cs_in_hud)
		g_c_cand[CIMP_COUNT]++;
	if (!g_dup) {
		fn(ctx, xo, xs, yo, ys, zo, zs);
		return;
	}
	dup_viewport(v);
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	fn(ctx, xo, xs, yo, ys, zo, zs);
	g_dup_ns[CIMP_COUNT] += (sceKernelGetProcessTimeWide() - t0) * 1000u;
	g_dup_calls[CIMP_COUNT]++;
}

/* sceGxmTransferCopy with its real prototype (see CI_TRANSFERCOPY) */
static SceUID g_hook_tcopy = -1;
static tai_hook_ref_t g_ref_tcopy;
static int hook_tcopy(unsigned int width, unsigned int height, unsigned int ck_value, unsigned int ck_mask, int ck_mode,
                      int src_format, int src_type, const void *src_addr, unsigned int src_x, unsigned int src_y, int src_stride,
                      int dst_format, int dst_type, void *dst_addr, unsigned int dst_x, unsigned int dst_y, int dst_stride,
                      void *sync, unsigned int sync_flags, const void *notification) {
	GQ_SYNC();
	census_note(CI_TRANSFERCOPY);
	if (g_rec)
		rec_before(CI_TRANSFERCOPY, (int)width, (int)height, (int)ck_value, (int)ck_mask, ck_mode, src_format, src_type);
	SceUInt64 t0 = g_dup ? sceKernelGetProcessTimeWide() : 0;
	int r = TAI_CONTINUE(int, g_ref_tcopy, width, height, ck_value, ck_mask, ck_mode, src_format, src_type, src_addr,
	                     src_x, src_y, src_stride, dst_format, dst_type, dst_addr, dst_x, dst_y, dst_stride,
	                     sync, sync_flags, notification);
	if (g_dup) {
		g_dup_ns[CI_TRANSFERCOPY] += (sceKernelGetProcessTimeWide() - t0) * 1000u;
		g_dup_calls[CI_TRANSFERCOPY]++;
	}
	if (g_rec)
		rec_after(CI_TRANSFERCOPY, (int)width, (int)height, r);
	return r;
}

/* at sceGxmDisplayQueueAddEntry, from hook_submit: the last scene's bucket is the HUD */
static void rec_frame_end(void);

static void census_frame_end(void) {
	rec_frame_end();
	g_cs_frames++;
	if (g_cs_cand_draws == 0)
		return;
	g_cs_hud_frames++;
	g_cs_hud_draws += g_cs_cand_draws;
	g_cs_hud_idx_bytes += g_cs_cand_idx_bytes;
	g_cs_hud_vtx_bytes += g_cs_cand_vtx_bytes;
	g_cs_hud_unknown += g_cs_cand_unknown;
	if (g_cs_cand_vtx_bytes > g_cs_max_hud_vtx)
		g_cs_max_hud_vtx = g_cs_cand_vtx_bytes;
	if (g_cs_cand_idx_bytes > g_cs_max_hud_idx)
		g_cs_max_hud_idx = g_cs_cand_idx_bytes;
	for (int i = 0; i <= CIMP_COUNT; i++)
		g_c_hud[i] += g_c_cand[i];
}

static void rec_install(void);
static void fast_init(void);
static void *fast_hook_for(int k);
static void *fast_viewport_hook(void);
static void fast_link(void);

static void census_install(void) {
	SceIoStat st;
	SW(g_census, sceIoGetstat(ROOT_DIR "/hudcensus", &st) >= 0);
	log_line("hudcensus", g_census);
	SW(g_dup, sceIoGetstat(ROOT_DIR "/gxmdup", &st) >= 0);
	log_line("gxmdup", g_dup);
	if (g_dup)
		dup_calibrate();
	rec_install();          /* the recorder needs the census hooks */
	fast_init();
	if (g_rec || g_dup)
		g_census = 1;
	if (!g_census)
		return;
	int ok = 0, bad = 0;
	for (int i = 0; i < CIMP_COUNT; i++) {
		if (i == CI_TRANSFERCOPY) {     /* 20 arguments: typed hook below */
			g_ch[i] = -1;
			continue;
		}
		void *fn = g_fast ? fast_hook_for(i) : g_cwraps[i];
		if (!fn) {
			g_ch[i] = -1;
			continue;
		}
		g_ch[i] = taiHookFunctionImport(&g_cref[i], TAI_MAIN_MODULE, TAI_ANY_LIBRARY, g_cimp[i].nid, fn);
		if (g_ch[i] >= 0)
			ok++;
		else
			bad++;
	}
	g_hook_tcopy = taiHookFunctionImport(&g_ref_tcopy, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, g_cimp[CI_TRANSFERCOPY].nid, hook_tcopy);
	log_line("hudcensus: hook TransferCopy (typed)", g_hook_tcopy);
	log_line("hudcensus: hooks installed", ok);
	log_line("hudcensus: hooks refused", bad);
	g_hook_cvp = taiHookFunctionImport(&g_ref_cvp, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceGxmSetViewport,
	                                   g_fast ? fast_viewport_hook() : (void *)hook_cvp);
	log_line("hudcensus: hook viewport", g_hook_cvp);
	if (g_fast)
		fast_link();
	g_hook_cvprog = taiHookFunctionImport(&g_ref_cvprog, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, 0xB7BBA6D5, hook_cvprog);
	log_line("hudcensus: hook create vertex program", g_hook_cvprog);
}

static void census_release(void) {
	for (int i = 0; i < CIMP_COUNT; i++)
		if (g_census && g_ch[i] >= 0)
			taiHookRelease(g_ch[i], g_cref[i]);
	if (g_hook_cvp >= 0)
		taiHookRelease(g_hook_cvp, g_ref_cvp);
	if (g_hook_tcopy >= 0)
		taiHookRelease(g_hook_tcopy, g_ref_tcopy);
	if (g_hook_cvprog >= 0)
		taiHookRelease(g_hook_cvprog, g_ref_cvprog);
}

/* every 30 s: totals, then every function with HUD calls (per HUD frame x100 for two decimals) */
static void census_log(void) {
	if (!g_census)
		return;
	dup_log();
	log_line("census: frames", (int)g_cs_frames);
	log_line("census: frames with a HUD segment", (int)g_cs_hud_frames);
	log_line("census: HUD draws", (int)g_cs_hud_draws);
	log_line("census: HUD index bytes", (int)g_cs_hud_idx_bytes);
	log_line("census: HUD vertex bytes", (int)g_cs_hud_vtx_bytes);
	log_line("census: HUD draws with unknown stride", (int)g_cs_hud_unknown);
	log_line("census: largest HUD frame, vertex bytes", (int)g_cs_max_hud_vtx);
	log_line("census: largest HUD frame, index bytes", (int)g_cs_max_hud_idx);
	log_line("census: vertex programs known", (int)g_vprog_n);
	log_line("census: vertex program table full", (int)g_vprog_full);
	SceUInt32 all = 0;
	for (int i = 0; i <= CIMP_COUNT; i++)
		all += g_c_total[i];
	log_line("census: GXM calls in all (since start)", (int)all);
	for (int i = 0; i <= CIMP_COUNT; i++) {
		if (!g_c_hud[i])
			continue;
		char msg[96];
		Out o = { msg, 0, sizeof(msg) - 1 };
		out_str(&o, "census HUD calls: ");
		out_str(&o, i == CIMP_COUNT ? "SetViewport" : g_cimp[i].name);
		msg[o.len] = 0;
		log_line(msg, (int)g_c_hud[i]);
	}
}
