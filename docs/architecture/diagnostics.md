# Diagnostics and support data

This document owns measurement provenance, diagnosis, aggregation and support artifacts. The [product specification](../product-spec.md#11-diagnostics-and-fix-actions) owns visible card/tile/notification behavior.

## Measurement before diagnosis

The diagnostic result export keeps measuredValue, budgetValue, valueUnit and impact separate from formatted card text. Missing fields are null. A terminal health sample describes the last interval. Cumulative loss and the frozen ledger determine whether an otherwise successful session was degraded.

The audio worker publishes raw device-clock drift, residual and correction rate together for each attributable track. A current correction-limit warning requires a valid reading at the rate cap beyond the control horizon. The snapshot keeps the last valid tuple and whether the track ever reached its limit separately from current availability. A fault excludes that track from the largest-residual selection. Mixed tracks have no single device clock. The session report retains the last physical meter poll as separate, anonymous input readings. Zero-based source indices refer only to that poll and group logical sources sharing the same physical clock. These estimates do not measure decoded A/V alignment.

A positive affected-slot count is evidence even without selection samples. A zero count without samples is unavailable. The live tile uses the current window for selection coverage. The report and snapshot export use cumulative coverage.

Every live metric has a producer, meaning, cadence, presentation consumer and log consumer. Hot-path instrumentation is bounded; aggregation and UI updates are lower frequency. Per-frame image-quality analysis does not belong in ordinary recording diagnostics.

Keep source progress, emitted CFR cadence, GPU elapsed time and CPU submission time distinct. A CPU bracket around a GPU command is not GPU execution time. A repeated held picture is not necessarily lost video. Drift measured from a device clock is not queue delay. A missing/stopped/refused producer withdraws its reading instead of leaving a stale number labeled live.

Engine snapshots carry availability alongside values. The application must not turn unavailable into zero, count an invalid snapshot twice, or carry deltas across session generations. Real-drop summaries consistently count backpressure, processing failures and undrained encoder output, not benign coalescing or pre-first-frame slots.

Compositor, encoder and buffered-write timings become unavailable when their rolling windows empty. Session totals and container capabilities do not establish that a timing sample exists. GPU query results describe individual passes. A recorder-wide GPU p99 and GPU bottleneck inference require measurements correlated by frame.

Duration skew compares mux video progress with each aligned audio track that has progressed and reports the greatest difference.
Video progress advances with accepted picture timestamps and with static VFR holds the video worker has committed through the mux queue.
The mux publishes the video and audio positions together during recording and on final drain.
Audio positions are aligned to the session video timeline before the container's codec-delay offset is applied.

Mux failures include rejected packets and container errors. At writer teardown, `disk.writeFailures` counts each segment with a failed write, seek, CRT flush or close once, including header writes that failed before the segment opened. A failed best-effort OS durability flush has its own counter and does not invalidate a successfully closed stream.

## Measurement-domain providers

Engine snapshots own capture, selection/pacing, recorder GPU passes, encoder, audio, mux/storage and preview measurements. `IPresentProvider`, `IDpcLatencyProvider`, `IGpuTelemetryProvider` and `IVideoMemoryProvider` are separate domain boundaries. Optional facts carry monotonic receipt time, source and adapter/process identity where meaningful. Missing fields remain unavailable. Background probes poll GPU/memory on the diagnostics probe cadence. Polling targets are the unique physical adapters derived from the pipeline role assignment, each tagged with the roles it serves, so one adapter carrying capture, processing and encoder roles is polled once rather than three times. Consumers reject another session/adapter and samples older than 15 seconds.

The NVIDIA provider dynamically loads read-only NVML entry points from the system directory. It never adjusts clocks, fans, power limits or driver settings. PCI device/subsystem matching must uniquely identify the DXGI adapter; ambiguous identical adapters remain unavailable, and NVML is queried only for NVIDIA targets. DXGI `IDXGIAdapter3::QueryVideoMemoryInfo` reports this process's local/nonlocal usage, budget, reservation and headroom, not total device VRAM usage, and is collected per unique relevant physical adapter regardless of vendor. AMD/Intel providers can implement the same fact contracts. NVAPI is not required.

## Diagnosis and presentation policy

Severity and tier are orthogonal. Pass/Notice/Blocker determines admission significance. Each diagnosis also declares its own tier:

| Tier | Meaning | Presentation rule |
|---|---|---|
| Blocker | Recording cannot be admitted | Always visible, blocks start |
| Measured problem | Observed runtime/environment issue | Always represented, attention tone |
| Optimization | A supported configuration could be improved | Quiet bundled tip, never makes readiness amber by itself |
| Fact | Capability/environment reference | Neutral reference information, excluded from verdict counts |

The durable diagnosis sequence is raw measurement, condition, compensation, recording outcome, then supported attribution. Raw present jitter/discards/mode flips, cumulative DPC peaks, expected duplicates, buffered write spikes and high device utilization do not establish an incident. `rec.001` requires affected CFR output slots. Storage/GPU attribution requires correlated pipeline/output pressure. A cumulative peak cannot establish timing or causality. Source silence alone may describe static content; confirmed target loss and measured output failure remain actionable.

Compensated facts use the same session lifecycle with a separate neutral collection. Counts describe observed condition periods, not individual spikes between polls. They appear only in In-depth and reports and never contribute incident marks or verdict severity.

The check declares its tier at creation. A downstream allowlist of diagnostic IDs must not recreate that knowledge. Environment facts use the same value vocabulary without becoming recommendations or blockers.

The application controller owns verdict construction and session-aware accounting. Adapters expose the result. Blocking probes, filesystem checks and self-tests execute asynchronously. An output-path write test is not repeated per frame or at the recording's telemetry rate.

The Diagnostics overview collects its trend samples while that page can render. Hiding the overview or minimizing the window discards the display history. The engine snapshot cadence, session aggregates, incident ledger and report collection are independent of this visibility.

## Fix actions

Fix actions describe intent, safety class, reversibility and consequences. Auto means an executable, reviewable change, not silent application. The confirmation path is structural: requesting a fix emits its summary; acceptance reaches the dispatcher. A target/scope or track-structure change always needs confirmation naming those consequences.

Assisted actions resolve stable video frame-pacing/frame-rate/resolution/quality, output folder and audio microphone/clock-slaving targets. The Settings page reveals and highlights the owning card and focuses the existing control without modifying settings. Unknown targets fail closed; External actions direct the user to an operation the application cannot perform. A fix never acquires additional authority because it came from Diagnostics rather than Settings. No generic shell or Windows-administration operation is introduced through a fix.

## Present and latency observation

Core Recording Health and In-depth engine/GPU/memory evidence work without elevation. An In-depth request opens the direct PresentMon consumer with its existing token, reporting access denial, conflicts and unsupported builds independently. The user's administrator preference controls whether the switch also requests the optional companion. A standard process requests Windows consent and an elevated process uses its existing rights. The automation command for ordinary measurement does not request the companion. The companion owns its dedicated DPC/ISR session and a separate PresentMon session if the direct open was denied. Presentation interval and target attribution still run in the main process. The original direct PresentMon session is never stopped by name.

The application MSI and portable ZIP both place `exosnap-helper.exe` next to `exosnap.exe`. The recorder opens the sibling files and checks the detached release signature covering their hashes before requesting consent. Directory and executable handles stay open across consent and collection. The launcher refuses reparse points, loader sidecars and directories where an ordinary process can alter the startup environment. The helper verifies the requesting recorder against the same signed pair before opening a trace.

The companion verifies its image and elevation. It admits only a live same-session pipe owner whose opened recorder image and companion match the same signed release pair. The companion uses the static C++ runtime, Windows-only imports, the linker system-directory load flag and a system-directory-only runtime DLL policy. It does not load Qt, plugins, or application runtime files.

Image checks bind the kernel-reported process image path to the pinned on-disk executable and verify the signed file pair. They do not attest live process memory or prevent same-user injection.

The medium process creates a random, first-instance, local message pipe. Its DACL admits the current logon, built-in administrators and SYSTEM, with pipe-instance creation denied to the two client roles. The companion opens it at identification impersonation level. The main process checks the kernel-reported client PID against the returned launch process handle, and the companion checks the kernel-reported server PID against a held process handle, process birth time and session. Windows consent authorizes the fixed operations for that process. The exact-size version-one request carries only the PresentMon retry bit, which can be cleared after the first request to stop that source. The response carries bounded present records projected to the owner's interactive session and system-wide DPC/ISR summaries. Unknown versions, invalid payloads and broken peers end the connection. An overflowing present batch withdraws the present source and stops its collector without representing a transport drop as an ETW loss.

The collector ties its ETW lifetime to the pipe and the application's process handle. Its temporary guard starts suspended; the collector checks the child's kernel-reported image against the pinned helper before resuming it. The launcher owns the exact child's termination until the ready handoff completes, including a failed image check, resume or startup deadline. After handoff, the guard waits on the collector's inherited process handle. Internally generated session names and ETW GUIDs go into an unnamed inherited section before either collector opens its trace. After a crash, including a crash while a collector is starting, the guard queries each exact name and stops only a session with the corresponding GUID using its returned control handle. If the guard dies first, the collector closes both sessions on its next poll. Simultaneous loss of both processes can leave an orphaned session until explicit cleanup or reboot.

The opt-in PresentMon consumer additionally exposes the number of presents it classified as lost/incomplete in this ETW session. This cumulative count is system-wide, not attributable to the captured process and not a complete ETW packet-loss measurement. An unmeasured count remains null. A nonzero count documents incomplete present observations; it does not prove a recording failure or alter readiness/incident severity. Both direct and companion PresentMon consumers disable the vendor's unused process-event output before starting their traces. Normal recording does not open this extra trace. When an attributed process exits, its measurements become unavailable while the system-wide trace remains open. Continued sampling drains and discards both completed and lost present output, so that target's exit does not suspend consumption or carry its pending losses into a later attribution window.

The companion resolves a present record's PID to an interactive session when publishing the batch. A process that has exited may no longer be attributable. This lookup does not establish the process birth at the event timestamp.

Present cadence is measured from DXGI Output Duplication timestamps only. WGC window/region capture exposes no present timestamp, so its cadence remains unsupported with null JSON measurements rather than fabricated delivery-time values. A monitor target using the developer WGC override remains a Display source and reports unavailable with null measurements, not Window/Region unsupported. PresentMon adds presentation-mode and related attribution alongside the unprivileged monitor-cadence source. Window capture attributes observations to the actual process instance. Display and region capture track the foreground process on the selected display when available. Diagnostics accepts observations for the current attribution scope for up to 15 seconds from the ETW present start. Queued observations can contribute to cumulative counts within that scope after they expire as a current measurement. The capture snapshot and fullscreen stall corroboration require a classified observation for a known process. Target and recording boundaries discard cached observations and reset totals even when the PID is unchanged.

The DPC/ISR consumer requests raw QPC event timestamps to compare with the entry ticks in the payload. Process exit, trace termination or unavailable decoding clears the live reading. A generic fullscreen signal is not proof of a capture failure. Mid-session stall reporting claims absence of frame progress and names exclusive fullscreen only as a corroborated possibility.

DPC/ISR attribution is best effort. An unresolved driver remains unidentified rather than being guessed. Compiling the provider or passing pure mapping tests is not evidence that elevated ETW delivery or driver attribution works on a particular machine.

## Session ledger and reports

The session ledger admits confirmed output frame loss on the first observation. Transient signals require consecutive distinct observations. Active entries retain duration and worst values; quiet entries remain available until the session ends. Configuration properties already true before start do not become runtime incidents just because they are still true.

A finished session freezes its ledger into the report. Individual frame-drop counts do not imply a timestamped drop-event history; only measured ledger occurrences can be located on its timeline. Use media duration when linking a session observation into Edit and clamp a tail observation to the actual file.

The engine JSON-lines log appends and rotates across launches. Its launch/session identity correlates with the human-readable application stream. A recording identifier is separate from the launch identifier and remains stable across its split segments; it must not depend on whether recovery-manifest protection was available.

A per-recording JSON report is written atomically alongside the logs and retains the ten newest reports. It includes resolved configuration/format, encoder initialization, duration/drop/drift/discontinuity information, segment status, failure phase and HRESULT, and the frozen ledger. Unmeasured values stay unavailable. Detailed errors can contain file paths and stay in local UI and logs. The session query and support bundle omit that field from older reports when they read them.

## Structured application logging

`AppLog` stores timestamp, severity, category, message and sequence in a bounded, mutex-protected history. Qt delivery coalesces queued appends. The Logs model uses incremental append/eviction notifications and a proxy for filtering, not parsing severity out of formatted strings. Copy exports the visible filtered rows; Export includes the current in-memory history. Rotated disk logs are a different, longer-lived source.

Source/window labels shown in the UI need not be safe to log. Window capture targets use a placeholder at the logging source. Additional bundle scrubbing removes recognized user paths, usernames, machine names and capture-target fields. Do not rely solely on a support operation to sanitize a log already written locally.

## Support bundles

Support bundles are user-created local ZIP files. They include selected log metadata, recent session reports and allowlisted capability and configuration facts. The collector parses engine JSONL one record at a time and projects approved fields and values. Application logs contribute timestamps, severity and recognized components from the prefix. Free-form messages remain in the local logs. Crash dumps use a separate consent-controlled channel.

Bundle work runs off the GUI thread. A successful write is reported truthfully; reveal/open behavior belongs to the product action that follows. Scrubbing known fields and path shapes is not a proof that arbitrary user-authored text can contain no personal information. Users should review a bundle before sharing it. Nothing uploads it automatically.

The [privacy review](../privacy-review.md) owns the egress inventory and checks. The [verification boundaries](verification-boundaries.md) document explains what each test instrument can establish.

## Implementation and tests

See [recommendation engine](../../app/diagnostics/RecommendationEngine.h), [controller](../../app/diagnostics/DiagnosticsController.cpp), [present provider](../../app/diagnostics/PresentMonProvider.h), [session report](../../app/diagnostics/SessionReport.cpp), [bundle](../../app/diagnostics/SupportBundle.cpp) and [pipeline snapshot](../../libs/engine/include/exosnap/engine/pipeline_diagnostics.h). Their tests cover tier requirements, stale-sample withdrawal, session resets, scrubbing and report availability.
