# Building Threshold from Source

> **License reminder:** Building from source is permitted for private study and
> verification only. Self-built binaries may not be redistributed. See
> [LICENSE](../LICENSE).

## Prerequisites

- **OS:** Windows 10 / 11 (x64)
- **Compiler & Assembler:** Visual Studio 2022 (MSVC x64 toolset, C++23 support, plus MASM `ml64.exe` for `src/CellRetention.asm`)
- **Build system:** CMake 3.21 or newer (`Ninja Multi-Config` recommended, or Visual Studio 17 2022 generator)
- **Dependencies:**
  - [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG) built with static CRT (`/MT`):
    - Unpatched multi-runtime baseline (`SE 1.5.97 + AE 1.6.x`, Address Library format 1 & 2)
    - Patched AE 1.7.x build (`Runtime::AE` for version `1.7.x` + Address Library format 5 dense table support)
  - `spdlog` (required by CommonLibSSE-NG and the offline test executables)
  - Windows SDK (`d3d11.lib`, `d3dcompiler.lib`, `dxguid.lib`, `version.lib`)

`include/LoadingFlowApi.h` is included in this repository. **SKSE Menu Framework 3 headers are not required** — the optional in-game menu resolves exports dynamically at runtime via `GetProcAddress`.

## Configure & Build

Open an **x64 Native Tools Command Prompt for VS 2022** (or run `vcvars64.bat`), then build one or both runtime targets from the same source tree.

### 1. SE 1.5.97 + AE 1.6.x Build

```bat
cmake -S . -B build -G "Ninja Multi-Config" ^
  -DCommonLibSSE_DIR="<path-to-clib-multi>/lib/cmake/CommonLibSSE" ^
  -DCMAKE_PREFIX_PATH="<path-to-spdlog-install-prefix>"

cmake --build build --config Release --target Threshold
```

Output: `build/Release/Threshold.dll`.

### 2. AE 1.7.x Build (Address Library format 5)

```bat
cmake -S . -B build_17 -G "Ninja Multi-Config" ^
  -DCommonLibSSE_DIR="<path-to-clib-17>/lib/cmake/CommonLibSSE" ^
  -DCMAKE_PREFIX_PATH="<path-to-spdlog-install-prefix>"

cmake --build build_17 --config Release --target Threshold
```

Output: `build_17/Release/Threshold.dll`.

Optional flag:

- `-DCLIBSSE_SRC="<path-to-CommonLibSSE-NG-source>"` — maps the local CommonLibSSE source root to `S:/clib` via `/pathmap` so local filesystem paths are not embedded in the binary.

## Offline Verification Tests

Six standalone verification targets are defined with `EXCLUDE_FROM_ALL` and are never shipped in the mod archive:

```bat
cmake --build build --config Release --target FrameClipTest DoorSwingTest NpcWalkTest MotionReadbackTest PortalMenuTest ThresholdRenderTest

build\Release\FrameClipTest.exe
build\Release\DoorSwingTest.exe
build\Release\NpcWalkTest.exe
build\Release\MotionReadbackTest.exe
build\Release\PortalMenuTest.exe Threshold.ini i18n\zh-CN\Threshold_Lang.ini
build\Release\ThresholdRenderTest.exe "<optional-shader-cache-dir>" src\NativeRenderLite.cpp
```

- `FrameClipTest` validates doorway axis/frame clipping selection, conservative doorway frustum culling, and unified preview physics helpers.
- `DoorSwingTest` validates upright single-door hinge swing behavior.
- `NpcWalkTest` validates NPC doorway traversal planning, warmup gating, and auto-close lease rules.
- `MotionReadbackTest` validates the D3D11 motion-vector staging readback, sampling window state machine, weather policy, and routing logic across WARP and hardware devices.
- `PortalMenuTest` validates INI parsing, atomic save/backup (`Threshold.ini.bak`), conflict detection, draft clamping, and language-file loading. (Creates its temporary scratch folder next to the test executable.)
- `ThresholdRenderTest` validates the `DoorClip` geometry shader clipping pipeline, `SkyPass` state restoration, `LightBudget` spreading, `CellRetention.asm` x64 ABI forwarding, and `FeatureData` Open Shaders `2.27` layout invariants.
