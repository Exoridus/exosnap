# Recording pipeline and durability

This document owns admission, worker/resource lifetime, packet flow, splitting, finalization and recording recovery. [Timing](timing-and-cfr.md) owns timestamps; [encoding and containers](encoding-and-containers.md) owns media representation.

## Transactional preparation

The GUI-side start performs a reentrancy/start-state gate, snapshots every configuration input by value and exposes Preparing. The named recording worker performs potentially blocking work: destination validation and creation, disk and display queries, effective configuration assembly, source and encoder preparation, webcam startup, recovery registration and the preview lease handshake. It then enters the recording session without returning blocking work to the GUI thread.

Preparation owns the webcam just as recording does. Idle preview synchronization must not concurrently stop or reopen the camera between the Preparing callback and the worker's recording flag. Cancellation is cooperative at preparation checkpoints; an already-running device operation finishes before the cancellation takes effect. A failed preparation closes resources it acquired and reports its phase. It must not flash Recording or restore a false Ready state after the user explicitly started a failed operation.

Webcam reads use asynchronous Media Foundation delivery with one outstanding request and a stop-aware worker wait. The callback owns its result without borrowing the service. Teardown closes callback admission before flushing the reader and shutting down the media source on its owning worker. A missing read callback cannot prevent the worker from observing stop. Native activation, control and shutdown calls remain separate driver boundaries.

Input snapshots include output, split, video, webcam, audio, target context and resolved capabilities. Reading mutable presentation models from that worker would create a recording assembled from different settings moments.

## Workers and queues

### Lifecycle reliability invariants

The recording request identity, its state selection and stop/split admission form one synchronization decision. A stale request must not stop a newer preparation, and a selected state must remain the state whose identity was checked. Request retirement applies to every admitted return, including failed preparation. A stop before admission belongs to its matching request and is consumed once.

Stop closes new capture work while permitting the finite encoder/mux tail to drain. An audio source that keeps reporting ready packets must not prevent the capture loop from observing stop between packets. This is separate from a driver call that has already blocked inside acquisition and from the bounded encoder flush.

Callback admission and callback completion are distinct. Closing a gate rejects new invocations; an already admitted invocation can outlast a bounded wait. Every object borrowed by that invocation must remain alive through its completion. A join timeout or a gate timeout cannot itself justify destroying borrowed owners.

| Transition | Required failure behavior |
|---|---|
| Idle to Preparing | Admit one request and capture immutable configuration; reject overlapping admission |
| Preparing to Running | Publish running state only after required preparation; cancel or roll back partial ownership on failure |
| Running to Paused or resumed | Preserve the selected session and its media-time policy; no second source ownership |
| Running to Stopping | Make stop effective once, wake blocked queues and prevent unbounded new capture work |
| Stopping to Draining | Retain worker state and callback owners while finite tail work remains |
| Draining to Finalizing | Preserve first failure and distinguish incomplete drain from complete delivery |
| Finalizing to Published | Publish only after required finalization and final-path operations succeed |
| Any admitted state to Failed | Retire request admission, keep valuable partials, preserve failure detail and prevent false Saved state |
| Finished to next Preparing | Use a fresh output generation; retained old workers must not receive reset state |

These are correctness contracts, not hardware qualification. The [soak runbook](../dev/soak-and-recovery-drills.md) distinguishes portable synchronization tests, native pipeline fixtures and actual device/OS transitions. Recovery after a device failure requires an explicit supported contract. A new codec, resolution or capture mode must not be introduced silently as a recovery action.

`RecorderSession` owns shared session state. Video work owns its D3D11 immediate/video contexts and encoder resources. Audio workers own capture, conversion and encoding for their resolved tracks. The mux worker serializes encoded audio/video packets into the container. Codec-private slots, duration accounting, track meters and container configuration share the central eight-track limit. UI callbacks are queued observations and may not touch an engine context from the GUI thread.

`ProductionRuntime` retains the native capture/GPU execution domain independently of `FileOutput`. Each recording gets fresh session state and an output generation. Runtime configuration keys include the effective capture, video, webcam and audio settings. GPU frame leases require actual completion before reuse; releasing the final CPU reader alone is insufficient. A timed-out SDK owner retains its resources instead of transferring them to a replacement thread.

The mux owner publishes immutable header descriptors and receipts only for closed, readable clusters. One bounded background `RecordingMediaIndex` journal retains every segment of a recording with a continuous commit sequence. Segment origin is frozen from the split keyframe before its header is written. A CRT flush proves readability; OS durability is a separate prefix. Finite committed views freeze an EOF and verify file identity, so active decoding never races into uncommitted tail bytes. The retained Recording Clip engine uses this finite read path independently of the primary recording, but the current application cannot admit a ClipJob. Each job pins source identities and leases through I/O completion, remuxes committed packets and publishes only after metadata verification.

Codec initialization and packet arrival are asynchronous. A bounded pre-mux buffer holds packets until the video private data and every declared audio track are ready. Readiness is explicit: PCM legitimately has empty codec-private bytes, which cannot be confused with an uninitialized track. Audio pre-mux storage reserves a three-second packet horizon for up to eight tracks at the shortest supported packet duration, with a separate 32 MiB payload ceiling. Premux, audio hold and mux reorder admission count retained vector capacity, including unused allocation space transferred with a packet. Releasing a packet releases the same capacity charge. Exceeding either preparation bound is a visible failure rather than unbounded memory growth.

Clip remux transfers packet storage from the reorder window into the active cluster without copying its payload. Both admissions count retained vector capacity. Ordinary recorder clusters keep compact payload copies so unused packet capacity cannot accumulate outside a cluster capacity limit. The clip writer limits each to 6 MiB, reads individual packets up to 4 MiB and spools extents and cues to disk. These component bounds do not establish the inclusive 32 MiB job contract: native EBML objects, allocation overhead, source lease metadata and publication temporaries require aggregate attribution.

The steady-state mux queue is also bounded. Producers wait for room within the queue policy, then fail cleanly if storage cannot keep up. They do not silently discard encoded audio or relabel a shortened recording as complete. Stop/failure wakes the waiters, and stop-related incomplete tails are distinguishable from ordinary backpressure.

Mux byte accounting charges retained packet vector capacity and releases that charge when ownership leaves the queue. Admission checks the current limits before inserting a packet, so one admitted packet may cross the byte threshold. This overshoot does not exempt unused packet allocation space from accounting.

The mux worker samples packet count, retained bytes and configured admission limits under the queue's lock before draining a batch. Diagnostics retains observed peaks and publishes them at the session snapshot cadence. The legacy `videoQueue` JSON key identifies this shared encoded audio/video queue as `encodedMux`; `audioQueue` identifies the initialization premux queue as `audioPremux`. Both publish their known packet and byte thresholds. Unobserved byte occupancy remains unavailable.

`SessionState` aggregates synchronized owners. `PremuxState` publishes codec bytes and readiness under the same private lock that protects its bounded packet buffers. Producers atomically choose premux buffering or mux routing. The mux takes pending packets into local ownership before performing output I/O. `MuxQueue` owns its lock, condition variables, packet storage, byte accounting and limits. Its enqueue operation waits before inserting a payload. A split sentinel and its first keyframe are inserted under one lock, while typed EOS records bypass capacity so shutdown can complete. A stop wakes waiters but still allows the bounded producer drain to write the tail when space becomes available. An exhausted wait during stop is distinct from storage backpressure.

`SessionFailureState` publishes a complete first-error snapshot under its own lock. `RequestCleanStop()` remains the only production path that raises stop: it records the first capture-end instant before publishing the flag, signals the Win32 event, and wakes premux, mux consumers and mux producers. Failure recording releases its lock before invoking that path. Queue callbacks may inspect failure state but must not request stop while the queue lock is held. Reset clears each synchronized owner's state only after its workers have finished; an abandoned worker retains its previous state instead of sharing a reset with the next recording.

The audio source owns its output-format wrapper and any enclosed mixer. The mixer's typed view is fixed at construction; the output-format view is a reference local to `Run()` and passed into its encode loop. Neither view can outlive the worker's source ownership. Session callbacks retain the per-recording `SessionCallbackGate`, so closing an old gate also makes late abandoned-worker callbacks inert.

Ownership survives a timeout. Workers retain shared state until their `Run()` returns; a timed-out join cannot leave a thread writing through a destroyed object. NVENC flush/event waits have finite budgets so a lost device does not wedge process shutdown indefinitely. An incomplete drain remains a failure/limited result, not proof that every submitted packet reached disk.

## Output artifacts

The configured destination is revalidated for the actual start. A missing/unreachable/unwritable destination is not a low-space query failure and blocks admission. Once reachability and writability are established, an unavailable free-space reading disables that protection with a log warning; it is not interpreted as zero free bytes. A measured zero is a full disk.

Valuable unfinished recordings use `.partial` on the configured volume. Disposable staging is separate from the valuable source. Final MKV/WebM publication uses an atomic rename after successful finalization. Remux/repair output uses a sibling temporary on the destination's volume and replaces the final path only after success. Cross-volume copy is not an atomic replacement primitive.

MP4 delivery records a Matroska source and stream-copies it to progressive MP4. The single-file successful MP4 path can retain the source as an `.edit.mkv` edit master. Failed/canceled remux preserves recoverable source media. The retained edit master consumes additional space; do not document successful MP4 delivery as unconditional deletion of every intermediate recording. Splits use their own per-segment completion path.

The low-disk hard-stop reserve includes coexistence of source and remuxed output and pending segment jobs. FAT32 produces an advisory, not automatic protection at the per-file limit. User-selected size splitting is approximate and keyframe-bound, so a limit near the filesystem maximum is not a safe guarantee.

## Split ordering

Time and size are independent limits, with zero disabling the respective axis. Time is measured on media progress; size comes from committed container bytes, not filesystem polling. The first limit reached requests a split. A shared request sequence prevents two observers from turning one boundary into two rolls.

The split crosses the packet pipeline as an ordered boundary. Force the next segment's first video picture to be independently decodable, carry the correct codec/color information, and do not move an old segment's packets behind the new header. Per-segment counters reset at that boundary. A size threshold is therefore approximate, not an exact byte ceiling.

MKV and WebM segments finalize independently. MP4 segments remux in the background while the next recording segment runs. The application may report a segment's completion separately, but the session is not Saved until all required remux work has completed. Manual split availability follows the product transport gate and is separate from automatic splitting.

## Recovery manifest

The recovery entry captures the intended final format and output snapshot, not whatever settings happen to be active on the next launch. A manifest write failure does not destroy a healthy recording or block its start; it produces a Recovery protection unavailable notification, and that session must no longer be represented as protected.

Recovery commits each entry separately. A stalled split commit cannot hold the lock for another recording's entry or an earlier segment's remux cleanup. The original single-file manifest remains readable. Finalization and removal of its entries are recorded separately, so an interrupted update leaves the previous recovery record intact.

Scanning retires empty files and missing artifacts whose parent directory is accessible. An unavailable directory, a failed size query or a non-regular entry defers recovery until a later scan. Only regular files of known positive size are offered.

| Operation | Contract |
|---|---|
| Finish | Repair/finalize/remux according to the candidate's saved intent; keep valuable source media if the repair fails |
| Continue | Only an unfinished crash candidate; retain/finish the old slice and arm the next independent slice paused |
| Delete | Explicit destructive confirmation before removing the candidate |
| Decide later | Leave it registered for a later launch |

Only one continuation can be armed. Choosing another resolves the previously armed continuation rather than leaving two hidden sessions. Continued slices are independent files, not concatenated streams. Already-finalized segments remain useful even if the active tail cannot be repaired.

Repair writes a sibling temporary. A successful remux can replace a stale file at the recorded destination, including an initially generated recording name. Split names marked as preferences and new fallback or alternative names refuse collisions through publication. If the intended output aliases the recovery source, repair chooses an unused sibling so an unretired manifest cannot offer the finished recording for deletion. After a successful media action, manifest cleanup failures are logged separately and do not invite a second action on that path.

## Durability boundary

Periodic durability flushing bounds what the process attempts to commit; container clustering and buffered reordering also affect the salvageable tail. Neither a unit test nor a successful `FlushFileBuffers` call proves a universal one- or two-second maximum loss on every storage device and power-failure mode. A crash can lose the active tail or the active segment. State that boundary instead of promising zero loss.

Synthetic truncation drills prove parser/repair behavior on real container bytes. They do not execute every coordinator crash window or prove physical power-loss durability. The [soak and recovery runbook](../dev/soak-and-recovery-drills.md) separates those tests from controlled live interruption.

## Implementation and tests

The primary owners are [RecordingCoordinator](../../app/services/RecordingCoordinator.cpp), [RecorderSession](../../libs/engine/src/recorder_session.cpp), [session internals](../../libs/engine/src/session_internal.h), [audio worker](../../libs/engine/src/audio_thread.cpp), [mux worker](../../libs/engine/src/mux_thread.cpp), [RecoveryService](../../app/services/RecoveryService.h) and [atomic file operations](../../app/services/AtomicFileOps.h). Their adjacent tests cover rollback, split ordering, queue limits, manifest handling and atomic publication.
