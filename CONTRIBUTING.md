# Contributing to BlueTape

The most useful contribution is a [device report](.github/ISSUE_TEMPLATE/device-report.md) from a real MPC. A test that failed is useful too. Include the model, firmware, plugin version and exact steps. Please keep private projects and personal identifiers out of reports.

## Build and test

Use macOS or Linux with Python 3, Git and a C++17 compiler. On Ubuntu install `build-essential`, `git` and `python3-venv`. Run from this directory:

```sh
python3 scripts/build.py
```

The first run needs internet access. It checks out [inMusic's stock SDK v1.2](https://github.com/inmusic-software/mpc-plugin-builder-sdk/tree/0e1866d2bb7d7527b4a1bde532aa754516bd0544) into `.sdk/`. The SDK can install Zig in a private environment. CI uses Zig 0.17.1. Set `ZIG` to a Zig executable or a Python interpreter with `ziglang` installed. Set `MPC_SDK` to reuse a clean checkout at the pinned revision.

The script builds the native library and both MPC libraries, runs `tests/test_*.cpp`, renders `build/test.wav` with the SDK host, checks the release folder and writes the manual zip and checksum to `dist/`. No MPC or paid software is required. The optional [ARM checks](docs/testing.md) need Docker with Linux ARMv7 and ARM64 support.

## Code and skin

- BlueTape is registered as `BT Sampler` by `Vellum` on the MPC. Keep those names, UID, binary paths, parameter IDs, order and existing choice positions stable. Append new parameters. Exercise old state chunks and check that loading cannot trigger actions.
- Keep allocation, locking, file access and device communication out of the audio callback. Include a focused regression test. Use material you can redistribute and document its origin and license.
- The generated `skins/` files are part of the source. For visual changes on macOS, build first, edit `skin-src/`, then run:

```sh
python3 skin-src/make_skin.py
swift -module-cache-path build/.swift-cache skin-src/preview.swift
swift -module-cache-path build/.swift-cache skin-src/preview.swift --defaults
swift -module-cache-path build/.swift-cache skin-src/preview.swift --states
python3 scripts/build.py
```

Review `build/previews/` at actual size, including long values, idle states, playback and export confirmation. Include matching generated assets. Label simulated previews separately from hardware screenshots.

The Swift renderer places `vellum_badge.png` and `bluetape_engraving.png` from `skin-src/assets/` on the five standard headers. Practice reserves that space for the loop editor. Keep the separate browser tile at `skins/browser_images/soundsmode.png`. The generator leaves it alone. Check diffs before including unrelated raster changes from system fonts or JPEG decoding.

Keep pull requests focused. Include what changed, the tests run and any hardware results. See [architecture](docs/architecture.md), [credits](THIRD_PARTY_NOTICES.md) and [release checklist](docs/releasing.md).
