# Third-party components

| Component | Used for | License |
|---|---|---|
| DejaVu Sans / Serif (from Bitstream Vera) | rendered into the bitmap fonts in `src/lk_fonts.inc` by `tools/mkfont.py` | Bitstream Vera license, DejaVu changes public domain: [licenses/dejavu-fonts-license.txt](licenses/dejavu-fonts-license.txt) |
| libnx | Switch system library (linked into the nro) | ISC: [licenses/libnx-ISC.txt](licenses/libnx-ISC.txt) |
| libounce | Switch 2 runtime (linked into the nro) | ISC: [licenses/libounce-ISC.txt](licenses/libounce-ISC.txt) |
| mimalloc | memory allocator inside libounce | MIT: [licenses/mimalloc-MIT.txt](licenses/mimalloc-MIT.txt) |
| OunceVK | Vulkan driver for Switch 2 homebrew (linked into the nro) | MIT (Mesa) and zlib: [licenses/ouncevk-mesa-license.rst](licenses/ouncevk-mesa-license.rst), [licenses/ouncevk-zlib-license.txt](licenses/ouncevk-zlib-license.txt) |

Not included: anything from the original disc. The program (ACER.EXE, PAINT.EXE) and all game data are read from
the user's own disc image at run time. `src/lk_win16_ords.inc` and `src/lk_paint_imp.inc` list Windows 3.1 API
ordinals and names (interface facts, as documented by the Wine project); `tools/api_map.py` reads Wine's
`*.spec` files, which are not part of this repository (place them in `ref/wine/` to use that tool).
