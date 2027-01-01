#!/bin/bash
# Rebuilds cursor-bubble next to its source.
set -e; cd "$(dirname "$(readlink -f "$0")")"; t=$(mktemp -d); trap 'rm -r "$t"' EXIT; P=/usr/share/wayland-protocols
gen(){ wayland-scanner client-header "$1" "$t/$2.h"; wayland-scanner private-code "$1" "$t/$2.c"; }
gen wlr-layer-shell-unstable-v1.xml layer; gen $P/stable/viewporter/viewporter.xml viewporter; gen $P/stable/presentation-time/presentation-time.xml present; gen $P/stable/xdg-shell/xdg-shell.xml xdg
gen $P/unstable/xdg-output/xdg-output-unstable-v1.xml xdgout; gen $P/staging/ext-idle-notify/ext-idle-notify-v1.xml idle
gcc -O3 -ffast-math -std=gnu11 -Wall -Wextra -Wno-unused-parameter -I"$t" cursor-bubble.c "$t"/*.c -o cursor-bubble.new $(pkg-config --cflags --libs wayland-client) -lm
mv cursor-bubble.new cursor-bubble
