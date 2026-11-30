# Hades II on Classic Metal

[Project overview](../README.md) · [中文项目说明](../README.zh-CN.md) · [Development reference](development.md)

Hades II runs its own Nintendo Switch ARM64 code through the shared nxnative host and the Classic Metal NVN backend in this repository. It is a separate app and game profile, not a separate runtime fork. This guide is for **Hades II**, not the original Hades (which uses Vulkan on Switch).

## Compatibility and tested version

| Item | Status |
|---|---|
| Profile | [`0100A00019DE0000`](../dm/games/0100A00019DE0000/game.tsv) |
| Validated update | **1.0.137848 (`v589824`)**; the render-scale patch is limited to this registered `main` build |
| Other versions | Base `v0` (0.0.126424) is registered; this fork's current endurance measurements are for `v589824`, not every registered or later version |
| Mac | Apple silicon, macOS 15+ build target; a short Mac gameplay test with forced Tier 1, BC disabled and file-backed guest memory reached Erebus at about 30 fps |
| iOS Simulator | **32-minute foreground gameplay test passed** on an M4 Pro Mac, iOS 18.6, iPad Pro 12.9-inch (3rd generation) simulator configuration |
| Physical iPad / iPhone | Unsigned ARM64 iOS 18 Release build with `apple-a12` compiled and linked. **Hades II on A12X hardware has not been verified in this fork.** |
| Network | Offline; online services are not supported |

The simulator uses the Mac's GPU, not the GPU or memory limit of the selected iPad model. Selecting an older iPad in Simulator does not test that iPad's hardware. A successful device build also does not establish that signing, launching, memory use, thermal behavior or extended gameplay will work on that device.

## 1. Prepare the game and tools

Install the dependencies and full Xcode toolchain described in the [shared setup instructions](../README.md#getting-started-mac). Keep the game data and generated outputs on a drive with enough free space, outside the source checkout.

Use your own Hades II base game and matching update NSPs, and your own console's `prod.keys`. For the measured build, the folder must contain the base and update `v589824`. The packer selects the newest available update unless `-p` is supplied; select the tested version explicitly when reproducing these results. Later versions can have different build IDs and shaders and may not receive the same fixes.

From the repository root, replace these example paths and the example bundle ID with your own:

```sh
GAME_DIR="/path/to/HadesII"
KEYS="/path/to/prod.keys"
APP_BUNDLE_ID="com.example.hadesii"
```

The build keeps game-specific files under `$GAME_DIR/0100A00019DE0000_build/`. It builds shaders from your own copy; no game programs, game data, keys or generated shader payloads are supplied by this project. Do not upload the generated game app or IPA containing those files.

## 2. Run on a Mac

```sh
python3 scripts/build_ipa_from_nsp.py "$GAME_DIR" -k "$KEYS" \
  -p v589824 --platform mac
```

Run the exact host command printed by the completed build. The OT2-specific `scripts/ot2_play.sh` is not the Hades II launcher. Mac saves are under `$GAME_DIR/0100A00019DE0000_build/run/save/` by default. Hades II uses the full gamepad layout; a physical controller with a right stick is recommended, particularly for weapons that use manual aiming.

## 3. Prepare a separate iOS/iPadOS app

Use the shared packer to generate a game-specific Xcode project. For an experimental A12/A12X/A12Z build, such as a 2018 iPad Pro, opt into the older CPU instruction target:

```sh
DM_IOS_CPU=apple-a12 python3 scripts/build_ipa_from_nsp.py "$GAME_DIR" \
  -k "$KEYS" -p v589824 --platform ios --prepare-xcode \
  --bundle-id "$APP_BUNDLE_ID"
```

The normal device CPU target is `apple-a17`; the older target changes the instructions the compiler may emit, not GPU capability or memory availability. The command prepares game files, rewritten modules and stamped shaders, and generates the project without signing or installing.

```sh
open "$GAME_DIR/0100A00019DE0000_build/xcode/DmIOS.xcodeproj"
```

Select the **Hades II (0100A00019DE0000)** scheme. Each game has its own project, build products, app bundle and save container; the generated projects reference the same runtime sources in the checkout. Keep the Hades II bundle ID when updating an installed copy. Reprepare the project after a shader-chain or game-version change; do not copy another game's compiled shader cache into it.

### Simulator: test without an iPad

Use an ARM64 iOS Simulator device with an installed runtime (the measured one was iOS 18.6). Xcode can build and run the scheme on that destination without a physical-device provisioning profile. A command-line build, without signing, is also supported:

```sh
xcodebuild -project "$GAME_DIR/0100A00019DE0000_build/xcode/DmIOS.xcodeproj" \
  -scheme "Hades II (0100A00019DE0000)" -configuration Release \
  -sdk iphonesimulator -destination 'generic/platform=iOS Simulator' \
  ARCHS=arm64 CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO build
```

Use the normal resource-copy phase: it generates the simulator's separate Metal libraries from matching stamped Mac MSL and stages the game resources. Physical-device libraries are not interchangeable with the simulator's libraries. Then select the simulator in Xcode and run the Release scheme.

For the measured configuration, set the following variables in the scheme's **Run > Arguments > Environment Variables**. `DM_LAUNCHER=0` skips the launcher so its saved choices cannot change the measurement:

| Variable | Test value |
|---|---|
| `DM_LAUNCHER` | `0` |
| `DM_FPS_TARGET` | `30` |
| `DM_RENDER_SCALE` | `0.75` |
| `DM_PRESENT_INTERVAL` | `display` |
| `DM_PRESENT_LINK` | `0` |
| `DM_NVN_DIRECT_BINDINGS` | `1` |
| `DM_NVN_TEX_EVICT_IDLE` | `1` |
| `DM_GUEST_FILE` | `0` |
| `DM_SHOW_FPS` | `1` |

The 75% scale renders the original 1280×720 scene at 960×540 for this build. The scale and acquire-pacing cap are independent; lowering the scale does not change the game clock. Fixed-slot direct bindings are enabled by default on the compatible simulator shaders; `DM_NVN_DIRECT_BINDINGS=0` selects the original argument-buffer path for comparison. Do not interpret this simulator-specific optimization as a measured performance gain on older iPads.

### Physical device: signing and installation

1. Connect and trust your own iPhone or iPad running iOS/iPadOS 18 or later. Enable [Developer Mode](https://developer.apple.com/documentation/xcode/enabling-developer-mode-on-a-device) on the device when Xcode requests it.
2. In **Xcode > Settings > Apple Accounts**, sign in with your Apple Account. In the `DmIOS` target's **Signing & Capabilities**, enable automatic signing and select your development team (or Personal Team for a free account). Use an available bundle ID that you control.
3. Select the physical device and Hades II scheme, and press Run. Xcode builds the app, provisions and signs it with the selected account, then attempts installation. The first build stages the complete game; allow space for another uncompressed copy. The build script itself never signs or installs the game.
4. Back up the app's `Documents/save` before replacing the app or changing its signing identity or bundle ID. Do not delete an existing installation without preserving its saves.

#### Free Apple Account / Personal Team

Apple's [developer account overview](https://developer.apple.com/help/account/basics/about-your-developer-account/) describes Personal Team signing for on-device testing. A free account is not a paid Apple Developer Program membership: up to three apps may be installed per device, and development provisioning profiles expire after seven days. Rebuild/reinstall through Xcode when the profile expires; this is local development testing, not a distribution method.

The generated device project normally requests **Increased Memory Limit**. If Xcode cannot provision that capability for your account/device, regenerate the project without its entitlements using the same bundle ID:

```sh
DM_IOS_CPU=apple-a12 DM_ENTITLEMENTS= python3 scripts/build_ipa_from_nsp.py "$GAME_DIR" \
  -k "$KEYS" -p v589824 --platform ios --prepare-xcode \
  --bundle-id "$APP_BUNDLE_ID"
```

This removes the entitlement request; it does not raise the system memory limit or guarantee that the game can launch. Apple specifies that [Increased Memory Limit](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.developer.kernel.increased-memory-limit) provides additional memory only on supported devices. Hades II requests an approximately 3.10 GB guest heap in addition to host and GPU costs. An older iPad or an app without the entitlement may be terminated for memory pressure even though compilation and signing succeeded. On physical Classic Tier 1 devices the host may select file-backed guest memory when available memory is low; this consumes disk space and has not been proven to make every A12X device playable.

For a locally signed app, start device trials with 30 fps and 75% render scale. These are a starting point, **not a verified A12X preset**. Keep device presentation and guest-memory policies at their defaults. Place the following text in the installed application's `Documents/env.txt` (visible in Files > On My iPad/iPhone > the app), then fully close and relaunch it:

```ini
DM_FPS_TARGET=30
DM_RENDER_SCALE=0.75
DM_SHOW_FPS=1
```

Environment-file settings take precedence over launcher choices; an existing process environment can take precedence over the file. The normal physical-device shader ABI remains the original Classic Metal argument-buffer ABI.

### Unsigned IPA alternative

Instead of preparing Xcode, the same packer may create a private unsigned IPA:

```sh
DM_IOS_CPU=apple-a12 python3 scripts/build_ipa_from_nsp.py "$GAME_DIR" \
  -k "$KEYS" -p v589824 --platform ios --bundle-id "$APP_BUNDLE_ID" \
  -o "$GAME_DIR/HadesII.ipa"
```

The IPA is not directly installable without applicable signing/provisioning. It contains the user's locally generated game payload, not a distributable project release.

## 4. Performance and stability evidence

The current measurements were made on November 30, 2026 on an M4 Pro Mac with iOS 18.6 Simulator, Hades II `v589824`, normal Release builds, 30 fps cap and 75% render scale. The comparable 32-minute foreground runs used scripted controller inputs and real game scenes. They were not a deterministic pixel-by-pixel benchmark or a complete playthrough.

| Metric | Earlier Classic Metal run | Optimized run |
|---|---:|---:|
| Measured frame intervals | 56,765 | 57,544 |
| Average frames/s | 29.565 | 29.971 |
| Frame interval p95 / p99 | 37.241 / 41.691 ms | 34.540 / 35.274 ms |
| NVN submission wall p50 / p95 | 27.924 / 32.630 ms | 2.589 / 3.321 ms |
| NVN replay CPU p50 | 12.921 ms | 2.398 ms |
| GPU time p50 | 0.596 ms | 1.751 ms |
| Process footprint at end | 2,418 MiB | 2,322 MiB |
| Frame intervals at least 100 ms | 2 | 9 |
| Largest frame interval | 835.084 ms | 516.341 ms |
| Observed crashes / GPU command-buffer failures | 0 | 0 |

The optimized run recorded 2,407 scripted controller commands and 23 GPU readbacks, including combat in Erebus, death/return and hub movement. Process footprint stayed between 2,319 and 2,322 MiB over the final 17 minutes. These figures exclude the simulator's separate GPU service and are not iPad memory measurements. The former three raster-state stub warnings dropped from 41,463 to zero; 16 unsupported entry-point lookup warnings remain.

The major gain is lower host encoding overhead; GPU time did not decrease. In a separate same-route A/B at frames 500–660, switching from Tier 1 argument encoding to the fixed-slot direct shader entries reduced NVN submission wall p50/p95 from 31.675/36.397 ms to 2.699/3.548 ms. A short 60 fps test in that window reached 16.622/17.703 ms frame interval p50/p95, but long loading frames still occurred. The long test therefore uses 30 fps. The largest optimized hitch involved a 144.8 MiB texture upload; most other >100 ms frames spent only a few milliseconds in NVN submission. No crash or stall of at least a second was observed, but hitches have not been eliminated.

Validation also includes 55 successfully built simulator shader libraries (53 with direct-binding variants), real-Metal regression tests for command ownership, ordered writes, vertex execution and texture lifetime, and a 665-frame game run with Metal API Validation enabled. Unsigned Release builds for both the simulator and physical iOS SDK succeeded. See the detailed [development measurements](development.md#simulator-smoke-testing-classic-nvn) and [Hades II internals](development.md) for the implementation.

## 5. Diagnostics and the next device acceptance test

| Symptom | First check |
|---|---|
| Xcode cannot sign or install | Check the selected team, unique bundle ID, Developer Mode and capability provisioning. For an unprovisionable entitlement, use the preparation command above. |
| App closes or fails to launch | Export `Documents/log.txt` and `log.prev.txt` from Files before another launch; check device memory-pressure/termination reports as well as application crash logs. A successful build does not resolve these failures. |
| Black screen or missing assets | Verify the base/update version and `romfs`/stamped shader resources. Reprepare for the same game version instead of mixing caches or disabling validation. |
| Slow or irregular frames | Start with the recommended diagnostic settings; report the model, OS, build, entitlement and scene. `DM_MEMSTAT=memstat.tsv` and `DM_NVN_TSV=perf.tsv` in `Documents/env.txt` collect additional metrics for a bounded diagnostic run; remove them when finished. |
| Two long thin aim lines through Melinoë when charging the staff | This is the game's own aiming effect, not a rendering defect. |

For physical-device acceptance, record the exact device model, OS version, game version, signing entitlement and settings; perform a cold launch, enter actual combat, cross areas, save/reload, background/resume, and play actively for at least 30 minutes. Check rendering, inputs and audio, frame pacing, temperature, memory-pressure/termination events and the runtime log. Only mark that device as verified after the observed run meets these criteria. Do not post keys, game files, full app bundles or private signing material in issue reports.
