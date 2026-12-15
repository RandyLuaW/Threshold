# Building Threshold from Source

> **License reminder:** Building from source is permitted for private study and
> verification only. Self-built binaries may not be redistributed. See
> [LICENSE](../LICENSE).

## Prerequisites

- **OS:** Windows 10 / 11 (x64)
- **Compiler:** Visual Studio 2022 (MSVC x64 toolset, C++23 support)
- **Build system:** CMake 3.21 or newer
- **Dependencies:**
  - [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG) configured for Skyrim SE 1.5.97 with static CRT (`/MT`)
  - `spdlog` (required by CommonLibSSE-NG and the offline test executables)
  - Windows SDK (`d3d11.lib`, `dxguid.lib`)

`include/LoadingFlowApi.h` is included in this repository. **SKSE Menu Framework 3 headers are not required** — the optional in-game menu resolves exports dynamically at runtime via `GetProcAddress`.

## Configure & Build

Open an **x64 Native Tools Command Prompt for VS 2022** (or run `vcvars64.bat`), then execute:

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 ^
  -DCommonLibSSE_DIR="<path-to-CommonLibSSEConfig.cmake-dir>" ^
  -DCMAKE_PREFIX_PATH="<path-to-spdlog-install-prefix>"

cmake --build build --config Release --target Threshold
```

The compiled plugin is written to `build/Release/Threshold.dll`.

Optional flag:

- `-DCLIBSSE_SRC="<path-to-CommonLibSSE-NG-source>"` — maps the local CommonLibSSE source root to `S:/clib` via `/pathmap` so local filesystem paths are not embedded in the binary.

## Offline Verification Tests

Two standalone verification targets are defined with `EXCLUDE_FROM_ALL` and are never shipped in the mod archive:

```bat
cmake --build build --config Release --target MotionReadbackTest PortalMenuTest

build\Release\MotionReadbackTest.exe
build\Release\PortalMenuTest.exe Threshold.ini i18n\zh-CN\Threshold_Lang.ini
```

- `MotionReadbackTest` validates the D3D11 motion-vector staging readback, sampling window state machine, and routing logic across WARP and hardware devices.
- `PortalMenuTest` validates INI parsing, atomic save/backup (`Threshold.ini.bak`), conflict detection, draft clamping, and language-file loading.
