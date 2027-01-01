PREFIX ?= $(HOME)/.local
CFLAGS ?= -O3 -march=native
WP     := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PROTO  := wlr-layer-shell-unstable-v1 xdg-shell viewporter xdg-output-unstable-v1 ext-idle-notify-v1
GEN    := $(PROTO:%=build/%.c) $(PROTO:%=build/%.h)
vpath %.xml protocols $(addprefix $(WP)/,stable/xdg-shell stable/viewporter unstable/xdg-output staging/ext-idle-notify)

cursor-bubble: cursor-bubble.c config.h $(GEN)
	$(CC) -std=gnu11 -Wall $(CFLAGS) -ffast-math -Ibuild $(filter %.c,$^) -o $@ $(shell pkg-config --cflags --libs wayland-client) -lm

build/%.h: %.xml | build
	wayland-scanner client-header $< $@
build/%.c: %.xml | build
	wayland-scanner private-code $< $@
build:
	mkdir -p $@

install: cursor-bubble
	install -Dm755 $< $(PREFIX)/bin/$<

# Build, install, and replace the running bubble.
restart: install
	-pkill -x cursor-bubble
	sleep .3; setsid -f $(PREFIX)/bin/cursor-bubble >/dev/null 2>&1

clean:
	rm -rf build cursor-bubble

.PHONY: install restart clean
