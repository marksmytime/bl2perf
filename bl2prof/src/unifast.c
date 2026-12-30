/*
 * Shader values written directly (2026-12-25, switch files "unifast" and "unicycle"; needs "hudfast"), and the
 * age of the controller data (switch file "padage").
 *
 * The game sets every shader value with sceGxmSetUniformDataF: about 1.3 ms of render-thread time per frame in
 * Opportunity (benchmarks/2026-12-24-renderprofile). For 32-bit floats that call only copies `count` words to
 * buffer + resource index + offset. fu_set does the copy itself for the simple cases and leaves everything else
 * (other types, arrays of anything but 4-component vectors, ranges past the end) to the library.
 *
 * Nothing is taken for granted: each kind of call (components 1-4, offset 0 or not) is first made by the library
 * FU_NEED times and compared with what the copy would have written, the parameter's fields with the library's own
 * getters. One difference switches that kind off for the session.
 *
 * "unicycle": 2 s phases on the process clock, odd = direct copy; one log line per phase.
 * Included from main.c before hudfast.c; fu_set and fu_frame run on the render thread.
 */

#define FU_NEED      2000u
#define FU_PHASE_US  2000000u
#define FU_MAXWORDS  1024u

typedef SceUInt32 __attribute__((may_alias)) AliasWord;
typedef struct {                    /* SceGxmProgramParameter; checked against the getters while learning */
	SceInt32 name;
	SceUInt32 kind;                 /* bits 0-3 category, 4-7 type, 8-11 components, 12-15 container */
	SceUInt32 array;
	SceInt32 index;                 /* words from the start of the buffer */
} FuParam;

static int g_uni, g_uni_cycle, g_uni_on;
static SceUInt32 g_fu_ok[8], g_fu_bad[8];           /* by (components - 1) | (offset != 0) << 2 */
static SceUInt32 g_fu_fast, g_fu_slow;

typedef struct { SceUInt32 on, frames, us, run, longest, fast, slow; } FuBlock;
static FuBlock g_fu_blocks[8];
static SceUInt32 g_fu_head, g_fu_tail;              /* render thread writes head, worker writes tail */
static SceUInt32 g_fu_phase, g_fu_t0, g_fu_run0, g_fu_last, g_fu_frames, g_fu_longest, g_fu_fast0, g_fu_slow0;

typedef int (*FuCall)(void *, const void *, SceUInt32, SceUInt32, const float *);

/* the library makes the call, then its result is compared with the copy we would have made */
static int fu_learn(FuCall real, void *buf, const void *param, SceUInt32 off, SceUInt32 n, const float *src, SceUInt32 cls) {
	const FuParam *p = (const FuParam *)param;
	const SceGxmProgramParameter *q = (const SceGxmProgramParameter *)param;
	int r = real(buf, param, off, n, src);
	int same = r == 0 &&
	           sceGxmProgramParameterGetCategory(q) == SCE_GXM_PARAMETER_CATEGORY_UNIFORM &&
	           sceGxmProgramParameterGetType(q) == SCE_GXM_PARAMETER_TYPE_F32 &&
	           sceGxmProgramParameterGetComponentCount(q) == ((p->kind >> 8) & 15u) &&
	           sceGxmProgramParameterGetArraySize(q) == p->array &&
	           sceGxmProgramParameterGetResourceIndex(q) == (SceUInt32)p->index;
	if (same) {
		const volatile AliasWord *d = (const volatile AliasWord *)buf + p->index + off;
		const AliasWord *s = (const AliasWord *)src;
		for (SceUInt32 i = 0; i < n; i++)
			if (d[i] != s[i])
				same = 0;
	}
	if (same)
		g_fu_ok[cls]++;
	else
		g_fu_bad[cls]++;
	return r;
}

static inline int fu_set(FuCall real, void *buf, const void *param, SceUInt32 off, SceUInt32 n, const float *src) {
	const FuParam *p = (const FuParam *)param;
	if (g_uni_on && buf && p && src) {
		SceUInt32 comps = (p->kind >> 8) & 15u, array = p->array;
		/* category uniform, type F32, 1 to 4 components; an array only if its elements lie without gaps */
		if ((p->kind & 0xFFu) == SCE_GXM_PARAMETER_CATEGORY_UNIFORM && comps - 1u < 4u && (array <= 1u || comps == 4u) &&
		    array <= FU_MAXWORDS && n - 1u < FU_MAXWORDS && off <= FU_MAXWORDS &&
		    off + n <= comps * (array ? array : 1u) && (SceUInt32)p->index < 0x4000u) {
			SceUInt32 cls = (comps - 1u) | (off ? 4u : 0u);
			if (!g_fu_bad[cls]) {
				if (__builtin_expect(g_fu_ok[cls] < FU_NEED, 0))
					return fu_learn(real, buf, param, off, n, src, cls);
				volatile AliasWord *d = (volatile AliasWord *)buf + p->index + off;
				const AliasWord *s = (const AliasWord *)src;
				g_fu_fast++;
				for (; n >= 4; n -= 4, d += 4, s += 4) {
					SceUInt32 a = s[0], b = s[1], c = s[2], e = s[3];
					d[0] = a;
					d[1] = b;
					d[2] = c;
					d[3] = e;
				}
				for (; n; n--)
					*d++ = *s++;
				return 0;
			}
		}
	}
	g_fu_slow++;
	return real(buf, param, off, n, src);
}

static SceUInt32 fu_run_clock(void) {
	SceKernelThreadInfo info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 ? (SceUInt32)info.runClocks : 0;
}

/* render thread, once per frame, when the frame is queued for the display */
static void fu_frame(void) {
	if (!g_uni)
		return;
	if (!g_uni_cycle) {
		g_uni_on = 1;
		return;
	}
	SceUInt32 now = (SceUInt32)sceKernelGetProcessTimeWide(), phase = now / FU_PHASE_US, dt = now - g_fu_last;
	g_fu_last = now;
	g_fu_frames++;
	if (dt > g_fu_longest)
		g_fu_longest = dt;
	if (phase == g_fu_phase)
		return;
	SceUInt32 run = fu_run_clock();
	SceUInt32 head = g_fu_head;
	if (g_fu_t0 && head - __atomic_load_n(&g_fu_tail, __ATOMIC_ACQUIRE) < 8) {
		FuBlock *b = &g_fu_blocks[head & 7];
		b->on = (SceUInt32)g_uni_on;
		b->frames = g_fu_frames;
		b->us = now - g_fu_t0;
		b->run = run - g_fu_run0;
		b->longest = g_fu_longest;
		b->fast = g_fu_fast - g_fu_fast0;
		b->slow = g_fu_slow - g_fu_slow0;
		__atomic_store_n(&g_fu_head, head + 1, __ATOMIC_RELEASE);
	}
	g_fu_phase = phase;
	g_fu_t0 = now;
	g_fu_run0 = run;
	g_fu_frames = 0;
	g_fu_longest = 0;
	g_fu_fast0 = g_fu_fast;
	g_fu_slow0 = g_fu_slow;
	g_uni_on = (int)(phase & 1u);
}

/* ---- age of the controller data when the game reads it ---- */
#define NID_sceCtrlReadBufferPositive2 0xC4226A3Eu
static int g_padage;
static SceUID g_hook_pad = -1;
static tai_hook_ref_t g_ref_pad;
/* [0] against the system clock, [1] against the process clock: which one the stamp uses is not known */
static SceUInt32 g_pad_n[2], g_pad_sum[2], g_pad_max[2], g_pad_calls, g_pad_call_us, g_pad_count, g_pad_failed;

static int hook_pad(int port, SceCtrlData *pad, int count) {
	SceUInt64 before = sceKernelGetSystemTimeWide();
	int r = TAI_CONTINUE(int, g_ref_pad, port, pad, count);
	SceUInt64 now[2] = { sceKernelGetSystemTimeWide(), sceKernelGetProcessTimeWide() };
	g_pad_calls++;
	g_pad_call_us += (SceUInt32)(now[0] - before);
	g_pad_count = (SceUInt32)count;
	if (r <= 0 || !pad) {
		g_pad_failed++;
		return r;
	}
	for (int i = 0; i < 2; i++) {
		SceUInt64 age = now[i] - pad->timeStamp;
		if (age < 100000u) {
			g_pad_n[i]++;
			g_pad_sum[i] += (SceUInt32)age;
			if ((SceUInt32)age > g_pad_max[i])
				g_pad_max[i] = (SceUInt32)age;
		}
	}
	return r;
}

/* worker, once a second */
static void fu_log(void) {
	static SceUInt32 seconds;
	char line[220];
	while (g_uni_cycle && g_fu_tail != __atomic_load_n(&g_fu_head, __ATOMIC_ACQUIRE)) {
		const FuBlock *b = &g_fu_blocks[g_fu_tail & 7];
		SceUInt32 v[7] = { b->on, b->frames, b->us, b->run, b->longest, b->fast, b->slow };
		Out o = { line, 0, sizeof(line) };
		out_u64(&o, sceKernelGetProcessTimeWide());
		out_str(&o, " unicycle: on, frames, us, render run us, longest frame us, copied, left to the library:");
		for (int i = 0; i < 7; i++) {
			out_ch(&o, ' ');
			out_u64(&o, v[i]);
		}
		out_ch(&o, '\n');
		write_out(g_fd_log, &o);
		__atomic_store_n(&g_fu_tail, g_fu_tail + 1, __ATOMIC_RELEASE);
	}
	if (++seconds % 30 != 0)
		return;
	if (g_uni) {
		Out o = { line, 0, sizeof(line) };
		out_u64(&o, sceKernelGetProcessTimeWide());
		out_str(&o, " unifast: checked and same / different, by kind:");
		for (int i = 0; i < 8; i++) {
			out_ch(&o, ' ');
			out_u64(&o, g_fu_ok[i]);
			out_ch(&o, '/');
			out_u64(&o, g_fu_bad[i]);
		}
		out_ch(&o, '\n');
		write_out(g_fd_log, &o);
	}
	if (g_padage) {
		SceUInt32 v[10] = { g_pad_calls, g_pad_call_us, g_pad_count, g_pad_failed, g_pad_n[0], g_pad_sum[0], g_pad_max[0],
		                    g_pad_n[1], g_pad_sum[1], g_pad_max[1] };
		Out o = { line, 0, sizeof(line) };
		out_u64(&o, sceKernelGetProcessTimeWide());
		out_str(&o, " padage: calls, us, count, failed; system clock n, sum, max; process clock n, sum, max:");
		for (int i = 0; i < 10; i++) {
			out_ch(&o, ' ');
			out_u64(&o, v[i]);
		}
		out_ch(&o, '\n');
		write_out(g_fd_log, &o);
	}
}

/* after hudfast has decided whether it runs */
static void fu_init(int hudfast_on) {
	SceIoStat st;
	SW(g_uni_cycle, hudfast_on && sceIoGetstat(ROOT_DIR "/unicycle", &st) >= 0);
	SW(g_uni, hudfast_on && (g_uni_cycle || sceIoGetstat(ROOT_DIR "/unifast", &st) >= 0));
	log_line("unifast", g_uni);
	log_line("unicycle (2 s: library / direct copy)", g_uni_cycle);
	SW(g_padage, sceIoGetstat(ROOT_DIR "/padage", &st) >= 0);
	if (TESTS && g_padage) {
		g_hook_pad = taiHookFunctionImport(&g_ref_pad, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceCtrlReadBufferPositive2, hook_pad);
		log_line("padage: hook", g_hook_pad);
		g_padage = g_hook_pad >= 0;
	}
}
