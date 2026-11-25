CC ?= cc
PKG_CONFIG ?= pkg-config

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wpedantic
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags sdl2 SDL2_image alsa libavformat libavcodec libavutil libswscale)
LDLIBS += $(shell $(PKG_CONFIG) --libs sdl2 SDL2_image alsa libavformat libavcodec libavutil libswscale) -pthread

.PHONY: all clean

all: n64mon

n64mon: n64mon.c source-menu.h recording.h n64.png menu-font.png
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f n64mon tests/recording-smoke

.PHONY: check
check: tests/recording-smoke
	python3 tests/check-recording.py

tests/recording-smoke: tests/recording-smoke.c n64mon.c source-menu.h recording.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDLIBS)
