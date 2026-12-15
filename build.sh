#!/bin/sh
# Build hdmiin for the Goggles 3 (aarch64, Android API 28).
#
# Needs an Android NDK clang and the two DJI runtime libraries that live on the
# goggles. Set these in the environment, or put them in a local build.env (gitignored):
#
#   NDK_BIN   the NDK's .../toolchains/llvm/prebuilt/<host>/bin directory
#   DJI_LIBS  a directory holding libOmxCore.so and libduml_hal.so, pulled from your
#             own goggles (adb pull /system/lib64/libOmxCore.so, etc.; see README)
#
# The DJI libraries are proprietary and are not distributed with this project.
set -e
cd "$(dirname "$0")"
[ -f build.env ] && . ./build.env
: "${NDK_BIN:?set NDK_BIN (see the header of build.sh) or create a build.env}"
: "${DJI_LIBS:?set DJI_LIBS (see the header of build.sh) or create a build.env}"
CLANG="$NDK_BIN/clang"; [ -x "$CLANG" ] || CLANG="$NDK_BIN/clang.exe"
"$CLANG" --target=aarch64-linux-android28 -mcpu=cortex-a55 -O3 -Wall -Wextra -Wno-unused-parameter \
  -Iinclude -fPIE -pie \
  -Wl,--pack-dyn-relocs=none -Wl,--allow-shlib-undefined -Wl,-z,max-page-size=4096 \
  hdmiin.c jpgdec.c picture.c "$DJI_LIBS/libOmxCore.so" "$DJI_LIBS/libduml_hal.so" -lm -o hdmiin
ls -l hdmiin
