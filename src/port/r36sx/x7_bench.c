/*
 * X7 Game (R36SX): a timed, headless benchmark mode for PCSX4ALL.
 *
 * RetroArch has X7_BENCH and x7-bench (X7Game docs/PERF-HARNESS.md); this
 * is the same for this standalone emulator, driven by the environment so
 * that a normal start is untouched:
 *
 *   X7_BENCH_FRAMES=N     on: time N emulated frames (vsyncs), then exit
 *   X7_BENCH_WARMUP=W     frames run before the clock starts (default 60):
 *                         the state load, the first block compiles
 *   X7_BENCH_STATE=FILE   a save state of this emulator, loaded at start
 *   X7_BENCH_PRESENT=1    draw every frame to the screen (no vsync wait);
 *                         default 0: the GPU still draws into VRAM, only
 *                         the copy to the framebuffer is left out
 *   X7_BENCH_FRAMESKIP=n  default 0 (auto frameskip would hide speed-ups)
 *   X7_BENCH_AUDIO=1      keep the ALSA output (default: the null driver;
 *                         the SPU itself still runs)
 *   X7_BENCH_REALTIME=1   keep pcsx4all.cfg's frame limit and frame skip
 *                         (with X7_BENCH_AUDIO=1: a game as played)
 *   X7_BENCH_PROFILE=FILE sample the program counter (and $ra) at
 *                         X7_BENCH_PROFILE_HZ (default 1000) during the
 *                         timed frames and write them to FILE
 *   X7_BENCH_INPUT=SCRIPT buttons to press, by frame (see below); default
 *                         none: the pad reads as nothing pressed
 *   X7_BENCH_INPUT_FILE=F the same script read from a file
 *   X7_BENCH_SHOTS=F,F,.. write the picture shown at these frames (the first
 *   X7_BENCH_SHOT_EVERY=N drawn frame from there) to X7_BENCH_SHOT_DIR as
 *                         shot-FFFFFF.ppm; or every N frames
 *   X7_BENCH_RAM_DUMP=F   write PS1 RAM (2 MB) to F at the end
 *   X7_BENCH_STATE_SAVE=F save a state of this emulator to F at the end
 *                         (a scene for X7_BENCH_STATE)
 *   X7_BENCH_MENU_AT=F    at frame F, change GPU settings the way the
 *   X7_BENCH_MENU_SET=..  emulator's menu does, and go on with the game:
 *                         half480=0|1 and halfwidth=0|1, comma-separated
 *
 * The input script: items separated by commas, spaces or new lines, '#' to
 * the end of a line is a comment. Each item is FRAMES:KEYS[:LEN]:
 *
 *   600:start          START held for 6 frames from frame 600
 *   600:start:2        ... for 2 frames
 *   900-1500:right     RIGHT held from frame 900 up to 1500
 *   2000/60:cross:4    from 2000 on, CROSS for 4 frames every 60 frames
 *   2000-4000/60:cross:4   the same, up to frame 4000
 *
 * KEYS: one or more of start select cross circle square triangle up down
 * left right l1 r1 l2 r2 l3 r3, joined with '+'. Frames count emulated
 * vsyncs from the start (from the state load with X7_BENCH_STATE), the
 * same frame numbers as X7_BENCH_HASH_EVERY and X7_BENCH_SEG, so a script
 * plays the same way every run and the hashes still compare.
 *
 * No frame limit, no input unless scripted, no settings
 * or memory cards written at the end: the process leaves with _exit()
 * after one line on stderr:
 *
 *   [X7 bench] frames=F seconds=S cpu=C drawn=D ram=XXXXXXXX vram=XXXXXXXX
 *
 * seconds/cpu cover the timed frames only. ram/vram are FNV-1a hashes of
 * PS1 RAM and VRAM at the end: the same state and frame count give the same
 * hashes run after run, so an optimisation that changes what the emulator
 * computes shows up there.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <ucontext.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

#include "psxcommon.h"
#include "psxmem.h"
#include "misc.h"
#include "plugins.h"
#include "gpu/gpulib/gpu.h"
#include "x7_bench.h"
#include "x7_hw.h"
#ifdef GPU_UNAI
#include "gpu/gpu_unai/gpu.h"
#endif
#include "plugin_lib/plugin_lib.h"

int x7_bench_on = 0;
int x7_bench_present = 0;
int x7_bench_audio = 0;
static int bench_realtime = 0;	/* X7_BENCH_REALTIME=1: the frame limit and
				 * frame skip of pcsx4all.cfg, as in a game */

static long bench_frames, bench_warmup = 60;
static long bench_load_at = 1, load_wait;	/* X7_BENCH_LOAD_AT */
static long menu_at;			/* X7_BENCH_MENU_AT */
static const char *menu_set;		/* X7_BENCH_MENU_SET */
static long hash_every;			/* X7_BENCH_HASH_EVERY */
static long seg_every;			/* X7_BENCH_SEG */

/* the input script */
struct in_item {
	long from, to;		/* frames [from, to) */
	long period, len;	/* period 0: held all of [from, to) */
	uint16_t keys;		/* pad bits, 1 = pressed */
};
#define MAX_INPUT 1024
static struct in_item input[MAX_INPUT];
static int n_input;

/* screenshots */
#define MAX_SHOTS 64
static long shots[MAX_SHOTS];
static int n_shots, next_shot;
static long shot_every, shot_last = -1;
static const char *shot_dir;
static struct timespec seg_t0;
static long seg_drawn0;
static int bench_frameskip = 0;
static const char *bench_state;
static long frame_no;		/* vsyncs since the CPU started */
static long drawn;		/* frames drawn during the timed part */
static struct timespec t0_wall, t0_cpu;
static int timing;

static void start_clock(void);

/* --------------------------------------------------------------- counters */

/*
 * The MIPS 74K counters over the timed frames only (start-up, the state
 * load and the warm-up left out). The same event numbers as X7 Game's
 * x7-perfstat (PERF_TYPE_RAW, event | 0x80 for an odd-only counter). The 74K
 * has 4 counters, 2 even and 2 odd: the default set fits without
 * multiplexing (cycles and instructions run on either kind). Other events
 * by X7_BENCH_EVENTS=name,name,...; more than fit are multiplexed and
 * scaled by time_enabled / time_running. Read every frame, so a 32-bit
 * counter cannot wrap unseen.
 */
#define MAX_EV 8
static const struct {
	const char *name;
	uint32_t type;
	uint64_t config;
} ev_table[] = {
	{ "cycles",        PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES },
	{ "instructions",  PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
	{ "branches",      PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS },
	{ "branch_misses", PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES },
	{ "l1i_access",    PERF_TYPE_RAW, 0x06 },
	{ "l1i_miss",      PERF_TYPE_RAW, 0x86 },
	{ "l1d_access",    PERF_TYPE_RAW, 0x97 },
	{ "l1d_miss",      PERF_TYPE_RAW, 0x98 },
	/* the kernel's generic TLB events, mapped to whatever the 74K has */
	{ "dtlb_miss",     PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_DTLB |
	  (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16) },
	{ "itlb_miss",     PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_ITLB |
	  (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16) },
	/* cycles in the kernel only (exception level included): with next to
	 * no system calls, mostly the software TLB refills */
	{ "cycles_k",      PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES },
	/* kernel software events: unaligned accesses the kernel emulated,
	 * emulated instructions, page faults */
	{ "align_faults",  PERF_TYPE_SOFTWARE, PERF_COUNT_SW_ALIGNMENT_FAULTS },
	{ "emu_faults",    PERF_TYPE_SOFTWARE, PERF_COUNT_SW_EMULATION_FAULTS },
	{ "page_faults",   PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS },
};
/* any other raw event as rNN (hex, | 0x80 for an odd counter): its name is
 * kept here */
static char ev_raw_name[MAX_EV][8];
static int ev_fd[MAX_EV], ev_idx[MAX_EV], ev_n;
static uint64_t ev_val[MAX_EV][3];	/* value, enabled, running at start */

static void ev_open(void)
{
	const char *list = getenv("X7_BENCH_EVENTS");
	char buf[256], *tok, *save;
	size_t i;

	/* the kernel gives each event the highest free counter it may use:
	 * the odd-only ones first, or cycles/instructions take the odd
	 * counters and the cache events have to be multiplexed */
	if (!list || !*list)
		list = "l1d_miss,l1i_miss,cycles,instructions";
	if (!strcmp(list, "none"))
		return;
	snprintf(buf, sizeof(buf), "%s", list);
	for (tok = strtok_r(buf, ",", &save); tok && ev_n < MAX_EV;
	     tok = strtok_r(NULL, ",", &save)) {
		struct perf_event_attr a;
		int fd;

		memset(&a, 0, sizeof(a));
		a.size = sizeof(a);
		ev_raw_name[ev_n][0] = 0;
		if (tok[0] == 'r' && tok[1] && strlen(tok) < sizeof(ev_raw_name[0]) &&
		    strspn(tok + 1, "0123456789abcdefABCDEF") == strlen(tok + 1)) {
			i = (size_t)-1;
			a.type = PERF_TYPE_RAW;
			a.config = strtoul(tok + 1, NULL, 16);
			strcpy(ev_raw_name[ev_n], tok);
		} else {
			for (i = 0; i < sizeof(ev_table) / sizeof(ev_table[0]); i++)
				if (!strcmp(ev_table[i].name, tok))
					break;
			if (i == sizeof(ev_table) / sizeof(ev_table[0])) {
				fprintf(stderr, "[X7 bench] unknown event %s\n", tok);
				continue;
			}
			a.type = ev_table[i].type;
			a.config = ev_table[i].config;
		}
		a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED |
				PERF_FORMAT_TOTAL_TIME_RUNNING;
		if (!ev_raw_name[ev_n][0] && !strcmp(ev_table[i].name, "cycles_k"))
			a.exclude_user = 1;
		a.exclude_kernel = 0;
		a.exclude_hv = 1;
		fd = (int)syscall(__NR_perf_event_open, &a, 0, -1, -1, 0);
		if (fd < 0) {
			fprintf(stderr, "[X7 bench] event %s: %s\n", tok, strerror(errno));
			continue;
		}
		ev_fd[ev_n] = fd;
		ev_idx[ev_n] = (int)i;
		ev_n++;
	}
}

static const char *ev_name(int k)
{
	return ev_raw_name[k][0] ? ev_raw_name[k] : ev_table[ev_idx[k]].name;
}

static void ev_read(int k, uint64_t v[3])
{
	if (read(ev_fd[k], v, 3 * sizeof(uint64_t)) != 3 * sizeof(uint64_t))
		v[0] = v[1] = v[2] = 0;
}

static void ev_start(void)
{
	int k;

	for (k = 0; k < ev_n; k++)
		ev_read(k, ev_val[k]);
}

/* every frame: the read makes the kernel fold the hardware count in */
static void ev_poll(void)
{
	uint64_t v[3];
	int k;

	for (k = 0; k < ev_n; k++)
		ev_read(k, v);
}

static void ev_print(void)
{
	int k;

	for (k = 0; k < ev_n; k++) {
		uint64_t v[3];
		double val, en, run;

		ev_read(k, v);
		val = (double)(v[0] - ev_val[k][0]);
		en = (double)(v[1] - ev_val[k][1]);
		run = (double)(v[2] - ev_val[k][2]);
		if (run > 0 && run < en)
			val = val * en / run;
		fprintf(stderr, " %s=%.0f", ev_name(k), val);
		if (run < en)	/* multiplexed: an estimate */
			fprintf(stderr, " %s_running=%.3f", ev_name(k),
				en > 0 ? run / en : 0.0);
	}
}

/* ---------------------------------------------------------------- profile */

static const char *prof_path;
static long prof_hz = 1000;
static uint32_t *prof_buf;	/* pc, ra pairs */
static volatile uint32_t prof_n;
static uint32_t prof_cap;
static timer_t prof_timer;
static int prof_running;

static void prof_handler(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = (ucontext_t *)ctx;
	uint32_t n = prof_n;

	(void)sig;
	(void)si;
	if (n < prof_cap) {
		prof_buf[2 * n] = (uint32_t)uc->uc_mcontext.pc;
		prof_buf[2 * n + 1] = (uint32_t)uc->uc_mcontext.gregs[31];
		prof_n = n + 1;
	}
}

static void prof_start(void)
{
	struct sigaction sa;
	struct sigevent sev;
	struct itimerspec its;

	if (!prof_path)
		return;
	prof_cap = (uint32_t)(prof_hz * 600);	/* ten minutes of samples */
	prof_buf = malloc((size_t)prof_cap * 8);
	if (!prof_buf) {
		fprintf(stderr, "[X7 bench] no memory for the profile\n");
		return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = prof_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGPROF, &sa, NULL);

	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_SIGNAL;
	sev.sigev_signo = SIGPROF;
	if (timer_create(CLOCK_MONOTONIC, &sev, &prof_timer) < 0) {
		perror("[X7 bench] timer_create");
		return;
	}
	its.it_interval.tv_sec = 0;
	its.it_interval.tv_nsec = 1000000000L / prof_hz;
	its.it_value = its.it_interval;
	timer_settime(prof_timer, 0, &its, NULL);
	prof_running = 1;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* "P pc count" for every sampled pc, then "C pc ra count" for every
 * (pc, $ra) pair: text, small enough to come back over the serial shell */
static void prof_halt(void)
{
	if (prof_running == 1) {
		timer_delete(prof_timer);
		prof_running = 2;	/* stopped, samples not written yet */
	}
}

static void prof_write(void)
{
	FILE *f;
	uint64_t *k;
	uint32_t i, j;

	prof_halt();
	if (prof_running != 2)
		return;
	prof_running = 0;
	f = fopen(prof_path, "w");
	if (!f) {
		perror("[X7 bench] profile");
		return;
	}
	fprintf(f, "# x7 bench profile hz=%ld samples=%u\n", prof_hz, prof_n);
	k = malloc((size_t)prof_n * sizeof(*k) + 8);
	if (!k) {
		fclose(f);
		return;
	}
	for (i = 0; i < prof_n; i++)
		k[i] = prof_buf[2 * i];
	qsort(k, prof_n, sizeof(*k), cmp_u64);
	for (i = 0; i < prof_n; i = j) {
		for (j = i; j < prof_n && k[j] == k[i]; j++)
			;
		fprintf(f, "P %08x %u\n", (uint32_t)k[i], j - i);
	}
	for (i = 0; i < prof_n; i++)
		k[i] = ((uint64_t)prof_buf[2 * i] << 32) | prof_buf[2 * i + 1];
	qsort(k, prof_n, sizeof(*k), cmp_u64);
	for (i = 0; i < prof_n; i = j) {
		for (j = i; j < prof_n && k[j] == k[i]; j++)
			;
		fprintf(f, "C %08x %08x %u\n", (uint32_t)(k[i] >> 32),
			(uint32_t)k[i], j - i);
	}
	free(k);
	fclose(f);
}

/* ------------------------------------------------------------------ runs */

static long env_long(const char *name, long def, long lo, long hi)
{
	const char *v = getenv(name);
	char *end;
	long n;

	if (!v || !*v)
		return def;
	n = strtol(v, &end, 10);
	if (*end || n < lo || n > hi) {
		fprintf(stderr, "[X7 bench] bad %s=%s (%ld..%ld)\n", name, v, lo, hi);
		_exit(2);
	}
	return n;
}

static const struct { const char *name; int bit; } key_names[] = {
	/* the PS1 pad's bits (port.c's DKEY_*) */
	{ "select", 0 }, { "l3", 1 }, { "r3", 2 }, { "start", 3 },
	{ "up", 4 }, { "right", 5 }, { "down", 6 }, { "left", 7 },
	{ "l2", 8 }, { "r2", 9 }, { "l1", 10 }, { "r1", 11 },
	{ "triangle", 12 }, { "circle", 13 }, { "cross", 14 }, { "square", 15 },
};

static void input_fail(const char *what, const char *item)
{
	fprintf(stderr, "[X7 bench] bad input script (%s): %s\n", what, item);
	_exit(2);
}

static void input_item(char *it)
{
	struct in_item in = { 0, 0, 0, 6, 0 };
	char *range = it, *keys, *len, *end, *k;
	long f;

	keys = strchr(it, ':');
	if (!keys)
		input_fail("no ':'", it);
	*keys++ = '\0';
	len = strchr(keys, ':');
	if (len) {
		*len++ = '\0';
		in.len = strtol(len, &end, 10);
		if (*end || in.len < 1)
			input_fail("length", len);
	}
	f = strtol(range, &end, 10);
	if (end == range || f < 0)
		input_fail("frame", range);
	in.from = f;
	in.to = -1;
	if (*end == '-') {
		range = end + 1;
		in.to = strtol(range, &end, 10);
		if (end == range || in.to <= in.from)
			input_fail("range", range);
	}
	if (*end == '/') {
		range = end + 1;
		in.period = strtol(range, &end, 10);
		if (end == range || in.period < 1)
			input_fail("period", range);
		if (in.to < 0)
			in.to = 0x7fffffffL;
	} else if (in.to < 0) {
		in.to = in.from + in.len;	/* one press */
	}
	if (*end)
		input_fail("frames", range);
	for (k = strtok(keys, "+"); k; k = strtok(NULL, "+")) {
		size_t i;

		for (i = 0; i < sizeof(key_names) / sizeof(key_names[0]); i++)
			if (!strcmp(k, key_names[i].name))
				break;
		if (i == sizeof(key_names) / sizeof(key_names[0]))
			input_fail("key", k);
		in.keys |= 1u << key_names[i].bit;
	}
	if (n_input == MAX_INPUT)
		input_fail("too many items", it);
	input[n_input++] = in;
}

static void input_parse(char *text)
{
	char *line, *save_line, *it, *save_it;

	for (line = strtok_r(text, "\n", &save_line); line;
	     line = strtok_r(NULL, "\n", &save_line)) {
		char *hash = strchr(line, '#');

		if (hash)
			*hash = '\0';
		for (it = strtok_r(line, ", \t\r", &save_it); it;
		     it = strtok_r(NULL, ", \t\r", &save_it))
			input_item(it);
	}
}

static void input_init(void)
{
	const char *v = getenv("X7_BENCH_INPUT");
	char *text = NULL;

	if (v && *v) {
		text = strdup(v);
	} else if ((v = getenv("X7_BENCH_INPUT_FILE")) && *v) {
		FILE *f = fopen(v, "r");
		long n;

		if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) < 0 ||
		    fseek(f, 0, SEEK_SET) || !(text = calloc(1, n + 1)) ||
		    fread(text, 1, n, f) != (size_t)n) {
			fprintf(stderr, "[X7 bench] cannot read %s\n", v);
			_exit(2);
		}
		fclose(f);
	}
	if (text) {
		input_parse(text);
		free(text);
	}
}

/* the pad for this frame: the PS1's active-low bits */
uint16_t x7_bench_pad(void)
{
	uint16_t keys = 0;
	int i;

	if (bench_state)	/* the state is not loaded yet */
		return 0xFFFF;
	for (i = 0; i < n_input; i++) {
		const struct in_item *in = &input[i];

		if (frame_no < in->from || frame_no >= in->to)
			continue;
		if (in->period && (frame_no - in->from) % in->period >= in->len)
			continue;
		keys |= in->keys;
	}
	return (uint16_t)~keys;
}

static void shots_init(void)
{
	const char *v = getenv("X7_BENCH_SHOTS");

	shot_dir = getenv("X7_BENCH_SHOT_DIR");
	if (!shot_dir || !*shot_dir)
		shot_dir = ".";
	shot_every = env_long("X7_BENCH_SHOT_EVERY", 0, 0, 1000000);
	while (v && *v && n_shots < MAX_SHOTS) {
		char *end;
		long f = strtol(v, &end, 10);

		if (end == v || f < 0 || (*end && *end != ','))
			input_fail("X7_BENCH_SHOTS", v);
		shots[n_shots++] = f;
		v = *end ? end + 1 : end;
	}
}

/* Called for each drawn frame: a file name when this one is to be kept */
int x7_bench_shot_due(char *path, size_t size)
{
	long f = -1;

	if (bench_state)
		return 0;
	while (next_shot < n_shots && shots[next_shot] <= frame_no)
		f = shots[next_shot++];
	if (f < 0 && shot_every &&
	    (shot_last < 0 || frame_no / shot_every != shot_last / shot_every) &&
	    frame_no >= shot_every)
		f = frame_no;
	if (f < 0)
		return 0;
	shot_last = frame_no;
	snprintf(path, size, "%s/shot-%06ld.ppm", shot_dir, frame_no);
	return 1;
}

void x7_bench_init(void)
{
	const char *v;

	bench_frames = env_long("X7_BENCH_FRAMES", 0, 0, 1000000);
	if (!bench_frames)
		return;
	x7_bench_on = 1;
	bench_warmup = env_long("X7_BENCH_WARMUP", 60, 0, 1000000);
	bench_load_at = env_long("X7_BENCH_LOAD_AT", 1, 1, 100000);
	hash_every = env_long("X7_BENCH_HASH_EVERY", 0, 0, 1000000);
	seg_every = env_long("X7_BENCH_SEG", 0, 0, 1000000);
	bench_frameskip = (int)env_long("X7_BENCH_FRAMESKIP", 0, -1, 3);
	x7_bench_present = (int)env_long("X7_BENCH_PRESENT", 0, 0, 1);
	x7_bench_audio = (int)env_long("X7_BENCH_AUDIO", 0, 0, 1);
	bench_realtime = (int)env_long("X7_BENCH_REALTIME", 0, 0, 1);
	prof_hz = env_long("X7_BENCH_PROFILE_HZ", 1000, 10, 20000);
	v = getenv("X7_BENCH_STATE");
	bench_state = (v && *v) ? v : NULL;
	menu_at = env_long("X7_BENCH_MENU_AT", 0, 0, 1000000);
	v = getenv("X7_BENCH_MENU_SET");
	menu_set = (v && *v) ? v : NULL;
	v = getenv("X7_BENCH_PROFILE");
	prof_path = (v && *v) ? v : NULL;
	input_init();
	shots_init();
	ev_open();
}

void x7_bench_config(void)
{
	if (!x7_bench_on)
		return;
	if (!bench_realtime) {
		Config.FrameLimit = 0;
		Config.FrameSkip = bench_frameskip;
	}
	Config.ShowFps = 0;
}

void x7_bench_start(void)
{
	if (!x7_bench_on)
		return;
	fprintf(stderr, "[X7 bench] warmup=%ld frames=%ld frameskip=%d present=%d audio=%d realtime=%d limit=%d\n",
		bench_warmup, bench_frames, Config.FrameSkip, x7_bench_present,
		x7_bench_audio, bench_realtime, (int)Config.FrameLimit);
	if (bench_warmup == 0 && !bench_state)
		start_clock();
}

/* The state is loaded at the first vsync, from inside the frame loop,
 * where the in-game menu loads one (LoadState() before the CPU has started
 * left the game hanging); the warm-up counts from there. */
static int load_state_now(void)
{
	const char *s = bench_state;

	bench_state = NULL;
	if (LoadState(s) < 0) {
		fprintf(stderr, "[X7 bench] cannot load the state %s\n", s);
		if (x7_bench_present)
			x7_video_restore();
		_exit(1);
	}
	fprintf(stderr, "[X7 bench] state %s loaded\n", s);
	frame_no = 0;
	if (bench_warmup == 0)
		start_clock();
	return 1;
}

static uint32_t fnv1a(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ *b++) * 16777619u;
	return h;
}

static void start_clock(void)
{
	timing = 1;
	drawn = 0;
	prof_start();
	ev_start();
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t0_cpu);
	clock_gettime(CLOCK_MONOTONIC, &t0_wall);
	seg_t0 = t0_wall;
	seg_drawn0 = 0;
}

static double ts_diff(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) + (b->tv_nsec - a->tv_nsec) * 1e-9;
}

extern void x7_tex4_report(void);	/* gpu_unai/gpulib_if.cpp */

/* X7_BENCH_RAM_DUMP=FILE: PS1 RAM at the end, for tests that leave their
 * results in memory (tools/lrbench/cputest) */
static void ram_dump(void)
{
	const char *path = getenv("X7_BENCH_RAM_DUMP");
	FILE *f;

	if (!path || !*path)
		return;
	f = fopen(path, "wb");
	if (!f || fwrite(psxM, 1, 0x200000, f) != 0x200000)
		fprintf(stderr, "[X7 bench] cannot write %s\n", path);
	if (f)
		fclose(f);
}

extern void __gcov_dump(void) __attribute__((weak));

/* X7_BENCH_STATE_SAVE=FILE: a save state at the end, the way the in-game
 * menu saves one; X7_BENCH_STATE loads it back */
static void bench_state_save(void)
{
	const char *path = getenv("X7_BENCH_STATE_SAVE");

	if (!path || !*path)
		return;
	if (SaveState(path) < 0)
		fprintf(stderr, "[X7 bench] cannot save a state to %s\n", path);
	else
		fprintf(stderr, "[X7 bench] state saved to %s\n", path);
}

#ifdef X7_GTE_SELFTEST
extern unsigned long long x7_gte_stats[6];	/* gte.c */
#endif

static void bench_finish(void)
{
#ifdef X7_GTE_SELFTEST
	fprintf(stderr, "[X7 gte] without a flag: RTPS %llu of %llu, RTPT %llu of %llu, MVMVA %llu of %llu; all the same as the original\n",
		x7_gte_stats[1], x7_gte_stats[0], x7_gte_stats[3], x7_gte_stats[2], x7_gte_stats[5], x7_gte_stats[4]);
	{
		FILE *sf = fopen("/tmp/x7-gte-stats.txt", "a");
		if (sf) {
			fprintf(sf, "%llu %llu %llu %llu %llu %llu\n", x7_gte_stats[0], x7_gte_stats[1], x7_gte_stats[2], x7_gte_stats[3], x7_gte_stats[4], x7_gte_stats[5]);
			fclose(sf);
		}
	}
#endif
	struct timespec t1_wall, t1_cpu;
	uint32_t hram, hvram;

	clock_gettime(CLOCK_MONOTONIC, &t1_wall);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t1_cpu);
	prof_halt();	/* no samples of what follows */
	hram = fnv1a(psxM, 0x200000);
	hvram = fnv1a(gpu.vram, 1024 * 512 * 2);
	fprintf(stderr, "[X7 bench] frames=%ld seconds=%.6f cpu=%.6f drawn=%ld ram=%08x vram=%08x",
		bench_frames, ts_diff(&t0_wall, &t1_wall), ts_diff(&t0_cpu, &t1_cpu),
		drawn, hram, hvram);
	ev_print();
	fputc('\n', stderr);
	prof_write();
	ram_dump();
	bench_state_save();
	x7_tex4_report();
	if (prof_path)
		fprintf(stderr, "[X7 bench] profile: %u samples in %s\n", prof_n, prof_path);
	fflush(stderr);
	fflush(stdout);
	if (x7_bench_present)
		x7_video_restore();
	/* a profile-gathering build (-fprofile-generate): write the profile,
	 * which _exit() would skip; a weak symbol, NULL in other builds */
	if (__gcov_dump)
		__gcov_dump();
	_exit(0);
}

/* X7_BENCH_HASH_EVERY=N: hashes of the machine's parts every N frames from
 * the state load on, to find where two runs part ways */

#ifdef SPU_PCSXREARMED
extern uint32_t x7_spu_hash(void);
#else
static uint32_t x7_spu_hash(void) { return 0; }
#endif

static void hash_checkpoint(void)
{
	fprintf(stderr, "[X7 hash] f=%ld cyc=%u pc=%08x regs=%08x ram=%08x vram=%08x spu=%08x scr=%08x hw=%08x\n",
		frame_no, psxRegs.cycle, psxRegs.pc,
		fnv1a(&psxRegs, offsetof(psxRegisters, psxM)),
		fnv1a(psxM, 0x200000), fnv1a(gpu.vram, 1024 * 512 * 2),
		x7_spu_hash(), fnv1a(psxH, 0x400), fnv1a(psxH + 0x1000, 0x2000));
}

/* X7_BENCH_MENU_AT: the settings change as in the emulator's menu (its
 * *_alter() functions write gpu_unai_config_ext), then pl_resume() as
 * port.c calls it when the menu closes */
static void menu_change(void)
{
#ifdef GPU_UNAI
	const char *p = menu_set;

	while (p && *p) {
		if (!strncmp(p, "half480=", 8))
			gpu_unai_config_ext.half480 = p[8] != '0';
		else if (!strncmp(p, "halfwidth=", 10))
			gpu_unai_config_ext.pixel_skip = p[10] != '0';
		p = strchr(p, ',');
		if (p)
			p++;
	}
#endif
	pl_resume();
	fprintf(stderr, "[X7 bench] settings changed at frame %ld: %s\n",
		frame_no, menu_set ? menu_set : "");
}

/* frame_no == bench_warmup: W frames are done, the next N are timed */
void x7_bench_frame(void)
{
	if (!x7_bench_on)
		return;
	if (bench_state && ++load_wait >= bench_load_at && load_state_now())
		return;
	if (bench_state)
		return;
	frame_no++;
	if (menu_at && frame_no == menu_at)
		menu_change();
	if (hash_every && frame_no % hash_every == 0)
		hash_checkpoint();
	if (!timing && frame_no >= bench_warmup) {
		start_clock();
		return;
	}
	if (timing)
		ev_poll();
	/* X7_BENCH_SEG=N: the time of every N timed frames, to find a game's
	 * slowest stretch rather than only its average */
	if (timing && seg_every && (frame_no - bench_warmup) % seg_every == 0) {
		struct timespec t;

		clock_gettime(CLOCK_MONOTONIC, &t);
		fprintf(stderr, "[X7 seg] f=%ld s=%.6f drawn=%ld\n",
			frame_no - bench_warmup, ts_diff(&seg_t0, &t), drawn - seg_drawn0);
		seg_t0 = t;
		seg_drawn0 = drawn;
	}
	if (timing && frame_no >= bench_warmup + bench_frames)
		bench_finish();
}

void x7_bench_drawn(void)
{
	drawn++;
}
