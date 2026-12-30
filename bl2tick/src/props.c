/* Script variables by name (2026-12-24): UObject Name +0x30, Class +0x38; UStruct parent +0x44, Children +0x48;
 * UProperty Next +0x40, Offset +0x5C. Name text: wide if bit 0 of the entry, else bytes, where 0x80 + n stands for
 * the two letters of dictionary entry n. */
#define PR_NAME      0x30
#define PR_CLASS     0x38
#define PR_PARENT    0x44
#define PR_CHILDREN  0x48
#define PR_NEXT      0x40
#define PR_OFFSET    0x5C
#define PR_NAMES     0x6ABD0

static int pr_ok(const void *p) {
	return p && !((SceUInt32)p & 3) && (SceUInt32)p >= 0x81000000u && (SceUInt32)p < 0xE0000000u;
}

static void pr_name(const unsigned char *obj, char *out, int max) {
	const TArray *names = (const TArray *)(g_seg1 + PR_NAMES);
	int index = *(const int *)(obj + PR_NAME), n = 0;
	const unsigned char *entry = names->data && index >= 0 && index < names->num
	                                 ? ((const unsigned char *const *)names->data)[index] : NULL;
	if (pr_ok(entry) && (*(const SceUInt32 *)entry & 1)) {
		const short *w = (const short *)(entry + 8);
		for (int i = 0; n < max - 1 && w[i]; i++)
			out[n++] = (w[i] > 32 && w[i] < 127) ? (char)w[i] : '?';
	} else if (pr_ok(entry)) {
		const char *const *dict = (const char *const *)(g_seg1 + NAME_DICT_SEG1);
		const unsigned char *p = entry + 8;
		for (int i = 0; n < max - 1 && p[i]; i++) {
			if (!(p[i] & 0x80)) {
				out[n++] = (p[i] > 32 && p[i] < 127) ? (char)p[i] : '?';
				continue;
			}
			const char *d = (p[i] & 0x7F) < 127 ? dict[p[i] & 0x7F] : NULL;
			if (d && (SceUInt32)d >= (SceUInt32)g_seg0 && (SceUInt32)d < 0x90000000u && d[0]) {
				out[n++] = d[0];
				if (d[1] && n < max - 1)
					out[n++] = d[1];
			} else {
				out[n++] = '?';
			}
		}
	}
	out[n] = 0;
}

static int pr_same(const char *a, const char *b) {
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* the variable of that name in the class or its parents; *owner = the class that declares it */
static const unsigned char *pr_find(const unsigned char *cls, const char *name, const unsigned char **owner) {
	char n[40];
	for (int up = 0; up < 16 && pr_ok(cls); up++, cls = *(const unsigned char *const *)(cls + PR_PARENT)) {
		const unsigned char *p = *(const unsigned char *const *)(cls + PR_CHILDREN);
		for (int k = 0; k < 3000 && pr_ok(p); k++, p = *(const unsigned char *const *)(p + PR_NEXT)) {
			pr_name(p, n, sizeof(n));
			if (pr_same(n, name)) {
				if (owner)
					*owner = cls;
				return p;
			}
		}
	}
	return NULL;
}
static SceUInt32 pr_offset(const unsigned char *cls, const char *name) {
	const unsigned char *p = pr_find(cls, name, NULL);
	return p ? *(const SceUInt32 *)(p + PR_OFFSET) : 0;
}

/* AActor::Instigator and Owner, looked up at the first weapon seen; 0 = not found */
static int g_pr_done;
static SceUInt32 g_inst_off, g_owner_off;
static void pr_actor(const unsigned char *actor) {
	const unsigned char *cls = *(const unsigned char *const *)(actor + PR_CLASS);
	g_pr_done = 1;
	g_inst_off = pr_offset(cls, "Instigator");
	g_owner_off = pr_offset(cls, "Owner");
	if (g_inst_off < 0x40 || g_inst_off > 0x300 || (g_inst_off & 3))
		g_inst_off = 0;
	if (g_owner_off < 0x40 || g_owner_off > 0x300 || (g_owner_off & 3))
		g_owner_off = 0;
}