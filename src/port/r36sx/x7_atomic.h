#ifndef X7_ATOMIC_H
#define X7_ATOMIC_H

/*
 * A file written so that a power cut leaves either the old file or the new
 * one: "<path>.tmp" is written beside it (same filesystem), the close is
 * checked, the file is fsynced, the name is renamed over the path and the
 * folder that holds it is fsynced. The command channel's status files and
 * the save states both go through this.
 *
 * A writer that cannot use a FILE (SaveState() opens its own) uses
 * x7_atomic_tmpname() and x7_atomic_commit() around its own close instead.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stddef.h>
#include <stdio.h>

/* "<path>.tmp" in tmp[0..size-1]. Returns -1 (writes nothing usable) when
 * the name does not fit. */
int x7_atomic_tmpname(const char *path, char *tmp, size_t size);

/* Opens "<path>.tmp" for writing (truncating a leftover, which a crashed
 * save may have left) and puts its name in tmp. NULL when the name does not
 * fit or the file cannot be opened. */
FILE *x7_atomic_open(const char *path, char *tmp, size_t size);

/* Finishes a stream from x7_atomic_open(): checked close, then
 * x7_atomic_commit(). The temporary file is removed on any failure and -1
 * returned; the old file is then untouched. */
int x7_atomic_finish(FILE *f, const char *tmp, const char *path);

/* Moves a complete temporary file over path and syncs its folder, so the new
 * name survives a power cut. The temporary file is removed when it cannot be
 * moved. */
int x7_atomic_commit(const char *tmp, const char *path);

#endif
