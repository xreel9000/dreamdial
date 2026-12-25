/* SPDX-License-Identifier: MPL-2.0 */
/* file.c - whole-file read and safe write (see file.h). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "file.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../platform/plat.h"

char *file_read(const char *path, size_t cap, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    size_t n = 0, have = cap < 4096 ? cap : 4096;
    if (len)
        *len = 0;
    if (!f)
        return NULL;
    buf = malloc(have + 1);
    while (buf) {
        size_t r;
        if (n == have) {
            char *nb;
            if (have >= cap)
                break;
            have = have * 2 > cap ? cap : have * 2;
            nb = realloc(buf, have + 1);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
        }
        r = fread(buf + n, 1, have - n, f);
        n += r;
        if (r == 0)
            break;
    }
    fclose(f);
    if (!buf)
        return NULL;
    buf[n] = 0;
    if (len)
        *len = n;
    return buf;
}

int file_write(const char *path, const char *data, size_t len, int private_file)
{
    char tmp[1024 + 8];
    FILE *f;
    int ok;
    if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp", path) >= sizeof tmp)
        return -1;
#ifdef _WIN32
    (void)private_file;     /* %LOCALAPPDATA% is already the user's own */
    f = fopen(tmp, "wb");
#else
    {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, private_file ? 0600 : 0644);
        if (fd < 0)
            return -1;
        if (private_file)
            fchmod(fd, 0600);
        f = fdopen(fd, "wb");
        if (!f) {
            close(fd);
            return -1;
        }
    }
#endif
    if (!f)
        return -1;
    ok = fwrite(data, 1, len, f) == len;
    /* on the disk before it replaces the old one: a power cut never leaves an empty file */
#ifdef _WIN32
    ok = fflush(f) == 0 && _commit(_fileno(f)) == 0 && ok;
#else
    ok = fflush(f) == 0 && fsync(fileno(f)) == 0 && ok;
#endif
    ok = (fclose(f) == 0) && ok;
    if (!ok || plat_replace_file(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

int file_set_aside(const char *path, char *kept, size_t cap)
{
    int i, n;
    for (i = 1; i < 100; i++) {
        n = i == 1 ? snprintf(kept, cap, "%s.damaged", path) : snprintf(kept, cap, "%s.damaged%d", path, i);
        if (n < 0 || (size_t)n >= cap)
            break;
        if (plat_file_mtime(kept) < 0)
            return plat_replace_file(path, kept);
    }
    return -1;
}
