# SPDX-License-Identifier: MPL-2.0
# DreamPi's native windows (Linux, GTK 3):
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

LEGACY_SRC := main.c net.c $(CJSON)/cJSON.c
dreamdial-legacy: $(LEGACY_SRC) net.h $(IUP)/lib/libiup.a
	$(CC) $(CFLAGS) -std=c99 $(WARN) $(GTK_CFLAGS) -I$(IUP)/include -I$(CJSON) -o $@ $(LEGACY_SRC) \
	  $(IUP)/lib/libiup.a $(GTK_LIBS) -lX11 -lm -lpthread

$(IUP)/lib/libiup.a:
	./build-iup.sh

clean:
	rm -f dreamdial-web dreamdial-legacy

.PHONY: all clean
