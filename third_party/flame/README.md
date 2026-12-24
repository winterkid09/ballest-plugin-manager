# FLAME

The recorder's MP3 encoder: Forecast's modified
[LAME](https://lame.sourceforge.io/), from https://github.com/marcoarment/flame at commit
`7f495df1fab3872e51bdd28ddcdc6dec3a5777c1` (2026-12-20). LGPL version 2 or later, see `COPYING`.

`include/` and `libmp3lame/` are upstream's files, unchanged; what the x86-64 encoder library does not need (frontend,
decoder, ARM code, build scripts) is left out. Only `config.h` is ours: upstream generates it with `configure`.
`build.sh` compiles the library to `build/flame/libflame.a` and links it into `version.dll`. To use a changed FLAME,
edit or replace the files here, delete `build/flame` and run `build.sh`.
