#!/bin/sh
# The Arbiter with its window, from the build folder. Close the window to stop
# it. Never run two arbiters at once.
cd /home/john/JS8Call/arbiter || exit 1
exec build/arbiter "$@"
