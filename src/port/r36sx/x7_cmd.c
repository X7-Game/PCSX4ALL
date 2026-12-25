/*
 * Command channel and status files for the X7 Game frontend.
 *
 * See x7_cmd.h for what this does. Only a FIFO on stdin is used: that is
 * what x7-launch opens for the game (read-write, so an empty pipe is "no
 * data", not end-of-file). A game started by hand has a terminal or
 * /dev/null there, and setting those non-blocking would change them for
 * the shell that started us; they are left completely alone, and a closed
 * stdin is not touched either, so the emulator never reads from a
 * descriptor that may have been reused for something else. The read waits
 * for poll() to report that data is there, so it cannot block.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "x7_atomic.h"
#include "x7_cmd.h"

/* a command is short; a longer line is junk and is dropped unread */
#define CMD_LINE_MAX 64
#define CMD_READ_MAX 128

/* how long a save or load may wait for a memory card write, in frames the
 * game runs (one poll is one frame; ~10 s at 60 Hz) */
#define STATE_BUSY_GRACE_FRAMES 600
/* how many can wait at once (the frontend sends one at a time) */
#define STATE_QUEUE_MAX 4

static int cmd_fd = -1;
static char cmd_line[CMD_LINE_MAX];
static int cmd_len;
static int cmd_discard;

void x7_cmd_init(void)
{
	struct stat st;

	/* a terminal or /dev/null is never a command channel */
	if (fstat(STDIN_FILENO, &st) < 0 || !S_ISFIFO(st.st_mode))
		return;
	cmd_fd = STDIN_FILENO;
	cmd_len = 0;
	cmd_discard = 0;
}

void x7_cmd_poll(const struct x7_cmd_ops *ops)
{
	struct pollfd pfd;
	char buf[CMD_READ_MAX];
	ssize_t n;

	if (cmd_fd < 0)
		return;

	pfd.fd = cmd_fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	/* no timeout: never wait, and read only what is already there */
	if (poll(&pfd, 1, 0) <= 0 ||
	    !(pfd.revents & (POLLIN | POLLHUP | POLLERR)))
		return;

	n = read(cmd_fd, buf, sizeof(buf));
	if (n > 0) {
		x7_cmd_feed(buf, (size_t)n, ops);
	} else if (n == 0) {
		/* the writer went away (also a closed pipe): nothing will
		 * ever come, so stop asking */
		cmd_fd = -1;
	} else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
		cmd_fd = -1;
	}
}

int x7_cmd_fd(void)
{
	return cmd_fd;
}

/* ------------------------------------------------------- line parsing */

static const char *skip_blank(const char *s)
{
	while (*s == ' ' || *s == '\t')
		s++;
	return s;
}

/* One decimal number and nothing else. */
static int parse_one(const char *s, long *v)
{
	char *end;

	s = skip_blank(s);
	if (*s < '0' || *s > '9')
		return -1;
	*v = strtol(s, &end, 10);
	if (end == s)
		return -1;
	if (*skip_blank(end))
		return -1;
	return 0;
}

/* Two decimal numbers and nothing else. */
static int parse_two(const char *s, long *a, long *b)
{
	char *end;

	s = skip_blank(s);
	if (*s < '0' || *s > '9')
		return -1;
	*a = strtol(s, &end, 10);
	if (end == s || (*end != ' ' && *end != '\t'))
		return -1;
	s = skip_blank(end);
	if (*s < '0' || *s > '9')
		return -1;
	*b = strtol(s, &end, 10);
	if (end == s)
		return -1;
	if (*skip_blank(end))
		return -1;
	return 0;
}

/* X7_OSD <volume|brightness|battery> <0..100> or <timer> <0..99>: strictly
 * one word and a number, so a garbled line never turns into a level. */
int x7_osd_parse(const char *s, int *kind, int *percent)
{
	int k, v = 0, digits = 0;

	s = skip_blank(s);
	if (strncmp(s, "timer", 5) == 0) {
		k = 3;
		s += 5;
	} else if (strncmp(s, "volume", 6) == 0) {
		k = 0;
		s += 6;
	} else if (strncmp(s, "brightness", 10) == 0) {
		k = 1;
		s += 10;
	} else if (strncmp(s, "battery", 7) == 0) {
		k = 2;
		s += 7;
	} else
		return -1;
	if (*s != ' ' && *s != '\t')
		return -1;
	s = skip_blank(s);
	if (*s < '0' || *s > '9')
		return -1;
	if (k == 3) {
		/* one or two digits, 0..99 */
		v = *s++ - '0';
		if (*s >= '0' && *s <= '9')
			v = v * 10 + (*s++ - '0');
		if (v > 99)
			return -1;
	} else {
		while (*s >= '0' && *s <= '9') {
			if (++digits > 3)
				return -1;
			v = v * 10 + (*s - '0');
			s++;
		}
		if (v > 100)
			return -1;
	}
	if (*skip_blank(s))
		return -1;
	*kind = k;
	*percent = v;
	return 0;
}

/* Returns the arguments when line starts with the whole command name, NULL
 * otherwise ("MENU_TOGGLE_X" is not "MENU_TOGGLE"). */
static const char *match_cmd(const char *line, const char *name)
{
	size_t n = strlen(name);

	if (strncmp(line, name, n) != 0)
		return NULL;
	if (line[n] != '\0' && line[n] != ' ' && line[n] != '\t')
		return NULL;
	return line + n;
}

/* 1 when the line ran a command */
static int run_line(char *line, const struct x7_cmd_ops *ops)
{
	const char *args;
	long a, b;
	size_t len;

	/* a terminal sends CR LF */
	len = strlen(line);
	while (len && line[len - 1] == '\r')
		line[--len] = '\0';

	if (!*line || !ops)
		return 0;

	if ((args = match_cmd(line, "SAVE_STATE_SLOT"))) {
		if (parse_one(args, &a) == 0 && a >= 0 &&
		    a <= X7_STATE_SLOT_MAX && ops->save_state) {
			ops->save_state((int)a);
			return 1;
		}
		return 0;
	}
	if ((args = match_cmd(line, "LOAD_STATE_SLOT"))) {
		if (parse_one(args, &a) == 0 && a >= 0 &&
		    a <= X7_STATE_SLOT_MAX && ops->load_state) {
			ops->load_state((int)a);
			return 1;
		}
		return 0;
	}
	if ((args = match_cmd(line, "MENU_TOGGLE"))) {
		if (!*skip_blank(args) && ops->menu_toggle) {
			ops->menu_toggle();
			return 1;
		}
		return 0;
	}
	if ((args = match_cmd(line, "CHEAT_SET"))) {
		/* the index range is the cheat list's business */
		if (parse_two(args, &a, &b) == 0 && a >= 0 && a <= 99999 &&
		    (b == 0 || b == 1) && ops->cheat_set) {
			ops->cheat_set((int)a, (int)b);
			return 1;
		}
		return 0;
	}
	if ((args = match_cmd(line, "RESET"))) {
		if (!*skip_blank(args) && ops->reset) {
			ops->reset();
			return 1;
		}
		return 0;
	}
	if ((args = match_cmd(line, "X7_OSD"))) {
		int kind, percent;

		if (x7_osd_parse(args, &kind, &percent) == 0 && ops->osd) {
			ops->osd(kind, percent);
			return 1;
		}
		return 0;
	}
	return 0;	/* anything else: not for us */
}

void x7_cmd_feed(const char *data, size_t len, const struct x7_cmd_ops *ops)
{
	size_t i;
	int ran = 0;

	for (i = 0; i < len; i++) {
		char c = data[i];

		if (c == '\n') {
			if (!cmd_discard) {
				cmd_line[cmd_len] = '\0';
				ran |= run_line(cmd_line, ops);
			}
			cmd_len = 0;
			cmd_discard = 0;
		} else if (c == '\0') {
			/* never part of a text line */
			cmd_discard = 1;
		} else if (!cmd_discard) {
			if (cmd_len >= (int)sizeof(cmd_line) - 1)
				cmd_discard = 1;	/* too long: drop */
			else
				cmd_line[cmd_len++] = c;
		}
	}
	/* one status write for a whole batch, not one per command */
	if (ran && ops->batch_end)
		ops->batch_end();
}

/* --------------------------------------------------- deferred save/load */

struct state_req {
	int slot;
	int load;
	unsigned int waited;	/* frames spent waiting for the card */
};

static struct state_req state_q[STATE_QUEUE_MAX];
static int state_qn;
/* the ops the queued requests run with, remembered by x7_cmd_queue_state():
 * the quit path runs the queue through them, and it has none of its own
 * (quit_now() sits above the port's state_ops in port.c) */
static const struct x7_cmd_state_ops *drain_ops;
/* State commands arrive as soon as the command FIFO opens, which is during
 * the BIOS boot. A LoadState() there leaves psxExecuteBios() waiting for
 * the shell PC forever, main() never writes x7-emu.info, and the game
 * never describes itself. Hold them until main has started the game, and
 * again while a Reset runs the BIOS (x7_cmd_hold_states()). */
static int game_started;

static void state_drop_first(void)
{
	if (state_qn > 1)
		memmove(&state_q[0], &state_q[1],
			(state_qn - 1) * sizeof(state_q[0]));
	state_qn--;
}

void x7_cmd_queue_state(int slot, int load,
			const struct x7_cmd_state_ops *ops)
{
	if (!ops || !ops->run)
		return;
	drain_ops = ops;

	/* nothing in the way: do it now, once the game is up. Before that
	 * a load inside a BIOS softCall hangs the boot. */
	if (game_started && state_qn == 0 &&
	    !(ops->busy && ops->busy(ops->arg))) {
		ops->run(slot, load, ops->arg);
		return;
	}

	if (state_qn >= STATE_QUEUE_MAX)
		return;	/* already backed up: drop */
	state_q[state_qn].slot = slot;
	state_q[state_qn].load = load;
	state_q[state_qn].waited = 0;
	state_qn++;
}

void x7_cmd_poll_states(const struct x7_cmd_state_ops *ops)
{
	struct state_req *r;

	/* held: this runs from pad_update(), which the BIOS calls too */
	if (!game_started || state_qn == 0 || !ops || !ops->run)
		return;

	if (ops->busy && ops->busy(ops->arg)) {
		r = &state_q[0];
		if (++r->waited < STATE_BUSY_GRACE_FRAMES)
			return;
		/* a card write does not take this long: give up on the
		 * request rather than run a save or load mid-write */
		printf("Dropping state %s for slot %d: memory card busy.\n",
		       r->load ? "load" : "save", r->slot);
		state_drop_first();
		return;
	}

	ops->run(state_q[0].slot, state_q[0].load, ops->arg);
	state_drop_first();
}

/* Runs every queued request now, without waiting for frames: for quitting,
 * where there are no next frames and a request held back for a memory card
 * write would be lost. One per pass, so it is bounded by what can be
 * queued; a card that is busy stops it (running a save or load mid-write
 * is what the queue exists to avoid, and a stuck write already had its
 * grace in x7_cmd_poll_states()). */
void x7_cmd_drain_states(void)
{
	if (!drain_ops || !drain_ops->run)
		return;
	/* quitting from inside the BIOS: there is no game yet to save, and a
	 * load would go nowhere */
	if (!game_started)
		state_qn = 0;
	while (state_qn &&
	       !(drain_ops->busy && drain_ops->busy(drain_ops->arg)))
		x7_cmd_poll_states(drain_ops);
}

/* main() calls this once its start is complete, and x7_reset_perform() once
 * its reset is: the next pad_update() runs the queue. Only a flag: Execute()
 * is not running here, and a LoadState() outside the frame loop leaves the
 * game hanging (rcntFreezeLoaded is consumed by the first vsync). */
void x7_cmd_game_started(void)
{
	game_started = 1;
}

int x7_cmd_game_up(void)
{
	return game_started;
}

/* A Reset runs the BIOS again inside psxReset(): queue until it is over. */
void x7_cmd_hold_states(void)
{
	game_started = 0;
}

/* Runs queued saves now. -1 when a required save did not land (a load
 * into the new game is dropped on purpose, a card still writing means
 * the save could not be done). The queue is empty either way. */
int x7_cmd_drain_saves(void)
{
	int failed = 0;

	/* no save was ever queued: nothing to do, not a failure */
	if (!drain_ops || !drain_ops->run || !state_qn)
		return 0;
	while (state_qn) {
		if (state_q[0].load) {
			/* a load into the game about to restart: dropped on purpose */
			state_drop_first();
			continue;
		}
		if (drain_ops->busy && drain_ops->busy(drain_ops->arg)) {
			failed = -1;	/* a card still writing: the save did not land */
			state_drop_first();
			continue;
		}
		if (drain_ops->run(state_q[0].slot, 0,
				   drain_ops->arg) != 0)
			failed = -1;
		state_drop_first();
	}
	return failed;
}

void x7_cmd_reset_states(void)
{
	state_qn = 0;
}

int x7_cmd_cheat_switchable(int state)
{
	return state == 0 || state == 1;
}

/* ------------------------------------------------------- status files */

/* "<dir>/<id>.%d.sav", '%' doubled.
 *
 * The frontend builds the slot's file name with printf(), so a '%' in a
 * directory or game id must survive the round trip. A newline would split
 * the line and cannot be represented at all: the caller then writes no
 * state line. */
int x7_cmd_state_pattern(char *out, size_t size, const char *dir,
			 const char *id)
{
	const char *parts[2];
	size_t o = 0;
	int k;

	if (!out || size == 0)
		return -1;
	parts[0] = dir ? dir : "";
	parts[1] = id ? id : "";

	for (k = 0; k < 2; k++) {
		const char *s = parts[k];

		for (; *s; s++) {
			if (*s == '\n')
				return -1;
			if (o + (*s == '%' ? 3 : 2) > size)
				return -1;
			if (*s == '%')
				out[o++] = '%';
			out[o++] = *s;
		}
		if (k == 0) {
			if (o + 2 > size)
				return -1;
			out[o++] = '/';
		}
	}
	/* ".%d.sav": the slot number is the frontend's to fill in */
	if (o + sizeof(".%d.sav") > size)
		return -1;
	memcpy(out + o, ".%d.sav", sizeof(".%d.sav"));
	return 0;
}

/* The fields of the last write, so a save/load result can be added later
 * without dropping the emu/state/cheats lines. */
static char info_path[1024], info_emu[256], info_state[512];
static char info_cheats[512], info_last[32];
static int info_ready;

static int write_info_file(void)
{
	char tmp[512];
	FILE *f;

	f = x7_atomic_open(info_path, tmp, sizeof(tmp));
	if (!f)
		return -1;
	/* One line per field. A field with a newline in it (only a path can
	 * have one) would split its line, so that line is left out instead:
	 * the frontend then reads no state pattern or no cheat file, but the
	 * other line still arrives. */
	if (info_emu[0])
		fprintf(f, "emu=%s\n", info_emu);
	if (info_state[0])
		fprintf(f, "state=%s\n", info_state);
	if (info_cheats[0])
		fprintf(f, "cheats=%s\n", info_cheats);
	if (info_last[0])
		fprintf(f, "last=%s\n", info_last);
	return x7_atomic_finish(f, tmp, info_path);
}

int x7_cmd_write_info(const char *path, const char *emu,
		      const char *state_pattern, const char *cheats)
{
	snprintf(info_path, sizeof(info_path), "%s", path ? path : "");
	/* a newline in a field would split its line: leave that line out */
	snprintf(info_emu, sizeof(info_emu), "%s",
		 emu && !strchr(emu, '\n') ? emu : "");
	snprintf(info_state, sizeof(info_state), "%s",
		 state_pattern && !strchr(state_pattern, '\n') ?
		 state_pattern : "");
	snprintf(info_cheats, sizeof(info_cheats), "%s",
		 cheats && !strchr(cheats, '\n') ? cheats : "");
	info_last[0] = '\0';
	info_ready = 1;
	return write_info_file();
}

/* The result of SAVE_STATE_SLOT / LOAD_STATE_SLOT ("save 99 ok", ...), in
 * the same file RetroArch reports it in, overwriting the old line. The
 * frontend at POWER waits for this instead of guessing from the file. */
void x7_cmd_write_last(const char *result)
{
	if (!info_ready)
		return;
	snprintf(info_last, sizeof(info_last), "%s", result ? result : "");
	if (write_info_file() != 0)
		fprintf(stderr, "x7: could not write last=%s to %s\n",
			info_last, info_path);
}

/* The current last= result, so a caller rewriting the emu/state/cheats
 * fields can put it back (write_info() clears it, as the tests expect). */
const char *x7_cmd_last(void)
{
	return info_last;
}

/* One description, with the separators of the line format turned into
 * spaces. */
static void write_desc(FILE *f, const char *desc)
{
	if (!desc)
		return;
	for (; *desc; desc++)
		fputc((*desc == '\t' || *desc == '\n' || *desc == '\r')
		      ? ' ' : *desc, f);
}

int x7_cmd_write_cheats(const char *path, x7_cmd_cheat_fn get, void *arg)
{
	char tmp[512];
	const char *desc;
	FILE *f;
	int i, on, r;

	f = x7_atomic_open(path, tmp, sizeof(tmp));
	if (!f)
		return -1;
	for (i = 0; get && (r = get(i, &on, &desc, arg)) >= 0; i++) {
		if (r > 0)
			continue;	/* left out; its index stays unused */
		fprintf(f, "%d\t%d\t", i, on ? 1 : 0);
		write_desc(f, desc);
		fputc('\n', f);
	}
	return x7_atomic_finish(f, tmp, path);
}
