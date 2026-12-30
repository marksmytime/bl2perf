/*
 * Forget the world when the game clears it away (2026-12-27, always on).
 *
 * "Save and quit" crashed (sess153-159): the game deletes the old level and the player, loads the main menu, and our hooks
 * went on using g_player_pawn (comp_tick_wrapper, sess159) and g_cuc_level (hook_cuc_front, sess158), kept from the last
 * frame of play. The menu needs so little memory that the game gives the old memory back, and reading it is a fault.
 *
 * Objects are only ever freed by the garbage collection, CollectGarbage 0x81008878 (12 callers, LoadMap three times), or in
 * steps after it. So everything here that points to an object, or knows one by its address, is dropped right before and
 * right after it. The next world tick finds the player and the levels again.
 */
#define COLLECT_OFFSET 0x00008878u
static const unsigned char collect_sig[16] = {
	0x2D,0xE9,0xF0,0x4F,0x99,0xB0,0x00,0x23,0x07,0x93,0x05,0x26,0xCD,0xE9,0x17,0x62,
};
static tai_hook_ref_t g_ref_collect;
static SceUInt32 g_forgot, g_forgot_player, g_forgot_level;

static void forget_world(void) {
	g_forgot_player += g_player_pawn != NULL;
	g_forgot_level += g_cuc_level != NULL;
	g_player_pawn = NULL;
	g_cuc_level = NULL;
	g_cuc_idx = -1;
	g_cf_qn = g_cf_scan = 0;
	g_lr_pk_cls = NULL;
	sceClibMemset(g_cuc_rest, 0, sizeof(g_cuc_rest));
	sceClibMemset(g_slots, 0, sizeof(g_slots));
	sceClibMemset(g_cuc_cache, 0, sizeof(g_cuc_cache));
	sceClibMemset(g_cf_rest, 0, sizeof(g_cf_rest));
	sceClibMemset(g_rs_slots, 0, sizeof(g_rs_slots));
	if (TESTS)
		sceClibMemset(g_wr_actor, 0, sizeof(g_wr_actor));
	if (TESTS)
		sceClibMemset(g_as_list, 0, sizeof(g_as_list));
	sceClibMemset(g_lr, 0, sizeof(g_lr));
	sceClibMemset(g_mv, 0, sizeof(g_mv));
}

static void hook_collect(int keep_flags, int full, int c, int d) {
	g_forgot++;
	forget_world();
	TAI_CONTINUE(void, g_ref_collect, keep_flags, full, c, d);
	forget_world();
}

static void forget_init(SceUID modid) {
	if (sceClibMemcmp(g_seg0 + COLLECT_OFFSET, collect_sig, sizeof(collect_sig)) == 0)
		g_hook_collect = taiHookFunctionOffset(&g_ref_collect, modid, 0, COLLECT_OFFSET, 1, hook_collect);
	log_line("forget: hook CollectGarbage", (SceUInt32)g_hook_collect);
}

static void forget_log(void) {
	log_line("forget: garbage collections", g_forgot);
	log_line("forget: of those with a player known", g_forgot_player);
	log_line("forget: of those inside a level's pass", g_forgot_level);
}
