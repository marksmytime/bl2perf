/* ---- memory for screen-sized buffers at 720x408 (switch file "fbfix") ----
 * VitaGrafix's patch for this game makes rows of 720 pixels 768 pixels long (0x814AA12C, depth surface 0x8136C6EC), and the
 * graphics chip writes depth in tiles of 32 rows, so 416 rows. The size of the memory still comes from 0x814A9EBA(format,
 * width, height, mip) with 720 x 408. The depth buffer ran over whatever lay behind it: relics, shields (white sheets).
 * Here the size of a texture as large as the screen is the size really used. 960x544 needs no change (15 x 64, 17 x 32). */
#define FBFIX_OFFSET  0x004A9EBAu
#define FBFIX_SCREEN  0x24A94u      /* seg1: width, height */
static SceUID g_hook_fbfix = -1;
static tai_hook_ref_t g_ref_fbfix;
static SceUInt32 g_fbfix_calls, g_fbfix_before, g_fbfix_after;

static int hook_fbfix(int format, SceUInt32 w, SceUInt32 h, int mip) {
	const SceUInt32 *screen = (const SceUInt32 *)(g_seg1 + FBFIX_SCREEN);
	if (mip != 0 || w != screen[0] || h != screen[1])
		return TAI_CONTINUE(int, g_ref_fbfix, format, w, h, mip);
	int before = TAI_CONTINUE(int, g_ref_fbfix, format, w, h, mip);
	int after = TAI_CONTINUE(int, g_ref_fbfix, format, (w + 63u) & ~63u, (h + 31u) & ~31u, mip);
	if (after < before)
		after = before;
	g_fbfix_before = (SceUInt32)before;
	g_fbfix_after = (SceUInt32)after;
	if (g_fbfix_calls++ < 16) {
		log_line("fbfix: screen buffer, format", (SceUInt32)format);
		log_line("fbfix: bytes before", (SceUInt32)before);
		log_line("fbfix: bytes now", (SceUInt32)after);
	}
	return after;
}
static void fbfix_init(SceUID modid) {
	static const unsigned char sig[8] = { 0x2d, 0xe9, 0xf0, 0x41, 0x05, 0x1c, 0x1e, 0x1c };
	SceIoStat st;
	if (sceIoGetstat(OUT_DIR "/fbfix", &st) < 0 || !g_seg0 || !g_seg1)
		return;
	if (sceClibMemcmp(g_seg0 + FBFIX_OFFSET, sig, 8) != 0) {
		log_line("fbfix: OFF, code differs", *(const SceUInt32 *)(g_seg0 + FBFIX_OFFSET + 4));
		return;
	}
	g_hook_fbfix = taiHookFunctionOffset(&g_ref_fbfix, modid, 0, FBFIX_OFFSET, 1, hook_fbfix);
	log_line("fbfix: ON, hook", (SceUInt32)g_hook_fbfix);
	log_line("fbfix: screen width at start", *(const SceUInt32 *)(g_seg1 + FBFIX_SCREEN));
}
