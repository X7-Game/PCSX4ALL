/*
 * X7 Game (R36SX) hardware layer for PCSX4ALL: framebuffer, buttons,
 * signals. No SDL.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#define _GNU_SOURCE	/* pipe2() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <stdint.h>
#include <ucontext.h>
#include <dirent.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/input.h>

#include "x7_hw.h"
#include "x7_bench.h"

/* sio.c: writes memory cards with unsaved changes, signal-safe */
extern void sioEmergencyFlushMcds(void);

/* ===================================================== framebuffer */

volatile uint32_t *x7_fb = NULL;
unsigned int x7_fb_pitch32 = 0;
int x7_fb_bgr = 0;

static int fb_fd = -1;
static size_t fb_map_size;
static struct fb_var_screeninfo fb_var_orig;
static int fb_var_saved = 0;

/* page flipping: the mapping, its two pages, the hidden one */
#define SCALE_ATTR "/sys/bus/platform/devices/1883a000.framebuffer/scale"
static uint8_t *fb_base;
static unsigned int fb_line;		/* bytes per line */
static int fb_pages = 1, fb_back = 0, flip_pending = 0;
static struct fb_var_screeninfo fb_var_cur;
/* hardware scaling */
int x7_fb_hwscale = 0;
static int scale_fd = -1;
static char scale_now[48];

static volatile uint32_t *fb_page(int page)
{
	return (volatile uint32_t *)(fb_base + (size_t)page * X7_FB_H * fb_line);
}
static int tty_fd = -1;
static int tty_mode_orig = -1;
static volatile sig_atomic_t video_restored = 0;

static int open_console(void)
{
	int mode;

	/* stdin is the console (tty1) when the game list starts us */
	if (ioctl(0, KDGETMODE, &mode) == 0) {
		int fd = fcntl(0, F_DUPFD_CLOEXEC, 3);
		if (fd >= 0) {
			tty_mode_orig = mode;
			return fd;
		}
	}
	{
		int fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
		if (fd >= 0 && ioctl(fd, KDGETMODE, &mode) == 0) {
			tty_mode_orig = mode;
			return fd;
		}
		if (fd >= 0)
			close(fd);
	}
	return -1;
}

int x7_video_init(void)
{
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	void *p;

	fb_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fb_fd < 0) {
		perror("x7: /dev/fb0");
		return -1;
	}
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &fb_var_orig) < 0) {
		perror("x7: FBIOGET_VSCREENINFO");
		goto fail;
	}
	fb_var_saved = 1;

	/* Text console off first: switched while still drawing, it would
	 * redraw the game list in 16 bits with its 32-bit colours (a yellow
	 * haze that stays after the game) */
	tty_fd = open_console();
	if (tty_fd >= 0 && ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0)
		perror("x7: KDSETMODE");

	/* RGB565, two pages (page flipping) where the kernel offers them */
	var = fb_var_orig;
	var.bits_per_pixel = 16;
	var.xoffset = 0;
	var.yoffset = 0;
	var.yres_virtual = X7_FB_H * 2;
	var.activate = FB_ACTIVATE_NOW;
	if (ioctl(fb_fd, FBIOPUT_VSCREENINFO, &var) < 0) {
		var.yres_virtual = X7_FB_H;	/* an older kernel: one page */
		if (ioctl(fb_fd, FBIOPUT_VSCREENINFO, &var) < 0)
			perror("x7: FBIOPUT_VSCREENINFO");
	}
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &var) < 0 ||
	    ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) < 0) {
		perror("x7: FBIOGET");
		goto fail;
	}
	if (var.bits_per_pixel != 16 || var.xres < X7_FB_W || var.yres < X7_FB_H ||
	    fix.line_length < X7_FB_W * 2 ||
	    fix.smem_len < (unsigned long)fix.line_length * (var.yoffset + X7_FB_H)) {
		fprintf(stderr, "x7: unusable framebuffer mode %ux%u %ubpp, line %u bytes\n",
			var.xres, var.yres, var.bits_per_pixel, fix.line_length);
		goto fail;
	}
	x7_fb_bgr = (var.blue.offset == 11 && var.red.offset == 0);
	printf("x7: framebuffer %ux%u 16bpp (%s565), line %u bytes\n",
	       var.xres, var.yres, x7_fb_bgr ? "BGR" : "RGB", fix.line_length);

	fb_map_size = fix.smem_len;
	p = mmap(NULL, fb_map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
	if (p == MAP_FAILED) {
		perror("x7: mmap /dev/fb0");
		goto fail;
	}
	x7_fb_pitch32 = fix.line_length / 4;
	fb_base = p;
	fb_line = fix.line_length;
	fb_var_cur = var;
	fb_pages = (var.yres_virtual >= 2 * X7_FB_H &&
		    fix.smem_len >= 2UL * X7_FB_H * fix.line_length) ? 2 : 1;
	video_restored = 0;
	/* clear every page; draw into the hidden one (page 0 is shown) */
	x7_fb = fb_page(0);
	x7_fb_clear_lines(0, X7_FB_H);
	if (fb_pages == 2) {
		x7_fb = fb_page(1);
		x7_fb_clear_lines(0, X7_FB_H);
	}
	fb_back = fb_pages - 1;
	x7_fb = fb_page(fb_back);
	flip_pending = 0;
	/* hardware scaling, when the system turned it on (x7game.cfg) */
	if (access("/run/x7-hwscale", F_OK) == 0) {
		scale_fd = open(SCALE_ATTR, O_WRONLY | O_CLOEXEC);
		x7_fb_hwscale = scale_fd >= 0;
	}
	scale_now[0] = 0;
	printf("x7: %s, %s\n", fb_pages == 2 ? "page flipping" : "one page",
	       x7_fb_hwscale ? "hardware scaling" : "scaling on the CPU");
	return 0;

fail:
	x7_video_restore();
	return -1;
}

void x7_video_restore(void)
{
	/* only system calls and plain stores: also used from signal handlers */
	if (video_restored)
		return;
	video_restored = 1;

	/* the text console needs the 1:1 picture back */
	if (scale_fd >= 0) {
		ssize_t r = write(scale_fd, "off", 3);

		(void)r;
		close(scale_fd);
		scale_fd = -1;
		x7_fb_hwscale = 0;
	}
	if (x7_fb) {
		x7_fb_clear_lines(0, X7_FB_H);
		x7_fb = NULL;
	}
	/* fb_var_orig is one page shown from the top (yres_virtual 480,
	 * yoffset 0) at the console's depth */
	if (fb_fd >= 0) {
		if (fb_var_saved) {
			struct fb_var_screeninfo var = fb_var_orig;
			var.activate = FB_ACTIVATE_NOW;
			ioctl(fb_fd, FBIOPUT_VSCREENINFO, &var);
		}
		close(fb_fd);
		fb_fd = -1;
	}
	if (tty_fd >= 0) {
		ioctl(tty_fd, KDSETMODE, tty_mode_orig >= 0 ? tty_mode_orig : KD_TEXT);
		close(tty_fd);
		tty_fd = -1;
	}
}

void x7_fb_clear_lines(int y0, int y1)
{
	int y, n;

	if (!x7_fb)
		return;
	if (y0 < 0) y0 = 0;
	if (y1 > X7_FB_H) y1 = X7_FB_H;
	for (y = y0; y < y1; y++) {
		volatile uint32_t *d = x7_fb + (unsigned int)y * x7_fb_pitch32;
		for (n = 0; n < X7_FB_W / 2; n += 8) {
			d[0] = 0; d[1] = 0; d[2] = 0; d[3] = 0;
			d[4] = 0; d[5] = 0; d[6] = 0; d[7] = 0;
			d += 8;
		}
	}
}

void x7_begin_frame(void)
{
	uint32_t crtc = 0;

	/* a benchmark that draws does not wait for the display (X7FB_NOSYNC) */
	if (flip_pending && fb_fd >= 0 && !x7_bench_on) {
		ioctl(fb_fd, FBIO_WAITFORVSYNC, &crtc);
		flip_pending = 0;
	}
}

void x7_present(void)
{
	if (fb_pages < 2 || fb_fd < 0 || !x7_fb)
		return;
	fb_var_cur.xoffset = 0;
	fb_var_cur.yoffset = fb_back * X7_FB_H;
	fb_var_cur.activate = FB_ACTIVATE_NOW;
	if (ioctl(fb_fd, FBIOPAN_DISPLAY, &fb_var_cur) < 0) {
		/* refused: draw on the page that is shown from now on */
		perror("x7: FBIOPAN_DISPLAY");
		fb_pages = 1;
		fb_back ^= 1;
		x7_fb = fb_page(fb_back);
		return;
	}
	fb_back ^= 1;
	x7_fb = fb_page(fb_back);
	flip_pending = 1;
}

int x7_scale(int w, int h, int out_w, int out_h, int sharp)
{
	char s[48];
	int n;

	if (scale_fd < 0)
		return -1;
	if (w)
		n = snprintf(s, sizeof(s), "%d %d %d %d %s", w, h, out_w, out_h,
			     sharp ? "sharp" : "smooth");
	else
		n = snprintf(s, sizeof(s), "off");
	if (!strcmp(s, scale_now))
		return 0;
	if (pwrite(scale_fd, s, n, 0) < 0) {
		fprintf(stderr, "x7: hardware scaling refused (%s): scaling on the CPU\n", s);
		close(scale_fd);
		scale_fd = -1;
		x7_fb_hwscale = 0;
		scale_now[0] = 0;
		return -1;
	}
	strcpy(scale_now, s);
	return 0;
}

void x7_present_canvas_2x(const uint16_t *canvas)
{
	uint32_t line[X7_FB_W / 2];
	int x, y;

	if (!x7_fb)
		return;
	x7_begin_frame();
	/* the display hardware doubles it: write it 1:1 */
	if (x7_fb_hwscale && x7_scale(X7_FB_W / 2, X7_FB_H / 2, X7_FB_W, X7_FB_H, 1) == 0) {
		for (y = 0; y < X7_FB_H / 2; y++) {
			const uint16_t *s = canvas + y * (X7_FB_W / 2);
			uint16_t *l16 = (uint16_t *)line;

			if (x7_fb_bgr) {
				for (x = 0; x < X7_FB_W / 2; x++) {
					uint32_t c = s[x];
					l16[x] = ((c & 0x1f) << 11) | (c & 0x7e0) | (c >> 11);
				}
			} else {
				memcpy(l16, s, X7_FB_W);
			}
			x7_fb_write_words(y, line, X7_FB_W / 4);
		}
		x7_osd_draw(1, X7_FB_W / 2, X7_FB_H / 2, 0, 0,
			    X7_FB_W, X7_FB_H);
		x7_timer_draw(1, X7_FB_W / 2, X7_FB_H / 2, 0, 0,
			      X7_FB_W, X7_FB_H);
		x7_present();
		return;
	}
	x7_scale(0, 0, 0, 0, 0);
	for (y = 0; y < X7_FB_H / 2; y++) {
		const uint16_t *s = canvas + y * (X7_FB_W / 2);
		if (x7_fb_bgr) {
			for (x = 0; x < X7_FB_W / 2; x++) {
				uint32_t c = s[x];
				c = ((c & 0x1f) << 11) | (c & 0x7e0) | (c >> 11);
				line[x] = c | (c << 16);
			}
		} else {
			for (x = 0; x < X7_FB_W / 2; x++) {
				uint32_t c = s[x];
				line[x] = c | (c << 16);
			}
		}
		x7_fb_write_line(2 * y, line);
		x7_fb_write_line(2 * y + 1, line);
	}
	x7_osd_draw(0, 0, 0, 0, 0, 0, 0);
	x7_timer_draw(0, 0, 0, 0, 0, 0, 0);
	x7_present();
}

void x7_fb_text(int x, int y, const char *text)
{
	int len = (int)strlen(text);
	int max = (X7_FB_W - x) / 16;
	int row, i, b;

	if (!x7_fb || y < 0 || y + 16 > X7_FB_H || x < 0)
		return;
	if (len > max)
		len = max;
	x &= ~1;
	for (row = 0; row < 8; row++) {
		volatile uint32_t *d0 = x7_fb + (unsigned int)(y + 2 * row) * x7_fb_pitch32 + x / 2;
		volatile uint32_t *d1 = d0 + x7_fb_pitch32;
		for (i = 0; i < len; i++) {
			unsigned char c = (unsigned char)text[i];
			unsigned char bits = x7_font8x8[(c > 127 ? '?' : c) * 8 + row];
			for (b = 0; b < 8; b++) {
				uint32_t w = (bits & (0x80 >> b)) ? 0xffffffffu : 0;
				*d0++ = w;
				*d1++ = w;
			}
		}
	}
}

/* ----------------------------------------- volume/brightness/battery pill
 *
 * x7-hwmon sends X7_OSD <volume|brightness> <percent> on the command
 * channel when a level changes. The pill shown over the game and over this
 * emulator's menu follows the one the frontend draws: a vertical bar 16 px
 * from the right edge, 44x180, with the level filled from the bottom and a
 * white icon near the bottom. It stays 1.5 s after the last change and
 * fades over 200 ms. X7_OSD battery <percent> is x7-hwmon's low-battery
 * warning in the same pill and place: filled amber (red at 10 % or below)
 * under a battery outline, held 4 s and faded over 300 ms; a volume or
 * brightness change replaces it. Monotonic time is used, so frame skipping
 * does not change the timing. The shape and the icons are made once. */

#define OSD_W 44
#define OSD_H 180
#define OSD_R 22
#define OSD_X (X7_FB_W - 16 - OSD_W)
#define OSD_Y ((X7_FB_H - OSD_H) / 2)
#define OSD_ICON 24
#define OSD_ICON_X ((OSD_W - OSD_ICON) / 2)
#define OSD_ICON_Y (OSD_H - 16 - OSD_ICON)
#define OSD_HOLD_MS 1500
#define OSD_FADE_MS 200
/* the low-battery warning stays longer: it is a warning, not a step */
#define OSD_BATT_HOLD_MS 4000
#define OSD_BATT_FADE_MS 300

struct x7_osd_state {
	unsigned int seq;		/* 0 until the first command */
	int kind, percent;
	unsigned int until;		/* monotonic ms */
	int drawn;			/* what is on the screen now */
	int done;			/* that command is over: one compare */
	int drawn_alpha, drawn_kind, drawn_percent;
};
static struct x7_osd_state x7_osd;
static int x7_osd_ready;
static int16_t x7_osd_x0[OSD_H], x7_osd_x1[OSD_H];
static uint8_t x7_osd_icon[6][OSD_ICON * OSD_ICON];
static uint16_t x7_osd_surface, x7_osd_fill, x7_osd_white;
static uint16_t x7_osd_amber, x7_osd_red;	/* the battery's fill */

static int x7_osd_isqrt(int v)
{
	int r = 0;

	while ((r + 1) * (r + 1) <= v)
		r++;
	return r;
}

static void x7_osd_px(uint8_t *m, int x, int y)
{
	if (x >= 0 && x < OSD_ICON && y >= 0 && y < OSD_ICON)
		m[y * OSD_ICON + x] = 1;
}

/* a two-pixel line, enough for a 24 px glyph */
static void x7_osd_line(uint8_t *m, int x0, int y0, int x1, int y1)
{
	int dx = x1 - x0, dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
	int err, e2;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	err = dx - dy;
	for (;;) {
		x7_osd_px(m, x0, y0);
		x7_osd_px(m, x0 + 1, y0);
		x7_osd_px(m, x0, y0 + 1);
		if (x0 == x1 && y0 == y1)
			break;
		e2 = 2 * err;
		if (e2 > -dy) {
			err -= dy;
			x0 += sx;
		}
		if (e2 < dx) {
			err += dx;
			y0 += sy;
		}
	}
}

/* the speaker: a box and a cone opening to the right */
static void x7_osd_speaker(uint8_t *m)
{
	int x, y;

	for (x = 2; x <= 12; x++) {
		int y0, y1;

		if (x <= 6) {
			y0 = 9;
			y1 = 14;
		} else {
			y0 = 9 - (5 * (x - 6)) / 6;
			y1 = 14 + (5 * (x - 6)) / 6;
		}
		for (y = y0; y <= y1; y++)
			x7_osd_px(m, x, y);
	}
}

/* one sound wave as an arc to the right of the speaker */
static void x7_osd_wave(uint8_t *m, int radius)
{
	int x, y, lo = (2 * radius - 1) * (2 * radius - 1);
	int hi = (2 * radius + 1) * (2 * radius + 1);

	for (y = 0; y < OSD_ICON; y++) {
		for (x = 0; x < OSD_ICON; x++) {
			int dx = 2 * x + 1 - 24, dy = 2 * y + 1 - 24;
			int r2 = dx * dx + dy * dy;

			if (dx > 1 && (dy < 0 ? -dy : dy) <= dx &&
			    r2 >= lo && r2 <= hi)
				x7_osd_px(m, x, y);
		}
	}
}

static void x7_osd_sun(uint8_t *m)
{
	static const int rays[8][4] = {
		{ 12, 3, 12, 1 }, { 18, 6, 20, 4 }, { 21, 12, 23, 12 },
		{ 18, 18, 20, 20 }, { 12, 21, 12, 23 }, { 6, 18, 4, 20 },
		{ 3, 12, 1, 12 }, { 6, 6, 4, 4 }
	};
	int i, x, y;

	for (y = 0; y < OSD_ICON; y++) {
		for (x = 0; x < OSD_ICON; x++) {
			int dx = 2 * x + 1 - 24, dy = 2 * y + 1 - 24;

			if (dx * dx + dy * dy <= 121)
				x7_osd_px(m, x, y);
		}
	}
	for (i = 0; i < 8; i++)
		x7_osd_line(m, rays[i][0], rays[i][1], rays[i][2], rays[i][3]);
}

/* an upright battery: a 2 px outline, hollow so the fill shows through,
 * with its terminal on top */
static void x7_osd_battery(uint8_t *m)
{
	int x, y;

	for (y = 5; y <= 22; y++)
		for (x = 6; x <= 17; x++)
			if (y <= 6 || y >= 21 || x <= 7 || x >= 16)
				x7_osd_px(m, x, y);
	for (y = 2; y <= 4; y++)
		for (x = 9; x <= 14; x++)
			x7_osd_px(m, x, y);
}

/* how long a look stays and fades: the battery warning longer */
static unsigned int x7_osd_hold_ms(int kind)
{
	return kind == 2 ? OSD_BATT_HOLD_MS : OSD_HOLD_MS;
}

static unsigned int x7_osd_fade_ms(int kind)
{
	return kind == 2 ? OSD_BATT_FADE_MS : OSD_FADE_MS;
}

/* the first filled row: the level from the bottom, rounded */
static int x7_osd_fill_top(int percent)
{
	return OSD_H - (OSD_H * percent + 50) / 100;
}

static uint16_t x7_osd_fill_colour(int kind, int percent)
{
	if (kind != 2)
		return x7_osd_fill;
	return percent <= 10 ? x7_osd_red : x7_osd_amber;
}

/* A colour in the framebuffer's own 16-bit order: on this panel blue is in
 * the low bits, but the emulator accepts a BGR panel too. */
static uint16_t x7_osd_colour(int r, int g, int b)
{
	int r5 = (r * 31 + 127) / 255;
	int g6 = (g * 63 + 127) / 255;
	int b5 = (b * 31 + 127) / 255;

	if (x7_fb_bgr)
		return (uint16_t)((b5 << 11) | (g6 << 5) | r5);
	return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

/* exactly six hex digits, RRGGBB, as 0xRRGGBB; -1 for anything else */
static long x7_osd_hex(const char *s)
{
	long v = 0;
	int i;

	if (!s)
		return -1;
	for (i = 0; i < 6; i++) {
		char c = s[i];
		int d;

		if (c >= '0' && c <= '9')
			d = c - '0';
		else if (c >= 'a' && c <= 'f')
			d = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			d = c - 'A' + 10;
		else
			return -1;	/* also the end of a shorter string */
		v = v * 16 + d;
	}
	return s[6] ? -1 : v;
}

/* The user's accent, which x7-launch exports from the frontend's
 * /run/x7-accent.state as X7_OSD_FILL, X7_OSD_TRACK and X7_OSD_TEXT
 * (RRGGBB); a variable that is missing or not exactly that is the given
 * colour. Read once, at the first overlay. */
static uint16_t x7_osd_env(const char *name, int r, int g, int b)
{
	long v = x7_osd_hex(getenv(name));

	if (v < 0)
		return x7_osd_colour(r, g, b);
	return x7_osd_colour((int)(v >> 16) & 255, (int)(v >> 8) & 255,
			     (int)v & 255);
}

static void x7_osd_init(void)
{
	int y;

	x7_osd_ready = 1;
	/* the track, the level and the icons (and the play-time banner):
	 * the accent; the battery's amber and red stay */
	x7_osd_surface = x7_osd_env("X7_OSD_TRACK", 0x2C, 0x2C, 0x33);
	x7_osd_fill = x7_osd_env("X7_OSD_FILL", 0x6A, 0x5E, 0xE0);
	x7_osd_white = x7_osd_env("X7_OSD_TEXT", 0xF0, 0xF0, 0xF4);
	x7_osd_amber = x7_osd_colour(0xF5, 0xA5, 0x24);
	x7_osd_red = x7_osd_colour(0xE5, 0x48, 0x4D);

	for (y = 0; y < OSD_H; y++) {
		int dy2 = 0, dx2, x0, x1;

		if (y < OSD_R)
			dy2 = 2 * OSD_R - (2 * y + 1);
		else if (y >= OSD_H - OSD_R)
			dy2 = (2 * y + 1) - 2 * (OSD_H - OSD_R);
		dx2 = x7_osd_isqrt(4 * OSD_R * OSD_R - dy2 * dy2);
		x0 = (2 * OSD_R - dx2) / 2;
		x1 = (2 * OSD_R + dx2 + 1) / 2;
		if (x0 < 0)
			x0 = 0;
		if (x1 > OSD_W)
			x1 = OSD_W;
		x7_osd_x0[y] = (int16_t)x0;
		x7_osd_x1[y] = (int16_t)x1;	/* exclusive */
	}

	/* 0: muted, 1..3: the waves by level, 4: brightness, 5: battery */
	x7_osd_speaker(x7_osd_icon[0]);
	x7_osd_line(x7_osd_icon[0], 15, 8, 21, 16);
	x7_osd_line(x7_osd_icon[0], 21, 8, 15, 16);

	x7_osd_speaker(x7_osd_icon[1]);
	x7_osd_wave(x7_osd_icon[1], 5);

	x7_osd_speaker(x7_osd_icon[2]);
	x7_osd_wave(x7_osd_icon[2], 5);
	x7_osd_wave(x7_osd_icon[2], 8);

	x7_osd_speaker(x7_osd_icon[3]);
	x7_osd_wave(x7_osd_icon[3], 5);
	x7_osd_wave(x7_osd_icon[3], 8);
	x7_osd_wave(x7_osd_icon[3], 11);

	x7_osd_sun(x7_osd_icon[4]);

	x7_osd_battery(x7_osd_icon[5]);
}

/* the colour at (px, py), relative to the pill's top left corner; 0 when
 * outside the rounded shape */
static int x7_osd_pixel(int px, int py, uint16_t *out)
{
	int fill_top, band, ix, iy;

	if (px < 0 || px >= OSD_W || py < 0 || py >= OSD_H)
		return 0;
	if (px < x7_osd_x0[py] || px >= x7_osd_x1[py])
		return 0;

	if (x7_osd.kind == 2)
		band = 5;
	else if (x7_osd.kind)
		band = 4;
	else
		band = x7_osd.percent == 0 ? 0 : x7_osd.percent <= 33 ? 1 :
		       x7_osd.percent <= 66 ? 2 : 3;
	ix = px - OSD_ICON_X;
	iy = py - OSD_ICON_Y;
	if (ix >= 0 && ix < OSD_ICON && iy >= 0 && iy < OSD_ICON &&
	    x7_osd_icon[band][iy * OSD_ICON + ix]) {
		*out = x7_osd_white;
		return 1;
	}

	fill_top = x7_osd_fill_top(x7_osd.percent);
	*out = py >= fill_top ? x7_osd_fill_colour(x7_osd.kind, x7_osd.percent) :
	       x7_osd_surface;
	return 1;
}

/* The picture leaves black bands above and below it, and those are not
 * painted again every frame. A pill that reached one must be wiped by
 * hand when it ends; inside the picture the next frame covers it. Both
 * pages are wiped: with page flipping the other one still holds the old
 * pill and would show it again every other frame. */
static void x7_osd_erase_bands(int oy, int oh)
{
	int page, x, y;

	for (page = 0; page < fb_pages; page++) {
		volatile uint32_t *base = fb_page(page);

		for (y = 0; y < OSD_H; y++) {
			int sy = OSD_Y + y;
			volatile uint16_t *row;

			if (sy >= oy && sy < oy + oh)
				continue;
			row = (volatile uint16_t *)(base +
				(unsigned int)sy * x7_fb_pitch32);
			for (x = 0; x < OSD_W; x++)
				row[OSD_X + x] = 0;
		}
	}
}

static uint16_t x7_osd_blend(uint16_t s, uint16_t d, int a)
{
	int ia = 256 - a;
	int sr = (s >> 11) & 31, sg = (s >> 5) & 63, sb = s & 31;
	int dr = (d >> 11) & 31, dg = (d >> 5) & 63, db = d & 31;

	sr = (sr * a + dr * ia) >> 8;
	sg = (sg * a + dg * ia) >> 8;
	sb = (sb * a + db * ia) >> 8;
	return (uint16_t)((sr << 11) | (sg << 5) | sb);
}

void x7_osd_command(int kind, int percent)
{
	x7_osd.seq++;
	x7_osd.done = 0;
	x7_osd.kind = kind;
	x7_osd.percent = percent;
	x7_osd.until = x7_ticks_ms() + x7_osd_hold_ms(kind);
}

/* up now? 1 with the opacity, 0 once it is gone */
static int x7_osd_state(int *alpha, int *kind, int *percent)
{
	unsigned int now, left, fade;

	if (!x7_osd.seq)
		return 0;
	now = x7_ticks_ms();
	if ((int)(now - x7_osd.until) < 0) {
		*alpha = 255;
		*kind = x7_osd.kind;
		*percent = x7_osd.percent;
		return 1;
	}
	left = now - x7_osd.until;
	fade = x7_osd_fade_ms(x7_osd.kind);
	if (left >= fade) {
		x7_osd.done = 1;
		return 0;
	}
	*alpha = 255 - (int)(left * 255 / fade);
	*kind = x7_osd.kind;
	*percent = x7_osd.percent;
	return 1;
}

/* Where the pill goes on the page and which screen pixel each of those
 * page pixels shows; (*sx, *sy) is the pill's top left corner on the
 * screen. With hardware scaling the pill is drawn at the picture's own
 * size and the display enlarges it, so it lands in the same size on the
 * 640x480 screen. */
static int x7_osd_rect(int hw, int sw, int sh, int ox, int oy, int ow, int oh,
		       int *rx, int *ry, int *rw, int *rh,
		       int *mapx, int *mapy, int *sx, int *sy)
{
	int i, px = OSD_X, py = OSD_Y;

	if (hw) {
		int x0, x1, y0, y1;

		if (sw <= 0 || sh <= 0 || ow <= 0 || oh <= 0)
			return 0;
		/* the display shows only its window: a picture that stops
		 * short of the screen's edge (letterboxed, integer scaled)
		 * gets the whole pill moved inside, not cut */
		if (px + OSD_W > ox + ow)
			px = ox + ow - OSD_W;
		if (px < ox)
			px = ox;
		if (py + OSD_H > oy + oh)
			py = oy + oh - OSD_H;
		if (py < oy)
			py = oy;
		x0 = ((px - ox) * sw + ow - 1) / ow;
		x1 = ((px + OSD_W - ox) * sw + ow - 1) / ow;
		y0 = ((py - oy) * sh + oh - 1) / oh;
		y1 = ((py + OSD_H - oy) * sh + oh - 1) / oh;
		x0 &= ~1;
		if (x1 & 1)
			x1++;
		if (x0 < 0)
			x0 = 0;
		if (y0 < 0)
			y0 = 0;
		if (x1 > sw)
			x1 = sw;
		if (y1 > sh)
			y1 = sh;
		if (x1 - x0 <= 0 || y1 - y0 <= 0)
			return 0;
		if (x1 - x0 > 64 || y1 - y0 > 200)
			return 0;
		*rx = x0;
		*ry = y0;
		*rw = x1 - x0;
		*rh = y1 - y0;
		for (i = 0; i < *rw; i++)
			mapx[i] = ox + ((2 * (x0 + i) + 1) * ow) / (2 * sw);
		for (i = 0; i < *rh; i++)
			mapy[i] = oy + ((2 * (y0 + i) + 1) * oh) / (2 * sh);
		*sx = px;
		*sy = py;
		return 1;
	}

	*rx = OSD_X;
	*ry = OSD_Y;
	*rw = OSD_W;
	*rh = OSD_H;
	for (i = 0; i < *rw; i++)
		mapx[i] = OSD_X + i;
	for (i = 0; i < *rh; i++)
		mapy[i] = OSD_Y + i;
	*sx = OSD_X;
	*sy = OSD_Y;
	return 1;
}

/* Draw the pill over the page the emulator just painted. hw != 0 says the
 * display enlarges the top-left sw x sh picture to an ow x oh window at
 * (ox, oy). */
void x7_osd_draw(int hw, int sw, int sh, int ox, int oy, int ow, int oh)
{
	int alpha, kind, percent, rx, ry, rw, rh, sx, sy, x, y;
	int mapx[64], mapy[200];
	uint16_t row[64];

	if (!x7_osd.seq || x7_osd.done) {
		x7_osd.drawn = 0;
		return;
	}
	if (!x7_osd_ready)
		x7_osd_init();
	if (!x7_fb)
		return;

	if (!x7_osd_state(&alpha, &kind, &percent) ||
	    !x7_osd_rect(hw, sw, sh, ox, oy, ow, oh,
			 &rx, &ry, &rw, &rh, mapx, mapy, &sx, &sy)) {
		if (x7_osd.drawn && !hw && oh > 0)
			x7_osd_erase_bands(oy, oh);
		x7_osd.drawn = 0;
		return;
	}

	for (y = 0; y < rh; y++) {
		volatile uint16_t *d16 = (volatile uint16_t *)(x7_fb +
			(unsigned int)(ry + y) * x7_fb_pitch32) + rx;
		volatile uint32_t *d32 = (volatile uint32_t *)d16;

		for (x = 0; x < rw; x++) {
			uint16_t c;

			if (!x7_osd_pixel(mapx[x] - sx,
					  mapy[y] - sy, &c)) {
				row[x] = d16[x];	/* the rounded corners */
			} else if (alpha >= 255) {
				row[x] = c;
			} else {
				row[x] = x7_osd_blend(c, d16[x], alpha);
			}
		}
		for (x = 0; x < rw; x += 2)
			d32[x / 2] = (uint32_t)row[x] |
				((uint32_t)row[x + 1] << 16);
	}

	x7_osd.drawn = 1;
	x7_osd.drawn_alpha = alpha;
	x7_osd.drawn_kind = kind;
	x7_osd.drawn_percent = percent;
}

/* for the menu, which only presents when it changes: does the page need
 * painting again? */
int x7_osd_needs_frame(void)
{
	int alpha, kind, percent;

	if (!x7_osd.seq)
		return 0;
	if (x7_osd.done)
		return x7_osd.drawn;
	if (!x7_osd_state(&alpha, &kind, &percent))
		return x7_osd.drawn;
	if (!x7_osd.drawn)
		return 1;
	return alpha != x7_osd.drawn_alpha || kind != x7_osd.drawn_kind ||
	       percent != x7_osd.drawn_percent;
}

/* how long the menu may sleep before the pill changes: -1 none, 0 now */
int x7_osd_wait_ms(void)
{
	unsigned int now;
	int left;

	if (!x7_osd.seq)
		return -1;
	/* over and done with: the caller drew the empty page already, so no
	 * timeout may keep it awake (a 0 here would spin the menu) */
	if (x7_osd.done)
		return -1;
	now = x7_ticks_ms();
	left = (int)(x7_osd.until - now);
	if (left > 0)
		return x7_osd.drawn ? left : 0;
	if (-left >= (int)x7_osd_fade_ms(x7_osd.kind))
		return x7_osd.drawn ? 0 : -1;
	return 16;	/* the next fade step */
}

/* ------------------------------------------------- play-time banner
 *
 * X7_OSD timer <minutes> comes from the frontend at 10 and 2 minutes left
 * (and 0 when the limit is reached). The banner is language-neutral: an
 * hourglass, the minutes in large seven-segment digits and a drawn prime
 * (U+2032 is not in the fonts). It shows for 4 s and fades over 300 ms,
 * beside the volume pill; both may be up at once. */

#define X7_TIMER_W 200
#define X7_TIMER_H 48
#define X7_TIMER_R 24
#define X7_TIMER_X ((X7_FB_W - X7_TIMER_W) / 2)
#define X7_TIMER_Y 24
#define X7_TIMER_ICON_W 24
#define X7_TIMER_ICON_H 24
#define X7_TIMER_ICON_Y 12
#define X7_TIMER_DIGIT_W 18
#define X7_TIMER_DIGIT_H 28
#define X7_TIMER_DIGIT_Y 10
#define X7_TIMER_STRIDE 20
#define X7_TIMER_PRIME_W 5
#define X7_TIMER_PRIME_H 10
#define X7_TIMER_PRIME_Y 8
#define X7_TIMER_HOLD_MS 4000
#define X7_TIMER_FADE_MS 300

struct x7_timer_state {
	unsigned int seq;
	int minutes;
	unsigned int until;		/* monotonic ms */
	int done;
	int drawn;
	int drawn_alpha, drawn_minutes;
};
static struct x7_timer_state x7_timer;
static int x7_timer_ready;
static int16_t x7_timer_x0[X7_TIMER_H], x7_timer_x1[X7_TIMER_H];
static uint8_t x7_timer_digit[10][X7_TIMER_DIGIT_W * X7_TIMER_DIGIT_H];
static uint8_t x7_timer_glass[X7_TIMER_ICON_W * X7_TIMER_ICON_H];
static uint8_t x7_timer_prime[X7_TIMER_PRIME_W * X7_TIMER_PRIME_H];

static int x7_timer_ndigits(int minutes)
{
	return minutes >= 10 ? 2 : 1;
}

static void x7_timer_px(uint8_t *m, int w, int h, int x, int y)
{
	if (x >= 0 && x < w && y >= 0 && y < h)
		m[y * w + x] = 1;
}

static void x7_timer_hseg(uint8_t *m, int y)
{
	int x, i;

	for (x = 3; x <= 14; x++)
		for (i = 0; i < 4; i++)
			x7_timer_px(m, X7_TIMER_DIGIT_W, X7_TIMER_DIGIT_H, x, y + i);
}

static void x7_timer_vseg(uint8_t *m, int x, int y0, int y1)
{
	int y, i;

	for (y = y0; y <= y1; y++)
		for (i = 0; i < 4; i++)
			x7_timer_px(m, X7_TIMER_DIGIT_W, X7_TIMER_DIGIT_H, x + i, y);
}

static void x7_timer_make_digit(size_t d, int seg)
{
	uint8_t *m = x7_timer_digit[d];

	memset(m, 0, X7_TIMER_DIGIT_W * X7_TIMER_DIGIT_H);
	if (seg & 0x01) x7_timer_hseg(m, 0);
	if (seg & 0x02) x7_timer_vseg(m, 14, 3, 12);
	if (seg & 0x04) x7_timer_vseg(m, 14, 15, 24);
	if (seg & 0x08) x7_timer_hseg(m, 24);
	if (seg & 0x10) x7_timer_vseg(m, 0, 15, 24);
	if (seg & 0x20) x7_timer_vseg(m, 0, 3, 12);
	if (seg & 0x40) x7_timer_hseg(m, 12);
}

static void x7_timer_glass_mask(uint8_t *m)
{
	int x, y;

	memset(m, 0, X7_TIMER_ICON_W * X7_TIMER_ICON_H);
	for (x = 5; x <= 18; x++) {
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, x, 4);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, x, 5);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, x, 18);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, x, 19);
	}
	for (y = 4; y <= 19; y++) {
		int dx = (y - 4) * 11 / 15;

		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, 6 + dx, y);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, 7 + dx, y);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, 17 - dx, y);
		x7_timer_px(m, X7_TIMER_ICON_W, X7_TIMER_ICON_H, 16 - dx, y);
	}
}

static void x7_timer_prime_mask(uint8_t *m)
{
	int y;

	memset(m, 0, X7_TIMER_PRIME_W * X7_TIMER_PRIME_H);
	for (y = 0; y < X7_TIMER_PRIME_H; y++) {
		int x = y * 3 / (X7_TIMER_PRIME_H - 1);

		x7_timer_px(m, X7_TIMER_PRIME_W, X7_TIMER_PRIME_H, x, y);
		x7_timer_px(m, X7_TIMER_PRIME_W, X7_TIMER_PRIME_H, x + 1, y);
		if (x + 2 < X7_TIMER_PRIME_W)
			x7_timer_px(m, X7_TIMER_PRIME_W, X7_TIMER_PRIME_H, x + 2, y);
	}
}

static void x7_timer_init(void)
{
	static const int segs[10] = {
		0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
	};
	int i, y;

	x7_timer_ready = 1;
	for (i = 0; i < 10; i++)
		x7_timer_make_digit((size_t)i, segs[i]);
	x7_timer_glass_mask(x7_timer_glass);
	x7_timer_prime_mask(x7_timer_prime);

	for (y = 0; y < X7_TIMER_H; y++) {
		int dy2, dx2;

		if (y < X7_TIMER_R)
			dy2 = 2 * X7_TIMER_R - (2 * y + 1);
		else
			dy2 = (2 * y + 1) - 2 * (X7_TIMER_H - X7_TIMER_R);
		dx2 = x7_osd_isqrt(4 * X7_TIMER_R * X7_TIMER_R - dy2 * dy2);
		x7_timer_x0[y] = (int16_t)((2 * X7_TIMER_R - dx2) / 2);
		x7_timer_x1[y] = (int16_t)((2 * (X7_TIMER_W - X7_TIMER_R) + dx2 + 1) / 2);
		if (x7_timer_x0[y] < 0)
			x7_timer_x0[y] = 0;
		if (x7_timer_x1[y] > X7_TIMER_W)
			x7_timer_x1[y] = X7_TIMER_W;
	}
}

/* the colour at (px, py), relative to the banner's top left corner */
static int x7_timer_pixel(int minutes, int px, int py, uint16_t *out)
{
	int n = x7_timer_ndigits(minutes);
	int content_w = 40 + n * X7_TIMER_STRIDE;
	int cx = (X7_TIMER_W - content_w) / 2;
	int dx = cx + 34;
	int prime_x = dx + n * X7_TIMER_STRIDE + 1;
	uint16_t digit_col = minutes <= 2 ? x7_osd_fill : x7_osd_white;
	int ix, iy;

	if (px < 0 || px >= X7_TIMER_W || py < 0 || py >= X7_TIMER_H)
		return 0;
	if (px < x7_timer_x0[py] || px >= x7_timer_x1[py])
		return 0;

	ix = px - cx;
	iy = py - X7_TIMER_ICON_Y;
	if (ix >= 0 && ix < X7_TIMER_ICON_W && iy >= 0 && iy < X7_TIMER_ICON_H &&
	    x7_timer_glass[iy * X7_TIMER_ICON_W + ix]) {
		*out = x7_osd_white;
		return 1;
	}
	if (py >= X7_TIMER_DIGIT_Y && py < X7_TIMER_DIGIT_Y + X7_TIMER_DIGIT_H && px >= dx &&
	    px < dx + n * X7_TIMER_STRIDE - 2) {
		int d = (px - dx) / X7_TIMER_STRIDE;
		int lx = (px - dx) % X7_TIMER_STRIDE;
		int value = n == 2 && d == 0 ? minutes / 10 : minutes % 10;

		if (lx < X7_TIMER_DIGIT_W &&
		    x7_timer_digit[value]
			[(py - X7_TIMER_DIGIT_Y) * X7_TIMER_DIGIT_W + lx]) {
			*out = digit_col;
			return 1;
		}
	}
	if (px >= prime_x && px < prime_x + X7_TIMER_PRIME_W &&
	    py >= X7_TIMER_PRIME_Y && py < X7_TIMER_PRIME_Y + X7_TIMER_PRIME_H &&
	    x7_timer_prime[(py - X7_TIMER_PRIME_Y) * X7_TIMER_PRIME_W + px - prime_x]) {
		*out = digit_col;
		return 1;
	}

	*out = x7_osd_surface;
	return 1;
}

void x7_timer_command(int minutes)
{
	x7_timer.seq++;
	x7_timer.minutes = minutes;
	x7_timer.done = 0;
	x7_timer.until = x7_ticks_ms() + X7_TIMER_HOLD_MS;
}

static int x7_timer_state(int *alpha, int *minutes)
{
	unsigned int now, left;

	if (!x7_timer.seq)
		return 0;
	now = x7_ticks_ms();
	if ((int)(now - x7_timer.until) < 0) {
		*alpha = 255;
		*minutes = x7_timer.minutes;
		return 1;
	}
	left = now - x7_timer.until;
	if (left >= X7_TIMER_FADE_MS) {
		x7_timer.done = 1;
		return 0;
	}
	*alpha = 255 - (int)(left * 255 / X7_TIMER_FADE_MS);
	*minutes = x7_timer.minutes;
	return 1;
}

/* the bands are not repainted every frame, so a banner that reached one
 * is wiped on both pages when it ends */
static void x7_timer_erase_bands(int oy, int oh)
{
	int page, x, y;

	for (page = 0; page < fb_pages; page++) {
		volatile uint32_t *base = fb_page(page);

		for (y = 0; y < X7_TIMER_H; y++) {
			int sy = X7_TIMER_Y + y;

			if (sy >= oy && sy < oy + oh)
				continue;
			{
				volatile uint16_t *row = (volatile uint16_t *)(base +
					(unsigned int)sy * x7_fb_pitch32);
				for (x = 0; x < X7_TIMER_W; x++)
					row[X7_TIMER_X + x] = 0;
			}
		}
	}
}

void x7_timer_draw(int hw, int sw, int sh, int ox, int oy, int ow, int oh)
{
	int alpha, minutes, rx, ry, rw, rh, x, y;
	int mapx[202], mapy[50];
	int px = X7_TIMER_X, py = X7_TIMER_Y;
	uint16_t row[202];

	if (!x7_timer.seq || x7_timer.done) {
		x7_timer.drawn = 0;
		return;
	}
	if (!x7_timer_ready)
		x7_timer_init();
	/* the banner uses the pill's colours; it may be the first overlay */
	if (!x7_osd_ready)
		x7_osd_init();
	if (!x7_fb) {
		x7_timer.drawn = 0;
		return;
	}

	if (!x7_timer_state(&alpha, &minutes)) {
		if (x7_timer.drawn && !hw && oh > 0)
			x7_timer_erase_bands(oy, oh);
		x7_timer.drawn = 0;
		return;
	}

	if (hw) {
		int x0, x1, y0, y1;

		if (sw <= 0 || sh <= 0 || ow <= 0 || oh <= 0) {
			x7_timer.drawn = 0;
			return;
		}
		/* the display only shows its window: move the banner inside */
		if (px < ox)
			px = ox;
		if (px + X7_TIMER_W > ox + ow)
			px = ox + ow - X7_TIMER_W;
		if (py < oy)
			py = oy;
		if (py + X7_TIMER_H > oy + oh)
			py = oy + oh - X7_TIMER_H;
		x0 = ((px - ox) * sw + ow - 1) / ow;
		x1 = ((px + X7_TIMER_W - ox) * sw + ow - 1) / ow;
		y0 = ((py - oy) * sh + oh - 1) / oh;
		y1 = ((py + X7_TIMER_H - oy) * sh + oh - 1) / oh;
		x0 &= ~1;
		if (x1 & 1)
			x1++;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > sw) x1 = sw;
		if (y1 > sh) y1 = sh;
		if (x1 - x0 <= 0 || y1 - y0 <= 0) {
			x7_timer.drawn = 0;
			return;
		}
		if (x1 - x0 > 202 || y1 - y0 > 50) {
			x7_timer.drawn = 0;
			return;
		}
		rx = x0;
		ry = y0;
		rw = x1 - x0;
		rh = y1 - y0;
		for (x = 0; x < rw; x++)
			mapx[x] = ox + ((2 * (x0 + x) + 1) * ow) / (2 * sw);
		for (y = 0; y < rh; y++)
			mapy[y] = oy + ((2 * (y0 + y) + 1) * oh) / (2 * sh);
	} else {
		rx = px;
		ry = py;
		rw = X7_TIMER_W;
		rh = X7_TIMER_H;
		for (x = 0; x < rw; x++)
			mapx[x] = px + x;
		for (y = 0; y < rh; y++)
			mapy[y] = py + y;
	}

	for (y = 0; y < rh; y++) {
		volatile uint16_t *d16 = (volatile uint16_t *)(x7_fb +
			(unsigned int)(ry + y) * x7_fb_pitch32) + rx;
		volatile uint32_t *d32 = (volatile uint32_t *)d16;

		for (x = 0; x < rw; x++) {
			uint16_t c;

			if (!x7_timer_pixel(minutes, mapx[x] - px,
					    mapy[y] - py, &c))
				row[x] = d16[x];	/* the rounded ends */
			else if (alpha >= 255)
				row[x] = c;
			else
				row[x] = x7_osd_blend(c, d16[x], alpha);
		}
		for (x = 0; x < rw; x += 2)
			d32[x / 2] = (uint32_t)row[x] |
				((uint32_t)row[x + 1] << 16);
	}

	x7_timer.drawn = 1;
	x7_timer.drawn_alpha = alpha;
	x7_timer.drawn_minutes = minutes;
}

int x7_timer_needs_frame(void)
{
	int alpha, minutes;

	if (!x7_timer.seq)
		return 0;
	if (x7_timer.done)
		return x7_timer.drawn;
	if (!x7_timer_state(&alpha, &minutes))
		return x7_timer.drawn;
	if (!x7_timer.drawn)
		return 1;
	return alpha != x7_timer.drawn_alpha ||
	       minutes != x7_timer.drawn_minutes;
}

int x7_timer_wait_ms(void)
{
	unsigned int now;
	int left;

	if (!x7_timer.seq)
		return -1;
	if (x7_timer.done)
		return -1;
	now = x7_ticks_ms();
	left = (int)(x7_timer.until - now);
	if (left > 0)
		return x7_timer.drawn ? left : 0;
	if (-left >= X7_TIMER_FADE_MS)
		return -1;
	return 16;	/* the next fade step */
}

/* ===================================================== buttons */

#define PAD_NAME "X7 Game Gamepad"
#define MAX_IN 8
#define LONG_BITS (sizeof(long) * 8)
#define TEST_BIT(a, n) (((a)[(n) / LONG_BITS] >> ((n) % LONG_BITS)) & 1)

static int in_fd[MAX_IN];
static int n_in = 0;
static int have_pad = 0;   /* in_fd[0] is the virtual pad (and the only fd) */
static uint32_t held = 0;
/* buttons held across a SIGCONT: pressed for the frontend's menu, hidden
 * from the game until released */
static uint32_t resume_mask = 0;
static unsigned int last_scan_ms = 0;
/* SIGCONT seen: the frontend let go of the pad, so the releases that
 * happened while it had it never reached us; read the devices again */
static volatile sig_atomic_t input_resync = 0;

#define X7B_ALL (X7B_B | X7B_A | X7B_X | X7B_Y | X7B_L1 | X7B_R1 | \
		 X7B_L2 | X7B_R2 | X7B_SELECT | X7B_START | X7B_FN | \
		 X7B_UP | X7B_DOWN | X7B_LEFT | X7B_RIGHT)

static uint32_t key_bit(unsigned int code)
{
	switch (code) {
	case BTN_SOUTH:      return X7B_B;
	case BTN_EAST:       return X7B_A;
	case BTN_NORTH:      return X7B_X;
	case BTN_WEST:       return X7B_Y;
	case BTN_TL:         return X7B_L1;
	case BTN_TR:         return X7B_R1;
	case BTN_TL2:        return X7B_L2;
	case BTN_TR2:        return X7B_R2;
	case BTN_SELECT:     return X7B_SELECT;
	case BTN_START:      return X7B_START;
	case BTN_MODE:       return X7B_FN;
	case BTN_DPAD_UP:    return X7B_UP;
	case BTN_DPAD_DOWN:  return X7B_DOWN;
	case BTN_DPAD_LEFT:  return X7B_LEFT;
	case BTN_DPAD_RIGHT: return X7B_RIGHT;
	}
	return 0;
}

static void set_hat(unsigned int axis, int value)
{
	if (axis == ABS_HAT0X) {
		held &= ~(X7B_LEFT | X7B_RIGHT);
		if (value < 0) held |= X7B_LEFT;
		else if (value > 0) held |= X7B_RIGHT;
	} else if (axis == ABS_HAT0Y) {
		held &= ~(X7B_UP | X7B_DOWN);
		if (value < 0) held |= X7B_UP;
		else if (value > 0) held |= X7B_DOWN;
	}
}

/* the buttons one device reports as held now */
static uint32_t device_held(int fd)
{
	unsigned long keys[(KEY_MAX + LONG_BITS) / LONG_BITS];
	struct input_absinfo abs;
	uint32_t mask = 0;
	unsigned int c;

	memset(keys, 0, sizeof(keys));
	if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) >= 0) {
		for (c = BTN_MISC; c <= BTN_DPAD_RIGHT; c++) {
			uint32_t b = key_bit(c);
			if (b && TEST_BIT(keys, c))
				mask |= b;
		}
	}
	if (ioctl(fd, EVIOCGABS(ABS_HAT0X), &abs) >= 0) {
		if (abs.value < 0) mask |= X7B_LEFT;
		else if (abs.value > 0) mask |= X7B_RIGHT;
	}
	if (ioctl(fd, EVIOCGABS(ABS_HAT0Y), &abs) >= 0) {
		if (abs.value < 0) mask |= X7B_UP;
		else if (abs.value > 0) mask |= X7B_DOWN;
	}
	return mask;
}

/* after SYN_DROPPED (or on open): read the device's current state */
static void resync(int fd)
{
	held = (held & ~X7B_ALL) | device_held(fd);
}

/* Read every open device; used after SIGCONT, when the frontend that had
 * grabbed the pad let go of it and releases were swallowed. */
static void resync_all(void)
{
	uint32_t mask = 0;
	int i;

	for (i = 0; i < n_in; i++)
		mask |= device_held(in_fd[i]);
	held = mask;
}

static void close_inputs(void)
{
	while (n_in > 0)
		close(in_fd[--n_in]);
	have_pad = 0;
	held = 0;
}

/* want_pad: opens the virtual pad only (returns its fd, -1 if absent);
 * else adds every device with pad buttons except the virtual pad to
 * in_fd[] (returns how many fds are open) */
static int scan_inputs(int want_pad)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int found = -1;

	if (!d)
		return want_pad ? -1 : n_in;
	while ((e = readdir(d))) {
		unsigned long keys[(KEY_MAX + LONG_BITS) / LONG_BITS];
		char path[300], name[96] = "";
		int fd, ok;

		if (strncmp(e->d_name, "event", 5))
			continue;
		if (!want_pad && n_in >= MAX_IN)
			break;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
		memset(keys, 0, sizeof(keys));
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
		if (want_pad)
			ok = !strcmp(name, PAD_NAME);
		else
			ok = strcmp(name, PAD_NAME) &&
			     (TEST_BIT(keys, BTN_SOUTH) || TEST_BIT(keys, BTN_DPAD_UP));
		if (!ok) {
			close(fd);
			continue;
		}
		printf("x7: buttons from %s (%s)\n", path, name);
		if (want_pad) {
			found = fd;
			break;
		}
		in_fd[n_in++] = fd;
		resync(fd);
	}
	closedir(d);
	return want_pad ? found : n_in;
}

/* the virtual pad replaces whatever raw devices were open */
static int use_pad(void)
{
	int fd = scan_inputs(1);

	if (fd < 0)
		return 0;
	close_inputs();
	in_fd[0] = fd;
	n_in = 1;
	have_pad = 1;
	resync(fd);
	return 1;
}

void x7_input_init(int wait_ms)
{
	unsigned int end = x7_ticks_ms() + (unsigned int)wait_ms;

	close_inputs();
	for (;;) {
		if (use_pad())
			break;
		if ((int)(x7_ticks_ms() - end) >= 0) {
			/* raw buttons until the pad shows up (see x7_input_poll) */
			scan_inputs(0);
			break;
		}
		usleep(100000);
	}
	if (!n_in)
		fprintf(stderr, "x7: no gamepad found\n");
	last_scan_ms = x7_ticks_ms();
}

void x7_input_shutdown(void)
{
	close_inputs();
}

uint32_t x7_input_poll(void)
{
	struct input_event ev[32];
	int i, j;

	if (input_resync) {
		input_resync = 0;
		resync_all();
		/* whatever is still held now was pressed for the frontend's
		 * menu: hide it until it is released */
		resume_mask = held;
	}

	for (i = 0; i < n_in; i++) {
		for (;;) {
			ssize_t r = read(in_fd[i], ev, sizeof(ev));
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0) {
				if (r < 0 && errno != EAGAIN) {
					/* device gone (x7-padd restarted?) */
					close(in_fd[i]);
					in_fd[i] = in_fd[--n_in];
					have_pad = 0;
					held = 0;
					i--;
				}
				break;
			}
			for (j = 0; j < (int)(r / sizeof(ev[0])); j++) {
				if (ev[j].type == EV_KEY) {
					uint32_t b = key_bit(ev[j].code);
					if (b) {
						if (ev[j].value)
							held |= b;
						else
							held &= ~b;
					}
				} else if (ev[j].type == EV_ABS) {
					set_hat(ev[j].code, ev[j].value);
				} else if (ev[j].type == EV_SYN && ev[j].code == SYN_DROPPED) {
					resync(in_fd[i]);
				}
			}
		}
	}

	/* Not on the virtual pad (missing at start, or x7-padd restarted):
	 * look for it once a second and switch to it; meanwhile the raw
	 * button devices, reopened if they went away too. */
	if (!have_pad && (unsigned int)(x7_ticks_ms() - last_scan_ms) >= 1000) {
		last_scan_ms = x7_ticks_ms();
		if (!use_pad() && n_in == 0)
			scan_inputs(0);
	}
	return x7_input_resume_mask(held, &resume_mask);
}

/* ===================================================== signals */

static volatile sig_atomic_t quit_requested = 0;
/* self-pipe: on_quit_signal() writes a byte, x7_input_wait() polls the read
 * end, so a SIGTERM that comes just before poll() still wakes it */
static int quit_pipe[2] = { -1, -1 };

uint32_t x7_input_wait(int timeout_ms, int extra_fd)
{
	struct pollfd pfd[MAX_IN + 2];
	int i, n = 0;

	/* without the pad, wake up at least once a second to look for it */
	if (!have_pad && (timeout_ms < 0 || timeout_ms > 1000))
		timeout_ms = 1000;
	for (i = 0; i < n_in; i++) {
		pfd[n].fd = in_fd[i];
		pfd[n].events = POLLIN;
		pfd[n++].revents = 0;
	}
	/* SIGCONT is process-directed and may be handled by another thread
	 * (the CD audio player), so waking on the command itself is what
	 * makes the menu answer promptly. The caller reads it right after. */
	if (extra_fd >= 0) {
		pfd[n].fd = extra_fd;
		pfd[n].events = POLLIN;
		pfd[n++].revents = 0;
	}
	if (quit_pipe[0] >= 0) {
		pfd[n].fd = quit_pipe[0];
		pfd[n].events = POLLIN;
		pfd[n++].revents = 0;
	}
	/* a signal arriving during poll() interrupts it; one arriving before
	 * makes the pipe readable (it is never drained: once asked to quit,
	 * every later wait returns at once) */
	if (!quit_requested)
		poll(pfd, (nfds_t)n, timeout_ms);
	return x7_input_poll();
}

int x7_quit_requested(void)
{
	return quit_requested;
}

static void emergency_cleanup(void)
{
	sioEmergencyFlushMcds();
	x7_video_restore();
}

static void on_quit_signal(int sig)
{
	int saved_errno = errno;

	(void)sig;
	if (quit_pipe[1] >= 0 && write(quit_pipe[1], "q", 1) < 0) {
		/* pipe full: it is readable already */
	}
	errno = saved_errno;
	if (!quit_requested) {
		quit_requested = 1;
		/* the main loop exits within a frame, or within 2 s when a game
		 * is writing a memory card; if it is stuck, SIGALRM finishes the
		 * job (X7 Game's shutdown waits 5 s) */
		alarm(4);
	}
}

static void on_alarm(int sig)
{
	static const char msg[] = "x7: no clean exit within 4 s, forcing it\n";
	(void)sig;
	if (write(2, msg, sizeof(msg) - 1) < 0) { /* nothing to do */ }
	emergency_cleanup();
	_exit(1);
}

/* "x7: crash sig=0000000b addr=... pc=... ra=..." on stderr: the faulting
 * instruction and its caller, to look up in the binary's symbols (nm -n).
 * write() only: a crash handler may not use stdio. */
static void crash_report(int sig, const siginfo_t *si, const void *ctx)
{
	static const char hex[] = "0123456789abcdef";
	static const char *const names[4] = { "x7: crash sig=", " addr=", " pc=", " ra=" };
	const ucontext_t *uc = ctx;
	uint32_t v[4];
	char buf[96];
	int i, k, n = 0;

	v[0] = (uint32_t)sig;
	v[1] = si ? (uint32_t)(uintptr_t)si->si_addr : 0;
	v[2] = uc ? (uint32_t)uc->uc_mcontext.pc : 0;
	v[3] = uc ? (uint32_t)uc->uc_mcontext.gregs[31] : 0;
	for (i = 0; i < 4; i++) {
		const char *nm = names[i];

		while (*nm)
			buf[n++] = *nm++;
		for (k = 28; k >= 0; k -= 4)
			buf[n++] = hex[(v[i] >> k) & 15];
	}
	buf[n++] = '\n';
	if (write(2, buf, n) < 0) { /* nothing to do */ }
}

static void on_crash(int sig, siginfo_t *si, void *ctx)
{
	crash_report(sig, si, ctx);
	emergency_cleanup();
	signal(sig, SIG_DFL);
	raise(sig);
	_exit(128 + sig);
}

/* The frontend continues us after its menu; it had grabbed the pad, so any
 * release during that time was never reported to us. The signal may be
 * taken by any thread (CD audio plays in one), so it only leaves a note;
 * x7_input_poll() asks the devices on the next frame, and the command FIFO
 * is what wakes the menu's poll. */
static void on_cont(int sig)
{
	(void)sig;
	input_resync = 1;
}

void x7_signals_init(void)
{
	struct sigaction sa;
	static const int quit_sigs[] = { SIGTERM, SIGINT, SIGHUP, SIGQUIT };
	static const int crash_sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
	unsigned int i;

	if (pipe2(quit_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
		perror("x7: pipe2");
		quit_pipe[0] = quit_pipe[1] = -1;
	}

	memset(&sa, 0, sizeof(sa));
	sigemptyset(&sa.sa_mask);

	sa.sa_handler = on_quit_signal;
	sa.sa_flags = SA_RESTART;
	for (i = 0; i < sizeof(quit_sigs) / sizeof(quit_sigs[0]); i++)
		sigaction(quit_sigs[i], &sa, NULL);

	sa.sa_handler = on_cont;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGCONT, &sa, NULL);

	sa.sa_handler = on_alarm;
	sa.sa_flags = 0;
	sigaction(SIGALRM, &sa, NULL);

	/* the crash handler on a stack of its own: a stack overflow is a
	 * crash too, and leaves no room on the normal one */
	{
		static uint8_t crash_stack[32768] __attribute__((aligned(16)));
		stack_t ss;

		ss.ss_sp = crash_stack;
		ss.ss_size = sizeof(crash_stack);
		ss.ss_flags = 0;
		if (sigaltstack(&ss, NULL) < 0)
			perror("x7: sigaltstack");
	}
	sa.sa_sigaction = on_crash;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND | SA_ONSTACK;
	for (i = 0; i < sizeof(crash_sigs) / sizeof(crash_sigs[0]); i++)
		sigaction(crash_sigs[i], &sa, NULL);

	signal(SIGPIPE, SIG_IGN);
}

unsigned int x7_ticks_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned int)ts.tv_sec * 1000u + (unsigned int)(ts.tv_nsec / 1000000);
}
