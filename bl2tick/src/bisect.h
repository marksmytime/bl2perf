/* Search for a crash by groups of switches (2026-12-25). The same file is in bl2tick and bl2prof.
 * If BIS_DIR/bisect exists, its digit is the number of this start of the game; it is counted up at once. On starts 1 to 6 some switch
 * files are treated as missing; from 7 on, and without the file, nothing changes. Which start crashes names the group:
 *   A gxmq | B sharp unifast | C cucquiet cucskel cucfast partrest gunrest inerttick | D lootray lootrescue moverskip rayfast load5s
 *   start 1 without A B, 2 without A C, 3 without B D
 *   crashes at  A: 3   B: 2   C: 1 3   D: 1 2   something else, or two of them: 1 2 3 (this is what happened)
 * Second round, with the crash catcher of bl2samp: 4 as every day, 5 without the four groups, 6 without anything of ours
 * (bl2tick then hooks nothing, bl2prof only records). */
static int g_bis_start = -1;

static int bis_is(const char *path, const char *list) {
	const char *name = path;
	for (const char *p = path; *p; p++)
		if (*p == '/')
			name = p + 1;
	while (*list) {
		int i = 0;
		while (list[i] && list[i] != ' ' && list[i] == name[i])
			i++;
		if ((!list[i] || list[i] == ' ') && !name[i])
			return 1;
		while (*list && *list != ' ')
			list++;
		while (*list == ' ')
			list++;
	}
	return 0;
}

static int bis_off(const char *path) {
	static const char *const group[4] = { "gxmq", "sharp unifast", "cucquiet cucskel cucfast partrest gunrest inerttick",
	                                      "lootray lootrescue moverskip rayfast load5s" };
	static const unsigned char off[7] = { 0, 1 | 2, 1 | 4, 2 | 8, 0, 15, 15 };
	if (g_bis_start < 0) {
		char d = '0';
		g_bis_start = 0;
		SceUID fd = sceIoOpen(BIS_DIR "/bisect", SCE_O_RDONLY, 0);
		if (fd >= 0) {
			if (sceIoRead(fd, &d, 1) != 1)
				d = '0';
			sceIoClose(fd);
			if (d >= '1' && d <= '8') {
				g_bis_start = d - '0';
				d++;
				fd = sceIoOpen(BIS_DIR "/bisect", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
				if (fd >= 0) {
					sceIoWrite(fd, &d, 1);
					sceIoClose(fd);
				}
			}
		}
	}
	if (g_bis_start < 1 || g_bis_start > 6)
		return 0;
	if (g_bis_start == 6) {
		for (const char *p = path; *p; p++)     /* a session folder is not a switch (this start wrote over sess000) */
			if (p[0] == '/' && p[1] == 's' && p[2] == 'e' && p[3] == 's' && p[4] == 's')
				return 0;
		return !bis_is(path, "lean deepsample");
	}
	for (int i = 0; i < 4; i++)
		if ((off[g_bis_start] >> i & 1) && bis_is(path, group[i]))
			return 1;
	return 0;
}

static int bis_getstat(const char *path, SceIoStat *st) {
	return bis_off(path) ? -1 : sceIoGetstat(path, st);
}
#define sceIoGetstat bis_getstat
/* a switch that is off stores nothing: in the release build (../../bl2perf/src/release.h) the code behind it then disappears */
#define SW(v, e) do { if (e) v = 1; } while (0)
#define TESTS 1
