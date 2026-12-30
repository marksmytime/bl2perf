/* Changes values in the game's decrypted settings archive (Coalesced_*.bin), in memory.
 * This text is compiled twice: as C in the plugin (config.c) and as C# on the PC (tools/bl2cfgtest.ps1), which compares the
 * result byte for byte with a file made by tools/bl2cfgmod.ps1. So: only what both languages understand.
 *
 * Archive: int32 files; per file a string (path) and int32 sections; per section a string and int32 pairs; per pair two strings.
 * String: int32 n; n < 0: -n UTF-16 characters, n > 0: n bytes, the closing zero counted; 0: empty.
 * List of changes: lines "file|section|key=value"; the first such key in such a section gets the value. At most 32 lines. */

static int cp_i32(u8 *p) {
	return (int)((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24);
}

/* place behind the string at pos, or -1 if it does not fit */
static int cp_next(u8 *p, int pos, int size) {
	if (pos < 0 || size - pos < 4)
		return -1;
	int n = cp_i32(p + pos);
	pos += 4;
	if (n < 0) {
		if (n < -10000000)
			return -1;
		n = -n * 2;
	}
	if (n > size - pos)
		return -1;
	return pos + n;
}

/* is the string at pos the text t? tail = 1: only its last path component has to be */
static int cp_same(u8 *p, int pos, u8 *t, int len, int tail) {
	int n = cp_i32(p + pos), w = 1;
	pos += 4;
	if (n < 0) {
		n = -n;
		w = 2;
	}
	n -= 1;
	if (n < len || (tail == 0 && n != len))
		return 0;
	int skip = n - len;
	for (int i = 0; i < len; i++) {
		int at = pos + (skip + i) * w;
		if (p[at] != t[i] || (w == 2 && p[at + 1] != 0))
			return 0;
	}
	if (skip > 0) {
		int c = p[pos + (skip - 1) * w];
		if (c != 92 && c != 47)
			return 0;
	}
	return 1;
}

/* part 0 file, 1 section, 2 key, 3 value of the line that begins at line; returns the beginning of the next line */
static int cp_part(u8 *tw, int twlen, int line, int part, int *from, int *to) {
	int i = line, k = 0;
	*from = line;
	*to = line;
	while (i < twlen && tw[i] != 10) {
		if ((k < 2 && tw[i] == 124) || (k == 2 && tw[i] == 61)) {
			if (k == part)
				*to = i;
			k++;
			if (k == part)
				*from = i + 1;
		}
		i++;
	}
	if (part == 3)
		*to = i;
	return i + 1;
}

/* the changes (one bit each) whose part is the string at pos */
static u32 cp_match(u8 *src, int pos, u8 *tw, int twlen, int part) {
	u32 m = 0;
	int line = 0;
	for (int i = 0; i < 32 && line < twlen; i++) {
		int from, to;
		int next = cp_part(tw, twlen, line, part, &from, &to);
		if (to > from && cp_same(src, pos, tw + from, to - from, part == 0 ? 1 : 0) != 0)
			m |= (u32)1 << i;
		line = next;
	}
	return m;
}

/* returns the new size, or -1: not such an archive, -2: dst too small. *done: the changes made */
static int cp_apply(u8 *src, int size, u8 *dst, int cap, u8 *tw, int twlen, u32 *done) {
	u32 got = 0;
	int pos = 4, run = 0, o = 0;
	*done = 0;
	if (size < 8)
		return -1;
	int files = cp_i32(src);
	if (files <= 0 || files > 10000)
		return -1;
	for (int f = 0; f < files; f++) {
		int name = pos;
		pos = cp_next(src, pos, size);
		if (pos < 0 || size - pos < 4)
			return -1;
		u32 fm = cp_match(src, name, tw, twlen, 0);
		int sections = cp_i32(src + pos);
		pos += 4;
		for (int s = 0; s < sections; s++) {
			name = pos;
			pos = cp_next(src, pos, size);
			if (pos < 0 || size - pos < 4)
				return -1;
			u32 sm = fm != 0 ? fm & cp_match(src, name, tw, twlen, 1) : 0;
			int pairs = cp_i32(src + pos);
			pos += 4;
			for (int k = 0; k < pairs; k++) {
				int key = pos;
				int val = cp_next(src, key, size);
				pos = cp_next(src, val, size);
				if (val < 0 || pos < 0)
					return -1;
				if ((sm & ~got) == 0)
					continue;
				u32 hit = sm & ~got & cp_match(src, key, tw, twlen, 2);
				if (hit == 0)
					continue;
				got |= hit;
				int i = 0, line = 0, from, to;
				while (((hit >> i) & 1) == 0)
					i++;
				for (int j = 0; j < i; j++)
					line = cp_part(tw, twlen, line, 3, &from, &to);
				cp_part(tw, twlen, line, 3, &from, &to);
				int len = to - from, n = val - run;
				if (n + 6 + len * 2 > cap - o)
					return -2;
				cp_copy(dst + o, src + run, n);
				o += n;
				run = pos;
				u32 c = (u32)(-(len + 1));
				for (int j = 0; j < 4; j++)
					dst[o++] = (u8)((c >> (j * 8)) & 255);
				for (int j = 0; j < len; j++) {
					dst[o++] = tw[from + j];
					dst[o++] = 0;
				}
				dst[o++] = 0;
				dst[o++] = 0;
			}
		}
	}
	if (pos != size)
		return -1;
	if (size - run > cap - o)
		return -2;
	cp_copy(dst + o, src + run, size - run);
	*done = got;
	return o + size - run;
}