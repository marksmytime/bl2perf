/* ---- bones a model uses but the game never sets (switch file "bonefix") ----
 * The "white sheet" at some dropped items (re/hot-code.md, "White sheet: bones that are never set"): a few huge planes from
 * the item to random points, different every frame. For every pose update the game allocates a new array of bone transforms
 * without clearing it (0x812C8998, called by the constructor of the render thread's copy) and writes only the bones in the
 * LOD's active list (LOD +0x18). A model part (chunk, 0x34 bytes, list at LOD +0xC) names the bones it uses in its own list
 * (+0x1C). A bone in the second list but not in the first is whatever the memory held before.
 *  - main thread, after 0x812C8998: such bones get the transform of the first active bone, impossible ones too.
 *  - render thread, 0x814AC260 (count, 3x4 matrices): impossible matrices are replaced by a good one of the same part.
 *  - every model is written to the log once, with its bones, so that a model the game sets up wrongly has a name.
 *  - sess110 showed no bone left unset, and the sheet stayed while all uploaded bones were zero. So the vertices use bone
 *    numbers beyond the count the game uploads (0x814AC260 uploads exactly count matrices; the rest of the shader's array is
 *    what the memory held before). Now the rest of the array is filled with the first matrix, up to the size the shader
 *    declares. The raw data of a few item models goes to mesh-*.bin (worker thread) to check the numbers.
 *  - L + R + D-pad up: test in steps of 2 s: skinned models hidden (weapon and people vanish), nothing, effects hidden
 *    (sprites and UP draws), guard off. A video of it tells what draws the sheet. */
#include <arm_neon.h>
#define BF_POSE_OFFSET    0x002C8998u
#define BF_MATRIX_OFFSET  0x004AC260u
#define BF_SPRITE_OFFSET  0x003AEB46u
#define BF_SUBUV_OFFSET   0x003AF4AAu
#define BF_UP_OFFSET      0x004A71ACu
#define BF_MAXBONES_SEG1  0xD806C      /* MobileBoneCount, 75 */
#define BF_GMALLOC_SEG1   0x756C       /* the game's allocator object; realloc = vtable +0x14 */
#define BF_MAXBONE        2048
#define BF_LODS           512u
#define BF_NOTES          128u
#define BF_TEST_US        2000000u
#define BF_PROGRAM_SEG1   0x25AC0      /* 0x82133AC0: program of the last draw; +0x68 list {slot, parameter}, +0x6C number */
#define BF_BONE_SLOT      23u
#define BF_SHADER_BONES   75
typedef struct { unsigned char *data; int num, max; } BfArray;
typedef struct {
	const unsigned char *lod, *chunks;
	SceUInt32 frame;
	SceUInt16 missing, past;            /* bones used but not in the active list; beyond the array */
	int top;                            /* highest bone a part uses */
} BfLod;
typedef struct {
	SceUInt32 mesh, mesh_num, owner;    /* FName indices */
	SceUInt16 lod, bones, active, chunks, most, missing, first, past;
	const unsigned char *mesh_at, *lod_at;
} BfNote;
static BfLod g_bf_lod[BF_LODS];
static BfNote g_bf_note[BF_NOTES];
static volatile SceUInt32 g_bf_note_head;
static SceUInt32 g_bf_note_tail, g_bf_note_lost;
static int g_bonefix;
static SceUID g_hook_bf[5] = { -1, -1, -1, -1, -1 };
static tai_hook_ref_t g_ref_bf[5];
static volatile SceUID g_render_tid;
static volatile SceUInt32 g_bf_test_t, g_bf_frame;
static SceUInt32 g_bf_tests;
static SceUInt32 g_bf_poses, g_bf_fixed_poses, g_bf_fixed, g_bf_bad, g_bf_past, g_bf_draws, g_bf_draw_bad, g_bf_draw_over;
static unsigned char g_bf_zero[32768] __attribute__((aligned(16)));
static float g_bf_mats[128 * 12] __attribute__((aligned(16)));

static int g_drawcap;

static int bf_step(SceUInt32 now) {     /* 0 skinned hidden, 1 nothing, 2 effects hidden, 3 guard off, -1 no test */
	SceUInt32 t = g_bf_test_t;
	if (!t)
		return -1;
	SceUInt32 s = (now - t) / BF_TEST_US;
	return s <= 3 ? (int)s : -1;
}
static int bf_step_now(void) {          /* reads the clock only while a test runs */
	return g_bf_test_t ? bf_step((SceUInt32)sceKernelGetProcessTimeWide()) : -1;   /* no longer started: see drawcap.c */
}

static int bf_list(const unsigned char *a, const SceUInt16 **data, int limit) {   /* TArray of 16-bit indices; -1 = not a list */
	int n = *(const int *)(a + 4);
	*data = *(const SceUInt16 *const *)a;
	if (!n)
		return 0;
	return n > 0 && n <= limit && lod_ptr_ok((const void *)((SceUInt32)*data & ~3u)) ? n : -1;
}

static void bf_mark(SceUInt32 *set, const SceUInt16 *list, int n) {
	for (int i = 0; i < n; i++)
		if (list[i] < BF_MAXBONE)
			set[list[i] >> 5] |= 1u << (list[i] & 31);
}

/* first and periodic look at a LOD: does a part use bones that are not in the active list? */
static void bf_check_lod(BfLod *e, const unsigned char *comp, const unsigned char *mesh, const unsigned char *lod, int lodi, int bones) {
	const unsigned char *chunks = *(const unsigned char *const *)(lod + 0xC);
	int nc = *(const int *)(lod + 0x10), fresh = e->lod != lod || e->chunks != chunks;
	SceUInt32 set[BF_MAXBONE / 32];
	const SceUInt16 *act, *map;
	int na = bf_list(lod + 0x18, &act, BF_MAXBONE), most = 0, first = 0xFFFF;
	e->lod = lod;
	e->chunks = chunks;
	e->frame = g_bf_frame;
	e->missing = e->past = 0;
	e->top = -1;
	if (na < 0 || nc <= 0 || nc > 64 || !lod_ptr_ok(chunks))
		return;
	sceClibMemset(set, 0, sizeof(set));
	bf_mark(set, act, na);
	for (int c = 0; c < nc; c++) {
		int n = bf_list(chunks + c * 0x34 + 0x1C, &map, 1024);
		if (n > most)
			most = n;
		for (int i = 0; i < n; i++) {
			SceUInt32 b = map[i];
			if ((int)b > e->top)
				e->top = (int)b;
			if (b >= (SceUInt32)bones || b >= BF_MAXBONE) {
				e->past++;
			} else if (!(set[b >> 5] & (1u << (b & 31)))) {
				if (!e->missing)
					first = (int)b;
				e->missing++;
			}
		}
	}
	if (!fresh)
		return;
	SceUInt32 h = g_bf_note_head;
	if (h - __atomic_load_n(&g_bf_note_tail, __ATOMIC_ACQUIRE) >= BF_NOTES) {
		g_bf_note_lost++;
		return;
	}
	BfNote *r = &g_bf_note[h % BF_NOTES];
	const unsigned char *owner = *(const unsigned char *const *)(comp + 0x54);
	const unsigned char *cls = lod_ptr_ok(owner) ? *(const unsigned char *const *)(owner + OBJ_CLASS_OFFSET) : NULL;
	r->mesh = *(const SceUInt32 *)(mesh + OBJ_NAME_OFFSET);
	r->mesh_num = *(const SceUInt32 *)(mesh + OBJ_NAME_OFFSET + 4);
	r->owner = lod_ptr_ok(cls) ? *(const SceUInt32 *)(cls + OBJ_NAME_OFFSET) : 0;
	r->lod = (SceUInt16)lodi;
	r->bones = (SceUInt16)bones;
	r->active = (SceUInt16)na;
	r->chunks = (SceUInt16)nc;
	r->most = (SceUInt16)most;
	r->missing = e->missing;
	r->first = (SceUInt16)first;
	r->past = e->past;
	r->mesh_at = mesh;
	r->lod_at = lod;
	__atomic_store_n(&g_bf_note_head, h + 1, __ATOMIC_RELEASE);
}

static int bf_bad_pose(const SceUInt32 *b) {    /* rotation x y z w, position x y z, scale; NaN is larger than every limit */
	for (int k = 0; k < 4; k++)
		if ((b[k] & 0x7FFFFFFFu) > 0x40000000u)         /* 2 */
			return 1;
	for (int k = 4; k < 7; k++)
		if ((b[k] & 0x7FFFFFFFu) > 0x49742400u)         /* 1,000,000 */
			return 1;
	return (b[7] & 0x7FFFFFFFu) > 0x461C4000u;              /* 10,000 */
}

static void bf_copy_pose(SceUInt32 *to, const SceUInt32 *from) {
	for (int k = 0; k < 8; k++)
		to[k] = from[k];
}

static void bf_after_pose(BfArray *out, const unsigned char *comp, int lodi, const unsigned char *extra) {
	static const SceUInt32 still[8] = { 0, 0, 0, 0x3F800000u, 0, 0, 0, 0x3F800000u };
	const unsigned char *mesh = *(const unsigned char *const *)(comp + 0x220);
	if (!lod_ptr_ok(mesh) || !out->data || out->num <= 0)
		return;
	const unsigned char *const *lods = *(const unsigned char *const *const *)(mesh + 0xD8);
	if (lodi < 0 || lodi >= *(const int *)(mesh + 0xDC) || !lod_ptr_ok(lods) || !lod_ptr_ok(lods[lodi]))
		return;
	const unsigned char *lod = lods[lodi], *master = *(const unsigned char *const *)(comp + 0x31C);
	BfLod *e = NULL, *set4 = &g_bf_lod[(((SceUInt32)lod >> 4) % (BF_LODS / 4u)) * 4u];
	for (int i = 0; i < 4 && !e; i++)
		if (set4[i].lod == lod)
			e = &set4[i];
	if (!e) {
		e = set4;
		for (int i = 1; i < 4; i++)
			if (!set4[i].lod || (e->lod && g_bf_frame - set4[i].frame > g_bf_frame - e->frame))
				e = &set4[i];
	}
	g_bf_poses++;
	if (e->lod != lod || e->chunks != *(const unsigned char *const *)(lod + 0xC) || g_bf_frame - e->frame > 120u)
		bf_check_lod(e, comp, mesh, lod, lodi, out->num);
	/* a part uses bones beyond the array: make room the way the game does and give them a pose; num stays */
	if (e->top >= out->num && e->top < 512) {
		static const SceUInt32 id[8] = { 0, 0, 0, 0x3F800000u, 0, 0, 0, 0x3F800000u };
		unsigned char *gm = *(unsigned char **)(g_seg1 + BF_GMALLOC_SEG1);
		if (gm && e->top >= out->max) {
			typedef void *(*ReallocFn)(void *self, void *p, SceUInt32 bytes, SceUInt32 align);
			void *p = (*(ReallocFn *)(*(unsigned char **)gm + 0x14))(gm, out->data, (SceUInt32)(e->top + 1) * 32u, 16);
			if (!p)
				return;
			out->data = p;
			out->max = e->top + 1;
		}
		for (int b = out->num; b <= e->top && b < out->max; b++)
			bf_copy_pose((SceUInt32 *)(out->data + b * 32), id);
		g_bf_past++;
	}
	/* this kind of attached part takes over all bones of its parent: everything was written */
	if (master && (*(const SceUInt32 *)(comp + 0x43C) & 0x4000u) && !(*(const SceUInt32 *)(master + 0x43C) & 0x4000u))
		return;
	const SceUInt16 *act, *ext = NULL, *map;
	int na = bf_list(lod + 0x18, &act, BF_MAXBONE), nx = extra ? bf_list(extra, &ext, BF_MAXBONE) : 0;
	if (na < 0)
		return;
	const SceUInt32 *root = still;
	for (int i = 0; i < na; i++) {
		if (act[i] >= out->num)
			continue;
		SceUInt32 *b = (SceUInt32 *)(out->data + act[i] * 32u);
		if (bf_bad_pose(b)) {
			bf_copy_pose(b, root);
			g_bf_bad++;
		} else if (root == still) {
			root = b;
		}
	}
	if (!e->missing)
		return;
	SceUInt32 set[BF_MAXBONE / 32];
	sceClibMemset(set, 0, sizeof(set));
	bf_mark(set, act, na);
	bf_mark(set, ext, nx);
	const unsigned char *chunks = *(const unsigned char *const *)(lod + 0xC);
	int nc = *(const int *)(lod + 0x10);
	for (int c = 0; c < nc; c++) {
		int n = bf_list(chunks + c * 0x34 + 0x1C, &map, 1024);
		for (int i = 0; i < n; i++) {
			SceUInt32 b = map[i];
			if (b < (SceUInt32)out->num && b < BF_MAXBONE && !(set[b >> 5] & (1u << (b & 31)))) {
				bf_copy_pose((SceUInt32 *)(out->data + b * 32u), root);
				g_bf_fixed++;
			}
		}
	}
	g_bf_fixed_poses++;
}

static void hook_bf_pose(BfArray *out, unsigned char *comp, int lodi, unsigned char *extra) {
	TAI_CONTINUE(int, g_ref_bf[0], out, comp, lodi, extra);
	if (bf_step_now() != 3)
		bf_after_pose(out, comp, lodi, extra);
}

static struct { SceUInt32 raw, elements, draws; } g_bf_decl[6];   /* bone arrays as the shaders declare them */
static int g_bf_decl_min;                                         /* smallest, in matrices; 0 = none seen */
static SceUInt32 g_bf_padded;

/* render thread: the bone array of the program that drew last (SceGxmProgramParameter: +4 bits 8-11 components, +8 elements) */
static void bf_see_program(void) {
	const unsigned char *p = *(const unsigned char *const *)(g_seg1 + BF_PROGRAM_SEG1);
	if (!lod_ptr_ok(p))
		return;
	const SceUInt32 *list = *(const SceUInt32 *const *)(p + 0x68);
	int n = *(const int *)(p + 0x6C);
	if (!lod_ptr_ok(list) || n <= 0 || n > 64)
		return;
	for (int i = 0; i < n; i++) {
		const SceUInt32 *par = (const SceUInt32 *)list[i * 2 + 1];
		if (list[i * 2] != BF_BONE_SLOT || !lod_ptr_ok(par))
			continue;
		SceUInt32 raw = par[1], el = par[2];
		int mats = (int)((raw >> 8 & 15u) * el / 12u);
		for (int k = 0; k < 6; k++) {
			if (g_bf_decl[k].draws && (g_bf_decl[k].raw != raw || g_bf_decl[k].elements != el))
				continue;
			g_bf_decl[k].raw = raw;
			g_bf_decl[k].elements = el;
			g_bf_decl[k].draws++;
			break;
		}
		if (el < 4096 && mats > 0 && (!g_bf_decl_min || mats < g_bf_decl_min))
			g_bf_decl_min = mats;
		return;
	}
}

/* count matrices, and the rest of the shader's array filled with the first one */
static int bf_send(int count, const float *m) {
	int room = *(const int *)(g_seg1 + BF_MAXBONES_SEG1);
	if (room > BF_SHADER_BONES)
		room = BF_SHADER_BONES;
	if (g_bf_decl_min < room)
		room = g_bf_decl_min;
	if (count >= room)
		return TAI_CONTINUE(int, g_ref_bf[1], count, m);
	if (m != g_bf_mats)
		for (int i = 0; i < count * 3; i++)
			vst1q_f32(g_bf_mats + i * 4, vld1q_f32(m + i * 4));
	float32x4_t a = vld1q_f32(g_bf_mats), b = vld1q_f32(g_bf_mats + 4), c = vld1q_f32(g_bf_mats + 8);
	for (int i = count; i < room; i++) {
		vst1q_f32(g_bf_mats + i * 12, a);
		vst1q_f32(g_bf_mats + i * 12 + 4, b);
		vst1q_f32(g_bf_mats + i * 12 + 8, c);
	}
	g_bf_padded++;
	return TAI_CONTINUE(int, g_ref_bf[1], room, g_bf_mats);
}

static int hook_bf_matrices(int count, const float *m) {
	int step = bf_step_now();
	g_render_tid = sceKernelGetThreadId();          /* every time: the game makes a new thread after loading */
	g_bf_draws++;
	bf_see_program();
	if (count > *(const int *)(g_seg1 + BF_MAXBONES_SEG1))
		g_bf_draw_over++;
	if (count <= 0 || count > 128 || !m || step == 3)
		return TAI_CONTINUE(int, g_ref_bf[1], count, m);
	if (step == 0)
		return bf_send(count, (const float *)g_bf_zero);
	float32x4_t limit = vdupq_n_f32(1000000.0f);
	uint32x4_t ok = vdupq_n_u32(0xFFFFFFFFu);
	for (int i = 0; i < count * 3; i++)
		ok = vandq_u32(ok, vcgeq_f32(limit, vabsq_f32(vld1q_f32(m + i * 4))));     /* false for NaN */
	uint32x2_t two = vand_u32(vget_low_u32(ok), vget_high_u32(ok));
	if (vget_lane_u32(two, 0) & vget_lane_u32(two, 1))
		return bf_send(count, m);
	int good = -1;
	unsigned char bad[128];
	for (int i = 0; i < count; i++) {
		bad[i] = 0;
		for (int k = 0; k < 12; k++) {
			SceUInt32 w = ((const SceUInt32 *)m)[i * 12 + k];
			g_bf_mats[i * 12 + k] = m[i * 12 + k];
			if ((w & 0x7FFFFFFFu) > 0x49742400u)
				bad[i] = 1;
		}
		if (!bad[i] && good < 0)
			good = i;
	}
	for (int i = 0; i < count; i++) {
		if (!bad[i])
			continue;
		g_bf_draw_bad++;
		for (int k = 0; k < 12; k++)
			g_bf_mats[i * 12 + k] = good < 0 ? 0.0f : g_bf_mats[good * 12 + k];
	}
	return bf_send(count, g_bf_mats);
}

/* effects: only for the test */
static void bf_hide_fill(int kind, const unsigned char *d, unsigned char *vertices) {
	int n = *(const int *)(d + 0xDC), limit = *(const int *)(d + 0x124);
	SceUInt32 stride = (kind ? 0x5Cu : 0x44u) + ((*(const SceUInt32 *)(d + 0xC0) & 1) ? 0x10u : 0u);
	if (limit >= 0 && n > limit)
		n = limit;
	if (n <= 0 || n > 16384 || !vertices || ((SceUInt32)vertices & 3))
		return;
	for (int i = 0; i < n * 4; i++)
		for (int w = 0; w < 9; w++)
			((SceUInt32 *)(vertices + (SceUInt32)i * stride))[w] = 0;
}
static int hook_bf_sprite(void *d, unsigned char *vertices, void *indices, const int *order) {
	int r = TAI_CONTINUE(int, g_ref_bf[2], d, vertices, indices, order);
	if (bf_step_now() == 2)
		bf_hide_fill(0, (const unsigned char *)d, vertices);
	return r;
}
static int hook_bf_subuv(void *d, unsigned char *vertices, void *indices, const int *order) {
	int r = TAI_CONTINUE(int, g_ref_bf[3], d, vertices, indices, order);
	if (bf_step_now() == 2)
		bf_hide_fill(1, (const unsigned char *)d, vertices);
	return r;
}
static int hook_bf_up(SceUInt32 prim, SceUInt32 lowest, int nverts, int nprims, const void *idx, SceUInt32 isize,
                      const unsigned char *data, SceUInt32 stride) {
	if (!g_render_tid)
		g_render_tid = sceKernelGetThreadId();
	if (data && bf_step_now() == 2 && stride >= 0x20 && nverts > 0 && nverts <= 16384 &&
	    (SceUInt32)nverts * stride <= sizeof(g_bf_zero))
		data = g_bf_zero;
	return TAI_CONTINUE(int, g_ref_bf[4], prim, lowest, nverts, nprims, idx, isize, data, stride);
}

/* main thread, once a frame */
static void bonefix_frame(void) {
	g_bf_frame++;
}

/* the value a movw / movt pair loads; the loader rewrites both to the real address, so the bytes differ from the file */
static SceUInt32 bf_movw_movt(const unsigned char *p) {
	SceUInt32 v = 0;
	for (int i = 0; i < 2; i++, p += 4) {
		SceUInt32 a = p[0] | (SceUInt32)p[1] << 8, b = p[2] | (SceUInt32)p[3] << 8;
		if ((a & 0xFBF0u) != (i ? 0xF2C0u : 0xF240u) || (b & 0x8000u))
			return 0;
		v |= ((a & 0xFu) << 12 | (a >> 10 & 1u) << 11 | (b >> 12 & 7u) << 8 | (b & 0xFFu)) << (i * 16);
	}
	return v;
}

static void bonefix_init(SceUID modid) {
	static const SceUInt32 at[5] = { BF_POSE_OFFSET, BF_MATRIX_OFFSET, BF_SPRITE_OFFSET, BF_SUBUV_OFFSET, BF_UP_OFFSET };
	static const unsigned char sig[5][8] = {       /* the first 8 bytes in the game's file; [1] is checked by the address it loads */
		{ 0x2d, 0xe9, 0xf0, 0x47, 0x2d, 0xed, 0x10, 0x8a },
		{ 0x70, 0xb5, 0x45, 0xf6, 0x20, 0x32, 0xc8, 0xf2 },
		{ 0x2d, 0xe9, 0xf0, 0x49, 0x2d, 0xed, 0x0e, 0x8a },
		{ 0x2d, 0xe9, 0xf0, 0x4f, 0x2d, 0xed, 0x10, 0x8a },
		{ 0x2d, 0xe9, 0xf0, 0x4f, 0x83, 0xb0, 0x0c, 0x9c },
	};
	static const void *const fn[5] = { hook_bf_pose, hook_bf_matrices, hook_bf_sprite, hook_bf_subuv, hook_bf_up };
	SceIoStat st;
	SceUInt32 skip = 0;
	if (sceIoGetstat(OUT_DIR "/bonefix", &st) < 0 || !g_seg1)
		return;
	for (int i = 0; i < 5; i++) {
		const unsigned char *p = g_seg0 + at[i];
		if (i == 1 ? p[0] != 0x70 || p[1] != 0xb5 || bf_movw_movt(p + 2) != (SceUInt32)g_seg1 + 0xD7B20u : sceClibMemcmp(p, sig[i], 8) != 0) {
			log_line("bonefix: code differs, hook left out", (SceUInt32)i);
			log_line("bonefix: address in the code", bf_movw_movt(p + 2));
			skip |= 1u << i;
		}
	}
	if (skip & 1u) {
		log_line("bonefix: OFF, pose update not found", skip);
		return;
	}
	log_line("bonefix: ON, hooks left out (bits)", skip);
	for (int i = 0; i < 5; i++) {
		if (skip & (1u << i))
			continue;
		g_hook_bf[i] = taiHookFunctionOffset(&g_ref_bf[i], modid, 0, at[i], 1, fn[i]);
		log_line("bonefix: hook", (SceUInt32)g_hook_bf[i]);
	}
	g_bonefix = 1;
}

/* worker thread: raw memory of an item model, records {tag, address, size, bytes}; only whole ranges inside one block */
static void bf_rec(SceUID f, SceUInt32 tag, const void *at, SceUInt32 size) {
	SceUInt32 h[3] = { tag, (SceUInt32)at, size };
	if (((SceUInt32)at & 3) || !lod_ptr_ok(at) || !size || size > 0x80000u)
		return;
	SceUID a = sceKernelFindMemBlockByAddr(at, 0), b = sceKernelFindMemBlockByAddr((const char *)at + size - 1, 0);
	if (a < 0 || a != b)
		return;
	sceIoWrite(f, h, sizeof(h));
	sceIoWrite(f, at, size);
}
static void bf_rec_words(SceUID f, SceUInt32 tag, const unsigned char *at, SceUInt32 size, SceUInt32 each) {
	for (SceUInt32 o = 0; o < size; o += 4)
		bf_rec(f, tag | o, *(const void *const *)(at + o), each);
}
static void bf_dump(const BfNote *r, const char *name) {
	static const char *const want[] = { "GestaltDef_Artifact_", "GestaltDef_Pistol_", "GestaltDef_Shields_" };
	static unsigned char done[3];
	for (int i = 0; i < 3; i++) {
		int k = 0;
		while (want[i][k] && want[i][k] == name[k])
			k++;
		if (want[i][k] || done[i])
			continue;
		done[i] = 1;
		SceUID f = sceIoOpen(i == 0 ? OUT_DIR "/mesh-artifact.bin" : i == 1 ? OUT_DIR "/mesh-pistol.bin" : OUT_DIR "/mesh-shield.bin",
		                     SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
		if (f < 0)
			return;
		const unsigned char *l = r->lod_at;
		bf_rec(f, 0x10000u, r->mesh_at, 0x400);
		bf_rec(f, 0x20000u, l, 0x140);
		bf_rec(f, 0x30000u, *(const void *const *)l, *(const SceUInt32 *)(l + 4) * 0x20u);               /* sections, size not known: more */
		bf_rec(f, 0x40000u, *(const void *const *)(l + 0xC), *(const SceUInt32 *)(l + 0x10) * 0x34u);     /* parts */
		bf_rec_words(f, 0x50000u, *(const unsigned char *const *)(l + 0xC), *(const SceUInt32 *)(l + 0x10) * 0x34u, 0x100);
		bf_rec(f, 0x60000u, *(const void *const *)(l + 0x78), *(const SceUInt32 *)(l + 0x7C) * *(const SceUInt32 *)(l + 0x80));   /* vertices */
		bf_rec_words(f, 0x70000u, l, 0x140, 0x800);
		const unsigned char *inf = *(const unsigned char *const *)(l + 0xC8);                                /* second sets of weights */
		SceUInt32 n = *(const SceUInt32 *)(l + 0xCC);
		if (lod_ptr_ok(inf) && n && n <= 32) {
			bf_rec(f, 0x80000u, inf, n * 0xA0u);
			for (SceUInt32 q = 0; q < n; q++)
				bf_rec_words(f, 0x90000u + (q << 20), inf + q * 0xA0u, 0xA0, 0x1000);
		}
		sceIoClose(f);
		log_line("bonefix: model data written", (SceUInt32)i);
		return;
	}
}

/* worker thread, once a second */
static void bonefix_write(SceUInt32 ticks) {
	SceUInt32 h = __atomic_load_n(&g_bf_note_head, __ATOMIC_ACQUIRE), t = g_bf_note_tail;
	for (; t != h; t++) {
		const BfNote *r = &g_bf_note[t % BF_NOTES];
		char buf[256];
		Out o = { buf, 0, sizeof(buf) };
		out_u64(&o, sceKernelGetProcessTimeWide());
		out_str(&o, r->missing || r->past ? " bonefix: BROKEN model " : " bonefix: model ");
		out_name(&o, r->mesh);
		out_ch(&o, '_');
		out_u64(&o, r->mesh_num);
		out_str(&o, " of ");
		out_name(&o, r->owner);
		static const char *const name[8] = { " lod ", " bones ", " active ", " parts ", " most bones in a part ", " not set ", " first ", " past the end " };
		const SceUInt16 *v = &r->lod;
		for (int k = 0; k < 8; k++) {
			out_str(&o, name[k]);
			out_u64(&o, v[k]);
		}
		out_ch(&o, '\n');
		if (g_fd_log >= 0)
			sceIoWrite(g_fd_log, buf, o.len);
		char nm[72];
		Out q = { nm, 0, sizeof(nm) - 1 };
		out_name(&q, r->mesh);
		nm[q.len] = 0;
		bf_dump(r, nm);
	}
	__atomic_store_n(&g_bf_note_tail, h, __ATOMIC_RELEASE);
	if (ticks % 15 != 0)
		return;
	log_line("bonefix: poses", g_bf_poses);
	log_line("bonefix: poses with bones not set", g_bf_fixed_poses);
	log_line("bonefix: bones not set, repaired", g_bf_fixed);
	log_line("bonefix: impossible bones, repaired", g_bf_bad);
	log_line("bonefix: poses of models with bones past the end", g_bf_past);
	log_line("bonefix: skinned draws", g_bf_draws);
	log_line("bonefix: impossible matrices in draws, repaired", g_bf_draw_bad);
	log_line("bonefix: draws with more bones than the limit", g_bf_draw_over);
	log_line("bonefix: draws filled up", g_bf_padded);
	log_line("bonefix: smallest bone array in a shader", (SceUInt32)g_bf_decl_min);
	for (int k = 0; k < 6 && g_bf_decl[k].draws; k++) {
		log_line("bonefix: shader bone array, type bits", g_bf_decl[k].raw);
		log_line("bonefix: shader bone array, elements", g_bf_decl[k].elements);
		log_line("bonefix: shader bone array, draws", g_bf_decl[k].draws);
	}
	log_line("bonefix: tests", g_bf_tests);
	log_line("bonefix: models not noted", g_bf_note_lost);
}
