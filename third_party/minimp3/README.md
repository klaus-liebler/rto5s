# minimp3

MP3 decoder by lieff, <https://github.com/lieff/minimp3>, CC0 1.0 (`LICENSE`).

- `minimp3.h`: unchanged from upstream commit `eeac2cfdd459f29581132419f870c55cb76c1ddc`.
- Not taken: `minimp3_ex.h` (file and stream helpers on `malloc`/`realloc`), the player, the
  test programs and the ISO conformance bitstreams of `vectors/`.

rto5s compiles it once, in `src/audio/mp3.cpp` (library `rtos_audio`), with
`MINIMP3_ONLY_MP3`, `MINIMP3_NO_SIMD` and `MINIMP3_NONSTANDARD_BUT_LOGICAL`, and uses it through
`include/rtos/audio/mp3.hpp`. To update: copy `minimp3.h` from upstream, put the commit here,
run the host test `Mp3`.
