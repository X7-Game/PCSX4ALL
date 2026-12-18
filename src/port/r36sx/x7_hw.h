#ifndef X7_HW_H
#define X7_HW_H

/*
 * X7 Game (R36SX) hardware layer for PCSX4ALL: framebuffer, buttons,
 * signals. No SDL.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stdint.h>

/* ------------------------------------------------------------- screen */

/* The screen is 640x480, RGB565 (or BGR565, see x7_fb_bgr). The memory is
 * UNCACHED: only write it, with 32-bit stores, never read it back. */
#define X7_FB_W 640
#define X7_FB_H 480

extern volatile uint32_t *x7_fb;   /* NULL until x7_video_init() succeeded */
extern unsigned int x7_fb_pitch32; /* framebuffer line length in 32-bit words */
extern int x7_fb_bgr;              /* 1: blue in the top bits (BGR565) */

int  x7_video_init(void);
/* Restores the framebuffer mode and the console mode (KD_TEXT) found at
 * start. Safe to call more than once and from a signal handler. */
void x7_video_restore(void);

/* Writes a 640-pixel line (320 words of two pixels) to screen line y. */
static inline void x7_fb_write_line(int y, const uint32_t *src)
{
	volatile uint32_t *d = x7_fb + (unsigned int)y * x7_fb_pitch32;
	int n;
	for (n = 0; n < X7_FB_W / 2; n += 8) {
		d[0] = src[0]; d[1] = src[1]; d[2] = src[2]; d[3] = src[3];
		d[4] = src[4]; d[5] = src[5]; d[6] = src[6]; d[7] = src[7];
		d += 8; src += 8;
	}
}

/* Writes n words (2n pixels) to line y from column 0 (a frame the display
 * hardware enlarges, see x7_scale). */
static inline void x7_fb_write_words(int y, const uint32_t *src, int n)
{
	volatile uint32_t *d = x7_fb + (unsigned int)y * x7_fb_pitch32;
	int i;
	for (i = 0; i < n; i++)
		d[i] = src[i];
}

/* Fills screen lines y0..y1-1 with black. */
void x7_fb_clear_lines(int y0, int y1);

/* Page flipping (X7 Game kernel patch 0020): with two pages, x7_fb points at
 * the hidden one; x7_present() shows it at the next frame boundary and the
 * other page becomes the drawing page. x7_begin_frame() waits, if needed,
 * until the last flip took effect, so the page drawn next is not on the
 * screen any more. Without page flipping both do nothing. */
void x7_begin_frame(void);
void x7_present(void);

/* Hardware scaling (kernel patch 0019, when /run/x7-hwscale exists): the
 * top-left w x h pixels of the page are shown enlarged in a centred
 * out_w x out_h window; w = 0 turns it off. Returns 0 when done. */
extern int x7_fb_hwscale;
int x7_scale(int w, int h, int out_w, int out_h, int sharp);

/* Shows a 320x240 RGB565 canvas doubled on the whole screen. */
void x7_present_canvas_2x(const uint16_t *canvas);

/* Draws text (8x8 font doubled to 16x16, opaque: white on black) straight
 * to the screen at screen pixel x (even), y. */
void x7_fb_text(int x, int y, const char *text);

/* The volume/brightness/battery pill (X7_OSD on the command channel): what
 * was asked for, and drawing it before x7_present(). hw != 0 says the display
 * enlarges the top-left sw x sh picture to an ow x oh window at (ox, oy);
 * the pill is then drawn at the picture's size and enlarged with it. */
void x7_osd_command(int kind, int percent);
void x7_osd_draw(int hw, int sw, int sh, int ox, int oy, int ow, int oh);
int x7_osd_needs_frame(void);
int x7_osd_wait_ms(void);

/* The play-time warning banner (X7_OSD timer <minutes>): 4 s, 300 ms fade,
 * beside the pill. Same drawing and scaling arguments as x7_osd_draw(). */
void x7_timer_command(int minutes);
void x7_timer_draw(int hw, int sw, int sh, int ox, int oy, int ow, int oh);
int x7_timer_needs_frame(void);
int x7_timer_wait_ms(void);

/* port.c: the 8x8 font, 8 bytes per character */
extern const unsigned char x7_font8x8[];

/* ------------------------------------------------------------- buttons */

enum {
	X7B_B      = 1 << 0,   /* BTN_SOUTH, bottom */
	X7B_A      = 1 << 1,   /* BTN_EAST, right */
	X7B_X      = 1 << 2,   /* BTN_NORTH, top */
	X7B_Y      = 1 << 3,   /* BTN_WEST, left */
	X7B_L1     = 1 << 4,
	X7B_R1     = 1 << 5,
	X7B_L2     = 1 << 6,
	X7B_R2     = 1 << 7,
	X7B_SELECT = 1 << 8,
	X7B_START  = 1 << 9,
	X7B_FN     = 1 << 10,  /* BTN_MODE */
	X7B_UP     = 1 << 11,
	X7B_DOWN   = 1 << 12,
	X7B_LEFT   = 1 << 13,
	X7B_RIGHT  = 1 << 14,
};

/* Opens "X7 Game Gamepad" (waits up to wait_ms for it), else every input
 * device with gamepad buttons; in that case x7_input_poll() keeps looking
 * for the virtual pad once a second and switches to it. */
void x7_input_init(int wait_ms);
void x7_input_shutdown(void);
/* Reads the pending input events; returns the X7B_* bits held now. */
uint32_t x7_input_poll(void);
/* Sleeps until an input event, a readable extra_fd (the frontend's command
 * FIFO; -1 for none), or timeout_ms (-1: no timeout, but at most 1 s while
 * the virtual pad is missing; a signal also wakes it), then does
 * x7_input_poll(). */
uint32_t x7_input_wait(int timeout_ms, int extra_fd);

/* Buttons held when the frontend gave the pad back were pressed for its
 * menu, not for the game. *mask keeps them; each poll drops the ones that
 * have been released since and hides the rest from the game. */
static inline uint32_t x7_input_resume_mask(uint32_t held, uint32_t *mask)
{
	*mask &= held;
	return held & ~*mask;
}

/* ------------------------------------------------------------- video out */

/* vout_x7.c: redraw the black bands above/below the picture with the next
 * frame (after the menu covered the whole screen) */
void x7_vout_invalidate(void);

/* ------------------------------------------------------------- signals */

/* SIGTERM/SIGINT/SIGHUP/SIGQUIT ask the emulator to quit (the main loop
 * sees x7_quit_requested() and exits cleanly within a frame, or within 2 s
 * while a game writes a memory card; if it has not within 4 seconds, the
 * screen is restored and the memory cards are written from the signal
 * handler). Crash signals restore the screen too. */
void x7_signals_init(void);
int  x7_quit_requested(void);

unsigned int x7_ticks_ms(void);

#endif
