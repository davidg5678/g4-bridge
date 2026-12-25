# Third-party code

G4 Bridge's own code is under the MIT licence ([LICENSE](LICENSE)). These parts aren't; they keep
their upstream licences:

| Path | Project | Licence |
| :--- | :--- | :--- |
| `third_party/lz4/` | LZ4 1.11.1 | BSD 2-clause: [LICENSE](third_party/lz4/LICENSE) |
| `third_party/libjpeg-turbo/` | libjpeg-turbo 3.2.1, with [local changes](third_party/libjpeg-turbo/G4BRIDGE-PATCHES.md) | IJG and modified BSD: [LICENSE.md](third_party/libjpeg-turbo/LICENSE.md), [README.ijg](third_party/libjpeg-turbo/README.ijg) |
| `toolchain/patches/gcc-*.patch` | changes to GCC 14.3.0 | the licence of the GCC file it changes (GPL v3 or later, with GCC's runtime library exception where that file has it) |
| `toolchain/patches/darwin-xtools-*.patch` | changes to darwin-xtools 1.1.0 (Apple's cctools and ld64, and LLVM's libunwind) | the licence of each file it changes (mostly the Apple Public Source License 2.0) |

This software is based in part on the work of the Independent JPEG Group.

If you distribute built binaries, include the LZ4 and libjpeg-turbo notices with them. The iMac
binaries also contain parts of GCC's runtime library (`-static-libgcc`).

Not included: Apple's Mac OS X 10.5 SDK and Xcode 3.1.4, which you get from Apple under its terms.
