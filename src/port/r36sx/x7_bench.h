/*
 * X7 Game (R36SX): a timed, headless benchmark mode for PCSX4ALL, the
 * counterpart of RetroArch's X7_BENCH (X7Game docs/PERF-HARNESS.md) for this
 * standalone emulator. Off unless X7_BENCH_FRAMES is set; see x7_bench.c.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef X7_BENCH_H
#define X7_BENCH_H

#include <stddef.h>
#include <stdint.h>

extern int x7_bench_on;		/* X7_BENCH_FRAMES was given */
extern int x7_bench_present;	/* draw to the screen (X7_BENCH_PRESENT=1) */

/* reads the environment; call before the config and the options are used */
void x7_bench_init(void);
/* after the config and the options: forces the settings a run needs */
void x7_bench_config(void);
/* right before the CPU starts: loads X7_BENCH_STATE, starts the clock */
void x7_bench_start(void);
/* once per emulated vsync; ends the process when the run is done */
void x7_bench_frame(void);
/* a frame reached vout_update (drawn, not skipped) */
void x7_bench_drawn(void);
/* the pad for this frame from X7_BENCH_INPUT (active low; 0xFFFF: none) */
uint16_t x7_bench_pad(void);
/* a drawn frame: nonzero and a file name when X7_BENCH_SHOTS wants it */
int x7_bench_shot_due(char *path, size_t size);

#endif
