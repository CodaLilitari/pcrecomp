#!/bin/sh
# Build and run every win32hle selftest, each linked with the whole layer.
#
# On Linux x86 the default is gcc -m32: guest addresses are host addresses
# (flat). HLE_BASED=1, or any macOS host, builds 64-bit instead, with the
# guest's 4 GB as one block in the host (based; guest_mem.c), and
# HLE_MEM_BASE=0x100000000000ull puts that block at a fixed address (the lift's
# RECOMP_MEM_BASE). Needs SDL2 and
# SDL2_ttf for the target (README; on a Mac, Homebrew's sdl2 and sdl2_ttf), or
# with HLE_SDL3=1, SDL3 and SDL3_ttf.
#
# HLE_WINDOWS=1 builds for 64-bit Windows with mingw-w64 (based), and runs
# each program with HLE_RUN, "wine" from Linux. There is no pkg-config to ask
# there: HLE_SDL_FLAGS is what compiles and links SDL.
set -u
if [ "${HLE_SDL3:-0}" = 1 ]; then SDL=sdl3 TTF=sdl3-ttf LSDL=SDL3 SDLV=-DHLE_SDL3; else SDL=sdl2 TTF=SDL2_ttf LSDL=SDL2 SDLV=; fi
cd "$(dirname "$0")"
CORE=$(ls *.c | grep -v _selftest.c)
TMP=${TMPDIR:-/tmp}
EXE= TESTF=
if [ "${HLE_WINDOWS:-0}" = 1 ]; then
  CC=${CC:-x86_64-w64-mingw32-gcc}
  ARCH="-DRECOMP_MEM_BASE=${HLE_MEM_BASE:-0x100000000000ull} -Iwin -include posix.h"
  LIBS="${HLE_SDL_FLAGS:?what compiles and links SDL for Windows} -lws2_32"
  CORE="$CORE $(ls win/*.c)"
  TESTF="-include selftest.h" EXE=.exe
  TMP=$TMP/hle-windows
  mkdir -p "$TMP"
elif [ "$(uname -s)" = Darwin ] || [ "${HLE_BASED:-0}" = 1 ]; then
  CC=${CC:-cc}
  ARCH=${HLE_MEM_BASE:+-DRECOMP_MEM_BASE=$HLE_MEM_BASE}
  LIBS=$(pkg-config --cflags --libs $SDL $TTF)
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
    for l in lib$LSDL.so lib${LSDL}_ttf.so; do
      f=$($CC $ARCH -print-file-name=$l 2>/dev/null)
      case $f in /*) ;; *) continue ;; esac
      d=${f%/*}/pkgconfig
      [ -d "$d" ] || continue
      d=$(cd "$d" && pwd -P)
      case ":$HLE_PKG_CONFIG_LIBDIR" in *":$d:"*) ;; *) HLE_PKG_CONFIG_LIBDIR=$HLE_PKG_CONFIG_LIBDIR$d: ;; esac
    done
    HLE_PKG_CONFIG_LIBDIR=${HLE_PKG_CONFIG_LIBDIR}/usr/share/pkgconfig
  fi
  # SDL_ttf.h includes only SDL.h, so the flags of SDL_ttf's private
  # requirements (freetype2, harfbuzz and theirs) are not needed: pkgconf stops
  # at depth 1 and does not ask for their 32-bit development files. The
  # older pkg-config, without the option, does the whole walk.
  export PKG_CONFIG_LIBDIR=$HLE_PKG_CONFIG_LIBDIR
  # Ubuntu 24.04's pkgconf 1.8.1 answers depth 1 with nothing and no error
  # (it counts the query itself as a level): an answer without -lSDL is no
  # answer, and the whole walk is asked for.
  LIBS=$(pkg-config --maximum-traverse-depth=1 --cflags --libs $SDL $TTF 2>/dev/null)
  case $LIBS in
    *-l$LSDL*) ;;
    *) if ! LIBS=$(pkg-config --cflags --libs $SDL $TTF); then
         echo "No 32-bit $LSDL and ${LSDL}_ttf in $HLE_PKG_CONFIG_LIBDIR: install their 32-bit development packages, with those they require, or set HLE_PKG_CONFIG_LIBDIR" >&2
         exit 1
       fi ;;
  esac
fi
CFLAGS="$ARCH $SDLV -O1 -Wall -Wno-unused-function -Wno-unused-but-set-variable -D_FILE_OFFSET_BITS=64 -I../recomp32 -I../cdda -I."
# The layer is compiled once, in parallel, and each test is linked against it.
# Each run has its own object folder, so two runs at once cannot mix them.
OBJ=$(mktemp -d "$TMP/hle-obj.XXXXXX") || exit 1
trap 'rm -rf "$OBJ"' EXIT
# Compiling takes SDL's compiler flags only: clang warns about each -L and -l.
SDLC=
for f in $LIBS; do case $f in -L*|-l*|-Wl,*|*.a) ;; *) SDLC="$SDLC $f" ;; esac; done
for c in $CORE ../cdda/cdda.c; do
  base=$(basename "$c" .c)
  # shellcheck disable=SC2086  # CFLAGS and SDLC are lists
  { $CC $CFLAGS $SDLC -c "$c" -o "$OBJ/$base.o" || echo "BUILD FAIL  $c" > "$OBJ/$base.fail"; } &
done
wait
if ls "$OBJ"/*.fail > /dev/null 2>&1; then cat "$OBJ"/*.fail; exit 1; fi
fail=0
for t in *_selftest.c; do
  exe=$TMP/${t%.c}$EXE
  # shellcheck disable=SC2086  # CFLAGS, TESTF, LIBS and HLE_RUN are lists
  if $CC $CFLAGS $TESTF "$OBJ"/*.o "$t" $LIBS -lpthread -lm -o "$exe"; then
    if SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy ${HLE_RUN:-} "$exe" > "$exe.out" 2>&1; then echo "ok    $t"; else echo "FAIL  $t"; grep "FAIL" "$exe.out" || tail -5 "$exe.out"; fail=1; fi
  else
    echo "BUILD FAIL  $t"; fail=1
  fi
done
exit $fail
