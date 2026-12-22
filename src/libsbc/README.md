# Google libsbc in BlueTape

Copyright 2022 Google LLC. The upstream public header credits Antoine SOULIER, Tempow / Google LLC. See the [Apache License, Version 2.0](LICENSE).

This is a subset of [google/libsbc at `6e505650145c9973d08a0bdd5e5f5e1914305e40`](https://github.com/google/libsbc/tree/6e505650145c9973d08a0bdd5e5f5e1914305e40), not the separate SBC library from the BlueZ project. That revision has a `LICENSE` and no `NOTICE` file.

BlueTape uses the decoder for Bluetooth A2DP audio. [The local wrapper](../libsbc_wrapper.cpp) includes both C files in a single C++17 translation unit with C linkage. Do not compile the C files separately as well. The upstream assembler, build files and tools are not included.

## Differences from that revision

- `src/bits.c` → [bits.c](bits.c): `sbc_setup_bits` clears the structure and assigns fields explicitly instead of using a C compound literal with nested designators. The data pointer and bit count use explicit casts.
- `src/sbc.c` → [sbc.c](sbc.c): include the local `"sbc.h"`; use positional initializers for the mSBC frame, loudness tables and frequency tables; cast CRC inputs to `const uint8_t *`; move `alignas` before the sample type in the decoder and encoder; initialize both decoder scale values to zero before processing a frame.
- `include/sbc.h` → [sbc.h](sbc.h): move `alignas` before the element type in the decoder and encoder state arrays.
- `src/bits.h` → [bits.h](bits.h) and `LICENSE` → [LICENSE](LICENSE): unchanged, byte for byte.

Each changed file carries a Vellum modification notice below the original license header. When updating, check the positional initializers against the upstream field and enum order, retain the upstream notices and refresh the [binary license copy](../../Content/licenses/google-libsbc-Apache-2.0.txt).
