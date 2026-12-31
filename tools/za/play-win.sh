#!/bin/bash
# Windows keyboard play helper (arrows = d-pad, Enter = A, Backspace = B, P = Plus, M = Minus, WASD = analog stick,
# K/J/L/I = A/B/X/Y). Log in tools/za/play.log, SHOT=<n>: screenshot every n frames to build/frame_*.png.
S=$(cd "$(dirname "$0")" && pwd)
cd "$S/../.." || exit 1
# EXE=build/o1/PokeLA-Victor.exe also takes that build's game library
[ -n "$EXE" ] && [ -z "$LARECOMP_GAME_LIB" ] && export LARECOMP_GAME_LIB="$PWD/$(dirname "$EXE")/lasgame.dll"
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
rm -f build/frame_*.png
export LARECOMP_SETTINGS=$S/za.ini LARECOMP_SCREENSHOT_EVERY=${SHOT:-0} LARECOMP_WAIT_DUMP=${WAIT:-10} LARECOMP_PROF_SVC=1 LARECOMP_SKIP_WHY=1
./${EXE:-build/PokeLA-Victor.exe} extracted --play > "$S/play.log" 2>&1
echo "rc=$?"
