/*
 * bl2perf: settings of the game (its Coalesced_*.bin), changed in memory after the game has decrypted them. Nothing on the
 * card is changed and no game file is needed. The list of changes: cfgtweaks.h, made from mods/perf-lite.txt and gc-180.txt.
 *
 * The loader reads the whole file, then wraps the buffer with a memory-reader constructor (seg0 +0x9A92CC):
 *     ctor(this, buffer, size, bFreeOnClose, const TCHAR *filename, int, int)
 * There the buffer is replaced by a changed copy from the game's own appMalloc; the reader frees what it is given.
 * If anything is not as expected, the game gets its own settings.
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/clib.h>
#include <taihen.h>
#include "cfgtweaks.h"

#define CTOR_OFFSET      0x9A92CC
#define MALLOC_OFFSET    0x9A92A0   /* appMalloc(size, alignment) */
#define FREE_OFFSET      0x006838   /* appFree(ptr) */
#define ROOM             4096       /* the changed copy may be this much longer */

extern int rel_log_write(const void *data, SceSize size);
/* Opening bytes of each function in update 1.09 (Thumb). The loader relocates
 * MOVW/MOVT immediates, so those bytes are masked out (mask 0x00). */
static const unsigned char ctor_signature[16] = {
	0xF0, 0xB5, 0x83, 0xB0, 0x08, 0x9E, 0x09, 0x9F,
	0x05, 0x1C, 0x0A, 0x9C, 0x00, 0x97, 0xFC, 0xF7,
};
static const unsigned char ctor_mask[16] = {
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
/* push {r4-r6,lr}; movw/movt r2, GMalloc; adds r5,r0; ldr r0,[r2]; adds r4,r1; cbnz */
static const unsigned char malloc_signature[16] = {
	0x70, 0xB5, 0x45, 0xF2, 0x6C, 0x52, 0xC8, 0xF2,
	0x11, 0x22, 0x05, 0x1C, 0x10, 0x68, 0x0C, 0x1C,
};
static const unsigned char malloc_mask[16] = {
	0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
/* push {r4,lr}; movw/movt r1, GMalloc; adds r4,r0; ldr r0,[r1]; cbnz */
static const unsigned char free_signature[16] = {
	0x10, 0xB5, 0x45, 0xF2, 0x6C, 0x51, 0xC8, 0xF2,
	0x11, 0x21, 0x04, 0x1C, 0x08, 0x68, 0x30, 0xB9,
};
static const unsigned char free_mask[16] = {
	0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};

typedef unsigned short tchar;
typedef void *(*AppMallocFn)(unsigned int size, unsigned int alignment);
typedef void (*AppFreeFn)(void *ptr);

static SceUID g_hook = -1;
static tai_hook_ref_t g_ref;
static AppMallocFn g_malloc;
static AppFreeFn g_free;

typedef unsigned char u8;
typedef unsigned int u32;
static void cp_copy(u8 *dst, u8 *src, int n) {
	sceClibMemcpy(dst, src, (SceSize)n);
}
#include "cfgpatch.inc"

static void say(const char *what, int a, int b) {
	char line[128];
	int n = sceClibSnprintf(line, sizeof(line), "config: %s %d %d\n", what, a, b);
	if (n > 0)
		rel_log_write(line, n < (int)sizeof(line) ? (SceSize)n : sizeof(line) - 1);
}

static int wcontains(const tchar *s, const char *needle) {
	for (; *s; s++) {
		int i = 0;
		while (needle[i] && s[i] == (tchar)needle[i])
			i++;
		if (!needle[i])
			return 1;
	}
	return 0;
}

static int matches(const unsigned char *code, const unsigned char *sig, const unsigned char *mask) {
	for (int i = 0; i < 16; i++)
		if ((code[i] & mask[i]) != (sig[i] & mask[i]))
			return 0;
	return 1;
}

static void *hook_ctor(void *self, void *buf, int size, int free_on_close, const tchar *filename, int a5, int a6) {
	if (filename && buf && size > 0 && size < 64 * 1024 * 1024 && wcontains(filename, "Coalesced")) {
		static const char tweaks[] = CFG_TWEAKS;
		u8 *copy = g_malloc((unsigned int)size + ROOM, 8);
		u32 done = 0;
		int n = copy ? cp_apply(buf, size, copy, size + ROOM, (u8 *)tweaks, (int)sizeof(tweaks) - 1, &done) : -3;
		if (n > 0 && done) {
			say("changed settings, of", __builtin_popcount(done), CFG_TWEAKS_N);
			if (free_on_close)
				g_free(buf);
			buf = copy;
			size = n;
			free_on_close = 1;
		} else {
			say("left as it was, answer, changes", n, (int)done);
			if (copy)
				g_free(copy);
		}
	}
	return TAI_CONTINUE(void *, g_ref, self, buf, size, free_on_close, filename, a5, a6);
}

int cfg_start(SceSize argc, const void *args) {
	(void)argc; (void)args;
	tai_module_info_t tinfo;
	SceKernelModuleInfo minfo;
	tinfo.size = sizeof(tinfo);
	sceClibMemset(&minfo, 0, sizeof(minfo));
	minfo.size = sizeof(minfo);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &tinfo) < 0 || sceKernelGetModuleInfo(tinfo.modid, &minfo) < 0)
		return -1;
	const unsigned char *code = (const unsigned char *)minfo.segments[0].vaddr;
	if (!code || !matches(code + CTOR_OFFSET, ctor_signature, ctor_mask) ||
	    !matches(code + MALLOC_OFFSET, malloc_signature, malloc_mask) || !matches(code + FREE_OFFSET, free_signature, free_mask)) {
		say("code differs, OFF", 0, 0);
		return -1;
	}
	g_malloc = (AppMallocFn)((unsigned int)(code + MALLOC_OFFSET) | 1);     /* Thumb */
	g_free = (AppFreeFn)((unsigned int)(code + FREE_OFFSET) | 1);
	g_hook = taiHookFunctionOffset(&g_ref, tinfo.modid, 0, CTOR_OFFSET, 1, hook_ctor);
	say("hook", g_hook >= 0, g_hook);
	return 0;
}

int cfg_stop(SceSize argc, const void *args) {
	(void)argc; (void)args;
	if (g_hook >= 0)
		taiHookRelease(g_hook, g_ref);
	return 0;
}