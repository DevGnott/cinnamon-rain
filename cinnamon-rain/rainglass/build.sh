#!/bin/sh
# Builds the rainglass renderer next to this script.
set -e
cd "$(dirname "$0")"
gcc -O2 -Wall -o rainglass rainglass.c rainsim.c $(pkg-config --cflags --libs gtk+-3.0 epoxy xrender x11) -lm
echo "built $(pwd)/rainglass"
