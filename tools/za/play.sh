#!/bin/bash
# Keyboard controls include the arrow keys, Enter for A, Backspace for B, P for Plus and M for Minus.
# WASD moves the stick. K/J/L/I map to A/B/X/Y.
# The debugger logs to za-tools/play.log and the game captures a frame every 120 frames.
S=$HOME/recomp/za-tools
cd $HOME/recomp/LASRecomp
rm -f build/frame_*.png
export LARECOMP_SETTINGS=$S/za.ini LARECOMP_SCREENSHOT_EVERY=${SHOT:-120} LARECOMP_WAIT_DUMP=${WAIT:-10} LARECOMP_PROF_SVC=1 LARECOMP_SKIP_WHY=1 LD_LIBRARY_PATH=$PWD/build/deps/lib
gdb -q -batch -x $S/hang.gdb --args ./build/lasrecomp extracted --play > $S/play.log 2>&1
echo "rc=$?"
