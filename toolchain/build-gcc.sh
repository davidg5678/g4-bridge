#!/bin/sh
# Builds FSF GCC 14.3 as a powerpc-apple-darwin9 (Leopard) cross compiler on an
# Apple Silicon Mac. Needs: build-xtools.sh run first, sysroot/MacOSX10.5.sdk
# (from Xcode 3.1.4's Packages/MacOSX10.5.pkg), and Homebrew gmp/mpfr/libmpc/isl.
set -e
T=$(cd "$(dirname "$0")" && pwd)
P=$T/prefix; V=14.3.0; TGT=powerpc-apple-darwin9
SDK=$T/sysroot/MacOSX10.5.sdk
[ -f "$SDK/usr/lib/crt1.o" ] || { echo "missing $SDK"; exit 1; }
mkdir -p "$T/src/dl"
if [ ! -d "$T/src/gcc-$V" ]; then
  cd "$T/src/dl"
  [ -f gcc-$V.tar.xz ] || curl -fLO https://ftpmirror.gnu.org/gcc/gcc-$V/gcc-$V.tar.xz
  curl -fsL https://gcc.gnu.org/pub/gcc/releases/gcc-$V/sha512.sum | grep "gcc-$V.tar.xz\$" | shasum -a 512 -c -
  tar xf gcc-$V.tar.xz -C "$T/src"
  (cd "$T/src/gcc-$V" && patch -p1 < "$T/patches/gcc-$V-ppc7450-lipo-arch.patch")
fi
# Target-prefixed tool names that GCC's build expects.
mkdir -p "$P/$TGT/bin"
for t in ar ranlib nm as ld strip lipo otool libtool install_name_tool size strings; do
  ln -sf $t "$P/bin/$TGT-$t"; ln -sf ../../bin/$t "$P/$TGT/bin/$t"
done
# Last in PATH: prefix/bin also has plain ar, ranlib and ld, which must not replace the Mac's own
# for GCC's host-side libraries (they reject arm64 objects). The powerpc-* names are only here.
export PATH="$PATH:$P/bin"
B=$T/build/gcc-cross; mkdir -p "$B"; cd "$B"
# The configure probe runs `as` for the host's default arch, which accepts
# .macosx_version_min; cctools' ppc assembler does not. Force it off.
# Exported because gcc/configure runs later, from make.
export gcc_cv_as_mmacosx_version_min=no
"$T/src/gcc-$V/configure" --target=$TGT --prefix="$P" --with-sysroot="$SDK" \
  --with-as="$P/bin/as" --with-ld="$P/bin/ld" --enable-languages=c,c++ \
  --disable-multilib --disable-nls --disable-bootstrap --with-system-zlib \
  --with-cpu=7450 --with-gmp=/opt/homebrew --with-mpfr=/opt/homebrew \
  --with-mpc=/opt/homebrew --with-isl=/opt/homebrew
N=$(sysctl -n hw.ncpu)
# Separate lines: set -e doesn't stop on a failure inside "a && b".
make -j$N all-gcc
make install-gcc
make -j$N all-target-libgcc
make install-target-libgcc
echo "done: $P/bin/$TGT-gcc"
