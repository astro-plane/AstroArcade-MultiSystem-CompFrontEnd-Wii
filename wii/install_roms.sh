#!/bin/bash
# Unpacks ROM sets (.7z/.zip) from a folder onto the SD card, only those a game here uses (its rom_set in games/*/game.cfg):
#   bash wii/install_roms.sh [FOLDER]      (default ~/Downloads/cps2; SD is "/Volumes/WII SD")
SRC="${1:-$HOME/Downloads/cps2}"; SD="${SD:-/Volumes/WII SD}"; ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[ -d "$SD" ] || { echo "SD card not found at $SD"; exit 1; }
for a in "$SRC"/*.7z "$SRC"/*.zip; do
  [ -f "$a" ] || continue
  n=$(basename "$a"); n="${n%.*}"; n=$(echo "$n" | sed "s/ *([0-9]*)$//")
  grep -qsx "rom_set = $n" "$ROOT"/games/*/game.cfg || { echo "skip $n (no game uses this set)"; continue; }
  d="$SD/cps2/rom/$n"; mkdir -p "$d"
  if command -v 7zz >/dev/null; then 7zz x -y -o"$d" "$a" >/dev/null
  elif command -v 7z >/dev/null; then 7z x -y -o"$d" "$a" >/dev/null
  else bsdtar --no-mac-metadata -xf "$a" -C "$d" 2>/dev/null || bsdtar -xf "$a" -C "$d"; fi && echo "ok   $n" || echo "FAIL $n"
  find "$d" -name '._*' -delete
done
