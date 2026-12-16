# Changelog

All notable changes to **Threshold** are documented in this file.

## [0.0.3] — 2026-12-16

Major internal pipeline refresh (SE 1.5.97 verified in game; AE 1.6.x and AE 1.7.x experimental / unverified) inside a single multi-runtime FOMOD installer.

- **Rewritten doorway clipping, sky pass, light budgeting, and cell retention modules:**
  - Replaced the doorway geometry shader and signature-key cache (`DoorClip.{h,cpp}`), sky backdrop state restoration (`SkyPass.h`), nearest-32 post-arrival light spreading (`LightBudget.h`), and x64 MASM cell-unload guard (`CellRetention.asm`), backed by a new offline `ThresholdRenderTest` verification target.
- **Interior NPC doorway visibility (`bInteriorActorPreviewCull=1`, `bInteriorActorAperture=1`):**
  - When looking from an exterior street into an interior through a live doorway, re-checks occluded interior NPCs whose bounding spheres intersect the 5-plane doorway aperture so actors remain visible together with their shadows.
- **Outdoor weather preview matching (`bDialWeatherPreview=1`):**
  - When the supported `DIAL_NAT.esp` plugin is loaded, predicts matching outdoor weather lighting for indoor-to-outdoor doorway previews instead of reusing stale pre-entry outdoor snapshots; stays inactive cleanly when not installed.
- **Open Shaders 2.27.0.0 exterior lighting support (`bOpenShaders227=1`):**
  - Detects `CommunityShaders.dll` `2.27.0.0` at startup and applies validated `0xF40` / `0xDE0` pixel-shader `b6` feature-buffer layouts during exterior doorway previews (preserving legacy layout validation for earlier versions and skipping when lighting weather differs).
- **Quiet release defaults & multi-runtime packaging:**
  - Diagnostic tracing flags (`bTraceDoorWeather`, `bTraceInteriorActors`, `bVerboseLog`, `bGpuMotionProbe`) all ship off by default in `Threshold.ini`.
  - Retains the single FOMOD multi-runtime installer (`SE 1.5.97 + AE 1.6.x` and `AE 1.7.x experimental`, plus optional Simplified Chinese menu labels) with full AE 1.6.x / AE 1.7.x hook and `BSGraphics::State` adaptations preserved.
- **Verification note:** Verified in game on Skyrim SE 1.5.97 (including NPC doorway preview, `DIAL_NAT.esp` weather matching, and Open Shaders `2.27.0.0` exterior tone). Offline tests (`MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`) pass on `0.0.3`. AE 1.6.x and AE 1.7.x builds remain experimental and NOT verified in game.

## [0.0.2] — 2026-12-16

Experimental multi-runtime release adding Skyrim AE 1.6.x and AE 1.7.x builds inside a single FOMOD installer.

- **Single FOMOD multi-runtime packaging:** Bundles two compiled `Threshold.dll` builds behind a runtime selector step — **Skyrim SE 1.5.97 and AE 1.6.x** (Address Library format 1 & 2) and **Skyrim AE 1.7.x (experimental)** (Address Library format 5) — alongside built-in English and optional Simplified Chinese menu labels.
- **AE 1.6.x & AE 1.7.x runtime adaptation (experimental, NOT verified in game):**
  - Replaced remaining SE-only `REL::ID(...)` and `!IsAE()` gates with paired SE/AE `REL::RelocationID` entries across `RemoteCellLite.cpp`, `NativeRenderLite.cpp`, and `SeamlessTravel.cpp`, and added version-aware `BSGraphics::State::kCameraDataCacheA` offsets (`+0xA0/+0xB0` SE, `+0xA8/+0xB8` AE 1.6.x, `+0xB8/+0xC8` AE 1.7.x).

## [0.0.1] — 2026-12-16

First public release of **Threshold** for Skyrim Special Edition 1.5.97.

- Standalone SKSE companion plugin (`Threshold.dll`, `Threshold.ini`, optional `Threshold_Lang.ini`) requiring **LoadingFlow 1.4.0+** (Companion API v1).
- Includes background intent preloading (interior, exterior 3x3 blocks, and reciprocal main gates of the five walled cities), live D3D11 doorway preview, walk-through cell handover with post-crossing static motion-vector stabilization, and an optional in-game settings menu via SKSE Menu Framework 3.
- Packaged as a FOMOD installer with built-in English and an optional Simplified Chinese menu translation.
- See [README.md](./README.md) for feature details, requirements, and known limitations.
