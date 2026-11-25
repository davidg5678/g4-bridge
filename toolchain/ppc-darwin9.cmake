# CMake cross-compile settings for the iMac G4 (Leopard, ppc 7450). Used for libjpeg-turbo.
# CMAKE_SYSTEM_NAME is Generic, not Darwin: CMake 4.x's Mach-O reader (file(READ_MACHO), run
# for Darwin targets after the compiler check) segfaults on a ppc binary. The SDK and
# deployment target are passed as plain flags instead.
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR powerpc)
set(_tc ${CMAKE_CURRENT_LIST_DIR})
set(CMAKE_C_COMPILER ${_tc}/prefix/bin/powerpc-apple-darwin9-gcc)
# G4_EXTRA_CFLAGS: added by the caller (the Makefile passes -DG4BRIDGE_NATIVE_RGB565)
set(CMAKE_C_FLAGS_INIT "-mcpu=7450 -maltivec -isysroot ${_tc}/sysroot/MacOSX10.5.sdk -mmacosx-version-min=10.5 -static-libgcc ${G4_EXTRA_CFLAGS}")
set(CMAKE_AR ${_tc}/prefix/bin/powerpc-apple-darwin9-ar)
set(CMAKE_RANLIB ${_tc}/prefix/bin/powerpc-apple-darwin9-ranlib)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
