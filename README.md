<div align="center">

# Threshold

**Experimental live doorways and background cell preloading for Skyrim SE / AE — open a load door, see the destination live through the frame, and walk straight across.**

[![License](https://img.shields.io/badge/license-Source--Available%20(All%20Rights%20Reserved)-red.svg)](./LICENSE)
[![Source](https://img.shields.io/badge/source-audit%20only-black.svg)](./LICENSE)
[![C++](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![Game](https://img.shields.io/badge/Skyrim-SE%201.5.97%20%7C%20AE%201.6.x%20%7C%201.7.x%20(exp)-blue.svg)](#requirements)
[![SKSE](https://img.shields.io/badge/SKSE64-2.0.20%2B-blue.svg)](#requirements)
[![Host](https://img.shields.io/badge/Requires-LoadingFlow%201.4.0%2B-informational.svg)](#requirements)

> **Source-available for reading and security audit only.** This repository hosts source code and build files — compiled release packages are distributed separately via Nexus Mods. It is **not** open-source software; see [LICENSE](./LICENSE).

</div>

---

## Overview

**Threshold** is a standalone SKSE64 companion plugin for [LoadingFlow](https://github.com/RandyLuaW/LoadingFlow) (`1.4.0+`, Companion API v1). When you approach and face an eligible load door, Threshold preloads the destination cell in the background, swings the door open in place with a live clipped view of the space beyond, and hands the preloaded cell over to the engine as you walk across the doorway plane.

No `.esp`, `.esm`, or `.esl` plugin is added, no game records are edited, and nothing is written into your save file. If a destination is not ready yet or a door is ineligible, Threshold yields cleanly to LoadingFlow's normal transition path.

> **Public Release (`1.0.4`):** Builds on `1.0.3` and adds **major main-thread frame-time optimization** (reducing `Threshold.dll` main-thread work from `3.59 ms` to `0.42 ms` in SE `1.5.97` field profiling via pointer-only scene filtering, cached main-target D3D11 hooks, per-frame doorway plane/clip caching, and lock-free fast flags), **three-layer doorway & non-main-camera shadow frustum culling** (`DoorwayCull`), and **bidirectional NPC live-doorway traversal** (`bNpcDoorTravel=1`, SE `1.5.97` only) so eligible NPCs walk through open doorways instead of pop-teleporting. Ships with the streamlined 48-key `Threshold.ini` (`bVerboseLog=0`, `bGpuMotionProbe=0`). **AE 1.6.x and AE 1.7.x support remains experimental and has NOT been verified in game** (derived from static binary, PDB, and Address Library analysis). Back up your saves before installing.

---

## What It Does

| Capability | How it works | What you see |
|---|---|---|
| **Background intent preloading** | Tracks approach distance, gaze alignment, and dwell time to attach the target interior cell, a 3x3 exterior cell block, or a reciprocal walled-city main gate onto a private scene root before you open the door. | Heavy cell attachment work happens while you walk up to the door rather than all at once on activation. |
| **Live clipped doorway preview** | Merges the ready destination root into the doorway frame, applies a D3D11 Geometry Shader clipping pipeline (`DoorClip`), checks interior NPC bounds against the 5-plane doorway aperture, swaps exterior lighting, sky/clouds, and distant LOD strictly inside the opening, and matches `Open Shaders 2.27` `b6` buffers and supported `DIAL_NAT.esp` outdoor weather lighting. | Pressing Activate swings the door open in place so you see the real interior or exterior scene — including interior NPCs, weather, outdoor tone, and distant scenery — right through the frame. |
| **Walk-through cell handover** | Crossing the doorway plane triggers a continuous-position cell transfer and hands the preloaded interior or 3x3 exterior block to the engine grid while recovering borrowed static, tree, scenery, and gate models and spreading light updates (`LightBudget`). | Walking through the open door completes the transition without a loading screen, with position and heading preserved. |
| **Post-crossing motion stabilization** | Aligns `previousWorld` transforms on static meshes, persistent structures, and delayed re-attached chunks across the arrival settle window, snaps camera view data on arrival, and resets cloth physics sinks (`hdtsmp64.dll`). | Helps prevent stretched cloth physics and static-mesh ghosting or texture shimmer under TAA, DLSS, frame generation, and Community Shaders / Open Shaders. |
| **Optional in-game menu** | Dynamically resolves 18 C exports from `SKSEMenuFramework.dll` at runtime (no compile-time dependency) to register **Threshold → Settings** with Basics, Experience, Status, and Diagnostics tabs. | Adjust routes, preload distances, door opening duration, autosave behavior, and diagnostics in game; saves atomically with `Threshold.ini.bak`. |

---

## What It Does NOT Do

Read these boundaries before installing:

- **It is not a zero-cost open-world conversion.** Skyrim still separates interiors, Tamriel, and the five walled cities into discrete cells and worldspaces. Preloading moves work earlier in time, and keeping another cell loaded and rendered alongside your current cell objectively adds frame-time overhead (a slight performance drop while preloading or holding a live doorway open). If you sprint up to a cold door and activate it immediately before preloading finishes, Threshold yields to LoadingFlow's normal transition.
- **It does not support Skyrim VR.** Release `1.0.4` ships two runtime builds inside one FOMOD archive: **SE 1.5.97 + AE 1.6.x** (`Address Library` format 1 & 2) and **AE 1.7.x** (`Address Library` format 5, experimental). **AE 1.6.x and AE 1.7.x have NOT been verified in game.**
- **It does not bundle LoadingFlow or SKSE Menu Framework 3.** Both are separate mods. Threshold stays safely dormant if `LoadingFlow.dll` (`1.4.0+`, Companion API v1) is missing.
- **It does not handle every teleport in the game.** Scripted `MoveTo` activators, trigger volumes, locked doors, and non-reciprocal or excluded transitions are left untouched for the engine / LoadingFlow.

---

## Requirements

| Requirement | Version / Notes |
|---|---|
| **Skyrim Special Edition / Anniversary Edition** | **SE 1.5.97** (verified in game), **AE 1.6.x** (experimental, NOT verified in game), or **AE 1.7.x** (experimental, NOT verified in game). VR is not supported. |
| **SKSE64** | Matching your game runtime (`2.0.20+` for SE 1.5.97, `2.2.x` for AE 1.6.x, `2.3.x` for AE 1.7.x) |
| **Address Library for SKSE Plugins** | Matching your game runtime (format 1 for SE 1.5.97, format 2 for AE 1.6.x, format 5 for AE 1.7.x) |
| **LoadingFlow** | **1.4.0+** matching your game runtime (must export Companion API v1) — [GitHub](https://github.com/RandyLuaW/LoadingFlow) |
| **SKSE Menu Framework 3** *(optional)* | For the in-game settings panel; Threshold works in INI-only mode without it |

No `.esp` / `.esm` / `.esl` file is used, so load order is unaffected.

---

## Quick Start

1. Install **LoadingFlow 1.4.0+** (matching your game runtime) and verify it loads normally.
2. Remove any older `Threshold` installation before upgrading, then install the **Threshold 1.0.4** FOMOD archive with Mod Organizer 2 or Vortex:
   - Choose **Skyrim SE 1.5.97 and AE 1.6.x** unless you are on **AE 1.7.x**.
   - English is built in; optionally tick **Simplified Chinese** to include `SKSE/Plugins/Threshold_Lang.ini`.
3. Launch the game through SKSE64.
4. Open `Documents/My Games/Skyrim Special Edition/SKSE/Threshold.log` and confirm you see:
   - `Threshold v1.0.4 initializing` on the first line, and
   - `[Bridge] Bound LoadingFlow.dll Companion API v1` and `[Init] Threshold M2 active` after data load.
5. *(Optional)* Open **Threshold → Settings** in SKSE Menu Framework 3 to inspect connection status or adjust distances, routes, and door opening speed. Changes apply when you move away from active doors; advanced INI flags (including `bEnabled`) require a game restart.

---

## Configuration & Files

| File | Location | Purpose |
|---|---|---|
| `Threshold.dll` | `Data/SKSE/Plugins/` | Main SKSE64 plugin (runtime build chosen in FOMOD) |
| `Threshold.ini` | `Data/SKSE/Plugins/` | Configuration file (all switches documented inline; diagnostics off by default) |
| `Threshold_Lang.ini` | `Data/SKSE/Plugins/` | Optional Simplified Chinese menu translation |
| `Threshold.ini.bak` | `Data/SKSE/Plugins/` | Automatic backup created before saving from the in-game menu |
| `Threshold.log` | `Documents/My Games/Skyrim Special Edition/SKSE/` | Runtime log (all diagnostic/trace switches are off by default; enable `bVerboseLog=1` or the in-game **Diagnostics** tab when reporting bugs) |

---

## Known Limitations

- **AE 1.6.x & AE 1.7.x are unverified in game:** All AE IDs, call sites, vtable slots, and struct layouts were audited statically against PDBs, Address Library databases, and reference images, and guarded by runtime call-site/prologue checks, but have **not** been tested inside a live AE game session. If a hook fails verification on a specific AE build, Threshold logs `[Hooks]` / `[Travel]` / `[RemoteCell]` diagnostics and degrades or disables cleanly rather than blindly patching.
- **Weather, shader & precipitation scope:** `bDialWeatherPreview=1` generically decodes supported `DIAL` plugin `VMAD` weather-pair mappings at startup (otherwise it stays inactive with standard exterior lighting). `bOpenShaders227=1` now automatically discovers Community Shaders / Open Shaders `FeatureData` (`b6`) cbuffer offsets from live Pixel Shader DXBC `RDEF` metadata (covering wetness, IBL, fog, rain refraction, and snow; cached per size with zero per-frame reflection cost; vanilla/ENB bypasses it). Doorway-clipped native rain/snow precipitation is currently **SE `1.5.97` only** (safely skipped on AE). Set either switch to `0` and restart to isolate.
- **Unready city-gate fallback recovery:** When you activate one of the five walled-city main gates before its background preview finishes and the host handles the transition, Threshold includes a built-in fallback recovery path for detached gate/borrowed scenery models. If you ever need to bypass walled-city gates, set `bAllowCityGates=0` in `Threshold.ini` (or toggle it in the in-game menu).
- **Unified preview physics scope (`bPreviewPhysics=1`):** Continuous preview Havok stepping across interiors and warm/cold exteriors is currently **SE `1.5.97` only** (AE `1.6.x` and `1.7.x` safely skip preview stepping until verified in game). Verified in game on SE `1.5.97` across cold-load and warm re-entry exterior cycles in Solitude (Castle Dour) and on the earlier Whiterun Bannered Mare baseline. On rare steep/low-elevation terrain slopes during pre-warm, a safety drop guard may pause stepping until the door opens and re-arms automatically. Set `bPreviewPhysics=0` in `Threshold.ini` and restart to isolate if needed.
- **Bidirectional NPC doorway travel scope (`bNpcDoorTravel=1`):** Routing eligible NPC activations through live doorways is currently **SE `1.5.97` only** (AE `1.6.x` and `1.7.x` safely log `[NpcDoor] bypass reason=runtime` and skip it). When multiple NPCs crowd through the same door simultaneously, the automatic close lease may occasionally leave the door ajar. Set `bNpcDoorTravel=0` in `Threshold.ini` and restart to isolate if needed.
- **Bidirectional NPC doorway travel scope (`bNpcDoorTravel=1`):** Routing eligible NPC activations through live doorways is currently **SE `1.5.97` only** (AE `1.6.x` and `1.7.x` safely log `[NpcDoor] bypass reason=runtime` and skip it). When multiple NPCs crowd through the same door simultaneously, the automatic close lease may occasionally leave the door ajar. Set `bNpcDoorTravel=0` in `Threshold.ini` and restart to isolate if needed.
- **First daytime weather snapshot:** On the very first exterior doorway preview after loading a daytime save, directional sun data may briefly wait ~2 seconds before matching the exterior weather blend.
- **Performance & frame-time impact:** Loading and rendering the destination cell (or a 3x3 exterior cell block / walled city) alongside your current cell objectively increases scene traversal, draw calls, CPU/VRAM usage, and frame time, so a slight performance drop is expected in the current release — especially while a live doorway is open or on heavy modlists. Lower `fPreAttachDistance` / `fExteriorPreAttachDistance`, disable specific routes, or turn off live doorway previews (`bEnableLiveDoorway=0`, keeping direct preloaded transitions) in the menu or `Threshold.ini` if your system is performance- or memory-constrained.

---

## Security & Privacy

- **Zero network access:** The plugin imports only standard Windows system DLLs (`kernel32.dll`, `ole32.dll`, `shell32.dll`, `user32.dll`, `version.dll`) and D3D11. It makes no network calls and collects no telemetry.
- **Zero save-file footprint:** Safe to disable or remove at any time (close the game completely first).
- **No GPL-3.0 code linked:** Optional SKSE Menu Framework 3 integration uses runtime `GetModuleHandleW` / `GetProcAddress` lookups only; no third-party GPL headers or libraries are included or linked.

---

## Building from Source

See [docs/BUILDING.md](./docs/BUILDING.md) for Visual Studio 2022 (MSVC + MASM `ml64.exe`) + CMake/Ninja dual-runtime build steps (`SE 1.5.97 + AE 1.6.x` and `AE 1.7.x`) and offline verification tests (`FrameClipTest`, `DoorSwingTest`, `NpcWalkTest`, `MotionReadbackTest`, `PortalMenuTest`, and `ThresholdRenderTest`).

---

## License & Third-Party Notices

**Source-Available — All Rights Reserved.**

This repository is published strictly for **reading and security auditing**. It is **not** open-source or free software. Modification, derivative works, public forks/mirrors, redistribution (source or binary), inclusion in mod packs, and commercial use are **not permitted** without prior written permission from the copyright holder. See [LICENSE](./LICENSE) and [NOTICE.txt](./NOTICE.txt).

Third-party libraries and public interfaces used at build time or runtime are listed in [THIRD-PARTY-NOTICES.txt](./THIRD-PARTY-NOTICES.txt):

- [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG) — MIT
- [spdlog](https://github.com/gabime/spdlog) — MIT
- [{fmt}](https://github.com/fmtlib/fmt) — MIT
- [rapidcsv](https://github.com/d99kris/rapidcsv) — BSD-3-Clause
- [LoadingFlow](https://github.com/RandyLuaW/LoadingFlow) Companion API v1 — runtime host dependency
- [SKSE Menu Framework 3](https://github.com/QTR-Modding/SKSE-Menu-Framework-3) — optional runtime-discovered menu host
- SKSE64 team and Address Library maintainers

*Provided as is, without warranty. Back up your saves. Not affiliated with Bethesda Softworks, ZeniMax Media, or the SKSE team.*
