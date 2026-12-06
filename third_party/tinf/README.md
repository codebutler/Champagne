tinf 1.2.1, the tiny inflate library by Joergen Ibsen (zlib licence),
from https://github.com/jibsen/tinf at 57ffa1f1d5e3dde19011b2127bd26d01689b694b:
tinf.h, tinflate.c, tinfzlib.c, adler32.c and LICENSE, unmodified.
The browser host inflates root image pieces with it (src/host/wasm/inflate.cpp);
zlib itself clashes with Unicorn's crc32 symbol.
