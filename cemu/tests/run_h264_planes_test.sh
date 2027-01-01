#!/bin/bash
# Builds and runs h264_planes_test.cpp (patch 0271: the H264 decoder's frame buffers kept for the texture cache, so a graphic pack's
# TextureRedefine can't clear a movie's Y or UV plane; src/Cafe/OS/libs/h264_avc/H264OutputPlanes.cpp) against a patched Cemu tree.
#   run_h264_planes_test.sh CEMU_TREE FMT_INCLUDE_DIR
set -euo pipefail
C=$(cd "$1" && pwd)
F=$(cd "$2" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
D="$(cd "$(dirname "$0")" && pwd)"
g++ -std=c++20 -w -O1 -DFMT_HEADER_ONLY -D__linux__ -I"$C/src" -I"$C/src/Common" -I"$C/dependencies" -I"$F" \
  -include "$C/src/Common/precompiled.h" "$C/src/Cafe/OS/libs/h264_avc/H264OutputPlanes.cpp" "$D/h264_planes_test.cpp" -o "$OUT/t" -lpthread
"$OUT/t"
