/* SPDX-License-Identifier: MPL-2.0 */
/* win_icon.h - the window's icon, from the .ico kept in the program as plain
 * data (RCDATA 1). Only DreamDial.exe has a real program icon: in the folder
 * it's the one to start. */
#ifndef DPC_WIN_ICON_H
#define DPC_WIN_ICON_H
#include <windows.h>

/* the smallest picture of at least px pixels, else the biggest; NULL if there is none */
static HICON win_icon(HINSTANCE inst, int px)
{
    HRSRC r = FindResourceA(inst, MAKEINTRESOURCEA(1), MAKEINTRESOURCEA(10));      /* RT_RCDATA */
    const BYTE *p = r ? (const BYTE *)LockResource(LoadResource(inst, r)) : NULL;
    DWORD len = r ? SizeofResource(inst, r) : 0, at = 0, size = 0;
    int i, n, best = 0;
    if (!p || len < 6)
        return NULL;
    n = p[4] | p[5] << 8;
    for (i = 0; i < n && 6 + 16 * (DWORD)(i + 1) <= len; i++) {
        const BYTE *e = p + 6 + 16 * i;
        int w = e[0] ? e[0] : 256;
        if (!best || (best < px ? w > best : w >= px && w < best)) {
            best = w;
            size = e[8] | e[9] << 8 | e[10] << 16 | (DWORD)e[11] << 24;
            at = e[12] | e[13] << 8 | e[14] << 16 | (DWORD)e[15] << 24;
        }
    }
    if (!best || at > len || size > len - at)
        return NULL;
    return CreateIconFromResourceEx((PBYTE)(p + at), size, TRUE, 0x00030000, px, px, 0);
}
#endif
