/*
 * Sharper picture (2026-12-25, switch files "sharp" and "sharpcycle"; needs "hudlive", not together with "fgshow").
 *
 * The game draws 720x408 and the display chip stretches it to 960x544 (bilinear; it knows only that and nearest neighbour).
 * The frame's last scene (effects, HUD) goes on from the picture the main scene left in memory. Just before the HUD is drawn, the
 * fine detail of that picture is added to the last scene once more: out = picture + K * (P - blur(P)), P = the picture in memory.
 * No scene, no picture memory and no wait of our own: three full-screen quads and two that only set the alpha.
 *   alpha = K/2 | - alpha * P(+1/2, +1/2) | - alpha * P(-1/2, -1/2) | alpha = K | + alpha * P
 * (each half-pixel step is the mean of four pixels). Effects and HUD are not sharpened.
 * P is read while the same memory is being written: a neighbouring 32x32 tile may already hold the finished picture, with effects and
 * HUD. Reading it drew a grid (sess149, tools and pictures in benchmarks/2026-12-25-sharp). So the two moved quads are cut at the tiles,
 * and the pixels at a tile's edge do not step over it (step 0 in that direction): no pixel of another tile is ever read.
 * The game's surface is gamma encoded, so P is read with gamma decoding and the sum is made in linear light, as tried on the
 * recorded frames (benchmarks/2026-12-25-sharp-preview, K = 1).
 *
 * "sharp": K in percent as text (1-100, empty = 100). "sharpcycle": 6 s off / on by the clock, one log line per block. L + R + SELECT: ends the
 * cycle and switches off / on by hand.
 * Included from main.c after framegen.c, whose small helpers and shaders it uses.
 */
#define SP_BLOCK_US 6000000u
#define SP_TILE     32

typedef struct { SceUInt32 v[8]; } SpBlock;

static int g_sp, g_sp_cycle, g_sp_k = 100, g_sp_err, g_sp_step;
static volatile int g_sp_state;             /* 0 = not set up, 1 = ready, -1 = given up */
static volatile int g_sp_on;
static int g_sp_ask, g_sp_open, g_sp_in_main, g_sp_done, g_sp_w, g_sp_h, g_sp_pitch, g_sp_gamma_ret;
static SceGxmColorSurface g_sp_col;         /* of the open scene */
static void *g_sp_cur, *g_sp_main;
static SceUInt32 g_sp_drawn, g_sp_missed, g_sp_us, g_sp_mixed;
static SceUID g_sp_blk[3] = { -1, -1, -1 };
static FgVertex *g_sp_vtx;
static SceUInt16 *g_sp_ind;
static FgVertex *g_sp_cut[2];               /* the moved quads, cut at the tiles: +1/2, -1/2 */
static SceUInt16 *g_sp_cut_ind;
static unsigned int g_sp_cut_n;             /* indices of one of them */
static SceGxmTexture g_sp_ta[2];            /* alpha K/2, K */
static SceGxmFragmentProgram *g_sp_fp[2][3];    /* output of 32 / 64 bits; alpha, subtract, add */
static SpBlock g_sp_blocks[8];
static SceUInt32 g_sp_head, g_sp_tail, g_sp_id, g_sp_t0, g_sp_last, g_sp_frames, g_sp_longest, g_sp_run0, g_sp_drawn0, g_sp_us0, g_sp_missed0;

static int sp_fail(int step, int err) {
	g_sp_err = err;
	g_sp_step = step;
	__atomic_store_n(&g_sp_state, -1, __ATOMIC_RELEASE);
	return -1;
}

/* from the BeginScene / EndScene wrappers, render thread; the queue of gxmq.c is empty at a BeginScene */
static void sp_note_begin(const void *col, const void *dep) {
	if (!g_sp)
		return;
	g_sp_open = 1;
	g_sp_in_main = 0;
	g_sp_cur = NULL;
	if (!col)
		return;
	sceClibMemcpy(&g_sp_col, col, sizeof(g_sp_col));
	g_sp_cur = sceGxmColorSurfaceGetData(&g_sp_col);
	if (dep && (*(const SceUInt32 *)dep & 4u) && !g_sp_main) {      /* the only scene that stores its depth */
		g_sp_main = g_sp_cur;
		g_sp_in_main = 1;
	}
}
static void sp_note_end(void) {
	g_sp_open = 0;
}

/* from the HUD's marker: is this frame to be sharpened now? Yes only once per frame */
static int sp_want(void) {
	if (!g_sp || !g_sp_on || g_sp_done || g_sp_state < 0)
		return 0;
	const int *screen = (const int *)(g_seg1 + SCREEN_W_SEG1);
	if (screen[0] >= 960)
		return 0;
	if (!g_sp_open || !g_sp_cur || g_sp_cur != g_sp_main || g_sp_in_main ||
	    sceGxmColorSurfaceGetType(&g_sp_col) != SCE_GXM_COLOR_SURFACE_LINEAR ||
	    sceGxmColorSurfaceGetFormat(&g_sp_col) != SCE_GXM_COLOR_FORMAT_A8B8G8R8 || !fg_state_known()) {
		g_sp_missed++;
		return 0;
	}
	if (g_sp_state == 0) {
		g_sp_w = screen[0];
		g_sp_h = screen[1];
		g_sp_pitch = (int)sceGxmColorSurfaceGetStrideInPixels(&g_sp_col);
		g_sp_ask = 1;
		return 0;
	}
	if (screen[0] != g_sp_w || screen[1] != g_sp_h || (int)sceGxmColorSurfaceGetStrideInPixels(&g_sp_col) != g_sp_pitch) {
		g_sp_missed++;
		return 0;
	}
	g_sp_done = 1;
	return 1;
}

static int sp_tex(SceGxmTexture *t, const void *data, SceGxmTextureFilter filter) {
	int e = sceGxmTextureInitLinear(t, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, (unsigned int)g_sp_pitch, (unsigned int)g_sp_h, 0);
	if (e < 0)
		return e;
	sceGxmTextureSetMinFilter(t, filter);
	sceGxmTextureSetMagFilter(t, filter);
	sceGxmTextureSetUAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
	sceGxmTextureSetVAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
	if (((const SceUInt32 *)&g_sp_col)[0] & 0x1000u)
		g_sp_gamma_ret = sceGxmTextureSetGammaMode(t, SCE_GXM_TEXTURE_GAMMA_BGR);
	return 0;
}

/* inside the game's last scene, by whoever issues (render thread or the helper of gxmq.c). The caller puts the state back */
static void sp_draw(void) {
	SceUInt32 t0 = now32();
	SceGxmTexture lin, pt;
	int e = 0, bad = 0;
	SceGxmFragmentProgram *const *fp = g_sp_fp[((const SceUInt32 *)&g_sp_col)[7] == SCE_GXM_OUTPUT_REGISTER_SIZE_64BIT];
	if ((e = sp_tex(&lin, g_sp_cur, SCE_GXM_TEXTURE_FILTER_LINEAR)) < 0 || (e = sp_tex(&pt, g_sp_cur, SCE_GXM_TEXTURE_FILTER_POINT)) < 0) {
		sp_fail(20, e);
		return;
	}
	fg_begin_layers(g_sp_w, g_sp_h);
	fg_layer(fp[0], &g_sp_ta[0], g_sp_vtx, g_sp_ind, 6, &bad, &e);
	fg_layer(fp[1], &lin, g_sp_cut[0], g_sp_cut_ind, g_sp_cut_n, &bad, &e);
	fg_layer(fp[1], &lin, g_sp_cut[1], g_sp_cut_ind, g_sp_cut_n, &bad, &e);
	fg_layer(fp[0], &g_sp_ta[1], g_sp_vtx, g_sp_ind, 6, &bad, &e);
	fg_layer(fp[2], &pt, g_sp_vtx, g_sp_ind, 6, &bad, &e);
	if (bad)
		sp_fail(bad, e);
	g_sp_drawn++;
	g_sp_us += now32() - t0;
}

/* the pieces along one axis of n pixels: from, to, step in half pixels. A tile is a long piece that steps by dir and one pixel that must not */
static int sp_pieces(int n, int dir, short (*p)[3]) {
	int k = 0;
	for (int a = 0; a < n; a += SP_TILE) {
		int b = a + SP_TILE < n ? a + SP_TILE : n, cut = dir > 0 ? b - 1 : a + 1;
		if (cut > a) {
			p[k][0] = (short)a; p[k][1] = (short)cut; p[k][2] = (short)(dir > 0 ? 1 : 0); k++;
		}
		if (b > cut) {
			p[k][0] = (short)cut; p[k][1] = (short)b; p[k][2] = (short)(dir > 0 ? 0 : -1); k++;
		}
	}
	return k;
}
static unsigned int sp_cut(FgVertex *v, int dir) {
	short px[2 * (960 / SP_TILE)][3], py[2 * (544 / SP_TILE)][3];
	int nx = sp_pieces(g_sp_w, dir, px), ny = sp_pieces(g_sp_h, dir, py);
	for (int j = 0; j < ny; j++)
		for (int i = 0; i < nx; i++)
			for (int c = 0; c < 4; c++, v++) {
				float x = (float)px[i][c & 1], y = (float)py[j][c >> 1];
				v->x = 2.0f * x / (float)g_sp_w - 1.0f;
				v->y = 1.0f - 2.0f * y / (float)g_sp_h;
				v->z = 0.5f;
				v->u = (x + 0.5f * (float)px[i][2]) / (float)g_sp_pitch;
				v->v = (y + 0.5f * (float)py[j][2]) / (float)g_sp_h;
			}
	return (unsigned int)(nx * ny);
}

/* render thread, between two frames, the queue is empty */
static int sp_setup(void) {
	int e;
	if (g_sp_w < 320 || g_sp_w > 960 || g_sp_h < 180 || g_sp_h > 544 || g_sp_pitch < g_sp_w || g_sp_pitch > 1024 || (g_sp_pitch & 7))
		return sp_fail(1, (g_sp_w << 16) | g_sp_pitch);
	const unsigned int maxq = 4u * (unsigned int)((g_sp_w + SP_TILE - 1) / SP_TILE) * (unsigned int)((g_sp_h + SP_TILE - 1) / SP_TILE);   /* four pieces per tile */
	const SceSize size = (FG_POOL + 0x1000 + 2 * maxq * 4 * sizeof(FgVertex) + maxq * 12 + 0xFFFF) & ~0xFFFFu;
	unsigned char *buf = fg_block("bl2sp_buf", size, &g_sp_blk[0]);
	void *vu = fg_block("bl2sp_vu", FG_POOL, &g_sp_blk[1]), *fu = fg_block("bl2sp_fu", FG_POOL, &g_sp_blk[2]);
	if (!buf || !vu || !fu)
		return sp_fail(2, g_sp_blk[0] < 0 ? g_sp_blk[0] : g_sp_blk[1] < 0 ? g_sp_blk[1] : g_sp_blk[2]);
	unsigned int vo = 0, fo = 0;
	if ((e = sceGxmMapMemory(buf, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0)
		return sp_fail(3, e);
	if ((e = sceGxmMapVertexUsseMemory(vu, FG_POOL, &vo)) < 0)
		return sp_fail(4, e);
	if ((e = sceGxmMapFragmentUsseMemory(fu, FG_POOL, &fo)) < 0)
		return sp_fail(5, e);
	SceGxmShaderPatcherParams pp;
	sceClibMemset(&pp, 0, sizeof(pp));
	pp.hostAllocCallback = fg_alloc;
	pp.hostFreeCallback = fg_free;
	pp.bufferMem = buf;
	pp.bufferMemSize = FG_POOL;
	pp.vertexUsseMem = vu;
	pp.vertexUsseMemSize = FG_POOL;
	pp.vertexUsseOffset = vo;
	pp.fragmentUsseMem = fu;
	pp.fragmentUsseMemSize = FG_POOL;
	pp.fragmentUsseOffset = fo;
	SceGxmShaderPatcher *pat = NULL;
	if ((e = sceGxmShaderPatcherCreate(&pp, &pat)) < 0)
		return sp_fail(6, e);
	const SceGxmProgram *vg = (const SceGxmProgram *)fg_texture_v_gxp, *fg = (const SceGxmProgram *)fg_texture_f_gxp;
	SceGxmShaderPatcherId vid, fid;
	if ((e = sceGxmShaderPatcherRegisterProgram(pat, vg, &vid)) < 0 || (e = sceGxmShaderPatcherRegisterProgram(pat, fg, &fid)) < 0)
		return sp_fail(7, e);
	const SceGxmProgramParameter *pos = sceGxmProgramFindParameterByName(vg, "aPosition");
	const SceGxmProgramParameter *tex = sceGxmProgramFindParameterByName(vg, "aTexcoord");
	g_fg_wvp = sceGxmProgramFindParameterByName(vg, "wvp");
	if (!pos || !tex || !g_fg_wvp)
		return sp_fail(8, 0);
	SceGxmVertexAttribute at[2];
	SceGxmVertexStream st;
	sceClibMemset(at, 0, sizeof(at));
	at[0].format = at[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
	at[0].componentCount = 3;
	at[0].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(pos);
	at[1].offset = 12;
	at[1].componentCount = 2;
	at[1].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(tex);
	st.stride = sizeof(FgVertex);
	st.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
	if ((e = sceGxmShaderPatcherCreateVertexProgram(pat, vid, at, 2, &st, 1, &g_fg_vp)) < 0)
		return sp_fail(9, e);
	static const SceGxmBlendInfo bl[3] = {
		{ SCE_GXM_COLOR_MASK_A, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO,
		  SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO },
		{ SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B, SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT, SCE_GXM_BLEND_FUNC_ADD,
		  SCE_GXM_BLEND_FACTOR_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE },
		{ SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD,
		  SCE_GXM_BLEND_FACTOR_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE },
	};
	for (int o = 0; o < 2; o++)
		for (int i = 0; i < 3; i++)
			if ((e = sceGxmShaderPatcherCreateFragmentProgram(pat, fid, o ? SCE_GXM_OUTPUT_REGISTER_FORMAT_HALF4 : SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
			                                                  SCE_GXM_MULTISAMPLE_NONE, &bl[i], vg, &g_sp_fp[o][i])) < 0)
				return sp_fail(10 + 3 * o + i, e);
	/* the straight quad; the ones moved by half a pixel to the lower right and to the upper left, cut at the tiles */
	unsigned char *d = buf + FG_POOL;
	g_sp_vtx = (FgVertex *)d;
	g_sp_ind = (SceUInt16 *)(d + 0x400);
	for (int i = 0; i < 4; i++) {
		FgVertex *v = &g_sp_vtx[i];
		float x = (float)(i & 1), y = (float)(i >> 1);
		v->x = 2.0f * x - 1.0f;
		v->y = 1.0f - 2.0f * y;
		v->z = 0.5f;
		v->u = x * (float)g_sp_w / (float)g_sp_pitch;
		v->v = y;
	}
	static const SceUInt16 ix[6] = { 0, 1, 2, 2, 1, 3 };
	sceClibMemcpy(g_sp_ind, ix, sizeof(ix));
	g_sp_cut[0] = (FgVertex *)(d + 0x1000);
	g_sp_cut[1] = g_sp_cut[0] + maxq * 4;
	g_sp_cut_ind = (SceUInt16 *)(g_sp_cut[1] + maxq * 4);
	unsigned int quads = sp_cut(g_sp_cut[0], 1);
	if (sp_cut(g_sp_cut[1], -1) != quads || !quads || quads > maxq)
		return sp_fail(17, (int)quads);
	for (unsigned int q = 0; q < quads; q++)
		for (int i = 0; i < 6; i++)
			g_sp_cut_ind[q * 6 + i] = (SceUInt16)(q * 4 + ix[i]);
	g_sp_cut_n = quads * 6;
	for (int i = 0; i < 2; i++) {
		unsigned char *c = d + 0x800 + 0x400 * i;
		sceClibMemset(c, (g_sp_k * 255 / 100) >> (1 - i), 8 * 8 * 4);
		if ((e = sceGxmTextureInitLinear(&g_sp_ta[i], c, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, 8, 8, 0)) < 0)
			return sp_fail(16, e);
	}
	__asm__ volatile("dmb sy");
	__atomic_store_n(&g_sp_state, 1, __ATOMIC_RELEASE);
	return 0;
}

/* render thread, once per frame, when the frame is queued for the display */
static void sp_frame(void) {
	if (!g_sp)
		return;
	if (g_sp_ask && g_sp_state == 0) {
		GQ_SYNC();
		g_sp_ask = 0;
		sp_setup();
	}
	g_sp_main = NULL;
	g_sp_done = 0;
	SceUInt32 now = now32(), id = now / SP_BLOCK_US, dt = now - g_sp_last;
	g_sp_last = now;
	g_sp_frames++;
	if (dt > g_sp_longest)
		g_sp_longest = dt;
	if (id == g_sp_id)
		return;
	SceUInt32 head = g_sp_head, run = fu_run_clock();
	if (g_sp_t0 && head - __atomic_load_n(&g_sp_tail, __ATOMIC_ACQUIRE) < 8) {
		const SceUInt32 v[8] = { g_sp_mixed ? 2u : (SceUInt32)(g_sp_on && g_sp_state == 1), g_sp_frames, now - g_sp_t0, g_sp_longest, run - g_sp_run0,
		                         g_sp_drawn - g_sp_drawn0, g_sp_us - g_sp_us0, g_sp_missed - g_sp_missed0 };
		sceClibMemcpy(g_sp_blocks[head & 7].v, v, sizeof(v));
		__atomic_store_n(&g_sp_head, head + 1, __ATOMIC_RELEASE);
	}
	g_sp_id = id;
	g_sp_t0 = now;
	g_sp_frames = g_sp_longest = g_sp_mixed = 0;
	g_sp_run0 = run;
	g_sp_drawn0 = g_sp_drawn;
	g_sp_us0 = g_sp_us;
	g_sp_missed0 = g_sp_missed;
	if (g_sp_cycle)
		g_sp_on = (int)(id & 1u);
}

/* worker thread: the buttons */
static void sp_toggle(void) {
	if (!g_sp)
		return;
	g_sp_cycle = 0;
	g_sp_mixed = 1;
	g_sp_on = !g_sp_on;
	log_line("sharp: switched by the buttons, now", g_sp_on);
}

/* worker thread, once a second */
static void sp_log(void) {
	static int told, seconds;
	if (!g_sp)
		return;
	if (g_sp_state != told) {
		told = g_sp_state;
		log_line(told > 0 ? "sharp: running, rows of pixels" : "sharp: OFF, failed at step", told > 0 ? g_sp_pitch : g_sp_step);
		if (told < 0)
			log_line("sharp: error", g_sp_err);
		else
			log_line("sharp: cut at the tiles, pieces", (int)g_sp_cut_n / 6);
	}
	while (g_sp_tail != __atomic_load_n(&g_sp_head, __ATOMIC_ACQUIRE)) {
		gq_line(" sharp: on, frames, us, longest frame us, render run us, sharpened, own calls us, not possible:", g_sp_blocks[g_sp_tail & 7].v, 8);
		__atomic_store_n(&g_sp_tail, g_sp_tail + 1, __ATOMIC_RELEASE);
	}
	if (++seconds == 60) {
		log_line("sharp: gamma decoding, answer", g_sp_gamma_ret);
		log_line("sharp: surface word 0", (int)((const SceUInt32 *)&g_sp_col)[0]);
		log_line("sharp: surface word 7", (int)((const SceUInt32 *)&g_sp_col)[7]);
	}
}

static void sp_init(void) {
	SceIoStat st;
	char t[4] = { 0, 0, 0, 0 };
	SceUID fd = bis_off(ROOT_DIR "/sharp") ? -1 : sceIoOpen(ROOT_DIR "/sharp", SCE_O_RDONLY, 0);
	SW(g_sp_cycle, sceIoGetstat(ROOT_DIR "/sharpcycle", &st) >= 0);
	if (fd >= 0) {
		int n = sceIoRead(fd, t, 3), k = 0;
		sceIoClose(fd);
		for (int i = 0; i < n && t[i] >= '0' && t[i] <= '9'; i++)
			k = k * 10 + (t[i] - '0');
		if (k >= 1 && k <= 100)
			g_sp_k = k;
	}
	g_sp = (fd >= 0 || g_sp_cycle) && g_rp_live && !g_gpu && !g_fg && g_seg1;
	g_sp_on = g_sp && !g_sp_cycle;
	log_line("sharp (percent)", g_sp ? g_sp_k : 0);
	log_line("sharpcycle (6 s off / on)", g_sp && g_sp_cycle);
}