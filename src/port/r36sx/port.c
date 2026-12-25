/*
 * PCSX4ALL port for X7 Game on the R36SX (HiChip E3100: one MIPS 74Kc core
 * at 900 MHz, no GPU, 640x480 screen). Based on src/port/sdl/port.c, with
 * SDL replaced by x7_hw.c (fbdev, evdev, signals) and vout_x7.c (scaling);
 * audio is the spu_pcsxrearmed ALSA driver.
 *
 *   pcsx4all [options] -iso <disc image>     (or just: pcsx4all <disc image>)
 *
 * Buttons: B = Cross, A = Circle, X = Triangle, Y = Square, L1/R1/L2/R2,
 * SELECT, START, D-pad. FN opens the menu (D-pad, A = confirm, B = back,
 * FN = back to the game; "Quit" returns to the game list).
 *
 * With X7_EXTERNAL_MENU=1 in the environment the frontend that starts the
 * game has a menu of its own: FN does nothing in the game and nothing in
 * this menu either (B leaves it), so a tap of FN always belongs to the
 * frontend. The frontend talks to the game over stdin, one command per
 * line, read every frame without blocking while the game runs:
 * SAVE_STATE_SLOT <n>, LOAD_STATE_SLOT <n> (slots 0..99), MENU_TOGGLE (open
 * this menu) and CHEAT_SET <index> <0|1>. /run/x7-emu.info tells it the
 * save state pattern and the cheat file, and /run/x7-emu.cheats the cheat
 * list (M codes, which cannot be switched, are left out); both are
 * rewritten when they change.
 *
 * Paths (directories are created as needed):
 *   BIOS            $PCSX4ALL_BIOS_DIR   (default /share/bios)
 *   memory cards    $PCSX4ALL_SAVE_DIR/memcards (default /share/saves/psx)
 *   save states     $PCSX4ALL_SAVE_DIR/states
 *   settings        $PCSX4ALL_CONFIG_DIR/pcsx4all.cfg (/share/system/pcsx4all)
 *   cheats, PPF     $PCSX4ALL_CONFIG_DIR/cheats, .../patches
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "port.h"
#include "r3000a.h"
#include "psxbios.h"
#include "psxcounters.h"
#include "plugins.h"
#include "plugin_lib.h"
#include "perfmon.h"
#include "cheat.h"
#include "cdrom_hacks.h"
#include "sio.h"
#include "x7_hw.h"
#include "x7_atomic.h"
#include "x7_cmd.h"
#include "x7_bench.h"

#ifdef SPU_PCSXREARMED
#include "spu/spu_pcsxrearmed/spu_config.h"		// To set spu-specific configuration
#endif

// New gpulib from Notaz's PCSX Rearmed handles duties common to GPU plugins
#ifdef USE_GPULIB
#include "gpu/gpulib/gpu.h"
#endif

#ifdef GPU_UNAI
#include "gpu/gpu_unai/gpu.h"
#endif

enum {
	DKEY_SELECT = 0,
	DKEY_L3,
	DKEY_R3,
	DKEY_START,
	DKEY_UP,
	DKEY_RIGHT,
	DKEY_DOWN,
	DKEY_LEFT,
	DKEY_L2,
	DKEY_R2,
	DKEY_L1,
	DKEY_R1,
	DKEY_TRIANGLE,
	DKEY_CIRCLE,
	DKEY_CROSS,
	DKEY_SQUARE,

	DKEY_TOTAL
};

/* frontend.c's menu key bits */
enum {
	MKEY_UP = 0x1, MKEY_LEFT = 0x4, MKEY_DOWN = 0x10, MKEY_RIGHT = 0x40,
	MKEY_START = 1 << 8, MKEY_SELECT = 1 << 9, MKEY_L = 1 << 10, MKEY_R = 1 << 11,
	MKEY_A = 1 << 12, MKEY_B = 1 << 13, MKEY_X = 1 << 14, MKEY_Y = 1 << 15,
};

/* the menu canvas (cached RAM), shown doubled by video_flip() */
static uint16_t menu_canvas[320 * 240] __attribute__((aligned(32)));
unsigned short *SCREEN = menu_canvas;
int SCREEN_WIDTH = 320, SCREEN_HEIGHT = 240;

static uint_fast8_t pcsx4all_initted = false;
static uint_fast8_t emu_running = false;
static uint_fast8_t hle_forced = false;  /* HLE only because no BIOS was found */
/* The player's own choice while a state goes on with the other BIOS, see
 * load_outside(); -1: the one in use is the player's */
static int hle_own = -1;
/* The state that waits until the CPU loop is left, see load_outside() */
static int wait_slot = -1;
static uint_fast8_t wait_bios;		/* it needs the other BIOS */
static uint_fast8_t wait_over;		/* state_load() loads it now */
static int wait_frames;
void config_load();
void config_save();
void update_window_size(int w, int h, uint_fast8_t ntsc_fix);

static void pcsx4all_exit(void)
{
	if (pcsx4all_initted == true) {
		// Flush, sync and close memory card files opened for writing
		sioSyncMcds();
		// unload cheats
		cheat_unload();
	}

	// Store config to file
	config_save();

	// The screen and the console go back to the game list first, in case
	//  the plugin shutdown below goes wrong
	x7_video_restore();
	x7_input_shutdown();

	if (pcsx4all_initted == true) {
		ReleasePlugins();
		psxShutdown();
	}
	fflush(stdout);
}

/* exit cleanly (memory cards, settings, screen: see pcsx4all_exit()) */
static void quit_now(void)
{
	printf("Quit requested, exiting.\n");

	/* A save or load that was held back for a memory card write is not
	 * lost on quit: the card is idle here (check_quit() waits for it,
	 * up to 2 s), so the queue is drained. It stops at a card that is
	 * still busy (its write is stuck past that grace), and is bounded
	 * by what can be queued. */
	x7_cmd_drain_states();

	exit(0);
}

/* SIGTERM & co (power-off): exit, but let a game that is writing a memory
 * card finish its save first, for up to 2 s (the signal handler's watchdog
 * forces the exit after 4 s, X7 Game's shutdown waits 5 s) */
#define QUIT_MCD_GRACE_MS 2000

static void check_quit(void)
{
	static unsigned int quit_since = 0;
	unsigned int now;

	if (!x7_quit_requested())
		return;
	now = x7_ticks_ms() | 1;
	if (!quit_since) {
		quit_since = now;
		if (sioMcdBusy())
			printf("Quit requested while a memory card is being written: "
			       "waiting for the save to finish\n");
	}
	if (!sioMcdBusy() || (unsigned int)(now - quit_since) >= QUIT_MCD_GRACE_MS)
		quit_now();
}

static char McdPath1[MAXPATHLEN] = "";
static char McdPath2[MAXPATHLEN] = "";
static char BiosFile[MAXPATHLEN] = "";

static char homedir[MAXPATHLEN];
static char savedir[MAXPATHLEN];
static char memcardsdir[MAXPATHLEN];
static char biosdir[MAXPATHLEN];
static char patchesdir[MAXPATHLEN];
char sstatesdir[MAXPATHLEN];
char cheatsdir[MAXPATHLEN];

/* mkdir -p */
static void make_dirs(const char *path)
{
	char tmp[MAXPATHLEN];
	char *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		printf("Warning: cannot create directory %s: %s\n", tmp, strerror(errno));
}

static const char *env_or(const char *name, const char *def)
{
	const char *v = getenv(name);
	return (v && *v) ? v : def;
}

static void setup_paths()
{
	snprintf(homedir, sizeof(homedir), "%s",
		 env_or("PCSX4ALL_CONFIG_DIR", "/share/system/pcsx4all"));
	snprintf(savedir, sizeof(savedir), "%s",
		 env_or("PCSX4ALL_SAVE_DIR", "/share/saves/psx"));
	snprintf(biosdir, sizeof(biosdir), "%s",
		 env_or("PCSX4ALL_BIOS_DIR", "/share/bios"));

	snprintf(sstatesdir, sizeof(sstatesdir), "%s/states", savedir);
	snprintf(memcardsdir, sizeof(memcardsdir), "%s/memcards", savedir);
	snprintf(patchesdir, sizeof(patchesdir), "%s/patches", homedir);
	snprintf(cheatsdir, sizeof(cheatsdir), "%s/cheats", homedir);

	make_dirs(homedir);
	make_dirs(sstatesdir);
	make_dirs(memcardsdir);
	make_dirs(biosdir);
	make_dirs(patchesdir);
	make_dirs(cheatsdir);
}

static int dir_exists(const char *path)
{
	struct stat st;
	return path && *path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void default_lastdir(void)
{
	const char *home = getenv("HOME");

	if (dir_exists("/share/roms/psx"))
		strcpy(Config.LastDir, "/share/roms/psx");
	else if (dir_exists("/share/roms"))
		strcpy(Config.LastDir, "/share/roms");
	else if (dir_exists("/share"))
		strcpy(Config.LastDir, "/share");
	else if (dir_exists(home))
		snprintf(Config.LastDir, sizeof(Config.LastDir), "%s", home);
	else
		strcpy(Config.LastDir, "/");
}

void probe_lastdir()
{
	if (!dir_exists(Config.LastDir))
		default_lastdir();
}

/* Case-insensitive look-up of 'name' in the BIOS directory; a file of at
 * least 512 KiB counts. */
static int bios_present(const char *name)
{
	DIR *d;
	struct dirent *e;
	int found = 0;

	if (string_is_empty(name) || !(d = opendir(Config.BiosDir)))
		return 0;
	while (!found && (e = readdir(d))) {
		if (!strcasecmp(e->d_name, name)) {
			char path[MAXPATHLEN * 2];
			struct stat st;
			snprintf(path, sizeof(path), "%s/%s", Config.BiosDir, e->d_name);
			found = stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
				st.st_size >= 0x80000;
		}
	}
	closedir(d);
	return found;
}

/* BIOS files tried in this order when the configured one is missing */
static const char *const known_bios[] = {
	"scph1001.bin", "scph5501.bin", "scph7001.bin", "scph7501.bin",
	"scph101.bin", "scph1000.bin", "scph3000.bin", "scph3500.bin",
	"scph5000.bin", "scph5500.bin", "scph7000.bin", "scph7500.bin",
	"scph9000.bin", "scph100.bin", "scph5502.bin", "scph5552.bin",
	"scph7002.bin", "scph7502.bin", "scph9002.bin", "scph102.bin",
	"scph1002.bin", "scph5002.bin", "psxonpsp660.bin", "ps1_rom.bin",
	NULL
};

/* Real BIOS when one is in the BIOS directory, else the HLE BIOS for this
 * run (without changing the saved setting). */
static void choose_bios(void)
{
	int i;

	hle_forced = false;
	if (Config.HLE)
		return;
	if (bios_present(Config.Bios))
		return;
	for (i = 0; known_bios[i]; i++) {
		if (bios_present(known_bios[i])) {
			printf("BIOS %s not found, using %s\n", Config.Bios, known_bios[i]);
			strcpy(Config.Bios, known_bios[i]);
			return;
		}
	}
	printf("No BIOS in %s (looked for %s, scph5501.bin, scph7001.bin, ...): "
	       "using the HLE BIOS.\n", Config.BiosDir, Config.Bios);
	Config.HLE = 1;
	hle_forced = true;
}

#ifdef PSXREC
extern uint32_t cycle_multiplier; // in mips/recompiler.cpp
#endif

static void config_path(char *buf, size_t size)
{
	snprintf(buf, size, "%s/pcsx4all.cfg", homedir);
}

void config_load()
{
	FILE *f;
	char config[MAXPATHLEN + 16];
	char line[MAXPATHLEN + 8 + 1];
	int lineNum = 0;

	config_path(config, sizeof(config));
	f = fopen(config, "r");

	if (f == NULL) {
		printf("No config file \"%s\" yet, using defaults.\n", config);
		return;
	}

	while (fgets(line, sizeof(line), f)) {
		char *arg = strchr(line, ' ');
		int value;

		++lineNum;

		if (!arg) {
			continue;
		}

		*arg = '\0';
		arg++;

		if (lineNum == 1) {
			if (!strcmp(line, "CONFIG_VERSION")) {
				sscanf(arg, "%d", &value);
				if (value == CONFIG_VERSION) {
					continue;
				} else {
					printf("Incompatible config version for \"%s\"."
					       "Required: %d. Found: %d. Ignoring.\n",
					       config, CONFIG_VERSION, value);
					break;
				}
			}

			printf("Incompatible config format for \"%s\"."
			       "Ignoring.\n", config);
			break;
		}

		if (!strcmp(line, "Xa")) {
			sscanf(arg, "%d", &value);
			Config.Xa = value;
		} else if (!strcmp(line, "Mdec")) {
			sscanf(arg, "%d", &value);
			Config.Mdec = value;
		} else if (!strcmp(line, "PsxAuto")) {
			sscanf(arg, "%d", &value);
			Config.PsxAuto = value;
		} else if (!strcmp(line, "Cdda")) {
			sscanf(arg, "%d", &value);
			Config.Cdda = value;
		} else if (!strcmp(line, "HLE")) {
			sscanf(arg, "%d", &value);
			Config.HLE = value;
		} else if (!strcmp(line, "SlowBoot")) {
			sscanf(arg, "%d", &value);
			Config.SlowBoot = value;
		} else if (!strcmp(line, "AnalogArrow")) {
			sscanf(arg, "%d", &value);
			Config.AnalogArrow = value;
		} else if (!strcmp(line, "Analog_Mode")) {
			sscanf(arg, "%d", &value);
			Config.AnalogMode = value;
		} else if (!strcmp(line, "AnalogDigital")) {
			sscanf(arg, "%d", &value);
			Config.AnalogDigital = value;
		} else if (!strcmp(line, "RCntFix")) {
			sscanf(arg, "%d", &value);
			Config.RCntFix = value;
		} else if (!strcmp(line, "VSyncWA")) {
			sscanf(arg, "%d", &value);
			Config.VSyncWA = value;
		} else if (!strcmp(line, "Cpu")) {
			sscanf(arg, "%d", &value);
			Config.Cpu = value;
		} else if (!strcmp(line, "PsxType")) {
			sscanf(arg, "%d", &value);
			Config.PsxType = value;
		} else if (!strcmp(line, "McdSlot1")) {
			sscanf(arg, "%d", &value);
			Config.McdSlot1 = value;
		} else if (!strcmp(line, "McdSlot2")) {
			sscanf(arg, "%d", &value);
			Config.McdSlot2 = value;
		} else if (!strcmp(line, "SpuIrq")) {
			sscanf(arg, "%d", &value);
			Config.SpuIrq = value;
		} else if (!strcmp(line, "SyncAudio")) {
			sscanf(arg, "%d", &value);
			Config.SyncAudio = value;
		} else if (!strcmp(line, "SpuUpdateFreq")) {
			sscanf(arg, "%d", &value);
			if (value < SPU_UPDATE_FREQ_MIN || value > SPU_UPDATE_FREQ_MAX)
				value = SPU_UPDATE_FREQ_DEFAULT;
			Config.SpuUpdateFreq = value;
		} else if (!strcmp(line, "ForcedXAUpdates")) {
			sscanf(arg, "%d", &value);
			if (value < FORCED_XA_UPDATES_MIN || value > FORCED_XA_UPDATES_MAX)
				value = FORCED_XA_UPDATES_DEFAULT;
			Config.ForcedXAUpdates = value;
		} else if (!strcmp(line, "ShowFps")) {
			sscanf(arg, "%d", &value);
			Config.ShowFps = value;
		} else if (!strcmp(line, "FrameLimit")) {
			sscanf(arg, "%d", &value);
			Config.FrameLimit = value;
		} else if (!strcmp(line, "FrameSkip")) {
			sscanf(arg, "%d", &value);
			if (value < FRAMESKIP_MIN || value > FRAMESKIP_MAX)
				value = FRAMESKIP_OFF;
			Config.FrameSkip = value;
		}
#ifdef SPU_PCSXREARMED
		else if (!strcmp(line, "SpuUseInterpolation")) {
			sscanf(arg, "%d", &value);
			spu_config.iUseInterpolation = value;
		} else if (!strcmp(line, "SpuUseReverb")) {
			sscanf(arg, "%d", &value);
			spu_config.iUseReverb = value;
		} else if (!strcmp(line, "SpuVolume")) {
			sscanf(arg, "%d", &value);
			if (value > 1024) value = 1024;
			if (value < 0) value = 0;
			spu_config.iVolume = value;
		}
#endif
		else if (!strcmp(line, "LastDir")) {
			int len = strlen(arg);

			if (len == 0 || len > sizeof(Config.LastDir) - 1) {
				continue;
			}

			if (arg[len-1] == '\n') {
				arg[len-1] = '\0';
			}

			strcpy(Config.LastDir, arg);
		} else if (!strcmp(line, "Bios")) {
			int len = strlen(arg);

			if (len == 0 || len > sizeof(Config.Bios) - 1) {
				continue;
			}

			if (arg[len-1] == '\n') {
				arg[len-1] = '\0';
			}

			strcpy(Config.Bios, arg);
		}
#ifdef PSXREC
		else if (!strcmp(line, "CycleMultiplier")) {
			sscanf(arg, "%03x", &value);
			cycle_multiplier = value;
		}
#endif
#ifdef GPU_UNAI
		else if (!strcmp(line, "lighting")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.lighting = value;
		} else if (!strcmp(line, "fast_lighting")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.fast_lighting = value;
		} else if (!strcmp(line, "blending")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.blending = value;
		} else if (!strcmp(line, "dithering")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.dithering = value;
		} else if (!strcmp(line, "interlace")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.ilace_force = value;
		} else if (!strcmp(line, "half480")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.half480 = value != 0;
		} else if (!strcmp(line, "halfwidth")) {
			sscanf(arg, "%d", &value);
			gpu_unai_config_ext.pixel_skip = value != 0;
		}
#endif
	}

	fclose(f);
}

void config_save()
{
	FILE *f;
	char config[MAXPATHLEN + 16];
	extern uint_fast8_t ishack_enabled;

	config_path(config, sizeof(config));

	f = fopen(config, "w");

	if (f == NULL) {
		printf("Failed to open config file: \"%s\" for writing.\n", config);
		return;
	}

	if (ishack_enabled == 1)
	{
		Config.VSyncWA = 0;
		/* Default is digital pad */
		Config.AnalogMode = 0;
		Config.RCntFix = 0;
	}

	fprintf(f, "CONFIG_VERSION %d\n"
		   "Xa %d\n"
		   "Mdec %d\n"
		   "PsxAuto %d\n"
		   "Cdda %d\n"
		   "HLE %d\n"
		   "SlowBoot %d\n"
		   "AnalogArrow %d\n"
		   "Analog_Mode %d\n"
		   "RCntFix %d\n"
		   "VSyncWA %d\n"
		   "Cpu %d\n"
		   "PsxType %d\n"
		   "McdSlot1 %d\n"
		   "McdSlot2 %d\n"
		   "SpuIrq %d\n"
		   "SyncAudio %d\n"
		   "SpuUpdateFreq %d\n"
		   "ForcedXAUpdates %d\n"
		   "ShowFps %d\n"
		   "FrameLimit %d\n"
		   "FrameSkip %d\n"
		   "AnalogDigital %d\n",
		   CONFIG_VERSION, Config.Xa, Config.Mdec, Config.PsxAuto, Config.Cdda,
		   /* HLE only because no BIOS was there: keep the user's choice */
		   hle_forced ? 0 : hle_own >= 0 ? hle_own : Config.HLE,
		   Config.SlowBoot, Config.AnalogArrow, Config.AnalogMode,
		   Config.RCntFix, Config.VSyncWA, Config.Cpu, Config.PsxType,
		   Config.McdSlot1, Config.McdSlot2, Config.SpuIrq, Config.SyncAudio,
		   Config.SpuUpdateFreq, Config.ForcedXAUpdates, Config.ShowFps,
		   Config.FrameLimit, Config.FrameSkip, Config.AnalogDigital);

#ifdef SPU_PCSXREARMED
	fprintf(f, "SpuUseInterpolation %d\n", spu_config.iUseInterpolation);
	fprintf(f, "SpuUseReverb %d\n", spu_config.iUseReverb);
	fprintf(f, "SpuVolume %d\n", spu_config.iVolume);
#endif

#ifdef PSXREC
	fprintf(f, "CycleMultiplier %03x\n", cycle_multiplier);
#endif

#ifdef GPU_UNAI
	fprintf(f, "interlace %d\n"
		   "half480 %d\n"
		   "halfwidth %d\n"
		   "lighting %d\n"
		   "fast_lighting %d\n"
		   "blending %d\n"
		   "dithering %d\n",
		   gpu_unai_config_ext.ilace_force,
		   gpu_unai_config_ext.half480,
		   gpu_unai_config_ext.pixel_skip,
		   gpu_unai_config_ext.lighting,
		   gpu_unai_config_ext.fast_lighting,
		   gpu_unai_config_ext.blending,
		   gpu_unai_config_ext.dithering);
#endif

	if (Config.LastDir[0]) {
		fprintf(f, "LastDir %s\n", Config.LastDir);
	}

	if (Config.Bios[0]) {
		fprintf(f, "Bios %s\n", Config.Bios);
	}

	if (fflush(f) == 0)
		fsync(fileno(f));
	fclose(f);
}

/* "<sstatesdir>/<CdromId>.<slot>.sav", or -1 when that does not fit: a cut
 * name would silently save over another game's state instead of failing. */
static int state_name(char *out, size_t size, int slot)
{
	int n = snprintf(out, size, "%s/%s.%d.sav", sstatesdir, CdromId, slot);

	if (n < 0 || (size_t)n >= size)
		return -1;
	return 0;
}

// Returns 0: success, 1: load_outside() will do it, -1: failure
int state_load(int slot)
{
	char savename[512];
	uint_fast8_t hle;

	if (state_name(savename, sizeof(savename), slot) != 0)
		return -1;
	if (FileExists(savename)) {
		/* Saved with the other kind of BIOS: that needs another CPU
		 * loop, so leave this one first. Leave it too while the built-in
		 * BIOS waits for a handler of the game: the state would go on
		 * inside that wait. A second load takes the place of one that
		 * still waits. */
		if (!wait_over &&
		    CheckState(savename, &hle, false, NULL) == CHECKSTATE_SUCCESS &&
		    (!hle != !Config.HLE || wait_slot >= 0 || psxBiosInHandler())) {
			wait_bios = !hle != !Config.HLE;
			wait_slot = slot;
			wait_frames = 0;
			x7_reset_pending = 1;
			psxRegs.io_cycle_counter = 0;
			return 1;
		}
		return LoadState(savename);
	}

	return -1;
}

int state_save(int slot)
{
	char savename[512];
	char tmpname[520];
	int ret;

	if (state_name(savename, sizeof(savename), slot) != 0)
		return -1;
	/* written beside the slot and moved over it only when complete, so a
	 * failed save never destroys the state that was there */
	if (x7_atomic_tmpname(savename, tmpname, sizeof(tmpname)) != 0)
		return -1;
	/* a leftover of a crashed save must not be taken for the new one */
	remove(tmpname);

	ret = SaveState(tmpname);	/* SaveState() fsyncs and closes it */
	if (ret < 0) {
		remove(tmpname);
		return ret;
	}
	if (x7_atomic_commit(tmpname, savename) != 0)
		return -1;
	sync();
	return 0;
}

/* ------------------------------------------------------- frontend channel */

#define X7_INFO_FILE   "/run/x7-emu.info"
#define X7_CHEATS_FILE "/run/x7-emu.cheats"

/* the frontend's cheat list: entry->name starts with the on/M marker and a
 * space ("  Infinite HP", "* Infinite HP", "M Foo"), so it starts at 2 */
static int cheat_list_get(int index, int *on, const char **desc, void *arg)
{
	const cheat_t *ch = cheat_get();

	(void)arg;
	if (!ch || index < 0 || index >= ch->num_entries)
		return -1;
	/* M codes are always on and cannot be switched: nothing to show */
	if (!x7_cmd_cheat_switchable(ch->entries[index].user_enabled))
		return 1;
	*on = ch->entries[index].user_enabled != 0;
	*desc = ch->entries[index].name + 2;
	return 0;
}

static void write_status_files(void)
{
	char pattern[MAXPATHLEN * 4 + 16];
	char cheatfile[MAXPATHLEN * 2];
	const char *state = NULL;
	struct stat st;

	/* the pattern state_save()/state_load() build their names from; a
	 * newline in a path would split the line, so then there is no state
	 * line at all */
	if (x7_cmd_state_pattern(pattern, sizeof(pattern), sstatesdir,
				 CdromId) == 0)
		state = pattern;

	/* the game's own cheat file, else the folder it would live in. A
	 * newline in that path only costs the cheats= line, which
	 * x7_cmd_write_info() drops; the state= line still goes out. */
	snprintf(cheatfile, sizeof(cheatfile), "%s/%s.txt", cheatsdir, CdromId);
	if (stat(cheatfile, &st) != 0)
		snprintf(cheatfile, sizeof(cheatfile), "%s", cheatsdir);

	x7_cmd_write_info(X7_INFO_FILE, "pcsx4all", state, cheatfile);
	x7_cmd_write_cheats(X7_CHEATS_FILE, cheat_list_get, NULL);
}

/* a save or load the frontend asked for: state_save() and state_load()
 * expect the game to be paused the way the menu pauses it. LoadState() then
 * makes psxcounters.c skip the rest of the frame (see EmuUpdate() there). */
static int run_state(int slot, int load, void *arg)
{
	char result[32];
	int ok;

	(void)arg;
	sioSyncMcds();
	emu_running = false;
	pl_pause();
	if (load) {
		ok = state_load(slot);
		if (ok == 1) {	/* not yet: it comes back here for that */
			emu_running = true;
			pl_resume();
			return 0;
		}
		ok = ok == 0;
		if (!ok)
			printf("No save state in slot %d.\n", slot);
	} else {
		ok = state_save(slot) == 0;
		if (!ok)
			printf("Save state to slot %d failed.\n", slot);
	}
	emu_running = true;
	pl_resume();
	/* the frontend at POWER reads this line: without it it waits for the
	 * state file to change and can give up before the save is done */
	snprintf(result, sizeof(result), "%s %d %s", load ? "load" : "save",
		 slot, ok ? "ok" : "fail");
	x7_cmd_write_last(result);
	return ok ? 0 : -1;
}

static int state_busy(void *arg)
{
	(void)arg;
	return sioMcdBusy();
}

static const struct x7_cmd_state_ops state_ops = {
	state_busy, run_state, NULL
};

/* both wait while a memory card is being written, as the menu does */
static void cmd_state_save(int slot)
{
	x7_cmd_queue_state(slot, 0, &state_ops);
}

static void cmd_state_load(int slot)
{
	x7_cmd_queue_state(slot, 1, &state_ops);
}

static uint_fast8_t cheats_changed = false;

static void cmd_cheat_set(int index, int on)
{
	const cheat_t *ch = cheat_get();
	cheat_entry_t *entry;

	/* out of range, or no cheat file for this game */
	if (!ch || index < 0 || index >= ch->num_entries)
		return;
	entry = &ch->entries[index];

	/* as the menu's toggle: M codes are always on and cannot be changed;
	 * the command says the state it wants, the toggle flips it */
	if (x7_cmd_cheat_switchable(entry->user_enabled) &&
	    ((entry->user_enabled != 0) != (on != 0)))
		cheat_toggle(index);

	cheats_changed = true;
}

/* one write for a whole read, however many CHEAT_SET lines it carried */
static void cmd_batch_end(void)
{
	if (!cheats_changed)
		return;
	cheats_changed = false;
	write_status_files();
}

/* ------------------------------------------------------------- buttons */

static uint16_t pad1 = 0xFFFF;
static uint16_t pad2 = 0xFFFF;

/* buttons held when switching between game and menu are ignored until
 * released, so the button that closed the menu does not reach the game */
static uint32_t game_suppress = 0;
static uint32_t menu_suppress = 0;
static uint32_t prev_held = 0;

struct ps1_controller player_controller[2];

void Set_Controller_Mode()
{
	switch (Config.AnalogMode) {
		/* Digital. Required for some games. */
	default: player_controller[0].id = 0x41;
		player_controller[0].pad_mode = 0;
		player_controller[0].pad_controllertype = 0;
		break;
		/* DualAnalog. Some games might misbehave with Dualshock like Descent so this is for those */
	case 1: player_controller[0].id = 0x53;
		player_controller[0].pad_mode = 1;
		player_controller[0].pad_controllertype = 1;
		break;
		/* DualShock, required for Ape Escape. */
	case 2: player_controller[0].id = 0x73;
		player_controller[0].pad_mode = 1;
		player_controller[0].pad_controllertype = 1;
		break;
	}
}

static void pad_init(void)
{
	player_controller[0].id = 0x41;
	player_controller[0].pad_mode = 0;
	player_controller[0].pad_controllertype = 0;

	player_controller[0].joy_left_ax0 = 127;
	player_controller[0].joy_left_ax1 = 127;
	player_controller[0].joy_right_ax0 = 127;
	player_controller[0].joy_right_ax1 = 127;

	player_controller[0].Vib[0] = 0;
	player_controller[0].Vib[1] = 0;
	player_controller[0].VibF[0] = 0;
	player_controller[0].VibF[1] = 0;

	player_controller[0].configmode = 0;

	Set_Controller_Mode();
}

/* menu state */
static uint_fast8_t in_game_menu = false; /* inside GameMenu() */
static uint_fast8_t menu_leave = false;   /* FN pressed: back to the game */
static uint_fast8_t menu_idle = false;    /* the last menu poll found no button */
static uint_fast8_t external_menu = false; /* X7_EXTERNAL_MENU=1: FN is the frontend's */

static void enter_menu(void)
{
	/* not over the BIOS (boot, or a Reset): "Load state" in there calls
	 * LoadState() itself, and psxExecuteBios() would then wait for ever */
	if (!x7_cmd_game_up())
		return;

	//Sync and close any memcard files opened for writing
	sioSyncMcds();

	emu_running = false;
	pl_pause();    // Tell plugin_lib we're pausing emu
	menu_suppress = x7_input_poll();
	menu_idle = false;
	menu_leave = false;
	in_game_menu = true;
	GameMenu();
	in_game_menu = false;
	menu_leave = false;
	emu_running = true;
	game_suppress = x7_input_poll();
	prev_held = game_suppress;
	x7_vout_invalidate();   // the menu covered the black bands too
	pl_resume();    // Tell plugin_lib we're reentering emu (redraws the screen)
	/* cheats may have been toggled in there */
	write_status_files();
}

/* This runs from EmuUpdate(), inside the recompiler: only ask for the
 * reset here. Clearing recRAM now would pull the block being executed
 * out from under the CPU. Force the next branch test and leave. */
static uint_fast8_t x7_reset_busy;

static void cmd_reset(void)
{
	/* one reset at a time: a second RESET during one is ignored */
	if (x7_reset_busy)
		return;
	wait_slot = -1;		/* nor a load that still waits */
	x7_reset_pending = 1;
	psxRegs.io_cycle_counter = 0;
}

/* the player's cheat toggles and the analog mode the game started with;
 * a reset reloads the cheat file and the disc-ID hacks, which must not
 * undo a choice made in this session */
static int *cheat_was;
static char (*cheat_was_name)[37];	/* names go with the toggles: order can change */
static int cheat_was_n;
static int analog_at_start;

static void cheats_forget(void)
{
	free(cheat_was);
	cheat_was = NULL;
	free(cheat_was_name);
	cheat_was_name = NULL;
}

static void cheats_remember(void)
{
	const cheat_t *ch = cheat_get();
	int i;

	cheats_forget();
	cheat_was_n = ch ? ch->num_entries : 0;
	if (cheat_was_n) {
		cheat_was = malloc((size_t)cheat_was_n * sizeof(int));
		cheat_was_name = malloc((size_t)cheat_was_n * sizeof(*cheat_was_name));
	}
	for (i = 0; i < cheat_was_n; i++) {
		if (!cheat_was || !cheat_was_name)
			break;
		cheat_was[i] = ch->entries[i].user_enabled;
		/* name[0] is the on/M marker cheat_toggle() rewrites: remember
		 * the description only, which survives a cheat-file reload.
		 * name+2 is at most 34 chars, the copy holds 36 + NUL (37). */
		snprintf(cheat_was_name[i], sizeof(cheat_was_name[i]), "%s",
			 ch->entries[i].name + 2);
	}
}

static void cheats_restore(void)
{
	const cheat_t *ch = cheat_get();
	char last[32];
	int i, j;

	snprintf(last, sizeof(last), "%s", x7_cmd_last());
	if (ch && cheat_was && cheat_was_name)
		for (i = 0; i < cheat_was_n; i++) {
			/* the reloaded file may reorder entries: match by name,
			 * not by the index remembered at reset */
			for (j = 0; j < ch->num_entries; j++)
				if (!strcmp(cheat_was_name[i],
					    ch->entries[j].name + 2))
					break;
			if (j < ch->num_entries &&
			    cheat_was[i] != ch->entries[j].user_enabled &&
			    x7_cmd_cheat_switchable(ch->entries[j].user_enabled))
				cheat_toggle(j);
		}
	cheats_forget();
	/* write_status_files() clears last=: put the drained save's result
	 * back after it, so POWER still sees "save N ok". */
	write_status_files();
	if (last[0])
		x7_cmd_write_last(last);
}

static int load_waiting(void)
{
	int slot = wait_slot, ret;

	wait_slot = -1;
	wait_over = 1;
	ret = run_state(slot, 1, NULL);
	wait_over = 0;
	return ret;
}

/* Loads the state in wait_slot. With wait_bios it was saved with the built-in
 * BIOS, and a real one is in use now, or the other way round. The BIOS keeps its
 * handlers and tables in the game's memory, so the game goes on with the one it
 * was saved with: a real one is in the state itself, the built-in one needs no
 * file. The next Reset or start takes the player's choice again. */
static void load_outside(void)
{
	x7_reset_pending = 0;
	if (wait_bios) {
		if (hle_own < 0)
			hle_own = Config.HLE;
		Config.HLE = !Config.HLE;
		if (Config.HLE == hle_own)
			hle_own = -1;
		printf("Saved with the %s BIOS: going on with that one.\n",
		       Config.HLE ? "built-in" : "real");
		psxBiosInit();
	}
	if (load_waiting() == 0)
		psxRcntLoadedOutside();
	else
		cmd_reset();	/* a broken file: start the game anew */
}

/* Every frame: the handler a load waits for went on with the game, so load in
 * it. The other BIOS can't be taken in there: that load fails. */
static void poll_waiting_load(void)
{
	char result[32];

	if (wait_slot < 0 || ++wait_frames <= 60)
		return;
	x7_reset_pending = 0;
	if (!wait_bios) {
		load_waiting();
		return;
	}
	snprintf(result, sizeof(result), "load %d fail", wait_slot);
	wait_slot = -1;
	x7_cmd_write_last(result);
}

/* The safe point: Execute() has unwound its loop, so no interpreter or
 * recompiled block is on the stack. Sync the cards and drain a queued save
 * first (a queued load was already dropped): if the save did not land,
 * nothing is changed - the live game keeps its audio and goes on. Only
 * once it is safe to reset, stop CDDA and clear the SPU's voices (pl_pause
 * alone only stops the perf monitor). Then restart as a cold start does:
 * check the BIOS, psxReset() and, with a disc loaded, LoadCdrom(). */
static void x7_reset_perform(void)
{
	const char *iso = GetIsoFile();	/* main()'s cdrfilename is local */
	int analog = Config.AnalogMode;

	if (wait_slot >= 0) {
		load_outside();
		return;
	}
	x7_reset_busy = 1;
	sioSyncMcds();
	if (x7_cmd_drain_saves() != 0) {
		/* the progress the player asked to save did not land: keep the
		 * live game rather than reset over it, and say why. run_state()
		 * already wrote the real last=save <slot> fail line. */
		fprintf(stderr, "x7: reset cancelled: a queued save failed\n");
		x7_reset_pending = 0;
		x7_reset_busy = 0;
		return;
	}
	/* psxReset() runs the BIOS, which polls the pad: a load arriving
	 * then must wait for the new game. The abort above holds nothing */
	x7_cmd_hold_states();
	pl_pause();
	CDR_stop();			/* the CDDA stream */
	SPU_clear_running();		/* SPU voices and mixing buffer */
	if (iso && iso[0] != '\0')
		check_spec_bios();	/* before psxReset(), as at startup */
	cheats_remember();
	if (hle_own >= 0) {
		Config.HLE = hle_own;
		hle_own = -1;
	}
	psxReset();
	x7_reset_pending = 0;	/* cleared only once the reset is done */
	if (iso && iso[0] != '\0') {
		if (LoadCdrom() == -1) {
			printf("Reset: could not reload the disc image.\n");
			cheats_forget();
		} else {
			cheat_load();
			cheats_restore();
		}
	} else
		cheats_forget();		/* no disc: nothing to restore */
	CheckforCDROMid_applyhacks();
	/* a disc hack may set the analog mode, but not over the player's choice */
	if (analog != analog_at_start)
		Config.AnalogMode = analog;
	pl_resume();
	x7_cmd_game_started();
	x7_reset_busy = 0;
}

static void cmd_menu_toggle(void)
{
	enter_menu();
}

static void cmd_osd(int kind, int percent)
{
	if (kind == 3)
		x7_timer_command(percent);
	else
		x7_osd_command(kind, percent);
}

static const struct x7_cmd_ops cmd_ops = {
	.save_state = cmd_state_save,
	.load_state = cmd_state_load,
	.menu_toggle = cmd_menu_toggle,
	.cheat_set = cmd_cheat_set,
	.reset = cmd_reset,
	.osd = cmd_osd,
	.batch_end = cmd_batch_end,
};

/* A save or load asked for while this menu is open: the game is paused
 * already, so it runs as the menu's own items do. If a memory card is being
 * written it goes to the deferred queue, which runs it once the menu is
 * gone. Either way the menu leaves. */
static void menu_state(int slot, int load)
{
	if (sioMcdBusy()) {
		x7_cmd_queue_state(slot, load, &state_ops);
	} else if (load) {
		if (state_load(slot) < 0)
			printf("No save state in slot %d.\n", slot);
	} else if (state_save(slot) < 0) {
		printf("Save state to slot %d failed.\n", slot);
	}
	menu_leave = true;
}

static void menu_state_save(int slot) { menu_state(slot, 0); }
static void menu_state_load(int slot) { menu_state(slot, 1); }

/* MENU_TOGGLE while the menu is open: leave it (one level per poll, as FN) */
static void menu_cmd_toggle(void)
{
	menu_leave = true;
}

/* RESET while our menu is up: reset the game and leave the menu */
static void menu_reset(void)
{
	cmd_reset();
	menu_leave = true;
}

static const struct x7_cmd_ops menu_cmd_ops = {
	.save_state = menu_state_save,
	.load_state = menu_state_load,
	.menu_toggle = menu_cmd_toggle,
	.cheat_set = cmd_cheat_set,
	.reset = menu_reset,
	.osd = cmd_osd,
	.batch_end = cmd_batch_end,
};

/* Commands written while this menu is up: the frontend stops us, writes
 * them and continues us. The command FIFO is in the menu's poll set, so the
 * bytes themselves wake it, whichever thread handled SIGCONT. */
static void menu_cmd_poll(void)
{
	x7_cmd_poll(&menu_cmd_ops);
	/* this menu draws only when something changes: present the pill or
	 * the play-time banner */
	if (in_game_menu &&
	    (x7_osd_needs_frame() || x7_timer_needs_frame()))
		video_flip();
}

int x7_external_menu(void)
{
	return external_menu;
}

void pad_update()
{
	uint32_t h, pressed;
	uint16_t b = 0xFFFF;

	check_quit();

	// A save or load that was held back for a memory card write
	x7_cmd_poll_states(&state_ops);

	// Frontend commands: may run the menu, save or load a state (a load
	// makes the frame loop return right after this)
	x7_cmd_poll(&cmd_ops);
	poll_waiting_load();

	/* a benchmark: the scripted buttons only (X7_BENCH_INPUT), no menu.
	 * The commands above are read first, as in a game (X7's osd test
	 * wants them before any return); a benchmark started by hand has a
	 * terminal or /dev/null on stdin, so there are none. */
	if (x7_bench_on) {
		pad1 = x7_bench_pad();
		return;
	}

	h = x7_input_poll();
	pressed = h & ~prev_held;

	prev_held = h;
	game_suppress &= h;
	h &= ~game_suppress;

	// FN: the menu, unless the frontend that started us has its own
	if ((pressed & X7B_FN & ~game_suppress) && !external_menu) {
		enter_menu();
		pad1 = 0xFFFF;
		return;
	}

	if (h & X7B_B)      b &= ~(1 << DKEY_CROSS);
	if (h & X7B_A)      b &= ~(1 << DKEY_CIRCLE);
	if (h & X7B_X)      b &= ~(1 << DKEY_TRIANGLE);
	if (h & X7B_Y)      b &= ~(1 << DKEY_SQUARE);
	if (h & X7B_L1)     b &= ~(1 << DKEY_L1);
	if (h & X7B_R1)     b &= ~(1 << DKEY_R1);
	if (h & X7B_L2)     b &= ~(1 << DKEY_L2);
	if (h & X7B_R2)     b &= ~(1 << DKEY_R2);
	if (h & X7B_SELECT) b &= ~(1 << DKEY_SELECT);
	if (h & X7B_START)  b &= ~(1 << DKEY_START);
	if (h & X7B_UP)     b &= ~(1 << DKEY_UP);
	if (h & X7B_DOWN)   b &= ~(1 << DKEY_DOWN);
	if (h & X7B_LEFT)   b &= ~(1 << DKEY_LEFT);
	if (h & X7B_RIGHT)  b &= ~(1 << DKEY_RIGHT);

	// "Map DPAD to L-stick": the D-pad also moves the left stick
	if (Config.AnalogArrow == 1) {
		player_controller[0].joy_left_ax0 =
			(h & X7B_LEFT) ? 0 : (h & X7B_RIGHT) ? 255 : 127;
		player_controller[0].joy_left_ax1 =
			(h & X7B_UP) ? 0 : (h & X7B_DOWN) ? 255 : 127;
	} else {
		player_controller[0].joy_left_ax0 = 127;
		player_controller[0].joy_left_ax1 = 127;
	}

	pad1 = b;
}

unsigned short pad_read(int num)
{
	return (num == 0 ? pad1 : pad2);
}

static unsigned int menu_keys_now(void)
{
	uint32_t h = x7_input_poll();
	unsigned int k = 0;

	menu_suppress &= h;
	h &= ~menu_suppress;

	if (h & X7B_UP)     k |= MKEY_UP;
	if (h & X7B_DOWN)   k |= MKEY_DOWN;
	if (h & X7B_LEFT)   k |= MKEY_LEFT;
	if (h & X7B_RIGHT)  k |= MKEY_RIGHT;
	if (h & X7B_A)      k |= MKEY_A;       // confirm
	if (h & X7B_B)      k |= MKEY_B;       // back
	if (h & X7B_X)      k |= MKEY_X;
	if (h & X7B_Y)      k |= MKEY_Y;
	if (h & X7B_L1)     k |= MKEY_L;
	if (h & X7B_R1)     k |= MKEY_R;
	if (h & X7B_START)  k |= MKEY_START;
	// FN is one menu level back, unless the frontend has its own menu: then
	//  a tap of FN is always its, here too (B still leaves the menu)
	if (h & (X7B_SELECT | (external_menu ? 0 : X7B_FN)))
		k |= MKEY_SELECT;

	// FN in the in-game menu: straight back to the game. frontend.c leaves
	//  one menu level per KEY_SELECT, so KEY_SELECT is reported until
	//  GameMenu() has returned.
	if ((h & X7B_FN) && in_game_menu && !external_menu)
		menu_leave = true;
	if (menu_leave)
		k |= MKEY_SELECT;
	return k;
}

unsigned int port_menu_keys(void)
{
	unsigned int k;

	check_quit();
	if (in_game_menu)
		menu_cmd_poll();
	k = menu_keys_now();

	// No button twice in a row: frontend.c has drawn its screen and waits
	//  for a button, polling every 50 ms. Sleep until an input event
	//  instead (the menus need no periodic redraw).
	if (k == 0 && menu_idle) {
		int wait = x7_quit_requested() ? 100 : -1;
		int osd_wait = x7_osd_wait_ms();
		int timer_wait = x7_timer_wait_ms();

		/* wake for an overlay's fade or its end, as for a command */
		if (timer_wait >= 0 && (osd_wait < 0 || timer_wait < osd_wait))
			osd_wait = timer_wait;
		if (osd_wait >= 0 && (wait < 0 || osd_wait < wait))
			wait = osd_wait;
		x7_input_wait(wait, in_game_menu ? x7_cmd_fd() : -1);
		check_quit();
		/* the command FIFO woke us: take the command (a half line
		 * just leaves the bytes consumed, so we can sleep again) */
		if (in_game_menu)
			menu_cmd_poll();
		k = menu_keys_now();
	}
	menu_idle = (k == 0);
	return k;
}

void port_menu_keys_reset(void)
{
	menu_suppress = x7_input_poll();
	menu_idle = false;
}

/* ------------------------------------------------------------- video */

void video_flip(void)
{
	// FN: menus are being left without drawing them
	if (menu_leave)
		return;
	x7_present_canvas_2x(menu_canvas);
}

void video_clear(void)
{
	memset(menu_canvas, 0, sizeof(menu_canvas));
}

/* no hardware scaler: nothing to resize (vout_x7.c scales in software) */
void update_window_size(int w, int h, uint_fast8_t ntsc_fix)
{
}

char *GetMemcardPath(int slot) {
	switch(slot) {
	case 1:
		if (Config.McdSlot1 == -1) {
			return NULL;
		} else {
			return McdPath1;
		}
	case 2:
		if (Config.McdSlot2 == -1) {
			return NULL;
		} else {
			return McdPath2;
		}
	}
	return NULL;
}


void update_memcards(int load_mcd) {

	if (Config.McdSlot1 == -1) {
		McdPath1[0] = '\0';
	} else if (Config.McdSlot1 == 0) {
		if (string_is_empty(CdromId)) {
			/* Fallback */
			snprintf(McdPath1, sizeof(McdPath1), "%s/%s", memcardsdir, "card1.mcd");
		} else {
			snprintf(McdPath1, sizeof(McdPath1), "%s/%s.1.mcr", memcardsdir, CdromId);
		}
	} else {
		snprintf(McdPath1, sizeof(McdPath1), "%s/mcd%03d.mcr", memcardsdir, (int)Config.McdSlot1);
	}

	if (Config.McdSlot2 == -1) {
		McdPath2[0] = '\0';
	} else if (Config.McdSlot2 == 0) {
		if (string_is_empty(CdromId)) {
			/* Fallback */
			snprintf(McdPath2, sizeof(McdPath2), "%s/%s", memcardsdir, "card2.mcd");
		} else {
			snprintf(McdPath2, sizeof(McdPath2), "%s/%s.2.mcr", memcardsdir, CdromId);
		}
	} else {
		snprintf(McdPath2, sizeof(McdPath2), "%s/mcd%03d.mcr", memcardsdir, (int)Config.McdSlot2);
	}

	if (load_mcd & 1)
		LoadMcd(MCD1, GetMemcardPath(1)); //Memcard 1
	if (load_mcd & 2)
		LoadMcd(MCD2, GetMemcardPath(2)); //Memcard 2
}

const char *bios_file_get() {
	return BiosFile;
}

// if [CdromId].bin is exsit, use the spec bios
void check_spec_bios() {
	FILE *f = NULL;
	char bios[MAXPATHLEN * 2];
	snprintf(bios, sizeof(bios), "%s/%s.bin", Config.BiosDir, CdromId);
	f = fopen(bios, "rb");
	if (f == NULL) {
		strcpy(BiosFile, Config.Bios);
		return;
	}
	fclose(f);
	snprintf(BiosFile, sizeof(BiosFile), "%s.bin", CdromId);
}

/* no rumble motor */
int set_rumble_gain(unsigned gain) { return 0; }
void Rumble_Init() {}
int trigger_rumble(uint8_t low, uint8_t high) { return 0; }

static void usage(void)
{
	printf("usage: pcsx4all [options] -iso <disc image>  (.cue .bin .img .iso .chd .pbp ...)\n"
	       "  -bios          use the real BIOS (from %s)\n"
	       "  -hle           use the HLE BIOS\n"
	       "  -interpreter   no dynarec\n"
	       "  -file <exe>    run a PS-X EXE\n"
	       "  -showfps -noframelimit -frameskip <-1..3> -pal -ntsc -silent ...\n",
	       Config.BiosDir);
}

int main (int argc, char **argv)
{
	char filename[256];
	const char *cdrfilename = GetIsoFile();
	uint_fast8_t iso_given = false;

	filename[0] = '\0'; /* Executable file name */

	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("PCSX4ALL for X7 Game (R36SX), built " __DATE__ " " __TIME__ "\n");

	x7_bench_init();
	setup_paths();
	/* before x7_signals_init(): with stdin closed, its quit pipe would
	 * take fd 0 and the channel would read from that instead */
	x7_cmd_init();
	x7_signals_init();

	/* The frontend's menu replaces FN in the game when it started us */
	{
		const char *ext = getenv("X7_EXTERNAL_MENU");

		external_menu = ext && !strcmp(ext, "1");
	}

	// PCSX
	Config.McdSlot1 = 1;
	Config.McdSlot2 = -1;
	update_memcards(0);
	snprintf(Config.PatchesDir, sizeof(Config.PatchesDir), "%s", patchesdir);
	snprintf(Config.BiosDir, sizeof(Config.BiosDir), "%s", biosdir);
	strcpy(Config.Bios, "scph1001.bin");

	Config.AnalogDigital = 0;
	Config.AnalogArrow = 0;
	Config.AnalogMode = 0; /* 0=digital pad (the console has no sticks), 1=DualAnalog, 2=DualShock */

	Config.Xa=0; /* 0=XA enabled, 1=XA disabled */
	Config.Mdec=0; /* 0=Black&White Mdecs Only Disabled, 1=Black&White Mdecs Only Enabled */
	Config.PsxAuto=1; /* 1=autodetect system (pal or ntsc) */
	Config.PsxType=0; /* PSX_TYPE_NTSC=ntsc, PSX_TYPE_PAL=pal */
	Config.Cdda=0; /* 0=Enable Cd audio, 1=Disable Cd audio */
	Config.HLE=0; /* 0=BIOS (HLE anyway when no BIOS file is found), 1=HLE */
#if defined (PSXREC)
	Config.Cpu=0; /* 0=recompiler, 1=interpreter */
#else
	Config.Cpu=1; /* 0=recompiler, 1=interpreter */
#endif
	Config.SlowBoot=0; /* 0=skip bios logo sequence on boot  1=show sequence (does not apply to HLE) */
	Config.RCntFix=0; /* 1=Parasite Eve 2, Vandal Hearts 1/2 Fix */
	Config.VSyncWA=0; /* 1=InuYasha Sengoku Battle Fix */
	Config.SpuIrq=0; /* 1=SPU IRQ always on, fixes some games */

	Config.SyncAudio=0;	/* 1=emu waits if audio output buffer is full
	                       (happens seldom with new auto frame limit) */

	// Number of times per frame to update SPU. Rearmed default is once per
	//  frame, but we are more flexible (for slower devices).
	//  Valid values: SPU_UPDATE_FREQ_1 .. SPU_UPDATE_FREQ_32
	Config.SpuUpdateFreq = SPU_UPDATE_FREQ_DEFAULT;

	//senquack - Added option to allow queuing CDREAD_INT interrupts sooner
	//           than they'd normally be issued when SPU's XA buffer is not
	//           full. This fixes droupouts in music/speech on slow devices.
	Config.ForcedXAUpdates = FORCED_XA_UPDATES_DEFAULT;

	Config.ShowFps=0;    // 0=don't show FPS
	Config.FrameLimit = true;
	Config.FrameSkip = FRAMESKIP_AUTO;	// skips only when the game falls behind

	// The whole 640x480 picture is drawn: no pixel skipping in gpu_unai
	Config.VideoScaling = 0;

	default_lastdir();

#ifdef SPU_PCSXREARMED
	// PCSX4ALL defaults (see src/port/sdl/port.c for the PCSX ReARMed ones)
	spu_config.iHaveConfiguration = 1;    // *MUST* be set to 1 before calling SPU_Init()
	spu_config.iUseReverb = 0;
	spu_config.iUseInterpolation = 0;
	spu_config.iXAPitch = 0;
	spu_config.iVolume = 1024;            // 1024 is max volume
	spu_config.iUseThread = 0;            // one core: no SPU thread
	spu_config.iUseFixedUpdates = 1;      // This is always set to 1 in libretro's pcsxReARMed
	spu_config.iTempo = 1;                // slow emulation stretches sound instead of stuttering
#endif

	// gpu_unai
#ifdef GPU_UNAI
	gpu_unai_config_ext.ilace_force = 0;
	gpu_unai_config_ext.half480 = 1;	/* X7 Game default: 480-line games at half the lines */
	gpu_unai_config_ext.pixel_skip = 0;
	gpu_unai_config_ext.lighting = 1;
	gpu_unai_config_ext.fast_lighting = 1;
	gpu_unai_config_ext.blending = 1;
	gpu_unai_config_ext.dithering = 0;
	gpu_unai_config_ext.ntsc_fix = 0;
#endif

	// Load config from file.
	config_load();
#ifdef GPU_UNAI
	{	/* benchmarks: X7_HALF480=0/1 overrides the saved setting */
		const char *e = getenv("X7_HALF480");
		if (e && *e)
			gpu_unai_config_ext.half480 = atoi(e) != 0;
		e = getenv("X7_HALFWIDTH");	/* and the half-width setting */
		if (e && *e)
			gpu_unai_config_ext.pixel_skip = atoi(e) != 0;
	}
#endif

	// Check if LastDir exists.
	probe_lastdir();

	// command line options
	uint_fast8_t param_parse_error = 0;
	for (int i = 1; i < argc; i++) {
		// PCSX
		// XA audio disabled
		if (strcmp(argv[i],"-noxa") == 0)
			Config.Xa = 1;

		// Black & White MDEC
		else if (strcmp(argv[i],"-bwmdec") == 0)
			Config.Mdec = 1;

		// Force PAL system
		else if (strcmp(argv[i],"-pal") == 0) {
			Config.PsxAuto = 0;
			Config.PsxType = 1;
		}

		// Force NTSC system
		else if (strcmp(argv[i],"-ntsc") == 0) {
			Config.PsxAuto = 0;
			Config.PsxType = 0;
		}

		// CD audio disabled
		else if (strcmp(argv[i],"-nocdda") == 0)
			Config.Cdda = 1;

		// BIOS enabled
		else if (strcmp(argv[i],"-bios") == 0)
			Config.HLE = 0;

		// HLE BIOS
		else if (strcmp(argv[i],"-hle") == 0)
			Config.HLE = 1;

		// Interpreter enabled
		else if (strcmp(argv[i],"-interpreter") == 0)
			Config.Cpu = 1;

		// Show BIOS logo sequence at BIOS startup (doesn't apply to HLE)
		else if (strcmp(argv[i],"-slowboot") == 0)
			Config.SlowBoot = 1;

		// Parasite Eve 2, Vandal Hearts 1/2 Fix
		else if (strcmp(argv[i],"-rcntfix") == 0)
			Config.RCntFix = 1;

		// InuYasha Sengoku Battle Fix
		else if (strcmp(argv[i],"-vsyncwa") == 0)
			Config.VSyncWA = 1;

		// SPU IRQ always enabled (fixes audio in some games)
		else if (strcmp(argv[i],"-spuirq") == 0)
			Config.SpuIrq = 1;

		// Set ISO file
		else if (strcmp(argv[i],"-iso") == 0) {
			if (i + 1 < argc) {
				SetIsoFile(argv[++i]);
				iso_given = true;
			} else {
				printf("ERROR: missing filename for -iso\n");
				param_parse_error = true;
				break;
			}
		}

		// Set executable file
		else if (strcmp(argv[i],"-file") == 0) {
			if (i + 1 < argc) {
				snprintf(filename, sizeof(filename), "%s", argv[++i]);
			} else {
				printf("ERROR: missing filename for -file\n");
				param_parse_error = true;
				break;
			}
		}

		// Audio synchronization option: if audio buffer full, main thread
		//  blocks. Otherwise, just drop the samples.
		else if (strcmp(argv[i],"-syncaudio") == 0)
			Config.SyncAudio = 1;

		// Number of times per frame to update SPU. PCSX Rearmed default is once
		//  per frame, but we are more flexible. Valid value is 0..5, where
		//  0 is once per frame, 5 is 32 times per frame (2^5)
		else if (strcmp(argv[i],"-spuupdatefreq") == 0) {
			int val = -1;
			if (++i < argc) {
				val = atoi(argv[i]);
				if (val >= SPU_UPDATE_FREQ_MIN && val <= SPU_UPDATE_FREQ_MAX) {
					Config.SpuUpdateFreq = val;
				} else val = -1;
			} else {
				printf("ERROR: missing value for -spuupdatefreq\n");
			}

			if (val == -1) {
				printf("ERROR: -spuupdatefreq value must be between %d..%d\n"
					   "(%d is once per frame)\n",
					   SPU_UPDATE_FREQ_MIN, SPU_UPDATE_FREQ_MAX, SPU_UPDATE_FREQ_1);
				param_parse_error = true;
				break;
			}
		}

		//senquack - Added option to allow queuing CDREAD_INT interrupts sooner
		//           than they'd normally be issued when SPU's XA buffer is not
		//           full. This fixes droupouts in music/speech on slow devices.
		else if (strcmp(argv[i],"-forcedxaupdates") == 0) {
			int val = -1;
			if (++i < argc) {
				val = atoi(argv[i]);
				if (val >= FORCED_XA_UPDATES_MIN && val <= FORCED_XA_UPDATES_MAX) {
					Config.ForcedXAUpdates = val;
				} else val = -1;
			} else {
				printf("ERROR: missing value for -forcedxaupdates\n");
			}

			if (val == -1) {
				printf("ERROR: -forcedxaupdates value must be between %d..%d\n",
					   FORCED_XA_UPDATES_MIN, FORCED_XA_UPDATES_MAX);
				param_parse_error = true;
				break;
			}
		}

		// Performance monitoring options
		else if (strcmp(argv[i],"-perfmon") == 0) {
			// Enable detailed stats and console output
			Config.PerfmonConsoleOutput = true;
			Config.PerfmonDetailedStats = true;
		}

		// GPU
		// show FPS
		else if (strcmp(argv[i],"-showfps") == 0) {
			Config.ShowFps = true;
		}

		// frame limit
		else if (strcmp(argv[i],"-noframelimit") == 0) {
			Config.FrameLimit = 0;
		}

		// frame skip
		else if (strcmp(argv[i],"-frameskip") == 0) {
			int val = -1000;
			if (++i < argc) {
				val = atoi(argv[i]);
				if (val >= -1 && val <= 3) {
					Config.FrameSkip = val;
				} else val = -1000;
			} else {
				printf("ERROR: missing value for -frameskip\n");
			}

			if (val == -1000) {
				printf("ERROR: -frameskip value must be between -1..3 (-1 is AUTO)\n");
				param_parse_error = true;
				break;
			}
		}

#ifdef GPU_UNAI
		// Render only every other line (looks ugly but faster)
		else if (strcmp(argv[i],"-interlace") == 0) {
			gpu_unai_config_ext.ilace_force = 1;
		}

		// Allow 24bpp->15bpp dithering (only polys, only if PS1 game uses it)
		else if (strcmp(argv[i],"-dither") == 0) {
			gpu_unai_config_ext.dithering = 1;
		}

		else if (strcmp(argv[i],"-nolight") == 0) {
			gpu_unai_config_ext.lighting = 0;
		}

		else if (strcmp(argv[i],"-noblend") == 0) {
			gpu_unai_config_ext.blending = 0;
		}

		// Apply lighting to all primitives. Default is to only light primitives
		//  with light values below a certain threshold (for speed).
		else if (strcmp(argv[i],"-nofastlight") == 0) {
			gpu_unai_config_ext.fast_lighting = 0;
		}
#endif //GPU_UNAI

	// SPU
#ifdef SPU_PCSXREARMED
		// No sound
		else if (strcmp(argv[i],"-silent") == 0) {
			spu_config.iDisabled = 1;
		}
		// Reverb
		else if (strcmp(argv[i],"-reverb") == 0) {
			spu_config.iUseReverb = 1;
		}
		// XA Pitch change support
		else if (strcmp(argv[i],"-xapitch") == 0) {
			spu_config.iXAPitch = 1;
		}

		// Don't output fixed number of samples per frame
		else if (strcmp(argv[i],"-nofixedupdates") == 0) {
			spu_config.iUseFixedUpdates = 0;
		}

		// Set interpolation none/simple/gaussian/cubic, default is none
		else if (strcmp(argv[i],"-interpolation") == 0) {
			int val = -1;
			if (++i < argc) {
				if (strcmp(argv[i],"none") == 0) val=0;
				if (strcmp(argv[i],"simple") == 0) val=1;
				if (strcmp(argv[i],"gaussian") == 0) val=2;
				if (strcmp(argv[i],"cubic") == 0) val=3;
			} else
				printf("ERROR: missing value for -interpolation\n");

			if (val == -1) {
				printf("ERROR: -interpolation value must be one of: none,simple,gaussian,cubic\n");
				param_parse_error = true; break;
			}

			spu_config.iUseInterpolation = val;
		}

		// Set volume level of SPU, 0-1024
		//  If value is 0, sound will be disabled.
		else if (strcmp(argv[i],"-volume") == 0) {
			int val = -1;
			if (++i < argc)
				val = atoi(argv[i]);
			else
				printf("ERROR: missing value for -volume\n");

			if (val < 0 || val > 1024) {
				printf("ERROR: -volume value must be between 0-1024. Value of 0 will mute sound\n"
						"        but SPU plugin will still run, ensuring best compatibility.\n"
						"        Use -silent flag to disable SPU plugin entirely.\n");
				param_parse_error = true; break;
			}

			spu_config.iVolume = val;
		}

		// Slow emulation stutters instead of stretching the sound
		else if (strcmp(argv[i],"-notempo") == 0) {
			spu_config.iTempo = 0;
		}
#endif //SPU_PCSXREARMED

		else if (strcmp(argv[i],"-h") == 0 || strcmp(argv[i],"-help") == 0 ||
			 strcmp(argv[i],"--help") == 0) {
			usage();
			return 0;
		}

		// A plain argument is the disc image
		else if (argv[i][0] != '-' && !iso_given) {
			SetIsoFile(argv[i]);
			iso_given = true;
		}

		else {
			printf("Ignoring unknown option %s\n", argv[i]);
		}
	}

	if (param_parse_error) {
		printf("Failed to parse command-line parameters, exiting.\n");
		exit(1);
	}

	x7_bench_config();
	choose_bios();
	if (Config.HLE)
		printf("BIOS: HLE (emulated)\n");
	else
		printf("BIOS: %s/%s\n", Config.BiosDir, Config.Bios);

	/* a benchmark without X7_BENCH_PRESENT leaves the screen alone */
	if ((!x7_bench_on || x7_bench_present) && x7_video_init() < 0) {
		printf("Cannot use the framebuffer, exiting.\n");
		exit(1);
	}
	atexit(pcsx4all_exit);

	/* a benchmark reads no buttons (and needs a game on the command line) */
	if (!x7_bench_on)
		x7_input_init(1000);

	/* a game, or a PS-X EXE alone (-file: the CPU and GPU tests) */
	if (x7_bench_on && cdrfilename[0] == '\0' && filename[0] == '\0') {
		fprintf(stderr, "[X7 bench] a game is needed (-iso FILE or -file EXE)\n");
		exit(2);
	}

	if ((argc < 2 || cdrfilename[0] == '\0') && !(x7_bench_on && filename[0] != '\0')) {
		// Enter frontend main-menu:
		emu_running = false;
		if (!SelectGame()) {
			printf("No game selected, exiting.\n");
			exit(0);
		}
		iso_given = cdrfilename[0] != '\0';
	}

	if (psxInit() == -1) {
		printf("PSX emulator couldn't be initialized.\n");
		exit(1);
	}

	if (LoadPlugins() == -1) {
		printf("Failed loading plugins.\n");
		exit(1);
	}

	update_memcards(0);
	strcpy(BiosFile, Config.Bios);
	Rumble_Init();

	pcsx4all_initted = true;
	emu_running = true;

	// Initialize plugin_lib, gpulib
	pl_init();

	if (cdrfilename[0] != '\0') {
		if (CheckCdrom() == -1) {
			printf("Failed checking ISO image: %s\n", cdrfilename);
			exit(1);
		} else {
			check_spec_bios();
			psxReset();
			printf("Running ISO image: %s.\n", cdrfilename);
			if (LoadCdrom() == -1) {
				printf("Failed loading ISO image.\n");
				exit(1);
			} else {
				// load cheats
				cheat_load();
			}
		}
	} else {
		psxReset();
	}

	CheckforCDROMid_applyhacks();
	analog_at_start = Config.AnalogMode;

	/* the frontend reads these from now on (not a benchmark's: no game was
	 * started from the frontend) */
	if (!x7_bench_on)
		write_status_files();
	/* the game is up: now (and only now) a state command queued during
	 * the BIOS boot can run without hanging it */
	x7_cmd_game_started();

	/* If we are using per-disk memory cards, load them now */
	if ((Config.McdSlot1 == 0) || (Config.McdSlot2 == 0)) {
		update_memcards(0);
		LoadMcd(MCD1, GetMemcardPath(1)); //Memcard 1
		LoadMcd(MCD2, GetMemcardPath(2)); //Memcard 2
	}
	pad_init();

	if (filename[0] != '\0') {
		if (Load(filename) == -1) {
			printf("Failed loading executable.\n");
			filename[0]='\0';
		}

		printf("Running executable: %s.\n",filename);
	}

	if ((cdrfilename[0] == '\0') && (filename[0] == '\0') && (Config.HLE == 0)) {
		printf("Running BIOS.\n");
	}

	if ((cdrfilename[0] != '\0') || (filename[0] != '\0') || (Config.HLE == 0)) {
		x7_bench_start();
		for (;;) {
			psxCpu->Execute();
			if (!x7_reset_pending)
				break;
			x7_reset_perform();
		}
	}

	return 0;
}

unsigned get_ticks(void)
{
#ifdef TIME_IN_MSEC
	return x7_ticks_ms();
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned)ts.tv_sec * 1000000u + (unsigned)(ts.tv_nsec / 1000);
#endif
}

void wait_ticks(unsigned s)
{
#ifdef TIME_IN_MSEC
	usleep(s * 1000);
#else
	usleep(s);
#endif
}

void port_printf(int x, int y, const char *text)
{
	unsigned short *screen = (SCREEN + x + y * SCREEN_WIDTH);
	int len = strlen(text);
	if (x < 0 || y < 0 || y + 8 > SCREEN_HEIGHT)
		return;
	if (len > (SCREEN_WIDTH - x) / 8)
		len = (SCREEN_WIDTH - x) / 8;
	for (int i = 0; i < len; i++) {
		int pos = 0;
		unsigned char c = (unsigned char)text[i];
		if (c > 127) c = '?';
		for (int l = 0; l < 8; l++) {
			unsigned char data = x7_font8x8[(c*8)+l];
			if (data&0x80u) screen[pos+0] = ~screen[pos+0];
			if (data&0x40u) screen[pos+1] = ~screen[pos+1];
			if (data&0x20u) screen[pos+2] = ~screen[pos+2];
			if (data&0x10u) screen[pos+3] = ~screen[pos+3];
			if (data&0x08u) screen[pos+4] = ~screen[pos+4];
			if (data&0x04u) screen[pos+5] = ~screen[pos+5];
			if (data&0x02u) screen[pos+6] = ~screen[pos+6];
			if (data&0x01u) screen[pos+7] = ~screen[pos+7];
			pos += SCREEN_WIDTH;
		}
		screen += 8;
	}
}

/* 8x8 font, characters 0..127 */
const unsigned char x7_font8x8[] =
{
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
		0x3C,0x42,0x99,0xBD,0xBD,0x99,0x42,0x3C,0x3C,0x42,0x81,0x81,0x81,0x81,0x42,0x3C,
		0xFE,0x82,0x8A,0xD2,0xA2,0x82,0xFE,0x00,0xFE,0x82,0x82,0x82,0x82,0x82,0xFE,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x38,0x64,0x74,0x7C,0x38,0x00,0x00,
		0x80,0xC0,0xF0,0xFC,0xF0,0xC0,0x80,0x00,0x01,0x03,0x0F,0x3F,0x0F,0x03,0x01,0x00,
		0x18,0x3C,0x7E,0x18,0x7E,0x3C,0x18,0x00,0xEE,0xEE,0xEE,0xCC,0x00,0xCC,0xCC,0x00,
		0x00,0x00,0x30,0x68,0x78,0x30,0x00,0x00,0x00,0x38,0x64,0x74,0x7C,0x38,0x00,0x00,
		0x3C,0x66,0x7A,0x7A,0x7E,0x7E,0x3C,0x00,0x0E,0x3E,0x3A,0x22,0x26,0x6E,0xE4,0x40,
		0x18,0x3C,0x7E,0x3C,0x3C,0x3C,0x3C,0x00,0x3C,0x3C,0x3C,0x3C,0x7E,0x3C,0x18,0x00,
		0x08,0x7C,0x7E,0x7E,0x7C,0x08,0x00,0x00,0x10,0x3E,0x7E,0x7E,0x3E,0x10,0x00,0x00,
		0x58,0x2A,0xDC,0xC8,0xDC,0x2A,0x58,0x00,0x24,0x66,0xFF,0xFF,0x66,0x24,0x00,0x00,
		0x00,0x10,0x10,0x38,0x38,0x7C,0xFE,0x00,0xFE,0x7C,0x38,0x38,0x10,0x10,0x00,0x00,
		0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x1C,0x1C,0x1C,0x18,0x00,0x18,0x18,0x00,
		0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00,0x00,0x28,0x7C,0x28,0x7C,0x28,0x00,0x00,
		0x10,0x38,0x60,0x38,0x0C,0x78,0x10,0x00,0x40,0xA4,0x48,0x10,0x24,0x4A,0x04,0x00,
		0x18,0x34,0x18,0x3A,0x6C,0x66,0x3A,0x00,0x18,0x18,0x20,0x00,0x00,0x00,0x00,0x00,
		0x30,0x60,0x60,0x60,0x60,0x60,0x30,0x00,0x0C,0x06,0x06,0x06,0x06,0x06,0x0C,0x00,
		0x10,0x54,0x38,0x7C,0x38,0x54,0x10,0x00,0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00,
		0x00,0x00,0x00,0x00,0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00,0x3E,0x00,0x00,0x00,
		0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x04,0x08,0x10,0x20,0x40,0x00,0x00,
		0x38,0x4C,0xC6,0xC6,0xC6,0x64,0x38,0x00,0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00,
		0x7C,0xC6,0x0E,0x3C,0x78,0xE0,0xFE,0x00,0x7E,0x0C,0x18,0x3C,0x06,0xC6,0x7C,0x00,
		0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00,0xFC,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00,
		0x3C,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00,0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00,
		0x78,0xC4,0xE4,0x78,0x86,0x86,0x7C,0x00,0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00,
		0x00,0x00,0x18,0x00,0x00,0x18,0x00,0x00,0x00,0x00,0x18,0x00,0x00,0x18,0x18,0x30,
		0x1C,0x38,0x70,0xE0,0x70,0x38,0x1C,0x00,0x00,0x7C,0x00,0x00,0x7C,0x00,0x00,0x00,
		0x70,0x38,0x1C,0x0E,0x1C,0x38,0x70,0x00,0x7C,0xC6,0xC6,0x1C,0x18,0x00,0x18,0x00,
		0x3C,0x42,0x99,0xA1,0xA5,0x99,0x42,0x3C,0x38,0x6C,0xC6,0xC6,0xFE,0xC6,0xC6,0x00,
		0xFC,0xC6,0xC6,0xFC,0xC6,0xC6,0xFC,0x00,0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00,
		0xF8,0xCC,0xC6,0xC6,0xC6,0xCC,0xF8,0x00,0xFE,0xC0,0xC0,0xFC,0xC0,0xC0,0xFE,0x00,
		0xFE,0xC0,0xC0,0xFC,0xC0,0xC0,0xC0,0x00,0x3E,0x60,0xC0,0xCE,0xC6,0x66,0x3E,0x00,
		0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00,0x7E,0x18,0x18,0x18,0x18,0x18,0x7E,0x00,
		0x06,0x06,0x06,0x06,0xC6,0xC6,0x7C,0x00,0xC6,0xCC,0xD8,0xF0,0xF8,0xDC,0xCE,0x00,
		0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00,0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00,
		0xC6,0xE6,0xF6,0xFE,0xDE,0xCE,0xC6,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,
		0xFC,0xC6,0xC6,0xC6,0xFC,0xC0,0xC0,0x00,0x7C,0xC6,0xC6,0xC6,0xDE,0xCC,0x7A,0x00,
		0xFC,0xC6,0xC6,0xCE,0xF8,0xDC,0xCE,0x00,0x78,0xCC,0xC0,0x7C,0x06,0xC6,0x7C,0x00,
		0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,
		0xC6,0xC6,0xC6,0xEE,0x7C,0x38,0x10,0x00,0xC6,0xC6,0xD6,0xFE,0xFE,0xEE,0xC6,0x00,
		0xC6,0xEE,0x3C,0x38,0x7C,0xEE,0xC6,0x00,0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00,
		0xFE,0x0E,0x1C,0x38,0x70,0xE0,0xFE,0x00,0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00,
		0x60,0x60,0x30,0x18,0x0C,0x06,0x06,0x00,0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00,
		0x18,0x3C,0x66,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF,
		0x30,0x30,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x3C,0x06,0x3E,0x66,0x66,0x3C,0x00,
		0x60,0x7C,0x66,0x66,0x66,0x66,0x7C,0x00,0x00,0x3C,0x66,0x60,0x60,0x66,0x3C,0x00,
		0x06,0x3E,0x66,0x66,0x66,0x66,0x3E,0x00,0x00,0x3C,0x66,0x66,0x7E,0x60,0x3C,0x00,
		0x1C,0x30,0x78,0x30,0x30,0x30,0x30,0x00,0x00,0x3E,0x66,0x66,0x66,0x3E,0x06,0x3C,
		0x60,0x7C,0x76,0x66,0x66,0x66,0x66,0x00,0x18,0x00,0x38,0x18,0x18,0x18,0x18,0x00,
		0x0C,0x00,0x1C,0x0C,0x0C,0x0C,0x0C,0x38,0x60,0x60,0x66,0x6C,0x78,0x6C,0x66,0x00,
		0x38,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0xEC,0xFE,0xFE,0xFE,0xD6,0xC6,0x00,
		0x00,0x7C,0x76,0x66,0x66,0x66,0x66,0x00,0x00,0x3C,0x66,0x66,0x66,0x66,0x3C,0x00,
		0x00,0x7C,0x66,0x66,0x66,0x7C,0x60,0x60,0x00,0x3E,0x66,0x66,0x66,0x3E,0x06,0x06,
		0x00,0x7E,0x70,0x60,0x60,0x60,0x60,0x00,0x00,0x3C,0x60,0x3C,0x06,0x66,0x3C,0x00,
		0x30,0x78,0x30,0x30,0x30,0x30,0x1C,0x00,0x00,0x66,0x66,0x66,0x66,0x6E,0x3E,0x00,
		0x00,0x66,0x66,0x66,0x66,0x3C,0x18,0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x7C,0x6C,0x00,
		0x00,0x66,0x3C,0x18,0x3C,0x66,0x66,0x00,0x00,0x66,0x66,0x66,0x66,0x3E,0x06,0x3C,
		0x00,0x7E,0x0C,0x18,0x30,0x60,0x7E,0x00,0x0E,0x18,0x0C,0x38,0x0C,0x18,0x0E,0x00,
		0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00,0x70,0x18,0x30,0x1C,0x30,0x18,0x70,0x00,
		0x00,0x00,0x76,0xDC,0x00,0x00,0x00,0x00,0x10,0x28,0x10,0x54,0xAA,0x44,0x00,0x00,
};
