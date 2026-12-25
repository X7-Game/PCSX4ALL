#ifndef X7_CMD_H
#define X7_CMD_H

/*
 * Command channel and status files for the X7 Game frontend.
 *
 * The emulator's stdin is a FIFO the frontend writes to. Commands are text
 * lines: SAVE_STATE_SLOT <n>, LOAD_STATE_SLOT <n>, MENU_TOGGLE, RESET and
 * CHEAT_SET <index> <0|1>. x7_cmd_poll() reads what has arrived without
 * blocking (call it once per frame) and hands complete lines to the
 * callbacks; unknown, malformed and over-long lines are dropped. A batch of
 * commands in one read ends with one batch_end() call.
 *
 * x7_cmd_write_info() and x7_cmd_write_cheats() write the files the
 * frontend reads, through x7_atomic.c's temporary file and rename so it
 * never sees a half-written file.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stddef.h>

struct x7_cmd_ops {
	void (*save_state)(int slot);
	void (*load_state)(int slot);
	void (*menu_toggle)(void);
	void (*cheat_set)(int index, int on);
	/* RESET: restart the game in place, as the frontend's in-game menu asks */
	void (*reset)(void);
	/* X7_OSD <volume|brightness|battery> <percent>: the overlay x7-hwmon
	 * asks for */
	void (*osd)(int kind, int percent);
	/* once after a read that carried at least one command */
	void (*batch_end)(void);
};

/* Turns the channel on when stdin is a FIFO (what x7-launch opens for the
 * game). A terminal, /dev/null or a closed stdin leaves it off, so nothing
 * is ever read from them. */
void x7_cmd_init(void);

/* Reads once from stdin; never blocks and never spins (end-of-file turns
 * the channel off). Run it where the pad is read, once per frame. */
void x7_cmd_poll(const struct x7_cmd_ops *ops);

/* X7_OSD <volume|brightness|battery> <0..100> or <timer> <0..99>; returns 0
 * and sets kind (0 volume, 1 brightness, 2 battery, 3 timer) and percent
 * (the timer's minutes) when the line is exactly that. */
int x7_osd_parse(const char *args, int *kind, int *percent);

/* The channel's fd, for poll() while a menu sleeps; -1 when the channel is
 * off. Readable means x7_cmd_poll() has something to take. */
int x7_cmd_fd(void);

/* The line assembler behind x7_cmd_poll(), for tests: feeds len bytes of
 * input and runs every command that is complete. */
void x7_cmd_feed(const char *data, size_t len, const struct x7_cmd_ops *ops);

/* Save states and loads asked for while the emulator is writing a memory
 * card wait for it, and are given up after ~10 s of running frames (time
 * spent stopped does not count: it is measured in polls, one per frame). */
struct x7_cmd_state_ops {
	int (*busy)(void *arg);		/* nonzero: not safe yet */
	int (*run)(int slot, int load, void *arg);	/* 0 ok, -1 failed */
	void *arg;
};

/* Runs the request at once, or queues it behind earlier ones and behind
 * the memory card write. */
void x7_cmd_queue_state(int slot, int load,
			const struct x7_cmd_state_ops *ops);

/* Call once per frame: runs the oldest queued request when the memory card
 * is idle, or forgets it after ~10 s of waiting frames. */
void x7_cmd_poll_states(const struct x7_cmd_state_ops *ops);

/* Runs every queued request at once (see x7_cmd_drain_states() in
 * x7_cmd.c): the quit path calls it, so a request held back for a memory
 * card write is not silently lost on the way out. */
void x7_cmd_drain_states(void);

/* Called once the game is up: releases state requests queued during the
 * BIOS boot, when a LoadState() would hang it. The next x7_cmd_poll_states()
 * runs them. */
void x7_cmd_game_started(void);
/* 0 until then, and while a Reset runs the BIOS */
int x7_cmd_game_up(void);

/* Queue state requests again: a Reset is about to run the BIOS. */
void x7_cmd_hold_states(void);

/* Runs queued saves now and throws away queued loads: when a game is
 * reset in place a save the player asked for must still land, but an old
 * state must not be loaded into the new game. The card is synced first.
 * The queue is empty afterwards. */
int x7_cmd_drain_saves(void);	/* -1: a queued save did not land */

/* Throws away everything queued; enter_menu() leaves the queue alone. */
void x7_cmd_reset_states(void);

/* cheat.c stores the state in a signed 2-bit bitfield: the 2 it uses for an
 * M code reads back as -2, so anything that is neither 0 (off) nor 1 (on)
 * is an M code and cannot be switched. */
int x7_cmd_cheat_switchable(int state);

/* "<dir>/<id>.%d.sav" with '%' doubled so the frontend can printf() it,
 * and with %d left for the slot. Returns -1 (writes nothing usable) when a
 * path contains a newline, which would break the line format. */
int x7_cmd_state_pattern(char *out, size_t size, const char *dir,
			 const char *id);

/* Save-state slots SAVE_STATE_SLOT and LOAD_STATE_SLOT take: 0 up to this.
 * Nothing is indexed by the slot (file names are built with %d), and the
 * frontend's own lists go further: RetroArch's channel takes 0..999, and
 * the time's-up state is slot 10 in both. */
#define X7_STATE_SLOT_MAX 99

/* Files, written on the device as "/run/x7-emu.info" and
 * "/run/x7-emu.cheats". Both return 0 on success, -1 on failure. A field of
 * x7_cmd_write_info() that is NULL, or has a newline in it, leaves its line
 * out (the others are still written). */
int x7_cmd_write_info(const char *path, const char *emu,
		      const char *state_pattern, const char *cheats);
/* Overwrite the last= line with this save/load result. */
void x7_cmd_write_last(const char *result);
/* The current last= result, to keep across a status-file rewrite. */
const char *x7_cmd_last(void);

/* Fills entry index; returns 0 with *on (0/1) and *desc set, 1 to leave
 * that index out of the list (gaps are fine), or -1 at the end. Tabs and
 * newlines in desc become spaces. */
typedef int (*x7_cmd_cheat_fn)(int index, int *on, const char **desc,
			       void *arg);
int x7_cmd_write_cheats(const char *path, x7_cmd_cheat_fn get, void *arg);

#endif
