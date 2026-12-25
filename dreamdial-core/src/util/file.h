/* SPDX-License-Identifier: MPL-2.0 */
/* file.h - whole-file read and safe write, for settings, the play log and the
 * phone adapter's backups. */
#ifndef DPC_FILE_H
#define DPC_FILE_H

#include <stddef.h>

/* Read a whole file (cap bytes at most); malloc'd, NUL-terminated. */
char *file_read(const char *path, size_t cap, size_t *len);
/* Write via a temporary file; private = owner-only (holds the adapter password).
 * 0 = ok, -1 = failed (the old file is left as it was). */
int file_write(const char *path, const char *data, size_t len, int private_file);

/* Move a file we can't make sense of out of the way (PATH.damaged, .damaged2 ...), so
 * the next save doesn't replace it. kept = its new path. -1 = couldn't: don't save. */
int file_set_aside(const char *path, char *kept, size_t cap);

#endif
