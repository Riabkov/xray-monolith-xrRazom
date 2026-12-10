# xrRazom

Peer-to-peer co-op for **S.T.A.L.K.E.R. Anomaly 1.5.3**. One player hosts the
world. Other players join it as peers and play alongside the host in the same
Zone: their avatars, the host's NPCs and monsters, items, stashes, quests,
weather and vehicles are kept in sync. It runs on base Anomaly and on GAMMA.

xrRazom is built on the **Modded Exes** engine (`themrdemonized/xray-monolith`,
the multi-threaded line `all-in-one-vs2022-wpo-mt`, currently release
**2026.10.11**). The co-op layer is a C++ subsystem inside `xrGame` plus a set of
Lua scripts. Engine edits that matter only in co-op are gated, so a solo game
runs the upstream path.

Players connect through Steam (Friends, Steam Datagram Relay) or, without
Steam, over LAN / direct IP through the standalone GameNetworkingSockets
library.

**Download a release** from the
[ModDB page](https://www.moddb.com/mods/xrrazom-stalker-anomaly-co-op), then follow the
[hosting guide](docs/guides/hosting_guide.md) to install it and host or join a session. What each
version changed is in the [release notes](docs/release/README.md). Building from source is only
needed to work on xrRazom itself.

## Requirements

### To play

Inherited from Modded Exes:

- Windows 10 version 1903 or later.
- The latest Visual C++ Redistributables (x64). The exes are built with
  Visual Studio 2026 (MSVC 14.51) and will not start on an older runtime.
- A clean shader cache before the first launch with new exes (delete it
  in the Anomaly launcher once).

xrRazom's own:

- Anomaly 1.5.3, base or GAMMA. Every player in a session must run the
  same xrRazom release with the same mods: the host turns away a peer whose
  protocol, configuration or world files differ.
- Steam running, for Steam connections. The game identifies itself to Steam as
  S.T.A.L.K.E.R.: Call of Pripyat, so a Steam session needs that game on every
  player's Steam account. Without Steam, only LAN / direct-IP connections
  work, and they need no Steam game at all.

### To build

- **Windows** with PowerShell 5.1 (built in) and **Git**.
- **Visual Studio 2026** or **VS 2026 Build Tools** with the C++ desktop
  workload, including **MSVC v145** and the **Windows 11 SDK
  (10.0.22621.0)**. The build is pinned to v145, and `build.ps1` finds the
  VS 2026 MSBuild through `vswhere`.
- **The Steamworks SDK**. It is Valve's and is not redistributed here.
  Downloading it needs a free Steamworks partner login.
- **`GameNetworkingSockets.dll`** v1.5.1. Copy it from the `bin\` of an xrRazom
  release zip, or
  [build it from source](#building-gamenetworkingsockets-from-source).

## Building from a fresh clone

All commands run from the repository root in PowerShell. If script execution
is disabled on the machine, prefix each with
`powershell -ExecutionPolicy Bypass -File`.

**1. Clone with submodules** (the Optick profiler):

```powershell
git clone --recursive https://github.com/Riabkov/xray-monolith-xrRazom.git
cd xray-monolith-xrRazom
```

In an existing clone, run `git submodule update --init --recursive` instead.

**2. Install the Steamworks SDK.** Download it from
[partner.steamgames.com/downloads](https://partner.steamgames.com/downloads/list),
then:

```powershell
.\tools\setup_steamworks.ps1 -Sdk <path to the steamworks_sdk zip or extracted folder>
```

This copies the headers into `3rd party\gns\include\steam\`, `steam_api64.lib`
into `3rd party\steamworks\lib\x64\`, and `steam_api64.dll` into `xrRazom\bin\`. It also
warns if the SDK's interface versions differ from the ones the code is written
against.

**3. Put `GameNetworkingSockets.dll` into `xrRazom\bin\`.** The import library
it links against is already in the repo (`3rd party\gns\lib\x64\`).

**4. Build:**

```powershell
.\build.ps1 -NoDeploy
```

This compiles the default configuration (DX11-AVX) and assembles the
installable tree in `_build\_stage\`:

| Staged path | Goes to |
| --- | --- |
| `Anomaly\bin\` | the game's `bin\`: the exe, `steam_api64.dll`, `steam_appid.txt`, `GameNetworkingSockets.dll`, licenses |
| `Anomaly\gamedata\` | the game's `gamedata\`: the Modded Exes companion scripts and configs |
| `gamedata\` | the game's `gamedata\` (or an MO2 mod): xrRazom's scripts, configs and assets |
| `db\mods\` | the game's `db\mods\`: packed `-Mod` archives, only when `-Mod` asks for one |

Built exes also land in `_build\_game\bin_dbg\`. Without `-NoDeploy`,
`build.ps1` stops before compiling when no deploy target is declared (step 5).

**5. Optional: deploy straight into test installs.** Copy
`build.local.example.ps1` to `build.local.ps1` (gitignored) and declare one
`$XrrDeployTargets` row per Anomaly install. Then:

```powershell
.\build.ps1                 # build DX11-AVX, deploy to every Default target
.\build.ps1 -SkipBuild      # script/config change only: restage and redeploy
.\build.ps1 -To peer2       # deploy to named targets only
.\build.ps1 -All            # all eight DX8..DX11 (+AVX) exes
.\build.ps1 -Zip            # also zip the staged tree with an MO2 installer
```

Every switch is documented in the header of [build.ps1](build.ps1).

**Third-party mods (optional).** `3rd party mods\` tracks each mod's README
and xrRazom's own additions to it. The payloads are other authors' work and are
gitignored: `.\tools\fetch_mods.ps1` downloads the
GitHub-hosted ones and unpacks ModDB archives downloaded by hand (`-From`), and `build.ps1 -Mod xrmpe,fdda,ua -MCM` stages them. To join
players who run a published build, use that build: a local one is stamped
`-local.<commit>` and joins only the same build. Release builds carry the xrMPE
animations (`-Mod xrmpe`), and their config is part of the fingerprint the host checks.

Related scripts:

- [build_gamma.ps1](build_gamma.ps1) builds into a GAMMA / Mod Organizer 2
  environment.
- [release.ps1](release.ps1) cuts the public zips; the Release workflow runs it
  on GitHub ([docs/release/ci_release.md](docs/release/ci_release.md)).
- [test.ps1](test.ps1) runs scripted in-game host + peer tests; see
  [tools/xrr_test/README.md](tools/xrr_test/README.md).
- [check-cpp.ps1](check-cpp.ps1) parses and type-checks changed C++ without a
  full build.

## Repository layout

| Path | What it is |
| --- | --- |
| `src/` | The engine. `src/engine.sln` is the solution. |
| `src/xrGame/xrRazom/` | xrRazom's C++. Subfolders: `core/` (engine bridge, serialisation, Lua glue), `net/` (transport, RPC, handshake), `player/` (peer avatar), `mirror/` (peer-side copies of host NPCs), `sync/` (one module per replicated subsystem), `ai/` (NPC state stream) |
| `xrRazom/gamedata/` | xrRazom's Lua scripts (`scripts/`; third-party mod patches in `scripts/mod_patches/`), configs, UI strings, animations |
| `gamedata/` | The Modded Exes companion gamedata (`axr_main`, engine callbacks, DXML, options UI). Ships loose beside the exes. |
| `3rd party/` | GameNetworkingSockets import lib, the installed Steamworks SDK, third-party license texts |
| `3rd party mods/` | Optional mods the build can stage. Only their READMEs and xrRazom's additions are tracked. |
| `lib/` | The build steps (compile, pack, stage, deploy, GAMMA, FOMOD) shared by the top-level scripts |
| `tools/` | Setup scripts, the scripted-test harness, profiling helpers |
| `docs/` | Documentation (below) |
| `sdk/` | Upstream's bundled SDK headers, libraries and runtime DLLs (DirectX, nvapi, Ogg/Vorbis, …) |
| `compressor/` | Upstream's `xrCompress` packer, used to pack optional mods into `.db0` archives |

Engine files outside `src/xrGame/xrRazom/` are edited too, in three kinds:
co-op hooks gated on the `bridge/xrr_bridge_core.h` predicates, engine fixes, and engine features.
Every ungated change is listed in
[docs/engine/upstream-divergence.md](docs/engine/upstream-divergence.md).

## Documentation

- [docs/README.md](docs/README.md): the index of all docs, with each one's
  status.
- Players: [hosting guide](docs/guides/hosting_guide.md),
  [release notes](docs/release/README.md).
- New to the terms (host, peer, mirror, avatar, row, lease)? The
  [glossary](docs/glossary.md) defines them.
- Mod authors: [modding guide](docs/guides/modding_guide.md),
  [Lua API](docs/guides/lua_api.md). GAMMA per-mod support:
  [docs/gamma/SUPPORT_STATUS.md](docs/gamma/SUPPORT_STATUS.md).
- Contributors: [CONTRIBUTING.md](CONTRIBUTING.md) has the rules a change must
  meet. [docs/guides/code_architecture.md](docs/guides/code_architecture.md)
  explains how the C++ is cut, the engine boundary and how to add a message.
  [docs/guides/](docs/guides/README.md) explains how each co-op subsystem works,
  and [docs/engine/](docs/engine/README.md) covers engine and vanilla behaviour
  by subject. [CLAUDE.md](CLAUDE.md) is the instruction file for AI coding
  agents; it points back to these docs.

### Modded Exes documentation

The upstream engine's own docs are kept as upstream ships them:

- [README-modded-exes.md](README-modded-exes.md): the feature and patch list,
  install and troubleshooting, the full changelog.
- [docs/axr_main.md](docs/axr_main.md): callback priorities and ordering.
- [docs/DXML.md](docs/DXML.md): XML injection.
- [docs/shader_bus.md](docs/shader_bus.md): the shader bus.
- Upstream repository:
  [themrdemonized/xray-monolith](https://github.com/themrdemonized/xray-monolith).

## Building GameNetworkingSockets from source

Needed only to replace the pinned DLL. Its version and SHA256 are in
[src/xrGame/xrRazom/core/xrr_gns_version.h](src/xrGame/xrRazom/core/xrr_gns_version.h).
The build links OpenSSL and protobuf statically, so the DLL is the only file
shipped.

Prerequisites: VS 2022 with MSVC v143 (CMake and ninja ship inside it), Git,
and a clone of
[ValveSoftware/GameNetworkingSockets](https://github.com/ValveSoftware/GameNetworkingSockets)
outside this repo, e.g. `C:\dev\GameNetworkingSockets`.

1. In the GNS clone, bootstrap vcpkg. The project's `vcpkg.json` pins protobuf
   and OpenSSL.

   ```powershell
   git clone https://github.com/microsoft/vcpkg
   .\vcpkg\bootstrap-vcpkg.bat -disableMetrics
   ```

   If CMake later reports a missing baseline commit, run
   `git -C vcpkg fetch --unshallow`.

2. Configure and build from a `.bat`. vcpkg also needs `vswhere.exe` on
   `PATH`. Adjust the VS paths to the local install:

   ```bat
   @echo off
   set GNS_ROOT=C:\dev\GameNetworkingSockets
   set VCVARS="C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
   set NINJA="C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

   cd /d "%GNS_ROOT%" || exit /b 1
   call %VCVARS%      || exit /b 1
   set PATH=%PATH%;C:\Program Files (x86)\Microsoft Visual Studio\Installer

   cmake -S . -B build -G Ninja ^
     -DCMAKE_MAKE_PROGRAM=%NINJA% ^
     -DCMAKE_BUILD_TYPE=Release ^
     -DCMAKE_TOOLCHAIN_FILE=vcpkg\scripts\buildsystems\vcpkg.cmake ^
     -DVCPKG_TARGET_TRIPLET=x64-windows-static-md ^
     -DBUILD_SHARED_LIB=ON -DBUILD_STATIC_LIB=OFF ^
     -DOPENSSL_USE_STATIC_LIBS=ON ^
     -DProtobuf_USE_STATIC_LIBS=ON ^
     -DMSVC_CRT_STATIC=OFF
   if errorlevel 1 exit /b 1

   %NINJA% -C build GameNetworkingSockets
   ```

   The first run is slow: vcpkg builds OpenSSL and protobuf. Later
   runs reuse them.

3. Check the dependencies with `dumpbin /dependents build\bin\GameNetworkingSockets.dll`.
   The output should list only system DLLs and the MSVC runtime. If
   `libcrypto`, `libprotobuf` or `abseil_*` appear, the static flags or the
   triplet did not take.

4. Copy the results into this repo:

   | From the GNS build | To this repo |
   | --- | --- |
   | `build\bin\GameNetworkingSockets.dll` | `xrRazom\bin\` (gitignored) |
   | `build\src\GameNetworkingSockets.lib` | `3rd party\gns\lib\x64\` (tracked) |

   Then update the SHA256 in `xrr_gns_version.h`, rebuild, and check that a
   peer without Steam connects.

**Leave `3rd party\gns\include\steam\` alone.** It holds the full Steamworks
SDK headers from `setup_steamworks.ps1`, not the GNS-only subset. The Steam
transport needs the extra headers, and the networking interfaces they declare
(`Sockets012`, `Utils004`, `Messages002`) match the GNS DLL. Copying the GNS
source tree's headers over them breaks the Steam path.

## License

The engine is GSC Game World's, under the non-commercial terms in
[License.txt](License.txt). xrRazom's own code is distributed under the same
terms. [NOTICE.txt](NOTICE.txt) lists the third-party components in a build.
Their license texts are in [`3rd party/licenses/`](3rd%20party/licenses/), and
release zips carry them all in `bin\licenses\`.
