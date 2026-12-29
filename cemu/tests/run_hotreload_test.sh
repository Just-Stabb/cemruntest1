#!/bin/bash
# Builds and runs hotreload_test.cpp (patches 0243 / 0244: hot reload of mod files, src/Cafe/Smash4/Smash4HotReload.cpp;
# docs/hot-reload-research.md): the table, the watcher's debounce, the plan and its refusals, the table given to the game's refresh, the
# folders' priorities, and the guest steps on fake memory; 0245's hot reload folder (the game's table format, the merge, the boot overlay,
# deletes; hotreload_drop_check.py reads the tables it wrote); 0246's folders (both default folders as one tree, the hint). Then, when an exe is given, hotreload_acmd_test.py: the ACMD swap through the
# game's own converter and bind (unicorn on the exe's sections), and hotreload_drop_exe_test.py: a packed folder's file read on its own,
# and hotreload_params_exe_test.py: 0261's words, and with HR_PARAMS_DIR (parameter files as the game has them) the game's own parse read
# again over the same layout in place.
#   [HR_PARAMS_DIR=DIR] run_hotreload_test.sh CEMU_TREE [CROSS_F.rpx ...]
# CEMU_TREE: a Cemu checkout with cemu/patches/0*.patch (0101 - 0246) applied. Needs zlib (-lz); the exe test python3 and unicorn.
# RB_TEST_ASAN=1: AddressSanitizer, UBSan
set -euo pipefail
C=$(cd "$1" && pwd)
shift
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
SAN=""
[ "${RB_TEST_ASAN:-0}" = 1 ] && SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
D="$(cd "$(dirname "$0")" && pwd)"
g++ -std=c++20 -Wall -Wextra -O2 $SAN -I"$C/src" "$C/src/Cafe/Smash4/Smash4HotReload.cpp" "$D/hotreload_test.cpp" -o "$OUT/t" -lz -lpthread
"$OUT/t" "$OUT"
python3 "$D/hotreload_drop_check.py" "$OUT"      # 0245: the tables it wrote, read by tools/rf_check.py, rf_diff.py and the game's way
if [ $# -gt 0 ]; then
  python3 "$D/hotreload_acmd_test.py" "$@"
  python3 "$D/hotreload_drop_exe_test.py" "$@"    # 0245: a file in a packed folder read on its own (0x032D4C88 / 0x032D4D38)
  python3 "$D/hotreload_params_exe_test.py" "$@" ${HR_PARAMS_DIR:+--params "$HR_PARAMS_DIR"}   # 0261: the params read again in place
fi
