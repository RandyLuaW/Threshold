# Changelog

All notable changes to **Threshold** are documented in this file.

## [0.0.2] — 2026-12-16

Experimental multi-runtime release adding Skyrim AE 1.6.x and AE 1.7.x builds inside a single FOMOD installer.

- **Single FOMOD multi-runtime packaging:** Bundles two compiled `Threshold.dll` builds behind a runtime selector step — **Skyrim SE 1.5.97 and AE 1.6.x** (Address Library format 1 & 2) and **Skyrim AE 1.7.x (experimental)** (Address Library format 5) — alongside built-in English and optional Simplified Chinese menu labels.
- **AE 1.6.x & AE 1.7.x runtime adaptation (experimental, NOT verified in game):**
  - Replaced remaining SE-only `REL::ID(...)` and `!IsAE()` gates with paired SE/AE `REL::RelocationID` entries across `RemoteCellLite.cpp` (exterior cell loaders `13620/13718`, `20026/20460`, `18513/18970`, `18331/18747`; LOD globals `516928/403439`, `516174/402325`, `516173/402324`, `516170/402321`; fog clip `527669/414583`; and `PortalGraphSync` `18683/19165` with fallback call site `18952+0x18E / 19366+0x1BA`), `NativeRenderLite.cpp` (`ImageSpaceManager` `527731/414660`, `ISSAOComposite` `100424+0x28D / 107142+0x2BA -> 100520/107245`, and version-aware `BSGraphics::State::kCameraDataCacheA` offsets `+0xA0/+0xB0` SE, `+0xA8/+0xB8` AE 1.6.x, `+0xB8/+0xC8` AE 1.7.x), and `SeamlessTravel.cpp` (`ShiftCameraViewData` `75696/77505` with AE call-site verification).
  - Kept runtime call-site and prologue verification active so mismatched sites log diagnostics and degrade cleanly instead of blindly patching.
- **Verification note:** Core SE 1.5.97 gameplay was verified on the `0.0.1` baseline; offline verification suites (`MotionReadbackTest` and `PortalMenuTest`, 102 checks) pass on `0.0.2`. Live in-game testing on AE 1.6.x and AE 1.7.x has **not** yet been performed.

## [0.0.1] — 2026-12-16

First public release of **Threshold** for Skyrim Special Edition 1.5.97.

- Standalone SKSE companion plugin (`Threshold.dll`, `Threshold.ini`, optional `Threshold_Lang.ini`) requiring **LoadingFlow 1.4.0+** (Companion API v1).
- Includes background intent preloading (interior, exterior 3x3 blocks, and reciprocal main gates of the five walled cities), live D3D11 doorway preview, walk-through cell handover with post-crossing static motion-vector stabilization, and an optional in-game settings menu via SKSE Menu Framework 3.
- Packaged as a FOMOD installer with built-in English and an optional Simplified Chinese menu translation.
- See [README.md](./README.md) for feature details, requirements, and known limitations.
