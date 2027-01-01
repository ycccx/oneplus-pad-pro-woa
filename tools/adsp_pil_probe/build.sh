#!/usr/bin/env bash
# Build TB710ADSP staged probe driver + adsp_ctl on Linux cross-compiler host.
# Requirements:
#   - clang + lld-link (LLVM) for aarch64-pc-windows-msvc freestanding driver
#   - llvm-mingw (aarch64-w64-mingw32-clang) for user-mode adsp_ctl.exe
#   - QcomScm.h / QcomRpmh.h / QcomRpmh.c from UniXNU/UniXNU-sm8550-common (BSD-2-Clause-Patent)
#     set IRISKIT to the directory containing QcomRpmh.c, or RISCPATH containing QcomRpmh.c.
#   - QcomGlink.c / QcomGlink.h ship in this directory (vendored from UniXNU, BSD-2-Clause-Patent,
#     with a small OPD2404 extension for late-ACK of a remote-initiated OPEN)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
KIT="${KIT:-/path/to/SM8550Kit/include}"        # win_nt_min.h, winsheng_klog.h (or equivalent minimal ntoskrnl headers)
IRISKIT="${IRISKIT:-/path/to/qcom_kits}"         # QcomScm.h, QcomRpmh.h, QcomRpmh.c
LIBDIR="${LIBDIR:-/path/to/wdk/um}"              # directory containing ntoskrnl.lib for ARM64
export PATH="${LLVM_MINGW_BIN:-/path/to/llvm-mingw/bin}:$PATH"

CFLAGS="--target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin -fno-stack-protector -mno-stack-arg-probe -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-but-set-variable"

clang $CFLAGS -I"$ROOT" -I"$KIT" -I"$IRISKIT" -c "$ROOT/tb710adsp.c" -o "$ROOT/tb710adsp.obj"
clang $CFLAGS -I"$IRISKIT" -c "$IRISKIT/QcomRpmh.c" -o "$ROOT/QcomRpmh.obj"
clang $CFLAGS -DKERNEL -I"$ROOT" -c "$ROOT/QcomGlink.c" -o "$ROOT/QcomGlink.obj"
lld-link /NOLOGO /DRIVER:WDM /SUBSYSTEM:NATIVE,10.00 /OSVERSION:10.0 /DYNAMICBASE /HIGHENTROPYVA /FIXED:NO /NXCOMPAT /TSAWARE:NO /INCREMENTAL:NO /ENTRY:DriverEntry /OUT:"$ROOT/tb710adsp.sys" "$ROOT/tb710adsp.obj" "$ROOT/QcomRpmh.obj" "$ROOT/QcomGlink.obj" "$LIBDIR/ntoskrnl.lib"

aarch64-w64-mingw32-clang -O2 -Wall -Wextra "$ROOT/adsp_ctl.c" -o "$ROOT/adsp_ctl.exe"
echo "Built tb710adsp.sys and adsp_ctl.exe"
