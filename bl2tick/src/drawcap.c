/* ---- what draws the white sheet: the draws around a relic saved (switch file "drawcap") ----
 * Hook on DrawMesh (0x8134FE2C: policy, mesh batch, element number), the one place all mesh draws of the engine go through.
 * Starts by itself when the relic model is drawn (its last vertex is number 980). Its draws are written to relic.bin, and three
 * times everything else for DC_WHOLE draws (short halts): batch, element, streams, index and vertex data, uniforms, program,
 * names of the objects the material proxy points to. Nothing is hidden: when build 3C6750B9 left out
 * single DrawMesh calls, the game fell to a frame every 2 s or slower until it was closed.
 * Records: {tag, address, size, bytes}, size rounded up to 4. */
#define DC_OFFSET      0x0034FE2Cu
#define DC_STATE_SEG1  0xF7258u     /* 0x82205258: 6 streams {buffer, stride, instanced, set}; +0x60 shaders */
#define DC_SLOTS_SEG1  0xF7678u     /* 0x82205678 -> uniform slots {counter, size, data} */
#define DC_RELIC_LAST  980u
#define DC_WHOLE       250
#define DC_BYTES       (48u << 20)
#define DC_KEYS        4096u
static SceUID g_hook_dc = -1, g_dc_fd = -1;
static tai_hook_ref_t g_ref_dc;
static int g_dc_left;                           /* draws still to save whatever they are */
static SceUInt32 g_dc_t, g_dc_draws, g_dc_bytes, g_dc_runs, g_dc_ids, g_dc_over, g_dc_fill, g_dc_relics;
static struct { SceUInt32 key, id; } g_dc_id[DC_KEYS];
static SceUInt32 g_dc_seen[DC_KEYS];
static unsigned char g_dc_buf[65536] __attribute__((aligned(16)));

static SceUInt32 dc_hash(SceUInt32 v) {
	v ^= v >> 15; v *= 0x2C1B3C6Du; v ^= v >> 12; v *= 0x297A2D39u; v ^= v >> 15;
	return v;
}
static int dc_mem(const void *at, SceUInt32 size) {     /* the whole range is in one memory block */
	if (((SceUInt32)at & 3) || (SceUInt32)at < 0x60000000u || !size)
		return 0;
	SceUID a = sceKernelFindMemBlockByAddr(at, 0);
	return a >= 0 && a == sceKernelFindMemBlockByAddr((const char *)at + size - 1, 0);
}
static int dc_new(SceUInt32 key) {                      /* 1 the first time this key comes */
	if (!key)
		return 0;
	for (SceUInt32 h = dc_hash(key), i = 0; i < 64; i++) {
		SceUInt32 *e = &g_dc_seen[(h + i) % DC_KEYS];
		if (*e == key)
			return 0;
		if (!*e) {
			*e = key;
			return 1;
		}
	}
	return 1;
}
static void dc_flush(void) {
	if (g_dc_fill && g_dc_fd >= 0)
		sceIoWrite(g_dc_fd, g_dc_buf, g_dc_fill);
	g_dc_bytes += g_dc_fill;
	g_dc_fill = 0;
}
static void dc_bytes(const void *p, SceUInt32 n) {
	while (n) {
		SceUInt32 k = sizeof(g_dc_buf) - g_dc_fill;
		if (k > n)
			k = n;
		sceClibMemcpy(g_dc_buf + g_dc_fill, p, k);
		g_dc_fill += k;
		p = (const char *)p + k;
		n -= k;
		if (g_dc_fill == sizeof(g_dc_buf))
			dc_flush();
	}
}
static void dc_rec(SceUInt32 tag, const void *at, const void *p, SceUInt32 size) {
	size = (size + 3u) & ~3u;
	SceUInt32 h[3] = { tag, (SceUInt32)at, size };
	dc_bytes(h, sizeof(h));
	dc_bytes(p, size);
}

static const unsigned char *dc_element(const unsigned char *b, int n) {
	const unsigned char *list = *(const unsigned char *const *)(b + 0xE0);
	return (list ? list : b + 0x30) + n * 0xB0;
}
/* index buffer object of the element (+8 data, +0x1C bytes per index), NULL if the draw has none */
static const unsigned char *dc_index(const unsigned char *b, const unsigned char *e) {
	const unsigned char *ib = *(const unsigned char *const *)(e + 0x80);
	return (b[0x108] & 1) || !ib ? NULL : *(const unsigned char *const *)(ib + 0x14);
}
static SceUInt32 dc_key(const unsigned char *b, const unsigned char *e) {
	const unsigned char *o = dc_index(b, e);
	SceUInt32 k = o ? *(const SceUInt32 *)(o + 8) + *(const SceUInt32 *)(e + 0x84) * *(const SceUInt32 *)(o + 0x1C)
	                : *(const SceUInt32 *)(b + 4) ^ 0x5A5A5A5Au;
	return k ? k : 1;
}
static SceUInt32 dc_number(SceUInt32 key) {
	SceUInt32 h = dc_hash(key);
	for (SceUInt32 i = 0; i < 64; i++) {
		SceUInt32 k = (h + i) % DC_KEYS;
		if (g_dc_id[k].key == key)
			return g_dc_id[k].id;
		if (!g_dc_id[k].key) {
			g_dc_id[k].key = key;
			return g_dc_id[k].id = g_dc_ids++;
		}
	}
	return 1023;
}

/* names of game objects among the first words of an engine structure; the class of a class is "Class", its own class */
static void dc_names(const void *owner, const SceUInt32 *w, int words) {
	char buf[512];
	Out o = { buf, 0, sizeof(buf) - 4 };
	for (int i = 0; i < words; i++) {
		const unsigned char *p = (const unsigned char *)w[i];
		if (!lod_ptr_ok(p) || !dc_mem(p, 0x60))
			continue;
		const unsigned char *c = *(const unsigned char *const *)(p + OBJ_CLASS_OFFSET);
		if (!lod_ptr_ok(c) || !dc_mem(c, 0x60))
			continue;
		const unsigned char *k = *(const unsigned char *const *)(c + OBJ_CLASS_OFFSET);
		if (!lod_ptr_ok(k) || !dc_mem(k, 0x60) || *(const unsigned char *const *)(k + OBJ_CLASS_OFFSET) != k || o.len > 380)
			continue;
		out_ch(&o, '+');
		out_hex(&o, (SceUInt32)i * 4u);
		out_ch(&o, ' ');
		out_name(&o, *(const SceUInt32 *)(c + OBJ_NAME_OFFSET));
		out_ch(&o, ' ');
		out_name(&o, *(const SceUInt32 *)(p + OBJ_NAME_OFFSET));
		out_ch(&o, '\n');
	}
	while (o.len & 3)
		out_ch(&o, ' ');
	if (o.len)
		dc_rec('N', owner, buf, (SceUInt32)o.len);
}

static void dc_save(const unsigned char *b, int n, const SceUInt32 *streams, SceUInt32 id) {
	const unsigned char *e = dc_element(b, n), *ib = dc_index(b, e);
	const SceUInt32 *prog = *(const SceUInt32 *const *)(g_seg1 + BF_PROGRAM_SEG1);
	SceUInt32 h[8] = { g_dc_draws, id, (SceUInt32)n, (SceUInt32)prog, 0, 0, (SceUInt32)sceKernelGetProcessTimeWide(), (SceUInt32)ib };
	SceUInt32 top = 0, start = *(const SceUInt32 *)(e + 0x84), prims = *(const SceUInt32 *)(e + 0x88);
	if (ib && prims < 200000u) {
		SceUInt32 size = *(const SceUInt32 *)(ib + 0x1C), count = b[0x10B] == 0 ? prims * 3u : prims + 2u;
		const unsigned char *data = *(const unsigned char *const *)(ib + 8) + start * size;
		const void *whole = (const void *)((SceUInt32)data & ~3u);
		SceUInt32 bytes = count * size + ((SceUInt32)data & 3u);
		if ((size == 2 || size == 4) && dc_mem(whole, bytes)) {
			for (SceUInt32 i = 0; i < count; i++) {
				SceUInt32 v = size == 2 ? ((const SceUInt16 *)data)[i] : ((const SceUInt32 *)data)[i];
				if (v > top && !(size == 2 && v == 0xFFFFu && b[0x10B]))
					top = v;
			}
			if (dc_new((SceUInt32)data ^ dc_hash(count)))
				dc_rec('X', data, whole, bytes);
		} else {
			top = 0xFFFFFFFFu;
		}
		h[4] = top;
		const unsigned char *vb = (const unsigned char *)streams[0];
		if (vb && streams[1]) {
			h[5] = *(const SceUInt32 *)(vb + 0x10) / streams[1];
			if (top >= h[5])
				g_dc_over++;
		}
		dc_rec('I', ib, ib, 0x20);
	}
	dc_rec('D', b, h, sizeof(h));
	dc_rec('B', b, b, 0x110);
	dc_rec('E', e, e, 0xB0);
	dc_rec('S', NULL, streams, 0xA0);
	for (int s = 0; s < 6; s++) {
		const unsigned char *vb = (const unsigned char *)streams[s * 4];
		if (!vb || !streams[s * 4 + 3])
			continue;
		dc_rec('V' | (SceUInt32)s << 8, vb, vb, 0x1C);
		const void *data = *(const void *const *)(vb + 8);
		SceUInt32 size = *(const SceUInt32 *)(vb + 0x10);
		if (size > 0x40000u)
			size = 0x40000u;
		if (dc_new((SceUInt32)data ^ dc_hash(size)) && dc_mem(data, size))
			dc_rec('W', data, data, size);
	}
	if (lod_ptr_ok(prog)) {
		const SceUInt32 *list = (const SceUInt32 *)prog[0x68 / 4], *slots = *(const SceUInt32 *const *)(g_seg1 + DC_SLOTS_SEG1);
		int k = (int)prog[0x6C / 4];
		if (dc_new((SceUInt32)prog) && dc_mem(prog, 0x100))
			dc_rec('P', prog, prog, 0x100);
		if (lod_ptr_ok(list) && lod_ptr_ok(slots) && k > 0 && k < 64)
			for (int i = 0; i < k; i++) {
				SceUInt32 s = list[i * 2];
				if (s >= 128)
					continue;
				SceUInt32 size = slots[s * 3 + 1], at = slots[s * 3 + 2];
				if (size && size <= 4096 && lod_ptr_ok((const void *)at))
					dc_rec('U' | s << 8, (const void *)at, (const void *)at, size);
			}
	}
	for (int k = 0; k < 2; k++) {                   /* +0 vertex factory, +4 material proxy */
		const SceUInt32 *p = *(const SceUInt32 *const *)(b + k * 4);
		if (lod_ptr_ok(p) && dc_new((SceUInt32)p) && dc_mem(p, 0x100)) {
			dc_rec('Q' | (SceUInt32)k << 8, p, p, 0x100);
			dc_names(p, p, 48);
		}
	}
}

/* switch file "reliccheck": only counts vertices of the relic model whose four bone weights do not add up to 255 */
static SceUInt32 g_rc_draws, g_rc_checks, g_rc_damaged, g_rc_most, g_rc_calls;
static void relic_check(const unsigned char *b, int n) {
	if ((g_rc_calls++ & 255u) == 0)
		g_render_tid = sceKernelGetThreadId();
	if ((b[0x108] & 1) || *(const SceUInt32 *)(dc_element(b, n) + 0x94) != DC_RELIC_LAST || g_rc_draws++ % 32u)
		return;
	const SceUInt32 *s = (const SceUInt32 *)(g_seg1 + DC_STATE_SEG1);
	const unsigned char *vb = (const unsigned char *)s[0];
	if (!vb || s[1] != 36u || *(const SceUInt32 *)(vb + 0x10) < 981u * 36u)
		return;
	const unsigned char *data = *(const unsigned char *const *)(vb + 8);
	if (!dc_mem(data, 981u * 36u))
		return;
	SceUInt32 bad = 0;
	for (int v = 0; v < 981; v++) {
		SceUInt32 w = *(const SceUInt32 *)(data + v * 36 + 12);
		if ((w & 255u) + (w >> 8 & 255u) + (w >> 16 & 255u) + (w >> 24) != 255u)
			bad++;
	}
	g_rc_checks++;
	if (bad)
		g_rc_damaged++;
	if (bad > g_rc_most)
		g_rc_most = bad;
}

static int hook_dc(void *policy, const unsigned char *b, int n) {
	if (g_drawcap == 2) {
		relic_check(b, n);
		return TAI_CONTINUE(int, g_ref_dc, policy, b, n);
	}
	int relic = !(b[0x108] & 1) && *(const SceUInt32 *)(dc_element(b, n) + 0x94) == DC_RELIC_LAST;
	if (!relic && !g_dc_left)
		return TAI_CONTINUE(int, g_ref_dc, policy, b, n);
	int save = g_dc_left > 0;
	if (relic) {
		SceUInt32 c = ++g_dc_relics;
		if (c == 60 || c == 1200 || c == 4000) {        /* a menu, and later the world; buffers are written again, did they change? */
			g_dc_left = DC_WHOLE;
			sceClibMemset(g_dc_seen, 0, sizeof(g_dc_seen));
		}
		if (c <= 40 || (c % 16 == 0 && c < 8000))
			save = 1;
	}
	if (g_dc_left)
		g_dc_left--;
	if (!save || g_dc_bytes > DC_BYTES)
		return TAI_CONTINUE(int, g_ref_dc, policy, b, n);
	SceUInt32 streams[0xA0 / 4], now = (SceUInt32)sceKernelGetProcessTimeWide();
	if (g_dc_fd < 0) {
		if (g_dc_runs++)
			return TAI_CONTINUE(int, g_ref_dc, policy, b, n);
		g_dc_fd = sceIoOpen(OUT_DIR "/relic.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
		log_line("drawcap: relic model drawn, file", (SceUInt32)g_dc_fd);
		g_dc_t = now;
		if (g_dc_fd < 0)
			return TAI_CONTINUE(int, g_ref_dc, policy, b, n);
	}
	sceClibMemcpy(streams, g_seg1 + DC_STATE_SEG1, sizeof(streams));
	int r = TAI_CONTINUE(int, g_ref_dc, policy, b, n);
	dc_save(b, n, streams, dc_number(dc_key(b, dc_element(b, n))));
	g_dc_draws++;
	if (now - g_dc_t > 1000000u && !g_dc_left) {    /* the game may be closed at any time */
		g_dc_t = now;
		dc_flush();
	}
	return r;
}

/* worker thread */
static void drawcap_log(void) {
	if (g_drawcap == 2) {
		log_line("reliccheck: relic draws", g_rc_draws);
		log_line("reliccheck: checks", g_rc_checks);
		log_line("reliccheck: checks with damaged vertices", g_rc_damaged);
		log_line("reliccheck: most damaged vertices of 981", g_rc_most);
		return;
	}
	log_line("drawcap: relic draws", g_dc_relics);
	log_line("drawcap: draws saved", g_dc_draws);
	log_line("drawcap: draws with an index beyond their vertices", g_dc_over);
}static void drawcap_init(SceUID modid) {
	static const unsigned char sig[8] = { 0x2d, 0xe9, 0xf0, 0x41, 0x84, 0xb0, 0x0d, 0x1c };
	SceIoStat st;
	int mode = sceIoGetstat(OUT_DIR "/drawcap", &st) >= 0 ? 1 : sceIoGetstat(OUT_DIR "/reliccheck", &st) >= 0 ? 2 : 0;
	if (!mode || !g_seg1)
		return;
	if (sceClibMemcmp(g_seg0 + DC_OFFSET, sig, 8) != 0) {
		log_line("drawcap: OFF, code differs", *(const SceUInt32 *)(g_seg0 + DC_OFFSET + 4));
		return;
	}
	g_hook_dc = taiHookFunctionOffset(&g_ref_dc, modid, 0, DC_OFFSET, 1, hook_dc);
	log_line("drawcap: ON, hook", (SceUInt32)g_hook_dc);
	log_line("drawcap: 1 records, 2 only checks the relic", (SceUInt32)mode);
	g_drawcap = g_hook_dc >= 0 ? mode : 0;
}
