# PowerPC Leopard cross toolchain (Apple Silicon host)

`prefix/bin/powerpc-apple-darwin9-gcc` builds G4 binaries for the iMac on this Mac.

## 1. Extract the SDK

Run this in the repository's top folder, with Apple's `xcode314_2809_developerdvd.dmg` there too. It opens
the image read-only and unpacks just the 10.5 SDK, without installing Xcode:

```sh
mkdir -p toolchain/sysroot/tmp
hdiutil attach -readonly -nobrowse -mountpoint toolchain/sysroot/tmp xcode314_2809_developerdvd.dmg
(cd toolchain/sysroot && xar -xf tmp/Packages/MacOSX10.5.pkg Payload)
hdiutil detach toolchain/sysroot/tmp
(cd toolchain/sysroot && gzip -dc Payload | cpio -idm && mv SDKs/MacOSX10.5.sdk . && rmdir SDKs tmp && rm Payload)
ls toolchain/sysroot/MacOSX10.5.sdk/usr/lib/crt1.o
```

The image used here has SHA-256 `9c612cb6809c05956f82012ee47254bfb80082f8277b75ffd90b2a5804fc16ad`.

## 2. Build

Needs CMake, and Homebrew's gmp, mpfr, libmpc and isl.

```sh
toolchain/build-xtools.sh
toolchain/build-gcc.sh
```

## Using it by hand

```sh
CC=toolchain/prefix/bin/powerpc-apple-darwin9-gcc
$CC -std=gnu99 -O2 -mcpu=7450 -maltivec -mmacosx-version-min=10.5 -static-libgcc \
    -o prog prog.c -framework OpenGL -framework ApplicationServices
```

Use `-static-libgcc`. Otherwise the binary references `libgcc_s.1.dylib` at its
path inside `prefix/`, which doesn't exist on the iMac.

| Piece | What | Source |
| :--- | :--- | :--- |
| as, ld, ar, ranlib, otool, lipo… | darwin-xtools 1.1.0 (cctools + ld64-253.9 with Iain Sandoe's PPC support) | `build-xtools.sh` |
| gcc, cc1, libgcc | FSF GCC 14.3.0, `--target=powerpc-apple-darwin9 --with-cpu=7450` | `build-gcc.sh` |
| sysroot | `MacOSX10.5.sdk` from Xcode 3.1.4 (`Packages/MacOSX10.5.pkg`: xar → gzip → cpio) | Apple's; not redistributable (step 1) |

Verified 2026-11-24: `bench/smoke.c` (pthreads, AltiVec, libgcc 64-bit math, CGL/OpenGL on the
GeForce4 MX) ran correctly on the iMac (Darwin 9.8.0).

## Patches, and why

The upstream tools assume 4 KB or 8 KB host pages. Apple Silicon uses 16 KB pages, which is
probably why Gentoo reports darwin-xtools as "not working on arm64".

- **`libtool`/`ranlib` `output_flush`:** hardcoded `host_pagesize = 0x2000` and then
  `vm_deallocate`s 8 KB chunks of its output buffer. On 16 KB pages that frees memory it
  still needs, so archives over a few pages come out truncated or the write fails with EFAULT.
- **ld64 `InputFiles.cpp`:** `mmap`s a fat file's slice when the offset is 4 KB-aligned.
  Slices are only 4 KB-aligned, so on a 16 KB-page host the call fails with EINVAL ("can't re-map file").
- **Host porting:** declares the x86 thread-state structs that the arm64 SDK hides. Also removes an
  unused `clone()` template, defaults ld to ppc, adds ObjC1 macros for otool, and sets `CMP0051` to NEW.
- **GCC `t-slibgcc-darwin`:** `lipo -info` reports `ppc7450` (because of `--with-cpu=7450`), and the
  driver's `-arch` rejects that, so the patch maps it to `ppc`.
- **Configure workarounds (in `build-gcc.sh`):**
  - `--with-system-zlib`: GCC's bundled zlib doesn't compile against current macOS headers.
  - `gcc_cv_as_mmacosx_version_min=no`: the configure probe tested the host's default assembler, not ppc's.

Not built: `ld_classic` (only needed for kexts and `-static`), libstdc++ (not needed by the C client yet).

## Prior art (found after the fact)
- [clang-retro/dos-sdk](https://github.com/clang-retro/dos-sdk) `macosx/`, with [clang-retro/llvm](https://github.com/clang-retro/llvm):
  clang targeting PowerPC Mac OS X 10.0–10.5, plus ld64-253.9 from
  [tpoechtrager/cctools-port](https://github.com/tpoechtrager/cctools-port) branch `877.8-ld64-253.9-ppc`.
  Documented for Linux hosts and tested on 10.4/10.5 in QEMU. This is the fallback if we ever need
  C++17 or Objective-C with libc++.
- [iains/darwin-xtools](https://github.com/iains/darwin-xtools): the linker/assembler used here.
