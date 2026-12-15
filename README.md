<div align="center">

# Threshold

**Live doorways and background cell preloading for Skyrim SE 1.5.97 — open a load door, see the destination live through the frame, and walk straight across.**

[![License](https://img.shields.io/badge/license-Source--Available%20(All%20Rights%20Reserved)-red.svg)](./LICENSE)
[![Source](https://img.shields.io/badge/source-audit%20only-black.svg)](./LICENSE)
[![C++](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![Game](https://img.shields.io/badge/Skyrim-SE%201.5.97-blue.svg)](#requirements)
[![SKSE](https://img.shields.io/badge/SKSE64-2.0.20%2B-blue.svg)](#requirements)
[![Host](https://img.shields.io/badge/Requires-LoadingFlow%201.4.0%2B-informational.svg)](#requirements)

> **Source-available for reading and security audit only.** This repository hosts source code and build files — compiled release packages are distributed separately via Nexus Mods. It is **not** open-source software; see [LICENSE](./LICENSE).

</div>

---

## Overview

**Threshold** is a standalone SKSE64 companion plugin for [LoadingFlow](https://github.com/RandyLuaW/LoadingFlow) (`1.4.0+`, Companion API v1). When you approach and face an eligible load door, Threshold preloads the destination cell in the background, swings the door open in place with a live clipped view of the space beyond, and hands the preloaded cell over to the engine as you walk across the doorway plane.

No `.esp`, `.esm`, or `.esl` plugin is added, no game records are edited, and nothing is written into your save file. If a destination is not ready yet or a door is ineligible, Threshold yields cleanly to LoadingFlow's normal transition path.

---

## What It Does

| Capability | How it works | What you see |
|---|---|---|
| **Background intent preloading** | Tracks approach distance, gaze alignment, and dwell time to attach the target interior cell, a 3x3 exterior cell block, or a reciprocal walled-city main gate onto a private scene root before you open the door. | Heavy cell attachment work happens while you walk up to the door rather than all at once on activation. |
| **Live clipped doorway preview** | Merges the ready destination root into the doorway frame, applies a D3D11 Geometry Shader 5-plane clipping mask, and swaps exterior lighting, sky/clouds, and distant LOD strictly inside the opening. | Pressing Activate swings the door open in place so you see the real interior or exterior scene — including actors and weather — through the frame. |
| **Walk-through cell handover** | Crossing the doorway plane triggers a continuous-position cell transfer and hands the preloaded interior or 3x3 exterior block to the engine grid while recovering borrowed static, tree, scenery, and gate models. | Walking through the open door completes the transition without a loading screen, with position and heading preserved. |
| **Post-crossing motion stabilization** | Aligns `previousWorld` transforms on static meshes, persistent structures, and delayed re-attached chunks across the arrival settle window, and resets cloth physics sinks (`hdtsmp64.dll`). | Prevents stretched cloth physics and static-mesh ghosting or texture shimmer under TAA, DLSS, frame generation, and Community Shaders / Open Shaders. |
| **Optional in-game menu** | Dynamically resolves 18 C exports from `SKSEMenuFramework.dll` at runtime (no compile-time dependency) to register **Threshold → Settings** with Basics, Experience, Status, and Diagnostics tabs. | Adjust routes, preload distances, door opening duration, autosave behavior, and diagnostics in game; saves atomically with `Threshold.ini.bak`. |

---

## What It Does NOT Do

Read these boundaries before installing:

- **It is not a zero-cost open-world conversion.** Skyrim still separates interiors, Tamriel, and the five walled cities into discrete cells and worldspaces. Preloading moves work earlier in time; if you sprint up to a cold door and activate it immediately before preloading finishes, Threshold yields to LoadingFlow's normal transition.
- **It does not support Skyrim AE 1.6.x, AE 1.7.x, or Skyrim VR.** Release `0.0.1` targets **Skyrim SE 1.5.97** only (`Address Library format 1`).
- **It does not bundle LoadingFlow or SKSE Menu Framework 3.** Both are separate mods. Threshold stays safely dormant if `LoadingFlow.dll` (`1.4.0+`, Companion API v1) is missing.
- **It does not handle every teleport in the game.** Scripted `MoveTo` activators, trigger volumes, locked doors, and non-reciprocal or excluded transitions are left untouched for the engine / LoadingFlow.

---

## Requirements

| Requirement | Version / Notes |
|---|---|
| **Skyrim Special Edition** | **1.5.97** only (verified target) |
| **SKSE64** | **2.0.20** or newer |
| **Address Library for SKSE Plugins** | All in one (Special Edition, format 1) |
| **LoadingFlow** | **1.4.0+** (must export Companion API v1) — [GitHub](https://github.com/RandyLuaW/LoadingFlow) |
| **SKSE Menu Framework 3** *(optional)* | For the in-game settings panel; Threshold works in INI-only mode without it |

No `.esp` / `.esm` / `.esl` file is used, so load order is unaffected.

---

## Quick Start

1. Install **LoadingFlow 1.4.0+** and verify it loads normally.
2. Install the **Threshold** FOMOD archive with Mod Organizer 2 or Vortex.
   - English is built in.
   - Optionally tick **Simplified Chinese** during installation to include `SKSE/Plugins/Threshold_Lang.ini`.
3. Launch the game through SKSE64.
4. Open `Documents/My Games/Skyrim Special Edition/SKSE/Threshold.log` and confirm you see:
   - `Threshold v... initializing` on the first line, and
   - `[Bridge] Bound LoadingFlow.dll Companion API v1` after data load.
5. *(Optional)* Open **Threshold → Settings** in SKSE Menu Framework 3 to inspect connection status or adjust distances, routes, and door opening speed. Changes apply when you move away from active doors; advanced INI flags (including `bEnabled`) require a game restart.

---

## Configuration & Files

| File | Location | Purpose |
|---|---|---|
| `Threshold.dll` | `Data/SKSE/Plugins/` | Main SKSE64 plugin |
| `Threshold.ini` | `Data/SKSE/Plugins/` | Configuration file (all switches documented inline; diagnostics off by default) |
| `Threshold_Lang.ini` | `Data/SKSE/Plugins/` | Optional Simplified Chinese menu translation |
| `Threshold.ini.bak` | `Data/SKSE/Plugins/` | Automatic backup created before saving from the in-game menu |
| `Threshold.log` | `Documents/My Games/Skyrim Special Edition/SKSE/` | Runtime log |

---

## Known Limitations

- **Unready city-gate fallback recovery:** When you activate one of the five walled-city main gates before its background preview finishes and the host handles the transition, Threshold includes a fallback recovery path (`bRecoverCityGateFallback=1`) for detached gate/borrowed scenery models. That fallback path is less exercised than the ready doorway walk-through path; set `bRecoverCityGateFallback=0` in `Threshold.ini` to isolate it if needed.
- **First daytime weather snapshot:** On the very first exterior doorway preview after loading a daytime save, directional sun data may briefly wait ~2 seconds before matching the exterior weather blend.
- **Heavy modlists & VRAM/CPU budget:** Preloading a 3x3 exterior cell block or walled city in the background uses additional CPU and memory while you stand near an exit door. Lower `fExteriorPreAttachDistance` or disable individual routes in the menu if your system is memory-constrained.

---

## Security & Privacy

- **Zero network access:** The plugin imports only standard Windows system DLLs (`kernel32.dll`, `ole32.dll`, `shell32.dll`, `user32.dll`, `version.dll`) and D3D11. It makes no network calls and collects no telemetry.
- **Zero save-file footprint:** Safe to disable or remove at any time (close the game completely first).
- **No GPL-3.0 code linked:** Optional SKSE Menu Framework 3 integration uses runtime `GetModuleHandleW` / `GetProcAddress` lookups only; no third-party GPL headers or libraries are included or linked.

---

## Building from Source

See [docs/BUILDING.md](./docs/BUILDING.md) for Visual Studio 2022 + CMake build steps and offline verification tests (`MotionReadbackTest` and `PortalMenuTest`).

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
