# Live Verify

Live Verify observes and drives a real ExoSnap process through application-owned semantic intents. It is not the product's general automation API and cannot administer Windows. [Verification boundaries](../architecture/verification-boundaries.md) owns the trust model. [Release verification](release-verify.md) owns candidate campaigns; the [release checklist](../release-checklist.md) owns acceptance requirements.

## Local runs

`exo-verify` is the only scenario runner. Close any existing ExoSnap instance before a run. A verification launch retains normal single-instance behavior; launching a second instance can activate the existing window instead of testing the chosen executable.

```powershell
exo-verify list --lane quick
exo-verify run --profile quick --product <installed-layout tree> --out <private run directory>
exo-verify run --profile quick --product <tree> --out <dir> --only preview.live-frames --only app.native-chrome
```

Each scenario reports PASS, FAIL, UNAVAILABLE, INFRA_ERROR or SKIPPED with its evidence under the run directory. Keep those outputs untracked. A human gate is an `operator` capability declared with `--attest operator`; without it the scenario is UNAVAILABLE, never approved. A rerun is a new run with a new identity; evidence from a prior run never carries over.

## Arming and connection identity

```powershell
exosnap.exe --live-verify-control <run-id>
exosnap-updater.exe --automation-control <run-id>
```

Run IDs are 8–64 characters from `[A-Za-z0-9._-]`. Malformed explicit activation exits with usage failure rather than starting normally. Normal launches create no endpoint. Use a fresh unpredictable run ID for each campaign.

The native pipe roles are `ExoSnap.LiveVerify.<run-id>` and `ExoSnap.Updater.<run-id>`. Both have a creating-user DACL and remote-client rejection. The common `libs/control` implementation owns framing, handshake, limits and teardown; each process owns its command allowlist. An update transaction ID correlates an operation but is not the pipe credential.

Live Verify is not a harness-isolation switch. Set `EXOSNAP_CONFIG_DIR` and `EXOSNAP_OUTPUT_DIR` explicitly when a run must not touch a user's profile/output. Do not disable the single-instance, close or recording guards to make a check pass.

```powershell
exo-verify control hello --run-id <run-id>
exo-verify control capabilities --run-id <run-id>
exo-verify control state --run-id <run-id>
exo-verify control describe --run-id <run-id>
exo-verify control query record --run-id <run-id>
exo-verify control command record.pause --run-id <run-id>
exo-verify control wait record.stateChanged --where stateText=Paused --timeout-seconds 10 --run-id <run-id>
```

The client exits 0 on success, 2 for usage, 3 for connection/handshake/protocol failure, 4 for an answered refusal and 5 for timeout. It does not silently reconnect/retry: process replacement can be the very fact an update test is observing.

## Protocol and discovery

Protocols 1 and 2 are supported; a connection negotiates one and cannot switch dialect halfway through its transcript. Use `system.capabilities` for the actual command/event surface and protocol-2 `ipc.describe` for parameters, errors, idempotence and settling behavior. Do not hardcode a historical command count as a support boundary.

Protocol 2 adds a monotonic `stateRevision` when published product state changes, `settled` on mutations, structured refusal `requires`/`actual`, and optional `includeState`. Progress bytes, meters and preview frames do not advance the state revision. `ok:true` can mean accepted asynchronously, not completed.

`invalid_state` means the operation has no valid current context. `blocked` means a product rule refuses an otherwise applicable operation. `operation_failed` means an admitted operation did not achieve its postcondition. Protocol 1 maps the applicable refusal cases to its older envelope; do not parse human text to reconstruct protocol-2 fields.

## Capture and webcam scenarios

The reusable capture stimulus (`tools/exo-verify/src/stimulus.rs`) owns the
window: a stable title, a per-frame barcode, a QPC log, deterministic
move/resize/freeze/restore/minimize commands and clean shutdown. A scenario
never spawns a shell-loop stand-in.

| Scenario | Interaction | What it protects |
|---|---|---|
| `capture.window-geometry-live` | semantic IPC | a moving WGC window keeps recording, and a client-size change ends the session with the structured size-change reason or encodes the new size |
| `clip.creation-unavailable` | production control IPC | creation requests and stale confirmations return `unavailable` without jobs, media or staging files. Included in release-ci-core, preflight and release-gpu |
| `capture.region-contract` | semantic IPC (`record.selectRegion`) | an exact physical-pixel region records exactly those dimensions with changing content |
| `capture.region-selector-interaction` | real pointer drag, commit click and Escape | the selector overlay turns the dragged rectangle into the product's reported region and cancels cleanly |
| `webcam.overlay-live` | semantic IPC, physical camera | the camera advances generations during a recording, the overlay rect reads back exactly, and disable/re-enable round-trips |

```powershell
exo-verify run --profile preflight --product <build tree>\app --out <run dir> --only capture.window-geometry-live
exo-verify run --profile preflight --product <build tree>\app --out <run dir> --only capture.region-contract
exo-verify run --profile preflight --product <build tree>\app --out <run dir> --only webcam.overlay-live
```

`capture.window-geometry-live`, `capture.region-contract` and
`capture.region-selector-interaction` are GPU-lane release scenarios that also
run in preflight against local bytes. `webcam.overlay-live` is a hardware
scenario: without a probed camera it reports UNAVAILABLE, never FAIL, so a
camera-free CI machine is not blocked. Every process a scenario starts is
adopted by its kill-on-close job object, so PASS, FAIL, timeout and error paths
all leave no stimulus behind.

Cross-monitor and mixed-DPI region checks stay VM/sandbox or hardware-lane
work (`Capability::MultiMonitor`, `Capability::MixedDpi`); they must not
capture the operator's other display locally.

## Application surfaces

Timeline mutation commands accept an optional `expectedRevision` from `editor.snapshot`. A mismatch is refused before dispatch. Their response includes an `edit` object with `attempted`, `changed`, `revisionBefore` and `revisionAfter`, beside the resulting editor snapshot. A successful no-op is distinguishable from a revision change. Use the command schema from `system.capabilities` for the exact parameters this binary accepts.

The `edit.timeline-semantic` preflight scenario launches the product offscreen, generates real media with FFmpeg, exercises edits and revision refusal through this endpoint, then confirms and independently decodes the export. It requires D3D11 and NVENC. It establishes semantic and media-output behavior, not native pointer, focus, physical display or audible synchronization acceptance.

The scenario also rejects a missing-file import without losing existing clips, then imports a valid source. Its final linked trim and audio edge fades remain applied during export: decoded frame identities and PCM ramp levels are checked independently. Discarding the prepared export must leave both the timeline and output folder unchanged, and a retry must complete. It also occupies the reviewed destination with an empty run-owned directory to verify publication failure and recovery without changing permissions. A separate render is canceled only after observed in-flight progress; cancellation must preserve the timeline and remove partial output. Undo restores the shorter timeline for the independently checked retry. Completion before cancellation is unavailable evidence, not a cancellation pass. These cases do not qualify disk-full or general permission failures.

The `record.edit-export` preflight scenario records an owned WGC stimulus with pause/resume, checks Recording Review identity and playback/seek behavior, reveals that identity in Edit and adds the registered recording from History. It confirms an export, compares every decoded frame identity and relative timestamp with the recording, verifies MKV/H.264 format and dimensions, reopens the export and verifies clean product shutdown. It requires an interactive desktop, WGC, D3D11, NVENC, FFmpeg and ffprobe. Configuration and output are isolated. When `EXO_VERIFY_MONITOR` is set, both the application and owned stimulus use that display. This video-only scenario does not qualify audio routing or physical presentation. Use it alongside `record.pause-resume` and `edit.timeline-semantic`, not as a replacement for those contracts.

`review.snapshot`, `review.playPause`, `review.seek` and `review.edit` expose the existing Recording Review adapter through protocol 2. Playback and Edit are asynchronous: wait for the snapshot's transport or handoff state instead of treating command acceptance as completion. Review's Edit action reveals the recording in the library; it does not add a timeline clip. `edit.appendRecording` performs the library Add action and requires a path already registered in recording History.

`exo-verify edit-reference --manifest <json> --product <installed-layout> --out <fresh-directory>` is an opt-in whole-source export check for externally frozen compact references. It is not part of default preflight. Missing files, mismatched hashes and malformed references stop before product launch. Use `--manifest <json> --validate-only` to check the inputs without launching the product or creating output. The command uses the ordinary offscreen control endpoint and export review, retains observations in `result.json` and per-case tool logs, and prints only a summary. The retained output envelope is at most 32 MiB. No ten-minute raw PCM is produced.

The strict JSON schema is `exosnap.edit-reference/1`. Paths resolve relative to the manifest; every source and CSV oracle must have an explicit SHA-256. IDs contain only ASCII letters, digits, hyphens and underscores. A manifest contains one to nine cases, each with `id`, `source`, `source_sha256`, `oracle`, `oracle_sha256` and `expect`, plus the top-level `schema`, `max_output_bytes` and `cases`. Freeze all detector values before observing product output. An audio expectation has this shape:

```json
{
  "kind": "audio",
  "source_rate": 48000,
  "source_channels": 1,
  "source_frames": 192000,
  "output_rate": 48000,
  "output_channels": 2,
  "channel_map": [0, 0],
  "channel_gain": [1, 1],
  "detector": {
    "window_samples": 32,
    "peak_offset_samples": 2,
    "sum_relative_tolerance": 0.1,
    "peak_min_ratio": 0.3,
    "peak_max_ratio": 1.2,
    "quiet_pcm24": 256
  }
}
```

Audio references are four seconds of mono or stereo PCM at 44.1, 48 or 96 kHz. The event CSV header is `channel,sample_index,pcm_s16`. Finished stereo uses an explicit expected channel map: typed timeline mono duplicates at unity gain, while stereo maps its two channels separately. At 48 kHz the oracle checks every output sample against the PCM24 full-scale quantizer. At other rates it checks declared interior impulse timing, signed area, peak bounds and unrelated silence; truncated edge-filter responses are excluded from the area/peak check. These resampling checks are not bit-exact agreement between different resamplers.

A video expectation contains `kind: "video"`, `output_fps_num`, `output_fps_den`, `pts_tolerance_us`, `barcode_threshold` and `allowed_paths` (`["Copy"]` for a bounded whole-source run). Its CSV header is `frame_id,pts_ticks,duration_ticks,time_base_num,time_base_den,barcode_lsb_first`. The compact counter source is video-only 320x180, with ten LSB-first barcode cells on row 20. Known contiguous source intervals define the expected frame identities and duration independently. Output timestamps and decoded barcodes are checked; rounded nominal frame-rate labels are insufficient.

Review path `Copy` is recorded as copy/export coverage, not evaluator or preview proof. A video `Render` plan is refused before confirmation because the current review does not expose a bitrate/geometry bound. Audio exports must decode as 48 kHz stereo PCM24. This command establishes neither native presentation, physical audio latency, RS-1 performance nor complete editor qualification.

| Surface | Use |
|---|---|
| `system.hello`, `system.capabilities`, `system.snapshot` | Process identity, exact surface and display/environment facts |
| `app.snapshot`, `ui.getState` | Appearance/navigation and named product state, blocking surface, edit session versus visibility, available actions |
| `app.quit` | The tray Quit's close-guard chain; an accepted quit ends through the normal shutdown that records a clean exit, and completion is the process ending |
| `window.snapshot`, `window.moveToScreen` | Native style/geometry/affinity and application-owned placement; use a screen name returned by snapshot |
| `preview.snapshot` | Publication/render counters and outstanding-frame debt |
| `gamepad.snapshot`, `gamepad.selectDevice`, `gamepad.selectLayout` | Observe the app-owned controller history and use the existing settings choices. Selection requires the observed `sourceId`, `itemId`, opaque string `editRevision` and string `choice`. Writes retain the settings recording and blocking-surface guards |
| `record.snapshot`, `record.selectTarget`, `record.selectRegion`, `record.openRegionSelector`, `record.start/pause/resume/stop/split/captureFrame`, `record.result` | Real source/transport/result flow with the same admission guards as UI. `record.selectRegion` applies an exact physical-pixel rect and `record.openRegionSelector` opens the real selector overlay; neither simulates a gesture, so a scenario can test region geometry and leave the drag/commit/Escape work to real pointer input |
| `clip.snapshot`, `clip.request`, `clip.confirm`, `clip.open` | `productAvailable` mirrors the disabled compile-time capability. Request/confirm return `unavailable` before dispatching work, including stale positive transport state. Retained completed rows use registered identity/generation for editor handoff. Previously saved clips also remain accessible through ordinary media import and History |
| `audio.routing.snapshot`, `audio.routing.addTrack`, `audio.routing.assignSource`, `audio.routing.setTrackRecordEnabled` | The existing audio routing adapter exposes observed track IDs, recording flags and revision. Writes require the observed revision and use the same persistence path as the profile inspector. Assignment mode 0 moves a source and mode 1 adds its route to another track. Disable recording tracks here for silent fixtures; legacy source-row flags do not configure an Audio1 graph |
| `ui.navigate`, `ui.reveal`, `ui.scrollHome`, `ui.scrollEnd` | Guarded navigation and actual visibility/scroll postconditions |
| `edit.open`, `edit.playPause/seek/setTrimIn/setTrimOut/timelineHome/timelineEnd/close` | Existing edit session operations; only open creates a session |
| `editor.snapshot` | Workspace revision, media, tracks, clips, junctions, selection, options, preview readiness, playback, monitoring, panels and export state |
| `edit.importMedia`, `edit.appendRecording`, `edit.appendMedia` | Probe/import or append through the editor adapters. Import completion is asynchronous and observable through `importPending` and the media/workspace state |
| `edit.selectClip/selectTransition/selectGap`, `edit.moveClip/trimClip/split/delete/closeGap/deleteTrack`, `edit.undo/redo` | Selection and transactional timeline commands. Ripple deletion of a selected gap or Spacer commits its close-gap preview |
| `edit.applyCrossfade/removeTransition/setJunctionWindow/setJunctionCurve/setJunctionAudioLaw/setJunctionCut/setClipFade` | Shared junction and fade controls, including the same overlap admission rules as the editor |
| `edit.setOption/setFixedTimelineEnd/setSelectionBoundary` | Editor options, fixed timeline end and export selection boundaries |
| `edit.play/pause/frameStep/setVolume/confirmMonitoring`, `edit.setPanel/setSourceTab` | Explicit transport, monitoring and page controls. Playback waits for monitoring confirmation. Panel snapshots report the page's actual overlay/pin decision |
| `export.setOptions/start/confirm/discard/reset/cancel` | Export options and the review lifecycle. `export.start` prepares the review; `export.confirm` accepts it and starts the worker |
| `sourcePicker.open/close`, `notificationHub.open/close`, `notification.clearAll` | Application popups and hub state |
| `diagnostics.snapshot`, `diagnostics.setInDepth` | Measured diagnostic state and the session-scoped in-depth switch |
| `settings.*`, `pipeline.*`, `notifications.*`, other discovered surfaces | Use the schema/allowlist returned by this build; fixture paths must match emitted data |

`record.selectTarget` accepts an optional positive integer `hwnd` for `kind: "window"`, instead of `titleFilter`. The HWND must identify a live window in the source list. `windows.snapshot` supplies the recorder window's HWND and process ID; callers can check `record.snapshot.presentAttributionPid` after selection.

`diagnostics.setInDepth` starts or stops ordinary measurement. The `app.askAdminForDiagnostics` global preference governs the user-facing switch. Changing that preference through `settings.set` does not request elevation. `diagnostics.snapshot.trendPlotsVisible` confirms whether the Diagnostics overview is collecting its visual trends.

Reveal/scroll commands require the target page to be the current page, even if another page's object remains resident. A syntactically valid target name is not proof that it reached the viewport. Navigation goes through the same guard as tabs and Ctrl+1…5. Pages other than Record load asynchronously on their first visit, so an accepted `ui.navigate` waits, bounded, for the destination's content before it answers `settled:true`. A page that does not finish loading in time is `operation_failed`.

`ui.navigate logs` remains a documented legacy alias: the shell normalizes it to the Diagnostics destination with the logs subview. `ui.getState` answers page `diagnostics` plus `diagnosticsSection` (`overview` or `logs`) -- never a fifth top-level page -- and `ui.scrollHome`/`ui.scrollEnd`/`ui.reveal` with surface `logs` address the internal log view, which is one instance loaded on first request and kept resident. `app.snapshot.currentPage` keeps its integer shape and reports Diagnostics (2) while the logs subview is showing; About keeps its own value (4).

`diagnostics.snapshot` reports `presentState` (the provider's real state: `notRequested`, `openNoData`, `measuring`, `accessDenied`, `sessionConflict`, `notBuilt`, `notSupported`, `failed`, `stopped`) and the four `measurementSources` rows. `environment.snapshot`'s present group carries the same `state` and an `availability` of `accessDenied` or `conflict` where those are the truth; `elevated` stays a process fact and is not a prediction of trace access.

The endpoint does not expose arbitrary shell execution, registry writes, Windows display/audio setters, arbitrary URL opening or destructive recovery/crash actions. Their UI state can be observable without granting mutation authority.

Events include application ready, recording state/result, screen change and protocol-2 UI state changes. Prefer a synchronous settled response, then an event/revision wait, then bounded polling of a field that has no event. Fixed measurement intervals and recording duration are legitimate; an arbitrary sleep in place of a postcondition is not.

The gamepad snapshot never starts a provider or opens another input reader. `source` and `options` describe the editable settings source, while `recordSource` describes the current recording projection. `selectedDevice` is the active overlay's configured opaque ID, with an empty string meaning Automatic. `reading.deviceId` identifies the controller that supplied the reading. Device paths and serial numbers are not exposed. A missing reading is `null`; unsupported and unavailable controls are distinct from released controls, and only released/active controls carry axis values. `capture100ns` and `observedCapture100ns` are decimal strings on the recorder capture clock. Sticks use positive y up.

Choose a value from the observed option row. `gamepad.selectDevice` accepts an empty string for Automatic; its `choice` descriptor is `any` to permit that value, but dispatch still requires a string. Extra parameters are rejected. Both selection commands return a fresh snapshot after the settings intent commits. This is not a promise that asynchronous artwork preparation or a new input reading has completed. Stale edit tokens, unavailable choices and mismatched source/item identities are refused by the existing settings adapter. Selection is settings-scoped and unavailable during recording; the snapshot remains readable. Native input and decoded overlay pixels require their own evidence, beyond a successful settings mutation.

## Update handoff and updater automation

`update.getState`, `update.check` and `update.apply` invoke the Settings card's real paths. Apply is accepted only when the card offers update/reinstall. Its response and state expose the child PID, staged executable/hash, pinned target and updater endpoint. Attach to that reported child; never discover an arbitrary updater process by name.

Cross-process checks require an installed-layout tree. A Debug build's suffixed Qt DLLs and sibling target directories are not the updater's runtime layout. Use a validated install tree or release package. A missing staged runtime file is an honest launch failure, not a reason to teach the product a special build-tree layout.

In app-handoff mode the updater validates one versioned handoff and independently verifies the supplied manifest signature before trusting its fields. It installs the pinned version or nothing, never resolves the feed again. Malformed/unknown handoff, wrong current install or target mismatch is a visible product refusal. A development HTTPS feed override belongs only to the app, is refused in official builds and does not change keys or hashes.

Updater commands are `updater.getState`, `.check`, `.download`, `.apply`, `.retry`, `.cancel` and `.close`. Follow `availableActions` and `retryEntryStep`. Actions are asynchronous; wait for an actual phase/revision result. Download byte progress is separate from revision. No command can arm/change a handoff after startup.

Cancel is honored only during download. Checking and waiting for the parent do not have cancellation-aware operations, and install/verify/launch are critical sections. A canceled download reports cancelled, no failure case, intact install and process exit 5. Updater process outcomes distinguish applied (0), failure (1), usage (2), manual up-to-date (3), reboot required (4) and canceled/no outcome (5).

`installState` can be intact, restored, strandedInBackup or unknown. In particular, MSI verification failure does not prove Windows Installer rollback. An attached client must not prevent process exit; server teardown does not wait indefinitely for a client to drain unread pipe data.

## Human and evidence limits

UI Automation can establish that a capture-excluded window exists and contains text. It cannot establish the color/alpha the desktop actually composes. A scene-graph grab has the same limit. A native interactive cross-monitor drag differs from programmatic placement. UAC is a Secure Desktop decision, never a scripted click.

`overlay.operable-hit-test` checks hit-testing, input regions and window styles; it does not deliver a click. When a change touches overlay input routing (window styles, `WM_NCHITTEST`, regions or z-order), confirm real delivery once with a `SendInput` click onto a stimulus window beneath the overlay that belongs to a different process than the overlay. A probe whose overlay and stimulus share a process is not evidence, because hit-test forwarding within one thread can succeed where cross-process routing fails. Synthesized input takes the desktop, so it needs the same coordination as any other input on a shared machine.

A scenario prepares machine-observable state, asks one bounded human question only at the irreducible boundary, and verifies the observable consequence afterward. A local run validates reachable behavior/infrastructure, not official candidate acceptance.

Tests live in the protocol/server suites:

```powershell
cargo exo-dev test --filter live_verify
```

They cover activation, framing, hostile clients, allowed intents, asynchronous state, shutdown and artifact-bound result handling. Real cross-process package installation and real hardware remain separate acceptance layers.
