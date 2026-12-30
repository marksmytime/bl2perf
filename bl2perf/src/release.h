/* bl2perf, the release: bl2cfg, bl2prof and bl2tick in one plugin, without switch files, tests and recordings.
 *
 * The sources of bl2prof and bl2tick are the ones used for testing. There every feature and every test asks for its switch
 * file; this header, included instead of bisect.h, answers: REL_LIST holds what was on in everyday play, with the text the
 * file had. Everything else is known to be off while compiling, so the tests leave no code behind.
 * Files are neither read nor written, except the short log (src/perf.c). A feature named in off.txt counts as off. */
#ifndef BL2_RELEASE_H
#define BL2_RELEASE_H

#define REL_LIST(X) \
	X("bl2prof/gxmq", "")          X("bl2prof/hudfast", "")       X("bl2prof/hudlive", "")      X("bl2prof/sharp", "") \
	X("bl2prof/unifast", "") \
	X("bl2tick/compskip", "")      X("bl2tick/cucfast", "")       X("bl2tick/cucprefetch", "")  X("bl2tick/cucquiet", "") \
	X("bl2tick/cucskel", "")       X("bl2tick/farcull", "16")     X("bl2tick/fbfix", "")        X("bl2tick/fdlfast", "") \
	X("bl2tick/gcmenu", "")        X("bl2tick/governor", "")      X("bl2tick/gunrest", "")      X("bl2tick/hudlite", "") \
	X("bl2tick/inerttick", "")     X("bl2tick/lootray", "")       X("bl2tick/lootrescue", "")   X("bl2tick/moverskip", "") \
	X("bl2tick/netskip", "")       X("bl2tick/novsync", "")       X("bl2tick/partrest", "")     X("bl2tick/rayfast", "") \
	X("bl2tick/skelfar", "")       X("bl2tick/skelobj", "")       X("bl2tick/skelthrottle", "") X("bl2tick/streammode", "1") \
	X("bl2tick/streamslow", "")    X("bl2tick/throttle", "2000 6000") X("bl2tick/worldidle", "")

#define REL_TEXT_FD 0x7E000000          /* + place in REL_LIST: "file" with the text of a switch */

/* src/perf.c */
extern int rel_is_off(int place);
extern SceUID rel_log_open(void);
extern int rel_log_write(const void *data, SceSize size);
extern int rel_text(int place, void *buf, SceSize size);

#define REL_INLINE static inline __attribute__((always_inline, unused))

REL_INLINE int rel_find(const char *path) {
	int i = 0;
#define X(name, text) if (__builtin_strcmp(path, "ux0:data/" name) == 0) return i; i++;
	REL_LIST(X)
#undef X
	return -1;
}
REL_INLINE int rel_on(const char *path) {
	int i = rel_find(path);
	return i >= 0 && !rel_is_off(i);
}
REL_INLINE SceUID rel_open(const char *path, int flags) {
	if (flags & SCE_O_WRONLY)
		return __builtin_strcmp(path, "ux0:data/bl2tick/log.txt") == 0 ? rel_log_open() : -1;
	return rel_on(path) ? REL_TEXT_FD + rel_find(path) : -1;
}
REL_INLINE int rel_read(SceUID fd, void *buf, SceSize size) {
	return fd >= REL_TEXT_FD ? rel_text(fd - REL_TEXT_FD, buf, size) : -1;
}
REL_INLINE int rel_write(SceUID fd, const void *data, SceSize size) {
	return fd >= 0 ? rel_log_write(data, size) : -1;
}
REL_INLINE int rel_close(SceUID fd) {
	return fd >= 0 ? 0 : -1;        /* the log is closed by perf.c */
}

#define sceIoGetstat(path, st)          ((void)(st), rel_on(path) ? 0 : -1)
#define sceIoOpen(path, flags, mode)    rel_open(path, flags)
#define sceIoRead(fd, buf, size)        rel_read(fd, buf, size)
#define sceIoWrite(fd, data, size)      rel_write(fd, data, size)
#define sceIoClose(fd)                  rel_close(fd)
#define sceIoMkdir(path, mode)          rel_close(-1)
#define sceIoRemove(path)               rel_close(-1)
#define sceIoRename(from, to)           rel_close(-1)

/* stores only what is on: a switch known to be off is then never written and the compiler drops all that depends on it */
#define SW(v, e) do { if (e) v = 1; } while (0)
#define TESTS 0

#define g_bis_start 0
#define bis_off(path) 0
#endif