#ifndef __PSXPORT_H__
#define __PSXPORT_H__

/*
 * PCSX4ALL port for X7 Game on the R36SX (HiChip E3100, MIPS 74Kc, no GPU).
 * Same interface as src/port/sdl/port.h, without SDL: video goes straight
 * to /dev/fb0 (640x480 RGB565), input comes from evdev, audio from the
 * spu_pcsxrearmed ALSA driver.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <sys/types.h>
#include <assert.h>

#ifndef MAXPATHLEN
#define MAXPATHLEN 256
#endif

extern char cheatsdir[MAXPATHLEN];

struct ps1_controller {
	uint8_t id;
	uint8_t joy_right_ax0;
	uint8_t joy_right_ax1;
	uint8_t joy_left_ax0;
	uint8_t joy_left_ax1;
	uint8_t Vib[2];
	uint8_t VibF[2];
	uint8_t pad_mode;
	uint8_t pad_controllertype;
	uint8_t configmode;
};

extern struct ps1_controller player_controller[2];

#define	CONFIG_VERSION	1

INLINE int string_is_empty(const char *data)
{
	return (!data || (*data == '\0')) ? 1 : 0;
}

unsigned get_ticks(void);
void wait_ticks(unsigned s);
void pad_update(void);
unsigned short pad_read(int num);

void video_flip(void);
void video_clear(void);
void port_printf(int x, int y, const char *text);

/* The menu draws into SCREEN, a cached 320x240 RGB565 canvas; video_flip()
 * shows it doubled on the 640x480 screen. Game frames do not use SCREEN:
 * vout_update() (vout_x7.c) writes them straight to the framebuffer. */
extern unsigned short *SCREEN;
extern int SCREEN_WIDTH, SCREEN_HEIGHT;

char *GetMemcardPath(int slot);

int state_load(int slot);
int state_save(int slot);

void update_memcards(int load_mcd);
const char *bios_file_get();
void check_spec_bios();

void Rumble_Init();
int trigger_rumble(uint8_t low, uint8_t high);
int set_rumble_gain(unsigned gain);

int SelectGame();
int GameMenu();

/* Menu buttons for frontend.c (it has no SDL here): the KEY_* bits of
 * frontend.c for the buttons held now. port_menu_keys_reset() forgets the
 * buttons held now until they are released (frontend.c's key_reset()). */
unsigned int port_menu_keys(void);
void port_menu_keys_reset(void);

/* X7_EXTERNAL_MENU=1: the frontend that started the game has its own FN
 * menu, so this one must not claim FN in its footer. */
int x7_external_menu(void);

#endif
