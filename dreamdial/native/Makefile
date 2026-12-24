# SPDX-License-Identifier: MPL-2.0
# DreamDial's native windows (Linux, GTK 3):
#   dreamdial-web     the modern interface in a plain window (system WebKitGTK, loaded at run time)
#   dreamdial-legacy  the legacy interface (C + IUP). First build runs ./build-iup.sh to fetch IUP.

CC      ?= cc
IUP     := third_party/iup
CJSON   := third_party/cjson
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type
GTK_CFLAGS := $(shell pkg-config --cflags gtk+-3.0)
GTK_LIBS   := $(shell pkg-config --libs gtk+-3.0)

all: dreamdial-web dreamdial-legacy

dreamdial-web: webview.c
	$(CC) $(CFLAGS) $(WARN) $(GTK_CFLAGS) -o $@ webview.c $(GTK_LIBS) -ldl

STB     := third_party/stb
LEGACY_SRC := main.c settings_tab.c ata_tab.c vmu_tab.c games_tab.c clist.c pics.c net.c $(CJSON)/cJSON.c
dreamdial-legacy: $(LEGACY_SRC) legacy.h net.h $(STB)/stb_image.h $(IUP)/lib/libiup.a
	$(CC) $(CFLAGS) -std=c99 $(WARN) $(GTK_CFLAGS) -I$(IUP)/include -I$(CJSON) -I$(STB) -o $@ $(LEGACY_SRC) \
	  $(IUP)/lib/libiup.a $(GTK_LIBS) -lX11 -lm -lpthread

$(IUP)/lib/libiup.a:
	./build-iup.sh

# The legacy window for Windows, XP and later (32-bit; needs mingw-w64)
W32 := i686-w64-mingw32-
W32_FLAGS := -Os -std=gnu99 -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -DWINVER=0x0501 -D__USE_MINGW_ANSI_STDIO=1
dreamdial-legacy.exe: $(LEGACY_SRC) legacy.h net.h $(STB)/stb_image.h legacy.rc legacy.manifest ../../dreamdial-core/src/gui/win_icon.h $(IUP)/lib-win32/libiup.a
	$(W32)windres legacy.rc -o legacy-res.o
	$(W32)gcc $(W32_FLAGS) $(WARN) -I$(IUP)/include -I$(CJSON) -I$(STB) -o $@ $(LEGACY_SRC) legacy-res.o \
	  $(IUP)/lib-win32/libiup.a -static -s -mwindows -lcomctl32 -lcomdlg32 -lole32 -luuid -lgdi32 -lws2_32 -lwinmm
	rm -f legacy-res.o

$(IUP)/lib-win32/libiup.a:
	./build-iup.sh win32

clean:
	rm -f dreamdial-web dreamdial-legacy dreamdial-legacy.exe

.PHONY: all clean
