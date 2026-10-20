# 0007: The commpage as assembly

**State:** accepted.

`src/kernel/commpage/commpage.S` is the whole two-page image, each routine
placed at its 10.6 offset with `.org`. `tools/codegen/commpage.py`
assembles it once (any Apple clang can target x86-64) into
`src/gen/commpage_image.inc`, which is checked in, so builds on other hosts
need no x86 assembler. Slow paths trap with Champagne's private class 0x7F
and fixed numbers, so nothing is patched at run time. The bytes match the
prototype's hand-assembled routines (except one jump now encoded as rel32).
