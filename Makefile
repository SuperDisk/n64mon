CC ?= cc
PKG_CONFIG ?= pkg-config

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wpedantic
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags sdl2 SDL2_image alsa)
LDLIBS += $(shell $(PKG_CONFIG) --libs sdl2 SDL2_image alsa) -pthread

.PHONY: all clean

all: n64mon

n64mon: n64mon.c source-menu.h n64.png menu-font.png
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f n64mon
