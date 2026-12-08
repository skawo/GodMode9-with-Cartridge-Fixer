#!/bin/bash
# Builds the PC bench (Linux or WSL, gcc with 32-bit support: gcc-multilib).
# The real fixer sources are compiled for a 32-bit host, like the ARM9, with
# AddressSanitizer and UndefinedBehaviorSanitizer, with the fault injection (FIXER_SIM).
#   bash bench/build.sh            -> bench/out/fixbench
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=bench/out
mkdir -p "$OUT"

SRC_FIXER="arm9/source/utils/fixer.c arm9/source/utils/fixerunit.c arm9/source/utils/fixerfiles.c
  arm9/source/utils/fixerrescue.c arm9/source/utils/fixersim.c arm9/source/utils/fixerui.c
  arm9/source/utils/fixerpre.c arm9/source/utils/fixerref.c
  arm9/source/game/romfs.c arm9/source/game/exefs.c arm9/source/common/utf.c"
SRC_BENCH="bench/host/main.c bench/host/stubs.c bench/host/sha256.c"

INC="-Ibench/host/include -Ibench/host -Icommon -Iarm9/source/common -Iarm9/source/game
  -Iarm9/source/gamecart -Iarm9/source/utils"

# -fno-sanitize-recover: the first sanitizer report fails the run.
# -Wno-format-truncation: glibc's fortified snprintf flags "dir/name" paths that
# cannot reach FIX_PATH_MAX (the folder name is capped at 63 characters).
# -fshort-enums: devkitARM makes enums one byte, as here; a 4-byte read of one is then caught by ASan.
gcc -m32 -std=gnu11 -O1 -g -fshort-enums -DARM9 -DFIXER_SIM -D_FILE_OFFSET_BITS=64 \
    -DTITLE_MAX_CONTENTS=1024 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-format-truncation \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    $INC $SRC_FIXER $SRC_BENCH -o "$OUT/fixbench"
echo "built $OUT/fixbench"
