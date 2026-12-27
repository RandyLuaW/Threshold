# Changelog

All notable changes to **Threshold** are documented in this file.

## [1.0.4] — 2026-12-27

Major performance, culling, and NPC doorway traversal update built on `1.0.3` (verified in game on SE `1.5.97`; AE `1.6.x` / `1.7.x` remain experimental and unverified in game), packaged inside a single multi-runtime FOMOD installer.

- **Main-thread frame-time optimization (`RemoteCellLite.cpp`, `NativeRenderLite.cpp`, `Config.{h,cpp}`, `DoorGeometry.cpp`, `NpcDoor.cpp`):**
  - Eliminated the four primary hot-path bottlenecks identified via `ScriptLagRecorder` profiling, reducing `Threshold.dll` main-thread `work` from `3.59 ms` (`11.6%`) to `0.42 ms` (`1.5%`, **-88.3%**, below `hdtsmp64.dll` `0.50 ms` / `1.8%`) in an 80-second SE `1.5.97` session (`waiting = 0.0%`, 0 warnings / 0 errors).
  - **Culling hot path (`RemoteCellLite.cpp`):** Added closed-door fast exit, pure-pointer parent-chain filtering (`FindUnderMerged`, zero virtual calls/RTTI on ~35k non-merged host nodes), sequence-cached last main-camera cull snapshot (`CachedLastMainCull` via `MainCullSeq`), sphere-cone rejection before `IsSafeToEarlyCullMergedNode`, and gated atomic diagnostic counters behind `Config::g_fast.verboseLog` so quiet play avoids `lock xadd` contention.
  - **Render & D3D11 hot path (`NativeRenderLite.cpp`):** Added frame-level render snapshot (`ActiveRenderDoor` / `g_renderPlayer3D`), single-pass `ClassifyGeometry`, cached main render-target binding via `ID3D11DeviceContext` vtable hooks (`OMSetRenderTargets` slot 33, `OMSetRenderTargetsAndUnorderedAccessViews` slot 34, `ClearState` slot 110) replacing ~24k `OMGetRenderTargets` queries/frame, per-frame cached doorway planes (`EnsureFramePlanes` / `SetPieceFromCached`), deduplicated `BindPass` constant-buffer uploads, a lock-free 1-slot VS/GS cache (`g_capturedVersion`), lock-free `EnsureContextHooks` / zero-copy `OriginalsPtr`, and `UnbindPass` `anyBound` fast exit.
  - **Supporting micro-optimizations:** Added atomic `Config::g_fast` flags updated on `Config::Publish`, switched `DoorGeometry::exemptLeafSubtree` from `std::unordered_set` to `std::vector`, and hoisted `LookupByID` out of `NpcDoor::Prepare`'s high-actor loop.
- **Three-layer doorway & non-main-camera shadow frustum culling (`DoorwayCull.h`, `NativeRenderLite.{h,cpp}`, `RemoteCellLite.cpp`):**
  - Added self-verifying 6-plane camera frustum construction (`CameraFrustum::BuildAndVerify`, auto-handling inward/outward/infinite-far plane conventions and conservatively staying visible on unverified/orthographic frustums).
  - Culls the entire merged subtree when the expanded doorway quad lies strictly outside the main camera frustum (with near-eye guard), applies conservative 5-plane doorway sub-frustum sphere culling on rigid merged geometry while protecting actors, door leaves, particles, lines, billboards, `BSMultiBoundNode`, fixed bounds, distant LOD, controllers, and skinned meshes, and reuses the last main-camera cull snapshot to skip hidden/off-cone merged nodes in shadow/paraboloid passes (with a 64-unit shadow cushion).
- **Bidirectional NPC live-doorway traversal (`NpcDoor.{h,cpp}`, `NpcWalk.h`, `Scanner.{h,cpp}`, `RemoteCellLite.{h,cpp}`, `SeamlessTravel.cpp`, `bNpcDoorTravel=1`, SE `1.5.97` only):**
  - Routes eligible NPC load-door activations (both incoming remote-to-host and outgoing host-to-remote) through the live open doorway instead of vanilla pop-teleporting, with landing-support checks, automatic door close lease, player takeover handling, and idle NPC warmup ranking behind player gaze.
  - Chains cleanly onto `LoadingFlow.dll`'s `TESObjectDOOR` vtable slot `0x37` with `VirtualQuery` verification; strictly gated to SE `1.5.97` (safely logs `[NpcDoor] bypass reason=runtime` and skips on AE `1.6.x` / `1.7.x`). Set `bNpcDoorTravel=0` in `Threshold.ini` and restart to disable.
  - Known minor edge case: when multiple NPCs crowd through the same door simultaneously, the automatic close lease may occasionally leave the door ajar.
- **Quiet default logging & 48-key INI (`Threshold.ini`, `DoorGeometry.cpp`, `Scanner.cpp`, `NativeRenderLite.cpp`):**
  - Added `bNpcDoorTravel=1` under `[PortalM2]` (48 keys total); all diagnostic switches remain off by default (`bVerboseLog=0`, `bGpuMotionProbe=0`).
  - Kept per-door/weather runtime `info` logs (`[DoorLeaf]`, `[DoorSwing]`, `[VerticalDoor]`, `[DoorPrecip] active`, `[NpcDoor]` traversal traces, and `[NativeMask] cullInit`) gated behind `bVerboseLog=1`.
- **Verification note:** Three-layer culling, bidirectional NPC doorway travel, and main-thread hot-path optimization (`0.42 ms` / `1.5%`, 0 warnings / 0 errors) were verified in game on SE `1.5.97`. All six offline test suites (`FrameClipTest`, `DoorSwingTest`, `NpcWalkTest`, `MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`) pass on `1.0.4`. AE `1.6.x` / `1.7.x` builds remain experimental and unverified in game.

## [1.0.4] — 2026-12-27

Major performance, culling, and NPC doorway traversal update built on `1.0.3` (verified in game on SE `1.5.97`; AE `1.6.x` / `1.7.x` remain experimental and unverified in game), packaged inside a single multi-runtime FOMOD installer.

- **Main-thread frame-time optimization (`RemoteCellLite.cpp`, `NativeRenderLite.cpp`, `Config.{h,cpp}`, `DoorGeometry.cpp`, `NpcDoor.cpp`):**
  - Eliminated the four primary hot-path bottlenecks identified via `ScriptLagRecorder` profiling, reducing `Threshold.dll` main-thread `work` from `3.59 ms` (`11.6%`) to `0.42 ms` (`1.5%`, **-88.3%**, below `hdtsmp64.dll` `0.50 ms` / `1.8%`) in an 80-second SE `1.5.97` session (`waiting = 0.0%`, 0 warnings / 0 errors).
  - **Culling hot path (`RemoteCellLite.cpp`):** Added closed-door fast exit, pure-pointer parent-chain filtering (`FindUnderMerged`, zero virtual calls/RTTI on ~35k non-merged host nodes), sequence-cached last main-camera cull snapshot (`CachedLastMainCull` via `MainCullSeq`), sphere-cone rejection before `IsSafeToEarlyCullMergedNode`, and gated atomic diagnostic counters behind `Config::g_fast.verboseLog` so quiet play avoids `lock xadd` contention.
  - **Render & D3D11 hot path (`NativeRenderLite.cpp`):** Added frame-level render snapshot (`ActiveRenderDoor` / `g_renderPlayer3D`), single-pass `ClassifyGeometry`, cached main render-target binding via `ID3D11DeviceContext` vtable hooks (`OMSetRenderTargets` slot 33, `OMSetRenderTargetsAndUnorderedAccessViews` slot 34, `ClearState` slot 110) replacing ~24k `OMGetRenderTargets` queries/frame, per-frame cached doorway planes (`EnsureFramePlanes` / `SetPieceFromCached`), deduplicated `BindPass` constant-buffer uploads, a lock-free 1-slot VS/GS cache (`g_capturedVersion`), lock-free `EnsureContextHooks` / zero-copy `OriginalsPtr`, and `UnbindPass` `anyBound` fast exit.
  - **Supporting micro-optimizations:** Added atomic `Config::g_fast` flags updated on `Config::Publish`, switched `DoorGeometry::exemptLeafSubtree` from `std::unordered_set` to `std::vector`, and hoisted `LookupByID` out of `NpcDoor::Prepare`'s high-actor loop.
- **Three-layer doorway & non-main-camera shadow frustum culling (`DoorwayCull.h`, `NativeRenderLite.{h,cpp}`, `RemoteCellLite.cpp`):**
  - Added self-verifying 6-plane camera frustum construction (`CameraFrustum::BuildAndVerify`, auto-handling inward/outward/infinite-far plane conventions and conservatively staying visible on unverified/orthographic frustums).
  - Culls the entire merged subtree when the expanded doorway quad lies strictly outside the main camera frustum (with near-eye guard), applies conservative 5-plane doorway sub-frustum sphere culling on rigid merged geometry while protecting actors, door leaves, particles, lines, billboards, `BSMultiBoundNode`, fixed bounds, distant LOD, controllers, and skinned meshes, and reuses the last main-camera cull snapshot to skip hidden/off-cone merged nodes in shadow/paraboloid passes (with a 64-unit shadow cushion).
- **Bidirectional NPC live-doorway traversal (`NpcDoor.{h,cpp}`, `NpcWalk.h`, `Scanner.{h,cpp}`, `RemoteCellLite.{h,cpp}`, `SeamlessTravel.cpp`, `bNpcDoorTravel=1`, SE `1.5.97` only):**
  - Routes eligible NPC load-door activations (both incoming remote-to-host and outgoing host-to-remote) through the live open doorway instead of vanilla pop-teleporting, with landing-support checks, automatic door close lease, player takeover handling, and idle NPC warmup ranking behind player gaze.
  - Chains cleanly onto `LoadingFlow.dll`'s `TESObjectDOOR` vtable slot `0x37` with `VirtualQuery` verification; strictly gated to SE `1.5.97` (safely logs `[NpcDoor] bypass reason=runtime` and skips on AE `1.6.x` / `1.7.x`). Set `bNpcDoorTravel=0` in `Threshold.ini` and restart to disable.
  - Known minor edge case: when multiple NPCs crowd through the same door simultaneously, the automatic close lease may occasionally leave the door ajar.
- **Quiet default logging & 48-key INI (`Threshold.ini`, `DoorGeometry.cpp`, `Scanner.cpp`, `NativeRenderLite.cpp`):**
  - Added `bNpcDoorTravel=1` under `[PortalM2]` (48 keys total); all diagnostic switches remain off by default (`bVerboseLog=0`, `bGpuMotionProbe=0`).
  - Kept per-door/weather runtime `info` logs (`[DoorLeaf]`, `[DoorSwing]`, `[VerticalDoor]`, `[DoorPrecip] active`, `[NpcDoor]` traversal traces, and `[NativeMask] cullInit`) gated behind `bVerboseLog=1`.
- **Verification note:** Three-layer culling, bidirectional NPC doorway travel, and main-thread hot-path optimization (`0.42 ms` / `1.5%`, 0 warnings / 0 errors) were verified in game on SE `1.5.97`. All six offline test suites (`FrameClipTest`, `DoorSwingTest`, `NpcWalkTest`, `MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`) pass on `1.0.4`. AE `1.6.x` / `1.7.x` builds remain experimental and unverified in game.

## [1.0.3] — 2026-12-22

Universal weather/precipitation and multi-door physics bug-fix update built on `1.0.2` (verified in game on SE `1.5.97`, including weather/precipitation/RDEF and the multi-door same-destination fix; AE `1.6.x` / `1.7.x` remain experimental and unverified in game), packaged inside a single multi-runtime FOMOD installer.

- **Fixed multi-door same-destination preview physics reset (`PreviewPhysics.h`, `RemoteCellLite.{h,cpp}`, `Scanner.cpp`):**
  - Previously, in interiors with multiple load doors sharing the same destination cell (such as the Bannered Mare's back door `0005D6A5` and front door `00016072` both targeting Whiterun `0001A276`), pre-attaching through one door and then opening the other caused `ExteriorPreview::MergedRoute` to reject `m->sourceDoorID != g_heldDoor` and call `ReleaseExterior()`, tearing down restored static floor collision and leaving outdoor NPCs floating/sliding (same class of issue also affected multi-entrance interiors in `RoomPreview`).
  - Added `InnStep::MergedDoorRoute` / `CanRetargetHeldDoor` and `RemoteCellLite::RetargetHeldDoor`, updating `Scanner::Tick` (`alreadyHeld`), `MergeToWorld`, `ExteriorPreview::{MergedRoute,Start,Step}`, and `RoomPreview::{Start,Take}` so switching to another door targeting the same already-held cell retargets cleanly and reuses existing restored floor collision without teardown.
- **Universal outdoor weather decoding, DXBC `RDEF` shader discovery & doorway precipitation (`WeatherPolicy.h`, `WeatherPreview.{h,cpp}`, `FeatureData.h`, `NativeRenderLite.cpp`):**
  - `WeatherPolicy::DecodePlugin` generically decodes `DIAL` plugin `VMAD` weather-pair mappings (verified on `DIAL_NAT.esp`, 80 pairs) instead of relying solely on hardcoded tables.
  - `FeatureData::Reflect` hooks `ID3D11Device::CreatePixelShader` (alongside the existing guarded `CreateVertexShader` vtable hook) to automatically reflect `FeatureData` (`b6`) cbuffer offsets (wetness, IBL, fog, rain refraction, snow) from live Pixel Shader DXBC `RDEF` metadata, cached by buffer size with zero per-frame cost.
  - Added doorway-clipped native rain/snow precipitation (`ParticleSetupHook` on `BSParticleShader` + private native `Precip_CreateGeom` / `Precip_TickGeom` geometry attached to `PrecipRootNode`, clipped against the 5 doorway planes; **SE `1.5.97` only**, safely skipped on AE, and with indoor precipitation occlusion neutralization).
- **Quiet default logging (`Threshold.ini`, `NativeRenderLite.cpp`, `Scanner.cpp`, `DoorGeometry.cpp`):**
  - Keeps the streamlined 47-key `Threshold.ini` with all diagnostic/logging switches off by default (`bVerboseLog=0`, `bGpuMotionProbe=0`).
  - Gated runtime `[DoorPrecip] active` (and `[RemoteCell] Retargeted held ...`) logs behind `bVerboseLog=1`, alongside existing `[DoorLeaf]`, `[DoorSwing]`, `[VerticalDoor]`, and `[RoomPhysics]`/`[ExteriorPhysics]` gates.
- **Verification note:** Universal weather decoding, RDEF auto-discovery (`0xDE0`/`0xF40`), doorway precipitation (`precipDraws=1216`), and the multi-door same-destination retarget fix were verified in game on SE `1.5.97`. All five offline suites pass (`FrameClipTest`, `DoorSwingTest`, `MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`). AE `1.6.x` / `1.7.x` builds remain experimental and unverified in game.

## [1.0.2] — 2026-12-21

Major preview-physics and configuration update built on `1.0.1` (verified in game on SE `1.5.97` across cold-load and warm re-entry exterior cycles; AE `1.6.x` / `1.7.x` remain experimental and unverified in game), packaged inside a single multi-runtime FOMOD installer.

- **Unified continuous preview physics (`PreviewPhysics.h`, `RemoteCellLite.cpp`, `bPreviewPhysics=1`, SE `1.5.97` only):**
  - Replaces the earlier scoped single-interior stepping experiment with unified continuous preview stepping (`RoomPhysics` and `ExteriorPhysics`) across all eligible interiors and both warm and cold exterior grids, resolving floating/sliding outdoor NPCs when looking out through open doorways.
  - **Full-grid detached static floor restoration (`RestoreExterior`, `PumpColdRestore`):** Scans both the persistent cell (5x5) and all held exterior cells for detached `kFixed` walkable structures (`STAT`, `SCOL`, `MSTT`, non-water `ACTI`, radius widened `4096 -> 16384`), and incrementally restores floors every 500 ms during cold loads while `!g_ready`.
  - **Dynamic-blocker-penetrating floor checks & general admission (`PreviewGround::Floor`, `FixedContact`, `StreetSupport`):** Retries raycasts 4 units beneath non-walkable hits (up to 4 retries) to locate real structural floors through passing NPCs/clutter, expands `FixedContact` to all non-actor `kFixed` structures, routes actors over verified flat floors into `preAir` landing supervision, and applies a general readiness gate without single-point lockups.
  - **Symmetric floor teardown & `SafeDrop` fix:** Restricts `SafeDrop` / `LedgeDropSupported` to `trial.calls > 0` and keeps restored static floors attached across `Stop()` / `End()`, performing a single symmetric `UndoExterior()` on `ReleaseExterior()` (`unmatched=0`).
  - **Cold-load fall-velocity clamping (`ClampFrozenFallVelocity`):** On the first step only (`calls == 0 -> 1`), clamps abnormally accumulated downward velocity (`vz < -10 m/s`) back to `-2 m/s` via `SetLinearVelocityImpl` without altering actor coordinates, heading, animations, or grounded state.
- **Streamlined INI baseline (`Threshold.ini`, `Config.{h,cpp}`, 47 keys):**
  - Reduced `Threshold.ini` from 77 keys to 47 keys by internalizing already-stable behaviors (`riverwoodFrame`, `interiorActorPreviewCull`, `interiorActorAperture`, `skipArcadiaWithAssetDoctor`, cold-static/city-gate recovery helpers) as compile-time constants and retiring obsolete legacy/diagnostic micro-toggles. Removed keys in older INI files are silently ignored.
- **Zero default background log spam (`Threshold.ini`, `DoorGeometry.cpp`, `Scanner.cpp`, `RemoteCellLite.cpp`):**
  - Ships all diagnostic and logging switches (`bVerboseLog=0`, `bGpuMotionProbe=0`) off by default.
  - Gated per-door runtime info logs (`[DoorLeaf]`, `[DoorSwing]`, `[VerticalDoor]`, plus `[RoomPhysics]` / `[ExteriorPhysics]` traces) behind `bVerboseLog=1` so normal play writes only one-time startup/hook/config lines and warnings/errors. Enable `bVerboseLog=1` in `Threshold.ini` or the in-game **Diagnostics** tab when collecting logs for bug reports.
- **Verification note:** Verified in game on SE `1.5.97` in Solitude (Castle Dour cold load + two warm re-entries: 3 exterior cycles, 2 interior cycles, 5,017 exterior steps, 69 interior steps, all 3 cleanups `unmatched=0`); Whiterun Bannered Mare was verified on the preceding baseline sharing the same invariants. All five offline test suites (`FrameClipTest` 176 checks, `DoorSwingTest` 16 checks, `MotionReadbackTest`, `PortalMenuTest` 109 checks incl. 60 Chinese labels, `ThresholdRenderTest`) pass on `1.0.2`. AE `1.6.x` / `1.7.x` builds remain experimental and unverified in game (preview stepping is safely skipped outside SE `1.5.97`).

## [1.0.1] — 2026-12-19

Maintenance and doorway-handling update built on `1.0.0` (SE `1.5.97` verified on individual updated paths; AE `1.6.x` / `1.7.x` remain experimental and unverified in game), packaged inside a single multi-runtime FOMOD installer.

- **Automatic host fallback for vertical doors (`VerticalDoor.h`, `Scanner.cpp`, `bSkipVerticalDoors=1`):**
  - Routes two-way vertical transitions (ladders, trapdoors, ceiling hatches, wells, lifts, and ship-anchor passages) cleanly back to LoadingFlow during preload, re-check, switch-buffer, and activation instead of attempting a horizontal live doorway preview, preventing stuck vertical exits. Verified against Skyrim's base 861 reciprocal `XTEL` door pairs (74 vertical pairs routed to host, 787 preserved) and in-game on SE `1.5.97`.
- **Upright single-door hinge & frame alignment (`DoorSwing.h`, `FrameClip.h`, `DoorGeometry.{h,cpp}`, `NativeRenderLite.{h,cpp}`):**
  - Preserves the animated hinge behavior on upright single doors and improves doorway model/marker axis comparison and clipping visibility.
  - Added `bRiverwoodFrame=1` (SE `1.5.97` only) to use measured closed-door axes on both sides of the Riverwood Trader doorway, including walk-through.
- **Bannered Mare front-door interior preview stepping (`PreviewPhysics.h`, `RemoteCellLite.cpp`, `bStepInnFrontPreview=1`, `bFullRoomPhysics=1`):**
  - While standing on the street with the Bannered Mare front door fully open (SE `1.5.97` only), steps the detached interior Havok world for up to 25 seconds per opening so interior NPCs remain grounded and walk normally when viewed or crossed into from outside.
- **Bannered Mare interior-side reopen stability (`PreviewPhysics.h`, `DoorGeometry.cpp`, `bKeepInnExitManager=1`):**
  - Extends `NiControllerManager` preservation to the matching interior-side Bannered Mare front door (`00016072 -> 0001A6F4`, base `000252C7`) while keeping its leaf writer frozen, so returning inside and reopening the door responds cleanly.
- **Removed Bannered Mare exit special-casing (`Threshold.ini`, `Config.{h,cpp}`, `Scanner.cpp`, `RemoteCellLite.cpp`, `PreviewPhysics.h`):**
  - Removed `bBanneredMareHostExit` and the experimental `bStepInnStreetPreview` (`StreetPreview`) path so exiting the Bannered Mare behaves identically to all other interiors (no special-case routing override). Old INI entries containing those two keys are silently ignored.
  - Known issue: when opening the Bannered Mare front door from inside to look out at Whiterun street, some street NPCs may float, slide, or cycle-fall while the doorway is held open (exterior Havok stepping remains disabled globally). This is tracked for a future general fix rather than a shop-specific workaround.
- **Zero background log spam (`Threshold.ini`, `Config.cpp`, `DoorGeometry.cpp`, `Scanner.cpp`, `RemoteCellLite.cpp`):**
  - Ships all diagnostic/trace flags (`bTraceInnGrounding`, `bTraceFrameClip`, `bTraceInnDoor`, `bTraceDoorWeather`, `bTraceInteriorActors`, `bVerboseLog`, `bGpuMotionProbe`) and legacy manual grounding (`bInnGrounding`) off by default.
  - Gated per-door runtime info logs (`[DoorLeaf]`, `[DoorSwing]`, `[FramePair]`, `[VerticalDoor]`, `[InnGround]`, `[InnItems]`, `[InnStep]`, `[StreetCheck]`) behind `bVerboseLog=1` (or their corresponding `bTrace*` switch) so normal gameplay writes only one-time startup/hook lines and warnings/errors. Logs active doorway policy once at startup under `[DoorPolicy]`.
- **Verification note:** Individual SE `1.5.97` improvements (upright single-door hinge/guardhouse frame, Riverwood Trader bidirectional doorway axes, Bannered Mare street-to-interior preview stepping, interior-side reopen routing, and vertical door host fallback) were verified in game; all five offline test suites (`FrameClipTest`, `DoorSwingTest`, `MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`) pass on `1.0.1`. Full combined `1.0.1` regression and AE `1.6.x` / `1.7.x` builds remain unverified in game.

## [1.0.0] — 2026-12-18

Stable baseline release (`R56` baseline merged with all multi-runtime AE `1.6.x` / `1.7.x` adaptations and `0.0.4` hotfixes) inside a single multi-runtime FOMOD installer.

- **Exterior preview physics isolation (`PreviewPhysics.h`, `RemoteCellLite.cpp`, `Config.{h,cpp}`):**
  - Removed speculative exterior Havok stepping and exterior actor promotion during previews (`bStepExteriorHavok=0`; legacy `=1` values are logged and ignored). End-of-frame Havok stepping now runs strictly for ready, unmerged interiors with their own enabled Havok world, preventing exterior NPC sinking and grounding regressions.
- **Bannered Mare safe host exit & front-door reopen stability (`PreviewPhysics.h`, `DoorGeometry.cpp`, `Scanner.cpp`):**
  - Added `bBanneredMareHostExit=1` so exits from the Bannered Mare (`0001605E`) to Whiterun street route through LoadingFlow for reliable street grounding.
  - Added `bKeepInnDoorManager=1` to preserve the native `NiControllerManager` on the matching Bannered Mare front door (`0001A6F4 -> 00016072`, base `000252C7`) while keeping its leaf transform writer frozen, fixing repeated door reopen glitches after NPC crossings.
- **96-slot interior NPC doorway re-check (`InteriorActors.h`, `RemoteCellLite.cpp`):**
  - Expanded `PreviewCull` working capacity from `32` to `96` distinct models (decoupled from the 32-row diagnostic sample) and logged `peakModels` / `capacity`, fixing interior NPCs disappearing on 2nd and 3rd doorway reopens in busy interiors.
- **AssetDoctor compatibility guard (`PreviewPhysics.h`, `Scanner.cpp`):**
  - Added `bSkipArcadiaWithAssetDoctor=1` so when `AssetDoctor.dll` is loaded, exterior entry into Arcadia's Cauldron (`000165B6`) yields cleanly to LoadingFlow.
- **Preserved multi-runtime AE `1.6.x` / `1.7.x` support & `0.0.4` crash fixes:**
  - Retains all `0.0.4` fixes (`MainDepthStencilData()` `+0x2008` shift on AE `1.6.1130+`, direct `interiorCell`/`gridCells` door scanning avoiding `TES::ForEachReferenceInRange`, `HookDeviceCreateVertexShader` re-hook guard, early `SKSE::AllocTrampoline(2048)` in `SKSEPluginLoad`, and `VirtualQuery` hook-chain guards) across both `SE 1.5.97 + AE 1.6.x` and `AE 1.7.x` DLLs.
  - Aligned `RemoteCellLite::StepAtEndOfFrame` `bhkWorld::toggleCollision` read to `Hooks::Offset(0xC5F9, 0xC5F9, 0xC5F9, 0xC701)` so AE `1.7.x` reads the shifted flag offset consistently with `RoomAttachHook`.
- **Lean release logging & reduced door-open overhead:**
  - Gated per-doorway scene/bone diagnostic walks in `MergeToWorld` and high-frequency runtime `info` logs behind `bVerboseLog=1`, and switched default log auto-flush from `info` to `warn` (with explicit flushes after `SKSEPluginLoad` and `kDataLoaded`) to eliminate unnecessary main-thread I/O during normal gameplay while preserving startup/hook/warning logs.
- **Verification note:** Core gameplay and individual SE `1.5.97` regressions (R32 lighting/weather/clipping, Bannered Mare host exit, front-door reopen manager preservation, and 96-slot interior NPC re-check) were verified in game on Skyrim SE `1.5.97`; offline test suites (`MotionReadbackTest`, `PortalMenuTest`, `ThresholdRenderTest`) pass on `1.0.0`. Full combined `1.0.0` regression and AE `1.6.x` / `1.7.x` builds remain unverified in game.

## [0.0.4] — 2026-12-17

AE 1.6.1130+ (1.6.1170 / 1.7.x) and shader-mod compatibility hotfix (SE 1.5.97 verified baseline; AE 1.6.x and AE 1.7.x experimental / NOT verified in game).

- **Fixed `ID3D11Device::CreateVertexShader` vtable re-hook recursion (`NativeRenderLite.cpp`):**
  - Guarded `HookDeviceCreateVertexShader` so an already-registered vtable is never overwritten during `kDataLoaded` when another graphics mod (Community Shaders, ENB, ReShade, upscalers, overlays) wraps slot 12 after `D3D11CreateDeviceAndSwapChain`, preventing a self-recursive call cycle and `0xC00000FD` stack-overflow crash.
- **Fixed AE 1.6.1130+ `RendererData::depthStencils` `+0x60` offset shift (`NativeRenderLite.cpp`):**
  - Added version-aware `MainDepthStencilData()` resolving `depthStencils[kMAIN]` at `RendererData + 0x2008` on AE `1.6.1130+` (including `1.6.1170` and `1.7.x`) vs. `+0x1FA8` on SE `1.5.97` and AE `< 1.6.1130` (verified across 14 Address Library databases via ID `411420`), fixing misread depth texture/SRV pointers during main-target checks and doorway atmosphere passes.
- **Fixed AE 1.6.1130+ `TES::worldSpace` offset crash during door scanning (`Scanner.cpp`, `RemoteCellLite.cpp`):**
  - Replaced `RE::TES::ForEachReferenceInRange` in `Scanner.cpp` with direct traversal of `tes->interiorCell` (`+0xC0`) and attached `tes->gridCells` (`+0x78`), eliminating a multi-runtime CommonLibSSE-NG crash where `[TES + 0x140]` was passed to `TESWorldSpace::GetSkyCell` on AE `1.6.1130+` (where `worldSpace` lives at `+0x148`).
  - Updated `TesWorldSpace()` in `RemoteCellLite.cpp` to switch on `version >= 1.6.1130` (`+0x148` vs. `+0x140`) so AE `1.6.353`–`1.6.640` also read the correct offset.
- **Hardened startup trampoline allocation and hook-chain inspection (`main.cpp`, `Hooks.cpp`):**
  - Moved `SKSE::AllocTrampoline(2048)` from `kDataLoaded` to `SKSEPluginLoad` so branch-pool memory is reserved early, and added runtime version anchors to `Threshold.log`.
  - Added `VirtualQuery` readability guards in `Hooks::FollowJumps`, `HexBytes`, and `VerifyCall` before dereferencing external jump stubs.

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
