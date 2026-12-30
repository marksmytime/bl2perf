/*
 * bl2perf: Borderlands 2 (PS Vita) runs faster. Unofficial, needs your own copy of the game.
 *
 * This file: start and stop, the version check, off.txt, the log. The work is done in
 *   config.c                       settings of the game, changed in memory
 *   ../../bl2prof/src/main.c       render thread: HUD, shader values, helper thread, sharper picture
 *   ../../bl2tick/src/main.c       main thread: what need not be updated every frame
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <taihen.h>

#include "release.h"
#undef sceIoGetstat
#undef sceIoOpen
#undef sceIoRead
#undef sceIoWrite
#undef sceIoClose
#undef sceIoMkdir
#undef sceIoRemove
#undef sceIoRename

#define VERSION   "0.9.0-beta1"
#define DIR       "ux0:data/bl2perf"
/* the game's program: US (PCSE00383) with update 1.09. Every offset in this plugin belongs to exactly this one */
#define GAME_NID  0x8440E1AEu
#define LOG_LINES 700           /* start-up needs about 250; no log may grow without end */

extern int cfg_start(SceSize argc, const void *args), cfg_stop(SceSize argc, const void *args);
extern int prof_start(SceSize argc, const void *args), prof_stop(SceSize argc, const void *args);
extern int tick_start(SceSize argc, const void *args), tick_stop(SceSize argc, const void *args);

static SceUID g_log = -1;
static int g_lines, g_started, g_cfg_on;

static const struct { const char *name, *text; } g_list[] = {
#define X(name, text) { name, text },
	REL_LIST(X)
#undef X
};
#define LIST_N ((int)(sizeof(g_list) / sizeof(g_list[0])))
static unsigned char g_off[LIST_N];
static char g_off_txt[1024];
static int g_all_off, g_cfg_off;

int strcmp(const char *a, const char *b) {
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

int rel_is_off(int place) {
	return place < 0 || place >= LIST_N || g_off[place];
}

SceUID rel_log_open(void) {
	return g_log;
}

int rel_log_write(const void *data, SceSize size) {
	if (g_log < 0 || __atomic_fetch_add(&g_lines, 1, __ATOMIC_RELAXED) >= LOG_LINES)
		return -1;
	return sceIoWrite(g_log, data, size);
}

int rel_text(int place, void *buf, SceSize size) {
	SceSize n = 0;
	if (place < 0 || place >= LIST_N)
		return -1;
	for (const char *s = g_list[place].text; *s && n < size; s++)
		((char *)buf)[n++] = *s;
	return (int)n;
}

static void note(const char *text, const char *more) {
	char line[160];
	int n = sceClibSnprintf(line, sizeof(line), "%s%s\n", text, more);
	if (n > 0)
		rel_log_write(line, n < (int)sizeof(line) ? (SceSize)n : sizeof(line) - 1);
}

/* off.txt: names of features to leave out, apart from each other in any way; "#" starts a comment; "all" = play without bl2perf */
static void read_off(void) {
	SceUID fd = sceIoOpen(DIR "/off.txt", SCE_O_RDONLY, 0);
	if (fd < 0)
		return;
	int n = sceIoRead(fd, g_off_txt, sizeof(g_off_txt) - 1);
	sceIoClose(fd);
	if (n < 0)
		n = 0;
	g_off_txt[n] = 0;
	for (char *p = g_off_txt; *p;) {
		if (*p == '#') {
			while (*p && *p != '\n')
				p++;
			continue;
		}
		if (*p < 'a' || *p > 'z') {
			p++;
			continue;
		}
		char *word = p;
		while ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'))
			p++;
		char end = *p;
		*p = 0;
		int known = 1;
		if (strcmp(word, "all") == 0)
			g_all_off = 1;
		else if (strcmp(word, "config") == 0)
			g_cfg_off = 1;
		else {
			known = 0;
			for (int i = 0; i < LIST_N; i++)
				if (strcmp(word, g_list[i].name + sizeof("bl2tick/") - 1) == 0)
					known = g_off[i] = 1;
		}
		note(known ? "off.txt: left out: " : "off.txt: no such feature: ", word);
		*p = end;
	}
}

/* fps.csv: if this file exists, every 5 s a line is added: seconds since the start, frames per second times 10, frames of 40 ms
 * or more, longest frame in ms. Works with "all" in off.txt too, for a fair comparison. No file: no hook, no thread. */
#define NID_sceDisplaySetFrameBuf 0x7A410B64
static SceUID g_fps_hook = -1, g_fps_thread = -1;
static tai_hook_ref_t g_fps_ref;
static volatile int g_fps_run;
static volatile SceUInt32 g_fps_frames, g_fps_slow, g_fps_max;
static SceUInt32 g_fps_last;

static int hook_fps(const SceDisplayFrameBuf *fb, SceDisplaySetBufSync sync) {
	SceUInt32 now = sceKernelGetProcessTimeLow(), dt = g_fps_last ? now - g_fps_last : 0;
	g_fps_last = now;
	g_fps_frames++;
	if (dt >= 40000)
		g_fps_slow++;
	if (dt > g_fps_max)
		g_fps_max = dt;
	return TAI_CONTINUE(int, g_fps_ref, fb, sync);
}

static void fps_line(const char *text, int n) {
	SceUID fd = sceIoOpen(DIR "/fps.csv", SCE_O_WRONLY | SCE_O_APPEND, 0666);
	if (fd < 0)
		return;
	sceIoWrite(fd, text, (SceSize)n);
	sceIoClose(fd);
}

static int fps_worker(SceSize argc, void *args) {
	(void)argc; (void)args;
	SceUInt32 t0 = sceKernelGetProcessTimeLow(), f0 = g_fps_frames, s0 = g_fps_slow;
	for (int i = 1; g_fps_run; i++) {
		sceKernelDelayThread(500000);
		if (i % 10)
			continue;
		SceUInt32 t = sceKernelGetProcessTimeLow(), f = g_fps_frames, s = g_fps_slow, max = g_fps_max, ms = (t - t0) / 1000;
		g_fps_max = 0;
		char line[64];
		int n = sceClibSnprintf(line, sizeof(line), "%u,%u,%u,%u\n", (unsigned int)(t / 1000000), (unsigned int)((f - f0) * 10000 / (ms ? ms : 1)),
		                        (unsigned int)(s - s0), (unsigned int)(max / 1000));
		if (n > 0 && n < (int)sizeof(line))
			fps_line(line, n);
		t0 = t;
		f0 = f;
		s0 = s;
	}
	return 0;
}

static void fps_start(void) {
	static const char on[] = "start,with bl2perf " VERSION "\n", off[] = "start,without bl2perf\n";
	SceIoStat st;
	if (sceIoGetstat(DIR "/fps.csv", &st) < 0)
		return;
	fps_line(g_all_off ? off : on, g_all_off ? (int)sizeof(off) - 1 : (int)sizeof(on) - 1);
	g_fps_hook = taiHookFunctionImport(&g_fps_ref, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, NID_sceDisplaySetFrameBuf, hook_fps);
	g_fps_run = g_fps_hook >= 0;
	if (g_fps_run)
		g_fps_thread = sceKernelCreateThread("bl2perf_fps", fps_worker, 0xBF, 0x1000, 0, 0, NULL);
	if (g_fps_thread >= 0)
		sceKernelStartThread(g_fps_thread, 0, NULL);
	note("fps.csv: ", g_fps_thread >= 0 ? "on" : "could not start");
}

static void fps_stop(void) {
	g_fps_run = 0;
	if (g_fps_thread >= 0) {
		sceKernelWaitThreadEnd(g_fps_thread, NULL, NULL);
		sceKernelDeleteThread(g_fps_thread);
	}
	if (g_fps_hook >= 0)
		taiHookRelease(g_fps_hook, g_fps_ref);
}

/* the parts it was made of, under their own names: both at once would hook everything twice */
static int old_parts(void) {
	static const char *const names[] = { "bl2tick", "bl2prof", "bl2cfg" };
	for (int i = 0; i < 3; i++) {
		tai_module_info_t m;
		sceClibMemset(&m, 0, sizeof(m));
		m.size = sizeof(m);
		if (taiGetModuleInfo(names[i], &m) >= 0) {
			note("Another plugin is loaded that does the same work. Take it out of config.txt. bl2perf does nothing now: ", names[i]);
			return 1;
		}
	}
	return 0;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void *args) {
	sceIoMkdir("ux0:data", 0777);
	sceIoMkdir(DIR, 0777);
	g_log = sceIoOpen(DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	note("bl2perf " VERSION, "");

	tai_module_info_t info;
	sceClibMemset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	int res = taiGetModuleInfo(TAI_MAIN_MODULE, &info);
	char hex[32];
	sceClibSnprintf(hex, sizeof(hex), "%08X (%08X)", (unsigned int)info.module_nid, (unsigned int)res);
	note("game program: ", hex);
	if (res < 0 || info.module_nid != GAME_NID) {
		note("This is not Borderlands 2 with the update bl2perf was made for. Nothing was changed.", "");
		return SCE_KERNEL_START_SUCCESS;
	}
	if (old_parts())
		return SCE_KERNEL_START_SUCCESS;
	read_off();
	if (g_all_off) {
		fps_start();
		note("off.txt says \"all\": the game runs without bl2perf.", "");
		return SCE_KERNEL_START_SUCCESS;
	}
	if (!g_cfg_off) {
		g_cfg_on = 1;
		cfg_start(argc, args);
	}
	prof_start(argc, args);
	tick_start(argc, args);
	g_started = 1;
	fps_start();
	note("started", "");
	return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
	fps_stop();
	if (g_started) {
		tick_stop(argc, args);
		prof_stop(argc, args);
	}
	if (g_cfg_on)
		cfg_stop(argc, args);
	if (g_log >= 0)
		sceIoClose(g_log);
	g_log = -1;
	return SCE_KERNEL_STOP_SUCCESS;
}