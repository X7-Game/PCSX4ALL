/*
 * Atomic file writes: "<path>.tmp", fsync, rename over path, fsync the
 * folder. See x7_atomic.h.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "x7_atomic.h"

int x7_atomic_tmpname(const char *path, char *tmp, size_t size)
{
	int n = snprintf(tmp, size, "%s.tmp", path);

	if (n < 0 || (size_t)n >= size)
		return -1;
	return 0;
}

/* fsync the folder that holds path, so the rename that put the new name
 * there survives a power cut: the file's own fsync covers its data, not the
 * folder entry. Best effort: the file is complete, and a retry here cannot
 * make the card store it. */
static void sync_parent(const char *path)
{
	char dir[512];
	char *slash;
	int fd, n;

	n = snprintf(dir, sizeof(dir), "%s", path);
	if (n < 0 || (size_t)n >= sizeof(dir))
		return;
	slash = strrchr(dir, '/');
	if (!slash)
		return;
	*slash = '\0';
	fd = open(*dir ? dir : "/", O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return;
	fsync(fd);
	close(fd);
}

int x7_atomic_commit(const char *tmp, const char *path)
{
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	sync_parent(path);
	return 0;
}

FILE *x7_atomic_open(const char *path, char *tmp, size_t size)
{
	if (x7_atomic_tmpname(path, tmp, size) != 0)
		return NULL;
	return fopen(tmp, "w");
}

int x7_atomic_finish(FILE *f, const char *tmp, const char *path)
{
	int fd;

	if (!f)
		return -1;
	if (ferror(f)) {
		fclose(f);
		unlink(tmp);
		return -1;
	}
	if (fflush(f) != 0) {
		fclose(f);
		unlink(tmp);
		return -1;
	}
	fd = fileno(f);
	if (fd >= 0)
		fsync(fd);	/* there before the frontend sees the name */
	if (fclose(f) != 0) {
		unlink(tmp);
		return -1;
	}
	return x7_atomic_commit(tmp, path);
}
