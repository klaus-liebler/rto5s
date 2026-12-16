#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Builds the cross compiler for the ESP32-S3's ULP-RISC-V coprocessor from upstream sources:
# binutils and GCC 16 (C only) for riscv32-unknown-elf, RV32IMC, ilp32. No C library: a ULP
# program is freestanding (a start file and its own code, libgcc for the rest; port/esp32s3/ulp).
#
# Run in an MSYS2 UCRT64 environment (cmd.exe, from the repository root):
#   set MSYSTEM=UCRT64& C:\opt\msys64\usr\bin\bash -l tools/riscv/build-toolchain.sh
# Result: $PREFIX (default C:\opt\gcc16-riscv32) with bin/riscv32-unknown-elf-{gcc,as,ld,objcopy,...}.
#
# Required MSYS2 packages: make diffutils bison flex mingw-w64-ucrt-x86_64-{gcc,gmp,mpfr,mpc,isl,zstd}
# The sources are the ones of tools/xtensa/build-toolchain.sh (same versions, same checksums).
set -euo pipefail

TARGET=riscv32-unknown-elf
BINUTILS=binutils-2.47
GCC=gcc-16.2.0

HERE=$(cygpath -u "$(cd "$(dirname "$0")" && pwd)")
PREFIX=$(cygpath -u "${PREFIX:-C:/opt/gcc16-riscv32}")
WORK=$(cygpath -u "${WORK:-$HERE/../../build/riscv-toolchain}")
JOBS=${JOBS:-$(nproc)}

mkdir -p "$WORK/dl"
cd "$WORK/dl"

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

cd "$WORK"
rm -rf src obj
mkdir -p src obj
for t in $BINUTILS.tar.xz $GCC.tar.xz; do
    tar -xf dl/$t -C src
done

export PATH="$PREFIX/bin:$PATH"
export MAKEINFO=true  # no texinfo: the manuals are not built
COMMON=(--target=$TARGET --prefix="$PREFIX" --disable-nls --disable-werror MAKEINFO=true)

# ---- binutils -------------------------------------------------------------------------------
mkdir -p obj/binutils && cd obj/binutils
../../src/$BINUTILS/configure "${COMMON[@]}" --disable-gdb --disable-gdbserver --disable-sim \
    --disable-gprof --disable-gprofng --disable-libdecnumber --disable-readline
make MAKEINFO=true -j"$JOBS" && make MAKEINFO=true install-strip
cd "$WORK"

# ---- GCC (C only, libgcc for RV32IMC / ilp32) -------------------------------------------------
mkdir -p obj/gcc && cd obj/gcc
CFLAGS_FOR_TARGET="-Os -g -ffunction-sections -fdata-sections" \
../../src/$GCC/configure "${COMMON[@]}" --enable-languages=c --without-headers --with-newlib \
    --with-arch=rv32imc --with-abi=ilp32 --disable-multilib --disable-shared --disable-threads \
    --disable-tls --disable-libssp --disable-libquadmath --disable-libgomp --disable-libatomic \
    --disable-lto --with-gnu-as --with-gnu-ld
make MAKEINFO=true -j"$JOBS" all-gcc all-target-libgcc && make MAKEINFO=true install-strip-gcc install-target-libgcc
cd "$WORK"

for d in libgmp-10 libmpfr-6 libmpc-3 libisl-23 libzstd libwinpthread-1 libgcc_s_seh-1 libstdc++-6 zlib1 libiconv-2; do
    [ -f /ucrt64/bin/$d.dll ] && cp -f /ucrt64/bin/$d.dll "$PREFIX/bin/" || true
done
cp -f /ucrt64/bin/libisl-*.dll "$PREFIX/bin/" 2>/dev/null || true

"$PREFIX/bin/$TARGET-gcc" --version
echo "toolchain installed in $PREFIX"
