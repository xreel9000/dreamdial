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

clean:
	rm -rf build

test: all
	python3 -m pytest -q

.PHONY: all clean test
