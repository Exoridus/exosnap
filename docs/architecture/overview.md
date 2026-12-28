# Architecture overview

This document owns subsystem boundaries and process composition. User-visible behavior and defaults belong to the [product specification](../product-spec.md). Operational commands belong to [developer documentation](../README.md#developer-workflows).

## Processes and layers

ExoSnap is a Windows x64 application with a C++20 recording engine and a Qt Quick frontend. `exosnap.exe` uses `QApplication` for its system tray and Qt Quick for its rendered surfaces. The separate updater uses `QGuiApplication` and the `ExoSnap.Updater` QML module. `exosnap-helper.exe` ships beside the application and runs only on explicit request for privileged ETW measurements. See [diagnostic privileges and ownership](diagnostics.md#present-and-latency-observation).

The root launcher starts the fixed `runtime/exosnap.exe` path and exits. The recorder owns process identity and the instance mutex. The launcher's version resource also allows the previous flat-layout updater to verify the initial layout upgrade. Later portable updates verify and swap the runtime directory, which keeps the user's root marker and data outside the transaction. An exclusive file handle in the stable root prevents startup recovery from restoring a backup during an active swap.

| Owner | Responsibility | Must not own |
|---|---|---|
| Process bootstrap | DLL search policy, install self-heal, application identity, logging lifetime, clean-exit bookkeeping and relaunch | Page state or recording policy |
| `QuickApplication` | Composition, service lifetime, persistence, propagation between models and adapters | A second encoder, mixer or compatibility resolver |
| QObject adapters and list models | Typed presentation state, narrow actions, transient input state | Independently derived capabilities, track resolution or storage formats |
| Application services | Recording orchestration, diagnostics, edit/export, notifications, update and recovery workflows | QML layout or engine-thread UI access |
| Capability and model libraries | Validation, compatible combinations, format resolution and source-to-track planning | Widgets, scene-graph objects or speculative hardware availability |
| Recording engine | Capture, GPU processing, clocks, encoding, packet queues and container writing | Dialogs, navigation, user prompts or Windows administration |
| Verification tools | Artifact-bound observation, test stimuli, environment setup and independent analysis | A bypass of the product's admission or security checks |

The practical dependency direction is presentation → application services/models → capability/engine contracts. Some application services use Qt Core for signals, files and asynchronous work. That does not make them part of the QML layer. Build layering checks and focused tests enforce the distinctions.

Encoder factories consume PCI vendor IDs through the engine contract. Their public headers do not require capability headers. Gamepad input shares the public, header-only performance-counter conversion in `exosnap/engine/qpc_100ns.h` without linking the engine or including its private source directory.

## Internal visual sources

`QuickApplication` composes a small typed capability registry, seals it before use and owns the visual source manager. Module registration and factories do not open devices. The manager validates desired source/item records, resolves aggregate consumer demand and delivers token-scoped status on the control thread. Native webcam and gamepad adapters alone request their existing backend work; recording preparation does not independently control those devices.

A source type contributes per-item context-menu entries by marking its selection actions `node_menu`. It cannot supply UI components or callbacks, and validation admits only selection actions and caps these entries at `kMaxNodeMenuActions`. The host builds the menu from those declarations with bounded choice lists, then appends its own stacking, visibility and removal operations, which no source can replace. Every request carries the item, runtime generation and edit token captured when the menu opened. `SettingsAdapter` rejects it when the item no longer belongs to that source, the runtime or token is stale, or Record editing is locked, and `ActionInvocation` carries the item for the same check.

The webcam service remains owned by `RecordingCoordinator`. Its bounded control pool serializes native work, and the application joins outstanding work before destroying the manager or service. Gamepad artwork work uses its existing joined pool. Stale completions report settlement but cannot publish or restart an old request. Camera device/mode changes remain deferred while a recording is preparing, active, paused or finalizing.

`VisualSceneRuntime` is a separate passive engine owner. Session workers retain host storage and immutable payloads, never application providers or native driver ownership. Source identity, runtime generation and request revision guard publication; a configuration revision identifies accepted scene intent. The last compositor-observed revision is a separate fact from control-side acceptance. Consumers hold bounded leases and prepare caches outside frame processing. [Capture and preview](capture-and-preview.md#overlay-composition) owns sampling, cache and composition rules.

## Native controller rendering

The developer-only `exosnap_controller3d` target owns a `GamepadOverlay` and borrows one raw, timestamped
reading per frame through `ReadingAt`. Device selection, normalization and history stay in the existing
SDL3 source. `ControllerState` uses `ReadControl` and the existing mapping's live/null permissions.
Unavailable input and disconnect clear transforms and highlights. The 2D `DisplayState` filter is not part
of this path. The engine's Qt-free sprite snapshot and immutable CPU atlas contract are unchanged.

C++ loads each embedded GLB with its rig and canonical control bindings. Variants share identical vertex and index buffers while keeping separate transforms, materials and input bindings. The 2D and 3D renderers derive Joy-Con lights from the player assignment on the same sampled reading. A pack's presence does not qualify hardware. `NativeControllerPack` selects the model eligible for live rendering.

Normal and Ghost use depth testing. Ghost draws a dim layer of movable controls behind the full scene. The nearest opaque surfaces mask this layer, while the translucent housing reveals rear inputs. The native producer renders offscreen into a D3D11 texture for the visual pipeline.

## Main data flows

A settings gesture reaches `SettingsAdapter`, then the existing reconciliation and sanitization functions. The composition root persists the resulting live configuration and supplies it to the recording coordinator. The recording inspector and global Settings share one adapter. A recording freezes the active configuration while explicit next-recording editing changes the persisted draft without reconfiguring active resources. On return to idle the draft is applied to coordinator preparation. Panel state and minimum preview geometry are reduced in C++, while QML presents overlays and explicit pinned insets. A start snapshots its inputs before crossing into a worker. The worker validates the destination and resolved configuration, acquires resources, and enters `RecorderSession`. Engine workers produce packets and measurements. The mux worker owns file serialization, while queued application callbacks update the presentation models.

The preview is a separate consumer of GPU images, not the capture or encode clock. Idle preview uses capture hubs. Recording preview consumes the composited engine image. An unavailable or slow preview must not hold the recorder's producer or encoder resources indefinitely.

`OverlayAdapter` owns overlay placement, visibility and recording state. `OverlayTelemetryAdapter` projects already-formatted values from the recording adapter and the authoritative Diagnostics pipeline verdict into one visible snapshot. Ordinary changed snapshots publish at least 200 ms apart, with a single-shot monotonic deadline only while different visible data is pending. Identical formatted values and hidden fields do not publish. Recording, visibility, source/content selection, pipeline warning and exposed audio-state changes bypass coalescing. Telemetry collection, session reports and the Diagnostics ledger retain their original cadence.

The publication interval is a UI responsiveness and composition-efficiency policy, not a hardware safety threshold. It is independent of monitor refresh, target FPS, PresentMon and VBlank. Qt, DirectComposition and Windows schedule native presentation. The recording indicator is static; ordinary telemetry does not create a periodic render loop.

Edit opens a recording as a temporary in-memory recipe. Playback decodes the media; export independently copies encoded streams. Closing the workspace releases playback resources but does not cancel an already-committed export. See [edit and export](edit-and-export.md).

## Startup and shutdown

`ProductionBootstrap::RunPreApplicationPhase()` runs before constructing the Qt application. DLL-search hardening must precede plugin loading, and interrupted-update repair must precede resolving installation-relative resources. Application metadata and logging initialization have separate phases so their ownership and measured startup costs remain distinguishable.

The frontend reads the previous session's crash context before beginning a new session. Otherwise a new clean context could overwrite the evidence needed by the next-launch crash surface. Recovery and crash-report prompts are separate concerns.

QML loads the main window hidden. C++ applies final native style and resolved geometry before the first show. A correction after the first rendered frame cannot satisfy the first-frame geometry contract. Shutdown destroys scene-graph consumers before the producer services and resources they reference. The bootstrap's RAII cleanup detaches logging, records clean termination and handles an approved relaunch.

A worker that outlives a bounded join must retain everything it can still access. Engine workers hold shared session state rather than borrowing stack or destroyed coordinator storage. Timeouts report incomplete work; they do not authorize destroying live resources or claiming a complete file.

## Cross-cutting invariants

There is one owner for each policy. Typed source/track/route intents are editable inputs and resolved tracks are engine results; neither is reconstructed in JavaScript. Legacy row configuration remains an explicit compatibility variant. Hardware availability is measured, not inferred from a product name. Unknown metrics remain unavailable rather than becoming zero. Files become final only after the operation that makes them valid succeeds. An update offer, its signed manifest, its installed version and its release notes refer to the same target.

Errors cross boundaries as typed outcomes with a phase and actionable detail. A diagnostic notice is not a blocker. A verification infrastructure error is not a product failure. A UI indication that a command was accepted is not evidence that an asynchronous operation completed.

## Implementation and tests

Start with [application composition](../../app/quick/ExoSnap/Quick/QuickApplication.h), [bootstrap](../../app/bootstrap/ProductionBootstrap.h), [recording coordinator](../../app/services/RecordingCoordinator.h), [session API](../../libs/engine/include/exosnap/engine/recorder_session.h), and the [layering rules](../../cmake/exosnap_layering.cmake). The [build and test guide](../dev/build-and-test.md) explains how to exercise those boundaries.
