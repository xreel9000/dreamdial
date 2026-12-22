/* SPDX-License-Identifier: MPL-2.0 */
/* file.c - whole-file read and safe write (see file.h). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "file.h"

#include <stdio.h>
#include <stdlib.h>

#ifndef _WIN32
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
    ok = (fclose(f) == 0) && ok;
    if (!ok || plat_replace_file(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}
