# ExoSnap — Third-Party Notices

ExoSnap is built with and distributes components from the following third-party
projects. This document identifies each component, its version (where
deterministically known), its license, and its linkage or deployment role.

## Setup bootstrapper dependencies

The offline Setup bundle contains its own UI runtime, separate from the
application installed by the MSI. Its native bootstrapper links the official
WiX Toolset 4.0.5 `WixToolset.BalUtil` and `WixToolset.DUtil` static libraries and
uses the `WixToolset.BootstrapperCore.Native` headers. The NuGet archives are
pinned by SHA-256 in `apps/setup/CMakeLists.txt`.

- **Project:** https://github.com/wixtoolset/wix
- **License:** Microsoft Reciprocal License (MS-RL)
- **Bundled license:** `licenses/wix.txt` in the Setup UI payload
- **Source:** https://github.com/wixtoolset/wix/tree/v4.0.5

Setup also embeds the same Qt and font license texts as the application and
private Microsoft Visual C++ runtime DLLs to render its UI before the system
redistributable is installed. The permanent chained redistributable remains the
application's shared runtime prerequisite.

## Bundled dependencies

The license text for each shipped dependency is installed into the `licenses/`
directory alongside the ExoSnap binary.

### spdlog

- **Version:** 1.14.1
- **Project:** https://github.com/gabime/spdlog
- **License:** MIT
- **Linkage:** static
- **Bundled license:** `licenses/spdlog.txt`
- **Note:** spdlog bundles `fmt` (also MIT-licensed). The bundled fmt library is
  statically compiled into ExoSnap.

### nlohmann/json

- **Version:** 3.11.3
- **Project:** https://github.com/nlohmann/json
- **License:** MIT
- **Linkage:** header-only
- **Bundled license:** `licenses/nlohmann_json.txt`

### toml++

- **Version:** 3.4.0
- **Project:** https://github.com/marzer/tomlplusplus
- **License:** MIT
- **Linkage:** header-only
- **Bundled license:** `licenses/tomlplusplus.txt`

### Opus

- **Version:** 1.5.2
- **Project:** https://opus-codec.org / https://github.com/xiph/opus
- **License:** BSD 3-Clause (IETF variant)
- **Linkage:** static
- **Bundled license:** `licenses/opus.txt`

### FLAC

- **Version:** 1.4.3
- **Project:** https://xiph.org/flac / https://github.com/xiph/flac
- **License:** BSD 3-Clause (libFLAC)
- **Linkage:** static
- **Bundled license:** `licenses/flac.txt`

### RNNoise

- **Version:** master @ `70f1d256acd4b34a572f999a05c87bf00b67730d`
- **Project:** https://github.com/xiph/rnnoise
- **License:** BSD 3-Clause
- **Linkage:** static
- **Bundled license:** `licenses/rnnoise.txt`
- **Note:** Neural microphone noise suppression. The trained model weights are
  not committed to the upstream git tree; the build downloads the pinned model
  tarball (verified by SHA256 from the repo's `model_version` file) at configure
  time. The tarball is mirrored on a project-owned GitHub release and fetched
  from there by default, falling back to the original upstream host
  `media.xiph.org` (same bytes, same license). ExoSnap builds its own static
  target over the upstream C sources (no upstream CMake).

### libebml

- **Version:** 1.4.5
- **Project:** https://github.com/Matroska-Org/libebml
- **License:** LGPL 2.1
- **Linkage:** static
- **Bundled license:** `licenses/libebml.txt`

### libmatroska

- **Version:** 1.7.1
- **Project:** https://github.com/Matroska-Org/libmatroska
- **License:** LGPL 2.1
- **Linkage:** static
- **Bundled license:** `licenses/libmatroska.txt`

### miniz

- **Version:** 3.1.2
- **Project:** https://github.com/richgel999/miniz
- **License:** MIT
- **Linkage:** static (vendored single-file amalgamation in
  `libs/update/third_party/miniz`, compiled into `exosnap.exe` and
  `exosnap-updater.exe`)
- **Bundled license:** `licenses/miniz.txt`
- **Role:** ZIP reading for the portable update path (`mz_zip_reader_*`). The
  vendored `miniz.h` is re-formatted to the repository `.clang-format` with no
  code changes; `miniz.c` is byte-identical to upstream. Per-file hashes are in
  `libs/update/third_party/miniz/NOTICE.md`.

### Monocypher

- **Version:** 4.0.2
- **Project:** https://github.com/LoupVaillant/Monocypher
- **License:** `BSD-2-Clause OR CC0-1.0` — dual-licensed, recipient's choice.
  Both options remain available downstream; ExoSnap does not relicense the code
  exclusively under either one.
- **Linkage:** static (vendored sources in
  `libs/update/third_party/monocypher`, compiled into `exosnap.exe` and
  `exosnap-updater.exe`)
- **Bundled license:** `licenses/monocypher.txt` (the upstream dual-licence
  text, both licences in full)
- **Role:** ed25519 signature verification of the update manifest
  (`crypto_ed25519_check`, the RFC 8032 SHA-512 variant). The sources are
  vendored unmodified; provenance and per-file hashes are in
  `libs/update/third_party/monocypher/NOTICE.md`.

### SDL3

- **Version:** 3.4.20 (official Visual C++ development archive, pinned by SHA-256)
- **Project:** https://github.com/libsdl-org/SDL
- **License:** zlib, Copyright (C) 1997-2026 Sam Lantinga.
- **Linkage:** dynamic; the Windows x64 runtime is loaded from the application directory.
- **Bundled files:** `SDL3.dll` from the official archive's `lib/x64` directory,
  next to `exosnap.exe` in MSI and portable packages.
- **Bundled licenses:** `licenses/sdl3.txt` (the archive's `LICENSE.txt`).
- **Role:** gamepad input for the recording overlay.

### Controller artwork

- **2D artwork revisions and additional layouts:** ExoSnap contributors.
  All controller layouts were substantially reworked, including the Steam
  Controller and Steam Deck layouts. Contributions include redrawn wireframe
  contours and controls, consistent line weights, separate moving parts,
  pressure and knockout surfaces, clipping and additional variants.
- **Source:** AL2009man / Al. Lopez, Gamepad Asset Pack
- **License:** MIT, Copyright (c) 2024 Al. Lopez
- **Bundled license and credits:** `licenses/gamepad-al2009man.txt` and
  `licenses/gamepad-al2009man-notice.txt`
- **Role:** editable SVG sources and JSON mappings compiled into the native
  controller widget's resources, also used by the HTML artwork viewer.
- **Modifications:** transparent line artwork, separate moving controls, pressure
  surfaces, alternate layouts and vendor-neutral generic controls.
- **Generic Dual-Stick:** original SVG artwork, mesh and rig, Copyright (c)
  2026 ExoSnap contributors (MIT). The license is retained in the bundled
  controller source notice.
- **Steam Controller 2026 fallback body:** redrawn from `Others/Amazon Luna/Luna_Diagram_Simple.png`
  in Nicolae (Xelu) Berbece's Free Controller & Key Prompts, updated by Paul Paun
  (2021), https://thoseawesomeguys.com/prompts/ (CC0-1.0). The controls remain
  adapted from the MIT-licensed AL2009man pack.
- **GameCube artwork:** retraced from `styles/gcn/gamecube_*.svg` in
  https://github.com/datkat21/ControllerOverlays (GPL-3.0-only). Modified as
  transparent line artwork with separate controls and pressure surfaces,
  without decorative branding. Its GPL version 3 terms are retained separately
  from the application's GPL-3.0-or-later license. The GPL text is included in
  the root `LICENSE`. Editable sources are `gamecube/source.svg` and `mapping.json`
  in the repository's controller artwork directory.
- **GameCube label:** START/PAUSE is outlined Inter SemiBold, Copyright (c) 2016
  The Inter Project Authors, https://github.com/rsms/inter (OFL-1.1).
  No Inter font file is bundled. Rendered artwork is covered by the OFL's
  document exception: https://openfontlicense.org/ofl-faq/
- **Steam Controller 2026 fallback:** CC0 Xelu/Luna geometry and MIT AL2009man controls credited above, recorded as
  MIT AND CC0-1.0. The editable source and all element exports use this generic
  geometry. No Steam Controller 2026 model-derived geometry is bundled in this
  layout. The drawing does not claim the physical controller's silhouette or
  qualified hardware support. Source links and attribution are retained in the
  bundled controller source notice.
- **Additional provenance:** source URLs and modification details for these
  artwork sources are retained in `licenses/gamepad-al2009man-notice.txt`.
- **Steam Deck full and compact 3D models:** ExoSnap's original MIT assemblies use the MIT full layout (Copyright (c) 2024 Al. Lopez, see `licenses/gamepad-al2009man-notice.txt`) and [Valve's published dimensions](https://www.steamdeck.com/en/tech). No Valve CAD or PadForge mesh is included.
- **Controller 3D models from Larf:** DualSense, DualShock 4, Xbox One, Xbox 360, Switch Pro, Joy-Con Grip, left and right Joy-Con and GameCube use licensed geometry from Larf's 3D Controller Overlay. The Joy-Con pair and horizontal orientations reuse the individual controllers. DualSense Edge, Xbox Elite and Series adapt the DualSense and Xbox One assemblies with independently authored parts. ExoSnap contributors provide additional button markings, the Xbox 360 Guide cap and fixed bezel, rail details, player indicators and material adjustments.
  https://github.com/larfingshnew/3d-controller-overlay (MIT, Copyright (c) 2024
  Larf). Their pivots and part manifests come from 3dco+,
  https://github.com/Khyretos/3dco-plus, revision
  `73b3a602a0b2afeb2fc7a2e9db940f9d2004ef9c` (MIT, Copyright (c) 2024 Larf and
  2024-2026 Khyretos). The Xbox One donor meshes come from Larf. The unrelated Sketchfab URL in the upstream part manifest is not a license source. The adapted packs exported by https://github.com/Exoridus/exosnap-controller-lab are pinned by manifest SHA-256 in `controller-packs.lock.json`, with per-file hashes in each manifest. The license texts
  are `LICENSE-models-larf.txt` and `LICENSE-models-3dco-plus.txt` in the
  controller artwork directory. They are installed as
  `controller-models-larf.txt` and `controller-models-3dco-plus.txt`. The models
  are compiled into the application's Controller3D scene resources and installed
  with the application. Models from PadForge, CGTrader or other sources without
  verified redistribution rights are excluded.
- **Legacy fixtures:** Nicolae (Xelu) Berbece, Free Controller & Key Prompts,
  https://thoseawesomeguys.com/prompts/ (CC0), remain in compatibility tests.
  Their original notice is retained as `licenses/gamepad-artwork.txt`.

### PresentMon (ETW present-diagnostics consumer)

- **Version:** v1.10.0 (pinned by commit SHA
  `2ce1158783e570539119f577d894252b395cadca`)
- **Project:** https://github.com/GameTechDev/PresentMon
- **License:** MIT
- **Linkage:** static
- **Bundled license:** `licenses/presentmon.txt`
- **Note:** Only a vendored subset is compiled — the `PresentData/` in-process ETW
  consumer translation units, not the upstream tool's `main()` executables. Feeds
  the opt-in present/tearing diagnostics correlation. Built by default
  (`EXOSNAP_WITH_PRESENTMON=ON`, the default CMake option); pass
  `-DEXOSNAP_WITH_PRESENTMON=OFF` to omit it from the build entirely.

### Qt

- **Version:** 6.12.0 (open source edition)
- **Project:** https://www.qt.io
- **License:** Available under LGPLv3, GPLv2, GPLv3, or Qt Commercial License.
  This distribution uses the open source edition.
- **Linkage:** dynamic, in two groups:
  - linked by ExoSnap: Core, Gui, Widgets, Svg, Qml, Quick, QuickControls2, QuickDialogs2, Quick3D, LabsPlatform
  - added by `windeployqt` because the above need them: the remaining Qml, Quick and Basic Controls style libraries, Network, OpenGL, and the platform, image format, icon engine, network information and style plugins

  The shipped tree carries only the Basic Quick Controls style ExoSnap selects, and no QML debugger/profiler/preview (`qmltooling`) plugins. `exo-verify package` prunes other styles and the tooling plugins and refuses their return. The package manifest is the authoritative list: it names every deployed file with its SHA-256.
- **Qt Quick 3D:** Used under GPLv3 by the recording application's Controller3D scene and by the separate developer pilot. It is linked into the recording application and deployed with it. ExoSnap is GPL-3.0-or-later, so the combined binary is distributed under GPLv3 with corresponding source available. The imported controller models are compiled into the application resources.
- **Bundled license:** `licenses/qt.txt` (canonical LGPLv3 text from the Free
  Software Foundation)
- **Note:** Qt DLLs are deployed alongside the ExoSnap binary by `windeployqt`.
  Under the LGPLv3, users are entitled to relink against modified Qt libraries.
  The specific commercial/Qt licensing terms for this distribution depend on the
  license under which the Qt binary SDK was obtained.

### IBM Plex Mono

- **Project:** https://github.com/IBM/plex
- **License:** SIL Open Font License 1.1 (Copyright © 2017 IBM Corp. with
  Reserved Font Name "Plex")
- **Files:** `IBMPlexMono-Regular.ttf`, `IBMPlexMono-Medium.ttf` (latin),
  compiled into the Qt resource system and loaded via `QFontDatabase`
- **Bundled license:** `licenses/ibm-plex-mono.txt`
- **Role:** the application's monospace UI face (timecode, chips, kicker
  labels, log viewer, metadata values).

### Hanken Grotesk

- **Project:** https://github.com/marcologous/hanken-grotesk
- **License:** SIL Open Font License 1.1 (Copyright © 2021 The Hanken Grotesk
  Project Authors)
- **Files:** `HankenGrotesk-Regular.ttf`, `HankenGrotesk-Medium.ttf`,
  `HankenGrotesk-SemiBold.ttf`, `HankenGrotesk-Bold.ttf`, compiled into the Qt
  resource system and loaded via `QFontDatabase`
- **Bundled license:** `licenses/hanken-grotesk.txt`
- **Role:** the application's primary sans-serif UI face (body text, labels,
  headings). It is not the system-provided Segoe UI.

### FFmpeg

- **Version:** exosnap-ffmpeg-build package `n9.0.2-exosnap.1` (upstream FFmpeg `n9.0.2`)
- **Project:** https://github.com/Exoridus/exosnap-ffmpeg-build (build/packaging
  repository) / https://ffmpeg.org (upstream FFmpeg source)
- **License:** LGPL-2.1-or-later (no GPL-licensed components; `--enable-gpl` is not set)
- **Linkage:** dynamic (shared DLLs deployed alongside the ExoSnap binary)
- **Bundled license:** `licenses/ffmpeg.txt`
- **DLLs deployed:** `avformat-63.dll`, `avcodec-63.dll`, `avutil-61.dll`,
  `swresample-7.dll` (avfilter/swscale/avdevice are not built by this component set and are
  excluded from the portable ZIP)
- **Role:** Post-recording stream-copy remux of MKV → progressive MP4 (`+faststart`), plus the
  native AAC-LC encoder.
- **Note:** ExoSnap's bundled FFmpeg is an LGPL shared build without software H.264/HEVC encoders (`libx264`/`libx265`). Video recording uses the native NVIDIA encoder path. Users may replace the DLLs with compatible versions. The current component roles include remux/trim, preview decode, native AAC-LC encoding and audio resampling. Distribution changes require a separate license and distribution review.

## Official-release-build-only dependencies (crash capture)

The following components are fetched, linked, and shipped only in official release
binaries built with `EXOSNAP_OFFICIAL_BUILD=ON` (see
`.github/workflows/release-candidate.yml`), which also turns on
`EXOSNAP_ENABLE_CRASH_CAPTURE=ON`. A self-build with the default CMake options does
not download, link, or ship any of the three components below, and does not produce
`crashpad_handler.exe`.

### sentry-native

- **Version:** 0.15.0
- **Project:** https://github.com/getsentry/sentry-native
- **License:** MIT
- **Linkage:** static
- **Bundled license:** `licenses/sentry-native.txt`
- **Role:** out-of-process crash-capture client library; configured with
  the Crashpad backend and WinHTTP transport.

### Crashpad

- **Version:** vendored by sentry-native 0.15.0 as a pinned git submodule (no
  independent upstream release tag)
- **Project:** https://github.com/chromium/crashpad (fetched via sentry-native's
  `external/crashpad` submodule)
- **License:** Apache-2.0
- **Linkage:** dynamic — a separate binary, `crashpad_handler.exe`, deployed
  alongside `exosnap.exe`
- **Bundled license:** `licenses/crashpad.txt`
- **Role:** out-of-process crash-handler executable launched by sentry-native to
  observe the main process and write minidumps on crash.

### mini_chromium

- **Version:** vendored by Crashpad as a pinned git submodule of the sentry-native
  0.15.0 tree (no independent upstream release tag)
- **Project:** https://github.com/chromium/mini_chromium
- **License:** BSD 3-Clause
- **Linkage:** static (compiled into `crashpad_handler.exe`)
- **Bundled license:** `licenses/mini_chromium.txt`
- **Role:** minimal Chromium base-library subset required to build Crashpad as a
  standalone component outside the full Chromium tree.

## Build-only dependencies (not shipped)

These components are used during the build process and are not included in the
distributed binary.

### SVGO

- **Version:** 4.1.0
- **Project:** https://github.com/svg/svgo
- **License:** MIT
- **Role:** optional development tool for controller-layer exports. It is
  installed separately and is not included in the application distribution.

### GoogleTest

- **Version:** 1.14.0
- **Project:** https://github.com/google/googletest
- **License:** BSD 3-Clause
- **Role:** build-only (test framework)

### NVIDIA Video Codec SDK

- **Project:** https://developer.nvidia.com/nvidia-video-codec-sdk
- **Role:** build-only (header file `nvEncodeAPI.h`). No SDK binaries are
  shipped. NVENC runtime support is provided by the NVIDIA display driver,
  which is a system component.

## System/runtime dependencies

ExoSnap uses Windows system APIs and the following redistributable.

- **Direct3D 11, DXGI** — Windows graphics infrastructure
- **Media Foundation** — Windows multimedia framework
- **WASAPI** — Windows audio session API
- **Microsoft Visual C++ Runtime** — The recorder, updater and Qt DLLs link the dynamic x64 MSVC runtime. The portable ZIP contains the required app-local DLLs from the Microsoft toolchain redistributable. Offline Setup uses a private runtime for its UI and installs the shared redistributable for the installed product when necessary. The raw MSI requires the shared runtime. WinGet declares `Microsoft.VCRedist.2015+.x64` and Chocolatey declares `vcredist140`.

---
*This document is maintained in the ExoSnap repository. For questions, see
the project README.*
