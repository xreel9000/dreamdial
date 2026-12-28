# SPDX-License-Identifier: MPL-2.0
CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11 -fPIC -Isrc
LDLIBS  = -lm
SRCS    = $(wildcard src/dsp/*.c src/modem/*.c src/api/*.c)
OBJS    = $(SRCS:src/%.c=build/%.o)

all: build/libsoftv90.so

build/libsoftv90.so: $(OBJS)
	$(CC) -shared -o $@ $^ $(LDLIBS)

build/%.o: src/%.c $(wildcard src/*/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# Hardware tool for the Apple USB Modem (needs libusb-1.0); not part of `all`.
applemodem: build/applemodem
build/applemodem: dreamdial-core/src/modem/applemodem.c
	@mkdir -p build
	$(CC) -O2 -g -Wall -Wextra -std=c11 $(shell pkg-config --cflags libusb-1.0) -o $@ $< $(shell pkg-config --libs libusb-1.0) -lm

# Live call loop in C (USB + SoftV90 + pppd pty threads), loaded by src/hw/rtline.py; not part of `all`. The sources live in dreamdial-core/src (the C engine uses them too).
rtline: build/librtline.so
build/librtline.so: dreamdial-core/src/modem/rtline.c dreamdial-core/src/modem/applemodem.c dreamdial-core/src/modem/apple_timing.h dreamdial-core/src/modem/softv90.h build/libsoftv90.so
	$(CC) -O2 -g -Wall -Wextra -std=c11 -fPIC -shared -Wno-unused-function -Wno-unused-variable $(shell pkg-config --cflags libusb-1.0) -o $@ $< \
	  $(shell pkg-config --libs libusb-1.0) -Lbuild -lsoftv90 -Wl,-rpath,'$$ORIGIN' -lpthread -lm

clean:
	rm -rf build

test: all
	python3 -m pytest -q

.PHONY: all clean test applemodem rtline
