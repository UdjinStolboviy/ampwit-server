# Third-party parts of `codecs.wasm`

Everything in `src/` is our own work under Apache-2.0, including the containers, FLAC, ALAC, TTA, Vorbis, Monkey's Audio, Musepack, ADPCM, DSD, DST, SACD, the SoundFont MIDI synthesizer, all tags and the game console sound chips. There is no GPL or LGPL code. Full texts are in [licenses](licenses).

| Part | Version | Licence |
| :-- | :-- | :-- |
| [libopenmpt](https://lib.openmpt.org) | 0.8.3 | BSD-3-Clause |
| [Opus](https://opus-codec.org) | 1.6.1 | BSD-3-Clause |
| [WavPack](https://www.wavpack.com) | 5.9.0 | BSD-3-Clause |
| [Monkey's Audio SDK](https://www.monkeysaudio.com): tables and arithmetic followed by `src/ape.cpp` | 13.74 | BSD-3-Clause |
| [Musepack, libmpcdec](https://www.musepack.net): tables and arithmetic followed by `src/musepack*` | r475 | BSD-3-Clause |
| [ymfm](https://github.com/aaronsgiles/ymfm) | 7c14828 | BSD-3-Clause |
| [minimp3](https://github.com/lieff/minimp3) | 928adbc | CC0-1.0 |
| [zlib](https://zlib.net) | 1.4 | zlib |
| [wasi-libc](https://github.com/WebAssembly/wasi-libc), musl; LLVM libc++ | WASI SDK 35 | MIT; Apache-2.0 with LLVM exception |
