#!/usr/bin/env bash
# SPDX-License-Identifier: EUPL-1.2
#
# Builds the ESP32-S3 cross toolchain from upstream sources: binutils, GCC 16 (C, C++) and newlib
# for the target xtensa-esp32s3-elf (Xtensa LX7, windowed ABI, single-precision FPU).
#
# Upstream GCC and binutils know Xtensa, but every Xtensa core is configured: the ISA options
# (windows, FPU, MAC16, loops, ...) and the instruction encodings come from a "core overlay".
# Espressif publishes the overlay of each chip (github.com/espressif/xtensa-overlays); it replaces
# include/xtensa-config.h (gcc, binutils), bfd/xtensa-modules.c (binutils) and newlib's core-isa.h.
# Nothing else of Espressif's toolchain fork is used.
#
# Run in an MSYS2 UCRT64 environment (cmd.exe, from the repository root):
#   set MSYSTEM=UCRT64& C:\opt\msys64\usr\bin\bash -l tools/xtensa/build-toolchain.sh
# Result: $PREFIX (default C:\opt\gcc16-xtensa-esp32s3) with bin/xtensa-esp32s3-elf-{gcc,g++,as,ld,...}.
#
# Required MSYS2 packages: make diffutils patch bison flex
#   mingw-w64-ucrt-x86_64-{gcc,gmp,mpfr,mpc,isl,zstd}
set -euo pipefail

TARGET=xtensa-esp32s3-elf
BINUTILS=binutils-2.47
GCC=gcc-16.2.0
NEWLIB=newlib-4.6.0.20260123
OVERLAY_REV=ef3bd5ed567e363e714d32402e73f2be99f03cfe

HERE=$(cygpath -u "$(cd "$(dirname "$0")" && pwd)")
PREFIX=$(cygpath -u "${PREFIX:-C:/opt/gcc16-xtensa-esp32s3}")
WORK=$(cygpath -u "${WORK:-$HERE/../../build/xtensa-toolchain}")
JOBS=${JOBS:-$(nproc)}

mkdir -p "$WORK/dl"
cd "$WORK/dl"

# ---- download and verify (sha512 from sourceware / the GPG-verified GNU releases) -----------
fetch() {  # url file sha512
    if [ ! -f "$2" ]; then
        curl -fsSL --retry 5 --retry-all-errors -o "$2.part" "$1"
        mv "$2.part" "$2"
    fi
    if ! echo "$3  $2" | sha512sum -c --quiet -; then
        rm -f "$2"
        echo "error: $2 has the wrong checksum (removed; run again to download it anew)" >&2
        exit 1
    fi
}
fetch https://ftp.gnu.org/gnu/binutils/$BINUTILS.tar.xz $BINUTILS.tar.xz \
    3126a1064374d8da40d4d70630c204ed1e75d542c447d53fca9778c7ceff095c28e9b445e15a313fef9729082d7966471ee6b5b715d479aa6d568528743e1d98
fetch https://ftp.gnu.org/gnu/gcc/$GCC/$GCC.tar.xz $GCC.tar.xz \
    c51c30ca7422d0cbecf504b2e0f33c3aca31e0f90a76b65217f465163fa6fa17b3f5de39e145c47e5bab90ac0ce7fff3b03c8d553ae36e01faaea5a50f8648d1
fetch https://sourceware.org/pub/newlib/$NEWLIB.tar.gz $NEWLIB.tar.gz \
    ffa16d6465c0b429264c46395fa760fbcf072d3ff86e87330ba1f483efcfe66393ef83b03932759444a0ebeaef94d3ca58a59e91ab7b97b2a6ac6be2e7589657
fetch https://github.com/espressif/xtensa-overlays/archive/$OVERLAY_REV.tar.gz overlays.tar.gz \
    e63a3ecef257b338e0e133e823925142ac9ea02c2511d2ed913dd0004f42989220db65b932a05f05f16601dd7ac75747ba2a2c3d900843514f87537f45517907

# ---- source trees + core overlay --------------------------------------------------------------
cd "$WORK"
rm -rf src obj
mkdir -p src obj
for t in $BINUTILS.tar.xz $GCC.tar.xz $NEWLIB.tar.gz overlays.tar.gz; do
    tar -xf dl/$t -C src
done
OVL=src/xtensa-overlays-$OVERLAY_REV/xtensa_esp32s3
cp -r $OVL/binutils/. src/$BINUTILS/
cp -r $OVL/gcc/. src/$GCC/
cp -r $OVL/newlib/. src/$NEWLIB/

export PATH="$PREFIX/bin:$PATH"
export MAKEINFO=true  # no texinfo: the manuals are not built
COMMON=(--target=$TARGET --prefix="$PREFIX" --disable-nls --disable-werror MAKEINFO=true)

# ---- binutils -------------------------------------------------------------------------------
mkdir -p obj/binutils && cd obj/binutils
../../src/$BINUTILS/configure "${COMMON[@]}" --disable-gdb --disable-gdbserver --disable-sim \
    --disable-gprof --disable-gprofng --disable-libdecnumber --disable-readline
make MAKEINFO=true -j"$JOBS" && make MAKEINFO=true install-strip
cd "$WORK"

# ---- GCC stage 1 (C only, for newlib) ---------------------------------------------------------
GCC_COMMON=(--with-newlib --disable-shared --disable-threads --disable-tls --disable-libssp
            --disable-libquadmath --disable-libgomp --disable-libatomic --disable-multilib
            --disable-lto --with-gnu-as --with-gnu-ld)
mkdir -p obj/gcc1 && cd obj/gcc1
../../src/$GCC/configure "${COMMON[@]}" "${GCC_COMMON[@]}" --enable-languages=c --without-headers
make MAKEINFO=true -j"$JOBS" all-gcc all-target-libgcc && make MAKEINFO=true install-gcc install-target-libgcc
cd "$WORK"

# ---- newlib (the nano configuration as the only libc: no heap at run time) ---------------------
mkdir -p obj/newlib && cd obj/newlib
CFLAGS_FOR_TARGET="-Os -g -ffunction-sections -fdata-sections -mlongcalls" \
../../src/$NEWLIB/configure --target=$TARGET --prefix="$PREFIX" MAKEINFO=true \
    --disable-newlib-supplied-syscalls --enable-newlib-reent-small --disable-newlib-fvwrite-in-streamio \
    --disable-newlib-fseek-optimization --disable-newlib-wide-orient --enable-newlib-nano-malloc \
    --disable-newlib-unbuf-stream-opt --enable-lite-exit --enable-newlib-global-atexit \
    --enable-newlib-nano-formatted-io --disable-nls
make MAKEINFO=true -j"$JOBS" && make MAKEINFO=true install
cd "$WORK"

# ---- GCC final (C, C++ with libstdc++ on newlib) -----------------------------------------------
mkdir -p obj/gcc2 && cd obj/gcc2
CFLAGS_FOR_TARGET="-Os -g -ffunction-sections -fdata-sections -mlongcalls" \
CXXFLAGS_FOR_TARGET="-Os -g -ffunction-sections -fdata-sections -mlongcalls" \
../../src/$GCC/configure "${COMMON[@]}" "${GCC_COMMON[@]}" --enable-languages=c,c++ \
    --with-headers="$PREFIX/$TARGET/include" --with-libstdcxx-zoneinfo=no \
    --disable-libstdcxx-pch --disable-libstdcxx-verbose --disable-libstdcxx-backtrace \
    --enable-libstdcxx-static-eh-pool --with-libstdcxx-eh-pool-obj-count=0
make MAKEINFO=true -j"$JOBS" && make MAKEINFO=true install-strip
cd "$WORK"

# The host runtime DLLs the compiler needs outside MSYS2 (like the arm toolchain's PATH entry)
for d in libgmp-10 libmpfr-6 libmpc-3 libisl-23 libzstd libwinpthread-1 libgcc_s_seh-1 libstdc++-6 zlib1 libiconv-2; do
    [ -f /ucrt64/bin/$d.dll ] && cp -f /ucrt64/bin/$d.dll "$PREFIX/bin/" || true
done
cp -f /ucrt64/bin/libisl-*.dll "$PREFIX/bin/" 2>/dev/null || true

"$PREFIX/bin/$TARGET-g++" --version
echo "toolchain installed in $PREFIX"
