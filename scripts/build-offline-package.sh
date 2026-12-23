#!/usr/bin/env bash
# Build the offline mode package: the folder "offline" the launcher looks for
# beside itself. It holds Windows programs, used on Linux too (inside the game's
# Wine or Proton prefix).
#
#   bash scripts/build-offline-package.sh [OUTPUT_DIR]      (default build/offline)
#
# The launcher's release workflow runs it on a clean checkout of this repository
# at the commit in the launcher's OFFLINE_REF, so it uses only what is in git.
# VERSION is that commit's full id: the launcher compares it with its own.
#
# Needs: git, Go, x86_64-w64-mingw32-gcc (SQLite is C), and for the mod clang
# with the mingw-w64 C++ headers and linker (x86_64-w64-mingw32-g++).
#
# NOTHING from run/ or certs/ belongs in it: every PC makes its own
# certificates and secrets (mmogbrain/cmd/offline-server). Only the files
# listed here are copied.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build/offline}"

if [ -e "$OUT" ] && [ ! -f "$OUT/VERSION" ] && [ -n "$(ls -A "$OUT")" ]; then
  echo "ERROR: $OUT exists and is not an offline package" >&2
  exit 1
fi
for tool in git go x86_64-w64-mingw32-gcc x86_64-w64-mingw32-g++ clang++; do
  command -v "$tool" >/dev/null || { echo "ERROR: $tool is not installed" >&2; exit 1; }
done
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

# mmogbrain builds through go.work, as the server does: on its own its go.mod
# says Go 1.24 while a dependency needs 1.25. dn-dedicated is not in go.work.
# The caller's GOWORK is replaced either way (the launcher's CI sets "off").
export GOOS=windows GOARCH=amd64 GOWORK="$ROOT/go.work"
# -trimpath and -s -w: no paths of the build machine in the programs.
FLAGS=(-trimpath -ldflags="-s -w")

echo "[*] mmogbrain.exe, offline-server.exe"
(cd "$ROOT/mmogbrain" && CGO_ENABLED=1 CC=x86_64-w64-mingw32-gcc go build "${FLAGS[@]}" -o "$OUT/mmogbrain.exe" .)
(cd "$ROOT/mmogbrain" && CGO_ENABLED=1 CC=x86_64-w64-mingw32-gcc go build "${FLAGS[@]}" -o "$OUT/offline-server.exe" ./cmd/offline-server)
echo "[*] dn-dedicated.exe"
(cd "$ROOT/dn-dedicated" && GOWORK=off CGO_ENABLED=0 go build "${FLAGS[@]}" -o "$OUT/dn-dedicated.exe" .)

echo "[*] battle server mod"
bash "$ROOT/battle-server-mod/build-linux.sh" >/dev/null
cp "$ROOT/battle-server-mod/build-linux/dn_host_loadout.dll" "$OUT/"

echo "[*] game data tables"
rm -rf "$OUT/data"
mkdir -p "$OUT/data"
# Only what is in git: no local or generated files travel.
(cd "$ROOT" && git ls-files -z data | xargs -0 -r -I{} cp --parents {} "$OUT/")

cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$OUT/"
version="$(git -C "$ROOT" rev-parse HEAD)"
if [ -n "$(git -C "$ROOT" status --porcelain --untracked-files=no)" ]; then version="$version-dirty"; fi
echo "$version" >"$OUT/VERSION"

# A package without one of its parts is not a package.
for part in mmogbrain.exe offline-server.exe dn-dedicated.exe dn_host_loadout.dll LICENSE NOTICE VERSION; do
  [ -s "$OUT/$part" ] || { echo "ERROR: $part is missing" >&2; exit 1; }
done
[ -n "$(find "$OUT/data" -type f -print -quit)" ] || { echo "ERROR: the game data tables are missing" >&2; exit 1; }

# The server's own certificates, keys and databases must not be in there.
if find "$OUT" -type f \( -name '*.key' -o -name '*.crt' -o -name '*.pem' -o -name '*.db' -o -name '*.env' \) | grep -q .; then
  echo "ERROR: the package holds a key, certificate, database or environment file" >&2
  exit 1
fi
echo "[+] $OUT ($(du -sh "$OUT" | cut -f1))"
