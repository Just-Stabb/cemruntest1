#!/bin/bash
# Builds and runs modsync_test.cpp (patches 0241 / 0242: the modpack and exe update, src/Cafe/Smash4/Smash4ModSync.cpp; docs/modpack-sync.md):
# the manifest, deltas (the RPX's too), the apply / undo / recovery, the path refusals, the transfer over a lossy wire and its resume, then
# a second run: a host process and a guest process over UDP on this machine, through Smash4Net's Mux on CH_SYNC when GEKKONET_DIR is given.
#   run_modsync_test.sh CEMU_TREE [GEKKONET_DIR]
# CEMU_TREE: a Cemu checkout with cemu/patches/0*.patch (0101 - 0242) applied. Needs zlib (-lz). RB_TEST_ASAN=1: AddressSanitizer, UBSan
set -euo pipefail
C=$(cd "$1" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
SAN=""
[ "${RB_TEST_ASAN:-0}" = 1 ] && SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
T="$(dirname "$0")/modsync_test.cpp"
if [ -n "${2:-}" ]; then
  G=$(cd "$2" && pwd)/GekkoLib
  for f in "$G"/src/*.cpp; do
    g++ -std=c++20 -w -O1 $SAN -DGEKKONET_STATIC -I"$G/include" -I"$G/include/private" -I"$G/thirdparty" -I"$G/thirdparty/asio" -c "$f" -o "$OUT/$(basename "$f" .cpp).o" &
  done
  wait
  g++ -std=c++20 -Wall -Wextra -O2 $SAN -DMODSYNC_WITH_MUX -DGEKKONET_STATIC -I"$C/src" -I"$G/include" -iquote "$G/include/private" \
    "$C/src/Cafe/Smash4/Smash4ModSync.cpp" "$C/src/Cafe/Smash4/Smash4Net.cpp" "$T" "$OUT"/*.o -o "$OUT/t" -lz -lpthread
else
  g++ -std=c++20 -Wall -Wextra -O2 $SAN -I"$C/src" "$C/src/Cafe/Smash4/Smash4ModSync.cpp" "$T" -o "$OUT/t" -lz -lpthread
fi
"$OUT/t" "$OUT"
"$OUT/t" "$OUT" --two-process
