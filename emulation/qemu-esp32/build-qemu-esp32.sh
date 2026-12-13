#!/usr/bin/env bash
# SPDX-License-Identifier: EUPL-1.2
#
# Build Espressif's QEMU fork (machine esp32s3) with the rto5s patches (patches/*.patch): models
# that the fork leaves out or only stubs, so the ESP32-S3 drivers can be tested in the emulator
# (CLAUDE.md: an emulator gap is fixed in the emulator model).
#
# Run in an MSYS2 UCRT64 environment (from the repository root):
#   set MSYSTEM=UCRT64& C:\opt\msys64\usr\bin\bash -l emulation/qemu-esp32/build-qemu-esp32.sh
# The source is unpacked and built in build/qemu-esp32 of this repository.
#
# Result: a self-contained installation (qemu-system-xtensa.exe + DLLs + the chip ROMs) in
# $PREFIX (default C:\opt\qemu-esp32-rto5s).
#
# Required MSYS2 packages:
#   make diffutils patch mingw-w64-ucrt-x86_64-{gcc,meson,ninja,python,pkgconf,glib2,pixman,dtc,zlib,libgcrypt}
set -euo pipefail

# GitHub's archive has no subprojects (keycodemapdb, ...): meson fetches them with git. MSYS2 has no
# git unless installed; Git for Windows does.
command -v git >/dev/null || export PATH="$PATH:/c/Program Files/Git/cmd"

TAG=esp-develop-9.2.2-20250817
COMMIT=bd84389ad04f4c8532c12f0c7e622035cf6f9fad   # git ls-remote espressif/qemu refs/tags/$TAG
SHA256=a742e58d930fe2d6a9ad408fe5971baaae8f3a310f3f3952324c13258a59f503  # GitHub's archive of $TAG

HERE=$(cygpath -u "$(cd "$(dirname "$0")" && pwd)")
PREFIX=$(cygpath -u "${PREFIX:-C:/opt/qemu-esp32-rto5s}")
WORK=$(cygpath -u "${WORK:-$HERE/../../build/qemu-esp32}")
TARBALL=qemu-$TAG.tar.gz

mkdir -p "$WORK"
cd "$WORK"
if [ ! -f "$TARBALL" ]; then
    curl -fsSL --retry 5 --retry-all-errors -o "$TARBALL.part" "https://github.com/espressif/qemu/archive/refs/tags/$TAG.tar.gz"
    mv "$TARBALL.part" "$TARBALL"
fi
if ! echo "$SHA256 *$TARBALL" | sha256sum -c --status; then
    rm -f "$TARBALL"
    echo "error: $TARBALL does not match the pinned SHA-256 (removed; run again to download it anew)" >&2
    exit 1
fi

rm -rf src || { sleep 5; rm -rf src; }   # Windows: an indexer may still hold a file of the last build
mkdir src
tar -xzf "$TARBALL" -C src --strip-components=1 --exclude="qemu-$TAG/roms"
for p in "$HERE"/patches/*.patch; do
    [ -e "$p" ] || continue
    patch -d src -p1 --forward < "$p"
done

mkdir -p src/build
cd src/build
../configure \
    --prefix="$PREFIX" \
    --target-list=xtensa-softmmu \
    --without-default-features \
    --enable-gcrypt \
    --disable-docs \
    --disable-werror
# Two of the fork's test programs do not link on MinGW (test-vmstate and qos-test need
# qemu_ftruncate64 from the block layer, which --without-default-features leaves out): build
# everything else (-k) and install without rebuilding. The emulator itself must exist.
make -j"$(nproc)" -k || true
test -f qemu-system-xtensa.exe
./pyvenv/bin/meson install --no-rebuild

# ---- self-contained installation: the MinGW runtime DLLs next to the executable ----------
for exe in "$PREFIX"/qemu-system-xtensa.exe; do
    ldd "$exe" | awk '/\/ucrt64\// { print $3 }' | sort -u | while read -r dll; do
        cp -u "$dll" "$PREFIX/"
    done
done
"$PREFIX/qemu-system-xtensa.exe" -M help | grep -E "^esp32s3 "
echo "installed to $PREFIX"
