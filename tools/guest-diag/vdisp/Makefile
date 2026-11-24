# SPDX-License-Identifier: BSD-3-Clause
# Guest virtual-display / GZDoom-on-X11 capture tooling.
CC ?= cc
CFLAGS ?= -O2 -Wall

all: globjprobe glburn sdl_cap.so

globjprobe: globjprobe.c
	$(CC) $(CFLAGS) -o $@ $< -lGL -lX11

glburn: glburn.c
	$(CC) $(CFLAGS) -o $@ $< -lGL -lX11

sdl_cap.so: sdl_cap.c
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< -lX11 -lGL -ldl

clean:
	rm -f globjprobe glburn sdl_cap.so

.PHONY: all clean
