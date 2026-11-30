# OT2 Mobile

**Native Nintendo Switch game execution on Apple silicon, with a Classic Metal compatibility backend.** Originally built for *Octopath Traveler II*, this fork of [nxnative](https://github.com/seedds/nxnative) now also develops and tests *Hades II*. The games' own ARM64 code runs directly on Apple chips, while the shared host implements Switch system services and rebuilds graphics on Metal. The classic Metal backend targets **macOS 15 and iOS/iPadOS 18**, rather than requiring Metal 4.

One shared runtime, independent game profiles, Xcode projects and app bundles. The project retains the OT2 Mobile name; it does not fork the runtime for each game.

Platforms: Apple silicon Mac · iPhone/iPad · ARM64 iOS Simulator · License: MIT · **Bring your own game files**

中文: [README.zh-CN.md](README.zh-CN.md)

## Current status

Local verification of this fork, not a claim that all inherited nxnative game profiles work on Classic Metal:

| Game and tested version | Mac | iOS Simulator | Physical device |
|---|---|---|---|
| **Octopath Traveler II 1.1.1** | Early story, first battle, save/reload at 30 fps with sound | Not verified | Earlier iPhone 18 Pro test reached the town scene at about 30 fps; extended play unverified |
| **Hades II 1.0.137848 (`v589824`)** | Short Erebus run at about 30 fps with forced Tier 1 | **32 minutes of active gameplay, 29.97 fps**, no observed crash or GPU command-buffer failure | A12-targeted unsigned iOS 18 build succeeded; **physical A12X gameplay not yet verified** |

The default device compiler target is A17 (`apple-a17`); `DM_IOS_CPU=apple-a12` is an experimental older-device build target, not a hardware compatibility promise. See the [Hades II guide](docs/hades-ii.md) for installation, Personal Team signing, measured performance and the remaining device acceptance test.

In the Hades II simulator soak, the NVN submission wall median fell from 27.924 to 2.589 ms and the frame interval p99 from 41.691 to 35.274 ms. This is a host-encoding improvement, not a measured A12X GPU speedup.

## Octopath Traveler II screenshots

<p align="center">
  <img src="docs/images/snow-town.jpg" width="100%" alt="A snowy town at night: red-lit windows, braziers, villagers with speech bubbles, the minimap at the bottom right">
</p>
<p align="center">
  <img src="docs/images/title.jpg" width="32%" alt="The title screen with the HD-2D city background">
  <img src="docs/images/tavern-dialogue.jpg" width="32%" alt="Agnea on the tavern stage: You're all too kind…">
  <img src="docs/images/first-battle.jpg" width="32%" alt="The first battle in the forest, Gus and a winged foe">
</p>

The earlier OT2 Mac tests ran the title attract scenes for two hours and the tavern for 31 minutes without a crash (resident memory peaked around 2.6 GB and still grew approximately 0.45 GB/hour). A previous static shader build extracted 13,942 unique shaders from 62,547 records. These are earlier OT2-specific measurements, not a new full-game validation of the later Hades II changes.

[OT2 bring-up history](docs/ot2-macos-trial.md) · [Hades II installation and validation](docs/hades-ii.md)


## What it is, and what it is not

**It is:**

- The games' own programs **executing directly on Apple silicon**, with no emulated CPU instruction loop. Only the instructions that cannot run unchanged under Apple's kernel are rewritten (nxnative's NSO rewriter).
- nxnative's host for Switch system services, plus a **Classic Metal NVN backend** derived from [d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile)'s `DM_NVN_M3` branch.
- A shared offline shader/build pipeline and [separate game profiles](dm/games/README.md), with game-specific memory layouts, shaders and version-gated patches.

**It is not:**

- A conventional CPU emulator, cloud gaming service or streaming solution.
- **A source of game content.** The repository does not distribute game binaries, RomFS data, console keys or generated shader libraries. The screenshots document local gameplay.
- An online-service implementation or proof of compatibility with every Switch game.

## What this fork adds to nxnative

| Change | Where |
|---|---|
| Classic Metal NVN backend for macOS 15 / iOS 18, derived from d2r-mobile | `dm/host/m3_routea_*`, `dm/host/m3gfx/` |
| Upstream command/control-memory semantics, fence-safe resource lifetime, pool and vertex binding caches and idle texture reclamation | `dm/host/m3_routea_*` |
| ARM64 iOS Simulator shader libraries and fixed-slot direct Metal bindings for eligible shaders; original physical-device ABI retained | `dm/ios/tools/sim_metal.py`, `dm/host/m3_routea_nvn_mtl.m` |
| Per-game Xcode preparation, separate bundle IDs and resource staging | `scripts/build_ipa_from_nsp.py`, `dm/ios/tools/` |
| OT2 UE4 allocator replacement and 4,064 MiB engine address-region layout | `dm/host/hle_uemalloc.c`, `dm/games/0100A3501946E000/` |
| UE4 version-11 inline shaders, runtime-capture fallback and OT2 static LZ4 shader extraction | `dm/gfx/tools/uepak.py`, `shader_split.py`, `nvn_capture_split.py`, `ot2_uexp_static.py` |
| Integer fragment outputs, slice-writing geometry folded into layered vertices, NVN depth-mode selection, and Hades II build-gated render scale | `dm/host/m3_routea_nvn_mtl.m`, `dm/games/0100A00019DE0000/patches.py` |
| Friendlier Mac keyboard: Return/Space confirm, Esc cancel | `dm/host/front_mac.m` |

## Getting started (Mac)

You need an Apple silicon Mac on macOS 15 or later, a full Xcode installation with the iOS SDK and Metal tools (Xcode 16 or later), your own Nintendo Switch game dump and your console's `prod.keys`. Use the tested version of the game listed above; substitute your actual paths in the examples below.

> This project provides tools only. Use only a copy of the game that you legally own. Keep game dumps, keys, extracted files and generated caches outside the source checkout, and do not distribute generated game apps or IPAs.

**1. Get the code and tools** (same as nxnative):

```
git clone https://github.com/leeashine/ot2-mobile.git && cd ot2-mobile
brew install xcodegen zstd spirv-cross glslang
brew install --cask dotnet-sdk
python3 -m venv /path/to/game-drive/.nxnative-venv
source /path/to/game-drive/.nxnative-venv/bin/activate
python3 -m pip install lz4 capstone fonttools "backports.zstd; python_version < '3.14'"
```

Homebrew Python may reject a global `pip install` with `externally-managed-environment`; use the virtual environment above instead.

Use the full Xcode toolchain. If several Xcode versions are installed, prefer a scoped `DEVELOPER_DIR` so this build does not change other projects:

```sh
export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
xcodebuild -version
xcrun --sdk iphoneos --show-sdk-path
xcrun -find metal
```

Alternatively, select it system-wide with `sudo xcode-select --switch "/Applications/Xcode.app/Contents/Developer"`. The selected Xcode must include the iOS SDK and Metal tools.

**2. Build for the Mac.** Choose the command for your game:

```sh
# Octopath Traveler II
python3 scripts/build_ipa_from_nsp.py ~/Games/OT2 -k ~/keys/prod.keys --platform mac

# Hades II, tested update
python3 scripts/build_ipa_from_nsp.py ~/Games/HadesII -k ~/keys/prod.keys -p v589824 --platform mac
```

The classic-Metal sources are vendored; no `M3_GFX_DIR` environment variable is needed.

The script extracts the game, rewrites its code modules, translates the shaders it can find and builds the Mac host, then prints the command that runs the game.

An earlier clean-clone OT2 Mac build took 775 seconds (~13 minutes) and produced a 3.5 GiB Mac shader cache. Build time and disk use depend on the game, inputs and hardware.

For an NVN profile that opts into runtime capture (including OT2), a first build without complete local snapshots runs a headless capture boot and merges the captured programs, even when static shaders were found. The profile's optional `nvn_capture_keys` supplies `DM_KEYS` input. This is separate from the interactive game command printed after the build.

For OT2, to collect runtime shaders from an area not seen during the initial boot, run the printed Mac command, play through that area, then rerun the build:

```sh
python3 scripts/build_ipa_from_nsp.py ~/Games/OT2 -k ~/keys/prod.keys --platform mac --capture-more
```

`--capture-more` merges complete local captures and rebuilds without starting the headless capture boot.

**3. Play.** Run the exact host command printed by the Mac build. For OT2, the repository also supplies this convenience launcher:

```sh
scripts/ot2_play.sh ~/Games/OT2
```

The OT2 launcher uses `<NSP folder>/0100A3501946E000_build` by default; set `OT2_WORK` to override it. Saves stay in `<OT2_WORK>/run/save`. Hades II has its own build directory and uses the printed host command, not `ot2_play.sh`. Click the game window before using the keyboard. A physical controller (Xbox, PlayStation, Switch Pro) is recommended, especially for Hades II's right-stick aiming.

OT2 keyboard controls:

| Key | Button |
|---|---|
| W A S D | Move (left stick) |
| Arrow keys | D-pad / menu navigation |
| Return / Space | A — confirm, talk |
| Esc / Delete | B — cancel |
| X / Tab | X — main menu |
| Y | Y |
| Q / E, Z / C | L / R, ZL / ZR |
| F / G | L3 / R3 |
| P / O | + / − |
| Cmd-Q | Quit |

## Getting started (iPhone, iPad and Simulator)

The same packer can generate a separate Xcode project for each game or produce a private unsigned IPA. For an older-device Hades II experiment, prepare the registered update with:

```sh
DM_IOS_CPU=apple-a12 python3 scripts/build_ipa_from_nsp.py ~/Games/HadesII \
  -k ~/keys/prod.keys -p v589824 --platform ios --prepare-xcode
```

Open `~/Games/HadesII/0100A00019DE0000_build/xcode/DmIOS.xcodeproj`, select the game's scheme, and use Xcode to run on a simulator or provision and sign for your own device. The packer itself never signs or installs. The simulator uses its own shader libraries, and a successful simulator run is not physical-device verification.

The generated device project requests **Increased Memory Limit** when available (`com.apple.developer.kernel.increased-memory-limit`). If a free Personal Team or another account cannot provision it, `DM_ENTITLEMENTS=` during project preparation removes that request; it does not raise the device's memory limit.

- [Hades II: complete setup, Personal Team, Simulator and device checklist](docs/hades-ii.md)
- [Shared Xcode build instructions and per-game workspace](docs/development.md#build-and-run-on-a-device-with-xcode)

## Known limitations

| Item | Status |
|---|---|
| Version and shader coverage | Game-specific; registered builds and their shaders must match. Inherited profiles and different updates are not automatically validated. |
| Hardware | Apple silicon only. macOS 15 / iOS 18 are build targets, not guarantees of playability on every device. A12/A12X/A12Z remains experimental. |
| Memory and stability | Guest memory, generated textures, signing entitlements and device limits matter. Simulator footprint excludes its GPU service; long device sessions still require testing. |
| Online | Out of scope. |

## How it works

| Part | Where | What it does |
|---|---|---|
| Rewriter | `dm/tools` | Rewrites the few instructions that cannot run unchanged under Apple's kernel |
| Host | `dm/host` | Loads the rewritten program and provides the Switch system services |
| Graphics | `dm/host/m3_routea_*`, `dm/gfx` | NVN on classic Metal; shaders translated offline from the game's own (Ryujinx's translator → SPIR-V → SPIRV-Cross → Metal) |
| Game profiles | `dm/games/<title ID>` | Independent identity, versioned patches, memory layout and shader metadata |
| iOS app | `dm/ios` | Shared application shell and per-game project generation; apps use separate bundle IDs and saves |

For internals see [docs/development.md](docs/development.md), the [profile system](dm/games/README.md), and the historical [OT2 Mac trial](docs/ot2-macos-trial.md). Game-specific user instructions belong in their own guides while compatibility fixes stay in the shared runtime.

## Legal

**You must own the game.** This is an independent, non-commercial project for learning, not affiliated with, endorsed by or sponsored by Square Enix, Supergiant Games or Nintendo. Game names, trademarks and game content belong to their respective owners. Screenshots are of the author's own copies and are shown to document the project. Do not redistribute game files, keys, rewritten game binaries, or generated apps/IPAs containing game content.

## Acknowledgements

- **[nxnative](https://github.com/seedds/nxnative)** (seedds, MIT): the host, rewriter, shader pipeline, game-profile system and iOS shell this fork is built on, and the upstream fixes ported into the classic backend.
- **[d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile)** (jhaizhou, MIT): the native-execution approach and the classic-Metal `DM_NVN_M3` backend.
- **Ryujinx / Ryubing** (MIT): the shader translator.
- Everything nxnative credits — Atmosphère, LibHac, SPIRV-Cross, glslang, deko3d, libvpx, stb_vorbis and more — see [dm/third_party](dm/third_party/README.md) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## License

MIT, see [LICENSE](LICENSE). Third-party code keeps its own license; see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
