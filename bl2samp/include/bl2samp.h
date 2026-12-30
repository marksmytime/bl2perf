#ifndef BL2SAMP_H
#define BL2SAMP_H

/* Shared between the bl2samp kernel plugin and its user-mode callers. */

#define BL2SAMP_THUMB  0x1u   /* pc is in Thumb state */
#define BL2SAMP_WAIT   0x2u   /* thread was not running; bits 8+ hold its status */

#define BL2SAMP_ERR_BUSY  ((int)0x80B20001)
#define BL2SAMP_ERR_ARG   ((int)0x80B20002)
#define BL2SAMP_ERR_SELF  ((int)0x80B20003)

#define BL2SAMP_STACK  6      /* return-address candidates per sample */

typedef struct {
	unsigned int t_us;    /* low 32 bits of system time */
	unsigned int pc;
	unsigned int lr;
	unsigned int flags;
	/* Words found on the thread's stack that look like Thumb return addresses into
	 * the game code range (odd, inside [code_base, code_base + code_size)), nearest
	 * first, zero-filled. A heuristic: stale stack contents produce false positives. */
	unsigned int stack[BL2SAMP_STACK];
} Bl2SampSample;

/* Deep samples (2026-12-25): bl2samp_start with hz | BL2SAMP_DEEP; code_base then points to a Bl2SampRanges and
 * code_size is its size. bl2samp_read then fills Bl2SampDeep records. A kernel plugin that does not know this
 * answers BL2SAMP_ERR_ARG (the rate is out of its range), so old and new parts cannot be mixed up. */
#define BL2SAMP_DEEP        0x10000
#define BL2SAMP_DEEP_STACK  42

typedef struct {
	unsigned int lo[2], hi[2];      /* code ranges; hi 0 = unused */
} Bl2SampRanges;

typedef struct {
	unsigned int t_us, pc, lr, flags;
	unsigned int sp;
	unsigned int n;                 /* return addresses found, may be more than are kept */
	/* words of the stack that lie in a code range and follow a BL/BLX, nearest first (stale ones are possible) */
	unsigned int stack[BL2SAMP_DEEP_STACK];
} Bl2SampDeep;

typedef struct {
	unsigned int samples;
	unsigned int waits;
	unsigned int dropped;
	unsigned int suspend_fail;
	unsigned int read_fail;
	unsigned int resume_fail;
	unsigned int target_gone;
	unsigned int running;
	unsigned int found_suspended;  /* target was already debug-suspended at a tick */
	unsigned int recovered;        /* resume needed the ChangeThreadSuspendStatus fallback */
	unsigned int stack_fail;       /* user stack could not be read */
} Bl2SampStats;

int bl2samp_start(int user_tid, int hz, unsigned int code_base, unsigned int code_size);
int bl2samp_stop(void);
int bl2samp_read(Bl2SampSample *buf, int max);
int bl2samp_stats(Bl2SampStats *stats);

#endif
