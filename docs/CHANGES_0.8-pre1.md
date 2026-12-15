# Changes in bbport 0.8-pre1 (testing pre-release)

`0.8-pre1` is an early testing pre-release on the `testing` branch introducing the new `v2` shader translator, `V2Ready` bindless pipeline path, full GPL shader precompilation, and the move to `GPL-3.0-or-later` with additional terms and a Mod Exception.

## Highlights

- **Shader translator v2 and V2Ready (`gpu/shader/v2`):**
  - Ported the standalone `v2` GCN-to-SPIR-V shader translator and `V2Ready` bindless pipeline architecture from `bine`.
  - Fixed `TransitSampled` subresource range clamping and accepted `BB_V2_READY=on/true`.
- **Full GPL shader precompilation (`VK_EXT_graphics_pipeline_library`):**
  - Added `ShaderScanner` to scan game shaders and precompile graphics pipeline libraries before play, with PS coverage expanded from `445` to `5,704` shaders and aligned GPL cache keys.
  - Synchronous startup precompilation is enabled by default (`sync`), with `async` and `off` options in *Launcher → Performance → Shaders*.
- **License transition to GPL-3.0-or-later with exceptions:**
  - Upgraded bbport's original code to **GNU GPL v3 or later** ([LICENSE](../LICENSE)) with additional terms under GPLv3 sections 7(b) (Attribution) and 7(e) (Name) and a **Mod Exception** ([ADDITIONAL_TERMS.md](../ADDITIONAL_TERMS.md)).
  - Updated SPDX headers across original bbport files to `GPL-3.0-or-later` while preserving upstream `GPL-2.0-or-later` / third-party copyright and license notices ([NOTICE](../NOTICE)).
- **Launcher and UX:**
  - Version set to `0.8-pre1`, reorganized sidebar tabs with **About** at the bottom, added GPL precompilation selector, removed obsolete `draw_pipe` toggle.
  - Respects global `MangoHud.conf` and includes `core_load` in the fallback preset.
- **Stability, GPU, and packaging fixes:**
  - CPU end-of-pipe GPU labels enabled by default on all GPUs; host-import memory fallback (`#406`); clear-shader reject logging (`#426`); fixed copy/mirror frame budgets when `upscaler=none`.
  - Ported high-FPS game logic, online guard, and core/render fixes from community forks.
  - Pinned `nix-appimage` to `6cdc3f8` for SteamOS AppImage compatibility and guarded optional Mesa `anti_lag` Vulkan layer on Mesa 26.3+.
  - Built Linux AppImage with full **LTO + fresh 3D gameplay PGO** profile.
