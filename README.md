# SkySaveSystemUltra (SSS-Ultra)

An SKSE plugin for Skyrim that hardens the save/load system: it classifies
saves, repairs saves that reference removed plugins (missing masters), keeps
load-order state consistent across sessions, and now adds **SafeSave** —
manual/quick saves are redirected to new numbered slots instead of overwriting
old ones, and saves are refused during unsafe moments (combat, nearby enemies,
NPC scenes, bleedout, lab-style paired animations, menus, movement, post-load
cooldown). Auto saves rotate through three dedicated AUTO slots.

A companion standalone repair tool (`SSS-Ultra-SaveDoctor.exe`) fixes a broken
`.ess` on the raw file layer before the engine ever parses it, so a save
referencing uninstalled mods no longer triggers the "The following content is
missing" dialog.

## Runtime support

- **Skyrim SE** 1.5.97
- **Skyrim AE / GOG** 1.6.x

Runtime function addresses are resolved through the **Skyrim Script Extender
Address Library**, so any game version that has a matching address library is
supported. Because the engine's reverse-engineered struct layouts differ between
SE and AE, **two separate binaries are shipped** (see *Building* below).

## Repository layout

| Path | Purpose |
|------|---------|
| `src/` | The SKSE plugin (DLL): save classification, repair policy, state store, load-order tracking, the DLL-side SaveDoctor launcher. |
| `doctor/` | `SSS-Ultra-SaveDoctor.exe` — standalone, dependency-free `.ess` repair tool (`ess.hpp`, `lz4.hpp`, `main.cpp`). No SKSE, no CommonLibSSE. |
| `tools/` | Engine-free offline test programs (CodecTest, PathTest, NotifyTest, HeaderTest, JournalTest, StateTest, RepairTest) that prove each subsystem without Skyrim. |
| `CMakeLists.txt` | Top-level build definition (plugin + SaveDoctor + tests). |
| `build_all.py` | Configure + build both the SE and AE trees with Visual Studio 2022. |
| `run_build.py` | Single-target build helper (defaults to AE; pass `se`/`ae`). |
| `deploy.py` | Copy finished artefacts into the MO2 mod folder. |
| `docs/description.md` | Nexus Mods release description (English BBCode + Chinese). |

## Prerequisites

- **Visual Studio 2022** with the **Desktop development with C++** workload (MSVC).
- **CMake** ≥ 3.21 (the VS2022-bundled CMake is used by the build scripts).
- **Git**.
- C++23 support (the project sets `CMAKE_CXX_STANDARD 23`).

## Dependencies (external, not vendored)

Locally the build expects two dependencies on fixed paths (mirroring the
maintainer's machine). CI instead checks out a pinned CommonLibSSE-NG ref into
`external/CommonLibSSE-NG` and installs static spdlog/rapidcsv through vcpkg.

1. **CommonLibSSE-NG** — clone to `D:/dev/CommonLibSSE-NG` for local builds.
   The pinned CI ref is `v3.6.0`; changing it changes the REL::ID set and must be
   validated against the target machine's Address Library.
2. **spdlog** — make it discoverable under `D:/dev/deps`.

## Building

CommonLibSSE-NG's real runtime switch is `ENABLE_SKYRIM_AE`. The old
`SKYRIM_SUPPORT_AE` macro is a dead macro in NG and is **not** used. Because
this historical codebase still touches structs with compile-time layouts, two
isolated build trees are produced:

- `build_se/` → SE layout (`ENABLE_SKYRIM_SE=ON`, `ENABLE_SKYRIM_AE=OFF`)
- `build_ae/` → AE layout (`ENABLE_SKYRIM_SE=ON`, `ENABLE_SKYRIM_AE=ON`)

CI workflow: `.github/workflows/build-plugin.yml` (SKSE DLL, SE + AE) and
`.github/workflows/build-doctor.yml` (standalone repair exe).

### Option A — one shot (both trees)

```bat
python build_all.py
```

### Option B — manual CMake

```bat
:: AE
cmake -S . -B build_ae -A x64 ^
  -DENABLE_SKYRIM_SE=ON -DENABLE_SKYRIM_AE=ON -DENABLE_SKYRIM_VR=OFF ^
  -DBUILD_TESTS=OFF -DSKSE_SUPPORT_XBYAK=OFF
cmake --build build_ae --config Release

:: SE
cmake -S . -B build_se -A x64 ^
  -DENABLE_SKYRIM_SE=ON -DENABLE_SKYRIM_AE=OFF -DENABLE_SKYRIM_VR=OFF ^
  -DBUILD_TESTS=OFF -DSKSE_SUPPORT_XBYAK=OFF
cmake --build build_se --config Release
```

### Outputs

- `build_ae/Release/SkySaveSystemUltra.dll` (+ `.pdb`) — the live AE plugin.
- `build_se/Release/SkySaveSystemUltra.dll` (+ `.pdb`) — the SE-only build.
- `build_ae/doctor/Release/SSS-Ultra-SaveDoctor.exe` — the repair tool
  (version-independent; built once, used by both runtimes).

## Deploying to a mod manager

`deploy.py` copies the artefacts into an MO2 mod folder:

- AE `SkySaveSystemUltra.{dll,pdb}` → `SKSE/Plugins/`
- SE `SkySaveSystemUltra.{dll,pdb}` → `SkySaveSystemUltra/SE/` (SE users copy
  these over the AE copy in `SKSE/Plugins/`)
- `SSS-Ultra-SaveDoctor.exe` → `SkySaveSystemUltra/`

```bat
python deploy.py
```

## Offline tests (optional)

Each subsystem has an engine-free test target you can build and run directly
(no Skyrim, no SKSE): `CodecTest`, `PathTest`, `NotifyTest`, `HeaderTest`,
`JournalTest`, `StateTest`, `RepairTest`.

## License

MIT — see [LICENSE](LICENSE).
