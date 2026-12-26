#!/usr/bin/env bash
# Publishes what community match hosts are checked against: the list of the
# operator's game files (sizes and SHA-256, no file contents) and the mod DLL
# they download. Run it again after every change to the mod or the game files.
#
#   scripts/make-host-files.sh GAME_DIR [OUT_DIR] [MOD_DLL]
#
# GAME_DIR  the game folder that holds DreadGame/Binaries/Win64
# OUT_DIR   default $DN_HOST_FILES_DIR, else run/host-files
# MOD_DLL   default the wer.dll deployed in GAME_DIR
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GAME_DIR="${1:?usage: make-host-files.sh GAME_DIR [OUT_DIR] [MOD_DLL]}"
OUT="${2:-${DN_HOST_FILES_DIR:-$ROOT/run/host-files}}"
MOD="${3:-$GAME_DIR/DreadGame/Binaries/Win64/wer.dll}"
[ -f "$MOD" ] || { echo "no mod DLL at $MOD" >&2; exit 1; }

BIN="$(mktemp -d)"
trap 'rm -rf "$BIN"' EXIT
(cd "$ROOT/dn-dedicated" && GOWORK=off CGO_ENABLED=0 go build -o "$BIN/dn-dedicated" .)
"$BIN/dn-dedicated" agent manifest --game-dir "$GAME_DIR" --mod-dll "$MOD" --out "$OUT"
echo "written to $OUT"
