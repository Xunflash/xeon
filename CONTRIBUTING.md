# Contributing to Xeon

Thank you for your interest in contributing to Xeon!

## Getting Started

1. Fork the repository and create a topic branch from `main`.
2. Build Xeon with warnings treated as errors and unit tests enabled:

   ```sh
   meson setup build -Dtest=enabled --werror
   meson compile -C build
   meson test -C build --print-errorlogs
   ```

3. Ensure `libxeon-fx.so` is built as well (`vulkan` + `glslc` installed).

## Coding Style

Xeon follows the upstream `labwc` C coding style (Linux kernel style with tabs for indentation, 80-column soft limit, braces on all `if`/`for`/`while` blocks, and C11).

Run the style and banned-function checks before opening a pull request:

```sh
./scripts/check
make -C scripts/helper
./scripts/find-banned.sh
```

`plugins/fx/` uses Vulkan's CamelCase API identifiers, so `./scripts/check` automatically validates `plugins/` with `--ignore CAMELCASE`.

## Testing & Debugging

- **Debug logging**: Run `xeon -d 2>xeon.log` (or `xeon -V` for info-level logs).
- **GPU profiling**: Run with `WLR_RENDERER=vulkan XEON_FX_PROFILE=1 xeon -V` to inspect per-second GPU timestamp and CPU frame timings.
- **Sanitizers**: Build with `-Db_sanitize=address,undefined` to catch memory or lifetime bugs:

  ```sh
  meson setup build-asan -Db_sanitize=address,undefined
  meson compile -C build-asan
  ```

- **Headless testing**: Run with `WLR_BACKENDS=headless WLR_RENDERER=vulkan ./build/xeon -d` to verify startup, rendering, and hot-reload without touching your active desktop session.
- **Hot-reload testing**: Point `XEON_PLUGIN_DIR=$PWD/build/plugins/fx` and trigger `xeon --reconfigure` or `kill -HUP $XEON_PID`.

## Pull Requests

- Keep commits focused and well-described (`subsystem: concise summary`).
- Preserve `SPDX-License-Identifier: GPL-2.0-only` headers on new C/H files.
- Keep core compositor changes minimal so upstream `labwc` fixes remain easy to merge.
- Verify that both `xeon` and `libxeon-fx.so` compile cleanly under `--werror`, all unit tests pass, and `./scripts/check` reports zero warnings/errors.
