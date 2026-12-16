#!/bin/sh
# Build and run every win32hle selftest, each linked with the whole layer.
#
# On Linux x86 the default is gcc -m32: guest addresses are host addresses
# (flat). HLE_BASED=1, or any macOS host, builds 64-bit instead, with the
# guest's 4 GB as one block in the host (based; guest_mem.c), and
# HLE_MEM_BASE=0x100000000000ull puts that block at a fixed address (the lift's
# RECOMP_MEM_BASE). Needs SDL2 and
# SDL2_ttf for the target (README; on a Mac, Homebrew's sdl2 and sdl2_ttf).
set -u
cd "$(dirname "$0")"
CORE=$(ls *.c | grep -v _selftest.c)
TMP=${TMPDIR:-/tmp}
UNAME=$(uname -s)
IS_WIN=0
case "$UNAME" in
  MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;;
esac
EXTRA_CFLAGS=
EXTRA_LDFLAGS=
EXE_EXT=
if [ "$IS_WIN" = 1 ]; then
  CC=${CC:-gcc}
  ARCH=${HLE_MEM_BASE:+-DRECOMP_MEM_BASE=$HLE_MEM_BASE}
  RAW_LIBS=$(pkg-config --cflags --libs sdl2 SDL2_ttf)
  LIBS=
  for f in $RAW_LIBS; do
    case $f in -Dmain=SDL_main|-lSDL2main|-mwindows|-Wl,-subsystem,windows|-Wl,--subsystem,windows) ;; *) LIBS="$LIBS $f" ;; esac
  done
  EXTRA_CFLAGS="-DSDL_MAIN_HANDLED -Iwin -include win/posix.h"
  EXTRA_LDFLAGS="-lws2_32 -lwinmm"
  EXE_EXT=".exe"
  TMP=$TMP/hle-win
  mkdir -p "$TMP"
elif [ "$UNAME" = Darwin ] || [ "${HLE_BASED:-0}" = 1 ]; then
  CC=${CC:-cc}
  ARCH=${HLE_MEM_BASE:+-DRECOMP_MEM_BASE=$HLE_MEM_BASE}
  LIBS=$(pkg-config --cflags --libs sdl2 SDL2_ttf)
  TMP=$TMP/hle-based
  mkdir -p "$TMP"
else
  CC=${CC:-gcc}
  ARCH=-m32
  # pkg-config reads the .pc files beside the 32-bit libSDL2.so and
  # libSDL2_ttf.so the compiler itself would link (Debian
  # /usr/lib/i386-linux-gnu, Fedora /usr/lib, Arch /usr/lib32), never the
  # host's 64-bit ones. -print-file-name answers on gcc and clang alike, with
  # the bare name when the library is not there. HLE_PKG_CONFIG_LIBDIR
  # replaces that search.
  if [ -z "${HLE_PKG_CONFIG_LIBDIR:-}" ]; then
    HLE_PKG_CONFIG_LIBDIR=
    for l in libSDL2.so libSDL2_ttf.so; do
      f=$($CC $ARCH -print-file-name=$l 2>/dev/null)
      case $f in /*) ;; *) continue ;; esac
      d=${f%/*}/pkgconfig
      [ -d "$d" ] || continue
      d=$(cd "$d" && pwd -P)
      case ":$HLE_PKG_CONFIG_LIBDIR" in *":$d:"*) ;; *) HLE_PKG_CONFIG_LIBDIR=$HLE_PKG_CONFIG_LIBDIR$d: ;; esac
    done
    HLE_PKG_CONFIG_LIBDIR=${HLE_PKG_CONFIG_LIBDIR}/usr/share/pkgconfig
  fi
  # SDL_ttf.h includes only SDL.h, so the flags of SDL2_ttf's private
  # requirements (freetype2, harfbuzz and theirs) are not needed: pkgconf stops
  # at depth 1 and does not ask for their 32-bit development files. The
  # older pkg-config, without the option, does the whole walk.
  export PKG_CONFIG_LIBDIR=$HLE_PKG_CONFIG_LIBDIR
  if ! LIBS=$(pkg-config --maximum-traverse-depth=1 --cflags --libs sdl2 SDL2_ttf 2>/dev/null ||
              pkg-config --cflags --libs sdl2 SDL2_ttf); then
    echo "No 32-bit SDL2 and SDL2_ttf in $HLE_PKG_CONFIG_LIBDIR: install their 32-bit development packages, with those they require, or set HLE_PKG_CONFIG_LIBDIR" >&2
    exit 1
  fi
fi
CFLAGS="$ARCH -O1 -Wall -Wno-unused-function -Wno-unused-but-set-variable -I../recomp32 -I. $EXTRA_CFLAGS"
# The layer is compiled once, in parallel, and each test is linked against it.
# Each run has its own object folder, so two runs at once cannot mix them.
OBJ=$(mktemp -d "$TMP/hle-obj.XXXXXX") || exit 1
trap 'rm -rf "$OBJ"' EXIT
# Compiling takes SDL's compiler flags only: clang warns about each -L and -l.
SDLC=
for f in $LIBS; do case $f in -L*|-l*|-Wl,*) ;; *) SDLC="$SDLC $f" ;; esac; done
for c in $CORE; do
  # shellcheck disable=SC2086  # CFLAGS and SDLC are lists
  { $CC $CFLAGS $SDLC -c "$c" -o "$OBJ/${c%.c}.o" || echo "BUILD FAIL  $c" > "$OBJ/${c%.c}.fail"; } &
done
if [ "$IS_WIN" = 1 ]; then
  # shellcheck disable=SC2086
  { $CC $CFLAGS $SDLC -c win/posix.c -o "$OBJ/posix.o" || echo "BUILD FAIL  win/posix.c" > "$OBJ/posix.fail"; } &
fi
wait
if ls "$OBJ"/*.fail > /dev/null 2>&1; then cat "$OBJ"/*.fail; exit 1; fi
fail=0
for t in *_selftest.c; do
  exe=$TMP/${t%.c}$EXE_EXT
  # shellcheck disable=SC2086  # CFLAGS, LIBS and EXTRA_LDFLAGS are lists
  if $CC $CFLAGS "$OBJ"/*.o "$t" $LIBS -lpthread -lm $EXTRA_LDFLAGS -o "$exe"; then
    if [ "$IS_WIN" = 1 ]; then
      if env -u TMPDIR SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$exe" > "$exe.out" 2>&1; then echo "ok    $t"; else echo "FAIL  $t"; tail -5 "$exe.out"; fail=1; fi
    elif SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$exe" > "$exe.out" 2>&1; then echo "ok    $t"; else echo "FAIL  $t"; tail -5 "$exe.out"; fail=1; fi
  else
    echo "BUILD FAIL  $t"; fail=1
  fi
done
exit $fail
