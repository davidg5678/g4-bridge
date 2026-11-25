# Local changes to libjpeg-turbo 3.2.1

- `src/jdcolor.c`, `src/jdmerge.c`: with `-DG4BRIDGE_NATIVE_RGB565`, `is_big_endian()` returns
  FALSE. Upstream's big-endian RGB565 output is byte-swapped (a little-endian layout), which
  OpenGL on the PowerPC iMac draws with scrambled colours. The "little-endian" path writes
  plain native 16-bit 5-6-5 values, which is what `GL_UNSIGNED_SHORT_5_6_5` expects there.
  The Makefile passes the define when it builds the library for the iMac.
