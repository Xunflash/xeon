## Summary

Describe the changes in this pull request and why they are needed.

## Testing

Describe how the changes were tested (unit tests, headless Vulkan smoke test, live desktop session, `XEON_FX_PROFILE=1`, etc.).

## Checklist

- [ ] Builds cleanly with `--werror` (both `xeon` and `libxeon-fx.so`)
- [ ] `./scripts/check` and `./scripts/find-banned.sh` pass with no errors
- [ ] `meson test` passes
- [ ] New/updated options or hooks are documented in `docs/PLUGINS.md` (if applicable)
- [ ] New source files include `SPDX-License-Identifier: GPL-2.0-only`
