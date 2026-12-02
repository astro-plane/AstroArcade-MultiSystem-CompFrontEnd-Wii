#!/bin/bash
# Translates and builds games for the SD card: bash wii/build_games.sh sf2ce hsf2 ...
cd "$(dirname "$0")/.." || exit 1
for g in "$@"; do
  echo "=== $g"
  make GAME="$g" gen > /tmp/gen_$g.log 2>&1 || { echo "gen FAILED (/tmp/gen_$g.log)"; tail -5 /tmp/gen_$g.log; continue; }
  GAME="$g" wii/build.sh || echo "build FAILED: $g"
done
