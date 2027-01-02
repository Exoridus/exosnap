#pragma once

#include <exosnap/engine/audio_limits.h>
#include <exosnap/engine/visual_diagnostics.h>

// Live recording-pipeline diagnostics.
//
// Immutable, UI-free typed telemetry snapshot for the active recording pipeline.
// Produced by SessionStatsCollector on a worker thread from the per-session
// PipelineDiagnosticsAggregator and delivered via DiagnosticsCallback. Every value
// is sourced from the subsystem that owns it; metrics that cannot be measured are
// marked Unavailable rather than reported as a fake zero.
//
// Transport declarations contain no UI or provider ownership.

#include "codec_types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace exosnap::engine {

// Whether a metric is backed by a real measurement this session.
enum class MetricAvailability : uint8_t {
    Available,
    Unavailable,
    // Sampled, and known to be wrong: the measurement's own preconditions were
    // violated (see PlausibleDriftBoundMs). Distinct from Unavailable on
    // purpose -- "nothing measured yet" invites waiting, "measured and invalid"
    // must not be read as a number at all.
    Faulted,
};

// Deterministic, evidence-based bottleneck classification.
enum class PipelineBottleneck : uint8_t {
    None,         // recording, no sustained constraint detected
    Capture,      // capture cannot keep up / capture-side loss
    Compositor,   // composition approaching frame budget
    VideoEncoder, // encoder backlog / latency rising
    Audio,        // audio drops / queue pressure
    Muxer,        // mux queue rising, writes healthy
    Disk,         // write latency/throughput insufficient
    Gpu,          // the GPU finishes the recorder's frame work late while submission stays cheap:
                  // the captured application saturates it
    Unknown,      // insufficient evidence
};

// Lightweight measurable health state.
enum class PipelineHealth : uint8_t {
    Idle, // no active recording
    Good,
    Warning,
    Critical,
    Unavailable, // diagnostics instrumentation unavailable
};

// Recording lifecycle as reflected in diagnostics presentation.
enum class DiagnosticsLifecycle : uint8_t {
    Idle,
    Initializing, // checking / countdown / preparing
    Recording,
    Paused,
    Stopping, // finalizing
    Completed,
    Failed,
};

// Capture source classification (derived from target kind + crop).
enum class CaptureSourceType : uint8_t {
    Unknown,
    Display,
    Window,
    Region,
};

// Presentation mode of the captured source (present/tearing diagnostics).
// Mirror of app::diagnostics::PresentMode, kept local so this engine header
// does not depend on the app-layer PresentProvider.h (layering: app → core only).
enum class PresentMode : uint8_t {
    Unknown,
    Composed,
    IndependentFlip,
    ExclusiveFullscreen,
};

// Mirror of SplitTriggerSource for the snapshot (kept local to avoid a heavy
// include cycle with recorder_session.h). None == no split has occurred yet.
enum class DiagnosticsSplitTrigger : uint8_t {
    None,
    AutomaticDuration,
    AutomaticSize,
    ManualButton,
    Hotkey,
};

// A source must produce no frame at all for at least this long before the
// pipeline calls it starved: long enough that a scheduling hiccup or a brief GPU
// hang never trips it, short enough that the user hears while there is still a
// recording to salvage.
inline constexpr double kCaptureStarveSeconds = 10.0;

struct TimingDistribution {
    uint64_t samples = 0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double latest_ms = 0.0;
};

// CFR outcome measurements. Empty distributions are unavailable. Residuals
// describe fresh phase-correct selections only; holding a static or slow source
// is expected and does not imply picture loss. Cadence measures worker submits,
// not encoded media PTS or display playback.
struct PacingDiagnostics {
    uint64_t selection_samples = 0;
    uint64_t worker_wakes = 0;
    uint64_t recent_frame_loss = 0;
    TimingDistribution selection_residual;
    TimingDistribution absolute_residual;
    TimingDistribution selected_frame_age;
    TimingDistribution worker_lateness;
    TimingDistribution output_cadence;
    uint64_t scheduled_slot_ns = 0;
    uint64_t selected_present_ns = 0;
    uint64_t output_slots = 0;
    uint64_t affected_slots = 0;
    uint64_t recent_affected_slots = 0;
    uint64_t skipped_output_slots = 0;
    uint64_t duplicate_run = 0;
    uint64_t longest_duplicate_run = 0;
    uint64_t ring_misses = 0;
    uint32_t ring_occupancy = 0;
    double worst_absolute_residual_ms = 0.0;
    double worst_worker_lateness_ms = 0.0;
};

struct CaptureDiagnostics {
    double target_fps = 0.0;
    double actual_fps = 0.0;                        // emitted frames Δ / elapsed Δ between publishes
    uint64_t frames_captured = 0;                   // frames the capture backend produced (true)
    uint64_t frames_emitted = 0;                    // frames handed to the encoder (CFR output rate)
    uint64_t frames_dropped_coalesced = 0;          // a newer frame replaced an unconsumed one
    uint64_t frames_dropped_cfr = 0;                // a scheduled tick had nothing to encode yet (benign pacing)
    uint64_t frames_dropped_backpressure = 0;       // encoder input slots were all in flight
    uint64_t frames_dropped_processing_failure = 0; // a frame was available and its conversion failed
    uint64_t frames_dropped_ring_eviction = 0;      // a captured, never-emitted frame was overwritten in the ring
    uint64_t frames_duplicated = 0;                 // CFR hold of the last real frame
    uint64_t vfr_encoder_heartbeats = 0;            // cached pictures submitted to drain a buffered VFR encoder
    double frame_interval_ms = 0.0;
    MetricAvailability interval_observed = MetricAvailability::Unavailable; // true only on VFR
    CaptureSourceType source_type = CaptureSourceType::Unknown;
    bool source_loss = false;
    // Time since the capture backend last produced a frame, while recording.
    // The emitted rate stays at target through any source stall (the CFR pacer
    // repeats the held frame), so this is the only counter that says whether the
    // picture is still moving. capture_starved latches once it has been at least
    // kCaptureStarveSeconds; whether that is a fault is the app's call (an idle
    // desktop is legitimately silent), but the pipeline card must not say Good.
    double seconds_without_capture = 0.0;
    bool capture_starved = false;

    // Present cadence (VRR/CFR judder correlation). DXGI Output Duplication
    // only: derived from DXGI_OUTDUPL_FRAME_INFO.LastPresentTime (QPC) deltas
    // and AccumulatedFrames. WGC exposes no present timestamp, so this stays
    // unavailable with null JSON values. A monitor target using the developer
    // WGC override remains Display and reports unavailable, not Window/Region
    // unsupported. Unavailable during warm-up / before enough samples accumulate.
    double source_present_interval_ms = 0.0; // mean inter-present interval over the rolling window
    // Spread of the DELIVERING intervals: p95 minus p5, over the intervals no
    // longer than four output periods. Intervals past that are the source having
    // stopped, not pacing unevenly, and belong to the duplication check -- counting
    // them made a still desktop read as the worst judder of the session. The
    // quantile pair keeps one late frame from speaking for the whole window.
    // Unavailable when too few delivering intervals remain to say anything.
    double source_present_jitter_ms = 0.0;
    double source_coalesce_ratio = 1.0; // mean AccumulatedFrames per acquire (>1 == presents coalesced)
    MetricAvailability present_cadence_availability = MetricAvailability::Unavailable;

    // Present mode + tearing (PresentMon ETW present-diagnostics). Elevation-
    // and opt-in-gated; Unavailable until the in-process PresentMon consumer is vendored
    // and a real present has been observed (never a fabricated Composed/zero).
    PresentMode source_present_mode = PresentMode::Unknown;
    bool source_tearing = false;
    MetricAvailability present_mode_availability = MetricAvailability::Unavailable;

    // Acquire+copy CPU duration (Source Capture card). steady_clock bracket around the
    // backend acquire/drain; NOT GPU time. Unavailable until the first sample this session.
    double acquire_latest_ms = 0.0;
    double acquire_average_ms = 0.0;
    double acquire_peak_ms = 0.0;
    MetricAvailability acquire_availability = MetricAvailability::Unavailable;

    [[nodiscard]] uint64_t frames_dropped_total() const noexcept {
        return frames_dropped_coalesced + frames_dropped_cfr + frames_dropped_backpressure +
               frames_dropped_processing_failure + frames_dropped_ring_eviction;
    }

    // "Problematic" drops: the drops that cost real picture. Excludes the two benign
    // categories -- frames_dropped_coalesced (the source is simply faster than the CFR
    // target, e.g. a 144 Hz display recorded at 60 fps) and frames_dropped_cfr (a
    // scheduled tick before the first frame exists, which resolves itself).
    //
    // This is the single definition of a "real" drop, shared by the internal
    // bottleneck/health classification AND every user-facing drop surface (report
    // card, review panel, live tile, dropped-frames notification), so the two can
    // never disagree about whether a session dropped frames.
    [[nodiscard]] uint64_t frames_dropped_problem() const noexcept {
        return frames_dropped_processing_failure + frames_dropped_backpressure;
    }
};

struct CompositorDiagnostics {
    bool active = false; // an overlay/cursor composition pass actually ran
    double latest_ms = 0.0;
    double average_ms = 0.0;
    double peak_ms = 0.0;
    uint64_t frames_composed = 0;
    MetricAvailability timing_availability = MetricAvailability::Unavailable;
    // A combined GPU percentile requires measurements correlated by frame.
    std::optional<double> gpu_exec_p99_ms;

    // VideoProcessorBlt (BGRA->NV12) CPU submission duration, folded into the Compositor
    // card. steady_clock bracket around VideoProcessorBlt; NOT GPU execution time.
    double vpblt_latest_ms = 0.0;
    double vpblt_average_ms = 0.0;
    double vpblt_peak_ms = 0.0;
    MetricAvailability vpblt_availability = MetricAvailability::Unavailable;
};

struct EncoderDiagnostics {
    double latest_ms = 0.0; // submit -> bitstream-ready (true per-frame) latency
    double average_ms = 0.0;
    double peak_ms = 0.0;
    // Rolling-window (≈2 s) percentiles of the same submit->ready encode latency.
    // Engine-internal in this stage: consumed by tests and the periodic perf log
    // record, not yet surfaced on any diagnostics card (the visibility decision is
    // deferred until the measurement campaign shows whether it is product-relevant).
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    MetricAvailability timing_availability = MetricAvailability::Unavailable;
    double output_fps = 0.0; // encoded packets Δ / elapsed Δ
    uint64_t frames_submitted = 0;
    uint64_t frames_encoded = 0;
    uint64_t backlog = 0;          // submitted - encoded (NVENC need-more-input buffering)
    uint64_t forced_keyframes = 0; // split-driven forced IDRs (not periodic GOP)
    // Order/keyframe validation mismatch counters. Non-zero indicates the
    // driver's actual outputTimeStamp echo / pictureType diverged from the
    // submission-side FIFO assignment / GOP-phase prediction at least once.
    //
    // keyframe_prediction_mismatches is warn-only and counts every occurrence.
    //
    // output_ts_mismatches is structurally always 0: an output-timestamp
    // mismatch aborts the encode before the packet is filled in, so the
    // EncodedVideoPacket flag this counter is fed from never reaches the video
    // thread as true. The counter is kept for symmetry with the packet flag and
    // so the wiring is already in place should the check ever be relaxed back to
    // a warning — read the encode failure, not this counter, to find out that a
    // mismatch happened.
    uint64_t output_ts_mismatches = 0;
    uint64_t keyframe_prediction_mismatches = 0;
    // Post-flight facts passed through from SessionStats at end of stream: the
    // shutdown drain did not deliver every submitted frame, and how many it left
    // behind. Only the terminal snapshot can carry a true value.
    bool flush_incomplete = false;
    uint64_t undrained_frames = 0;
    // Audio packets the muxer could not place: they arrived for a segment that a
    // split had already finalized. Not in any file; non-zero means the split
    // cost this much audio.
    uint64_t audio_packets_trimmed_at_split = 0;
    VideoCodec codec = VideoCodec::Av1;
    uint32_t width = 0;
    uint32_t height = 0;
    bool cfr = true;
};

// Immutable encoder initialization parameters, captured once when the encoder is
// configured and carried unchanged on every snapshot thereafter. Plain data only —
// no NVENC types leak to the app layer. `valid` is
// false until the encoder has been configured (e.g. a failure before configure).
struct EncoderInitInfo {
    bool valid = false;
    VideoCodec codec = VideoCodec::Av1;
    // Backend-owned, process-lifetime tokens; no cross-backend quality equivalence.
    std::string_view backend_id;
    std::string_view backend_preset;
    RateControlMode rc_mode = RateControlMode::ConstantQuality;
    uint32_t target_bitrate_kbps = 0; // averageBitRate (0 for pure CQ)
    uint32_t max_bitrate_kbps = 0;    // maxBitRate
    uint32_t cq = 0;                  // constant-quality target (CQ mode)
    uint32_t gop_length = 0;          // frames between IDRs
    uint32_t bframes = 0;             // maximum consecutive B-frames
    uint32_t lookahead_frames = 0;    // resolved rate-control lookahead depth
    bool temporal_aq = false;
    bool spatial_aq = false;
    std::string_view backend_b_ref_mode;
    std::string_view backend_multipass;
    uint32_t input_slots = 0;
    uint32_t output_depth = 0;
    BitDepth bit_depth = BitDepth::Bit8;
    ChromaSubsampling chroma = ChromaSubsampling::Cs420;
    bool color_full_range = false;
    HdrMode hdr_mode = HdrMode::Off;
};

// Whole-tick video-thread frame time: composite + tonemap + VP-Blt + encode +
// mux-queue wait, measured per emitted frame from the start of the tick body to
// after the packet is routed. This is the metric checked against the frame budget
// (16.67 ms @ 60 fps). Engine-internal in this stage (tests + periodic perf log
// record); not surfaced on any diagnostics card yet. Percentiles are rolling-window
// (≈2 s); Unavailable until the first emitted frame this session.
struct VideoTimingDiagnostics {
    double tick_p50_ms = 0.0;
    double tick_p99_ms = 0.0;
    double tick_peak_ms = 0.0;
    double budget_ms = 0.0; // 1000 / target_fps
    MetricAvailability availability = MetricAvailability::Unavailable;
};

struct AudioDiagnostics {
    bool active = false;
    uint64_t packets_encoded = 0;
    uint64_t bytes_encoded = 0;
    uint32_t queue_depth = 0; // WASAPI pending-frame proxy
    uint32_t queue_peak = 0;
    uint64_t discontinuities = 0; // outages the device reported and the timeline lost frames to
    // Audio time lost to those outages, and the longest single one. The count
    // alone cannot say whether a listener notices: many sub-millisecond gaps and
    // one half-second dropout are the same number. Silence of exactly this
    // length was written in their place, so the track stays aligned with video.
    uint64_t discontinuity_frames_total = 0;
    uint32_t discontinuity_frames_longest = 0;
    MetricAvailability discontinuity_availability = MetricAvailability::Available;
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    AudioCodec codec = AudioCodec::Opus;
    uint32_t track_count = 0;
    // Device hot-swap health. degraded_sources = capture sources
    // across all audio tracks whose endpoint is currently lost and contributing
    // honest silence (the recording keeps running; the source reactivates when
    // the device returns). source_degraded == degraded_sources > 0. A calm,
    // measured live notice — never a blocker.
    uint32_t degraded_sources = 0;
    uint32_t degraded_source_kinds = 0;
    bool source_degraded = false;
    // A degraded source whose endpoint is still present but refused with an
    // in-use error on reactivation: another application holds it in exclusive
    // mode. Reconnecting the device does nothing for this one.
    bool degraded_endpoint_in_use = false;
    // Latched post-flight fact: at least one audio capture source was lost
    // mid-recording and degraded to honest silence at some point this session,
    // even if every source is healthy again by the final snapshot. Passed through
    // from SessionStats; there is no per-event history behind it.
    bool source_degraded_occurred = false;
    // Resampler tail flushed at stop, per track (index = audio track id, bounded
    // by CodecPrivateData::kMaxAudioTracks). Passed through from SessionStats and
    // therefore only populated on the terminal snapshot, after the audio workers
    // have drained. undrained > 0 means captured audio was dropped. The counters
    // are meaningful only where resampler_drain_recorded is true — a track that
    // never reached its drain (failed session, join timeout, no resample context)
    // leaves them at 0, which is not a measurement.
    std::array<bool, exosnap::engine::kMaxAudioTracks> resampler_drain_recorded{};
    std::array<uint64_t, exosnap::engine::kMaxAudioTracks> resampler_drained_frames{};
    std::array<uint64_t, exosnap::engine::kMaxAudioTracks> resampler_undrained_frames{};
};

struct QueueDiagnostics {
    TimingDistribution producer_wait;
    uint32_t current_depth = 0;
    // For the mux queue, both peaks are exact per-recording high-water marks
    // kept by the queue itself, not maxima of the sampled values.
    uint32_t peak_depth = 0;
    uint32_t capacity = 0; // packet admission threshold when bounded
    bool bounded = false;
    std::optional<uint64_t> retained_bytes;
    std::optional<uint64_t> peak_retained_bytes;
    std::optional<uint64_t> byte_capacity;
    uint64_t dropped_items = 0;
    MetricAvailability availability = MetricAvailability::Available;
};

struct MuxDiagnostics {
    uint64_t packets_processed = 0;
    uint64_t bytes_written = 0; // at the filesystem write boundary (cluster render)
    double throughput_mib_s = 0.0;
    double latest_write_ms = 0.0; // write-call latency (buffered stdio), not physical media
    double average_write_ms = 0.0;
    double peak_write_ms = 0.0;
    uint32_t current_segment_index = 0; // 0-based
    uint32_t segment_count = 0;
    uint64_t finalizations = 0;
    double latest_finalize_ms = 0.0;
    uint64_t split_transitions = 0;
    uint64_t failures = 0;
    // Streaming Matroska reorder window (bounded). Segment-local.
    uint32_t reorder_packets = 0;
    uint32_t reorder_packets_peak = 0;
    uint64_t reorder_bytes = 0;
    uint64_t reorder_bytes_peak = 0;
    MetricAvailability availability = MetricAvailability::Available; // Unavailable for MP4

    // Mux drain-loop CPU processing duration (Muxer card). steady_clock bracket around
    // the per-iteration queue drain; Unavailable until the first batch is processed.
    double process_latest_ms = 0.0;
    double process_average_ms = 0.0;
    double process_peak_ms = 0.0;
    MetricAvailability process_availability = MetricAvailability::Unavailable;
};

struct DiskDiagnostics {
    uint64_t finalized_io_segments = 0;
    double crt_write_total_ms = 0.0;
    double crt_flush_total_ms = 0.0;
    double durability_flush_total_ms = 0.0;
    uint64_t durability_flush_failures = 0;
    uint64_t bytes_written = 0;
    double throughput_mib_s = 0.0;
    double latest_write_ms = 0.0; // write-call latency, NOT physical disk latency
    double average_write_ms = 0.0;
    double peak_write_ms = 0.0;
    std::string output_target;   // drive / root only (privacy-safe)
    uint64_t write_failures = 0; // segments with a failed output write, seek, CRT flush or close
    MetricAvailability latency_availability = MetricAvailability::Unavailable;
};

struct SplitDiagnostics {
    bool split_supported = false; // container can split (Matroska/WebM yes, MP4 no)
    uint32_t current_segment = 0; // 1-based for display (0 == none yet)
    uint32_t completed_segments = 0;
    bool split_pending = false;
    DiagnosticsSplitTrigger last_trigger = DiagnosticsSplitTrigger::None;
    double last_finalize_ms = 0.0;
    uint64_t split_failures = 0;
    double seconds_until_auto_split = -1.0; // <0 == not scheduled / unavailable
    MetricAvailability availability = MetricAvailability::Available;
};

// Canonical immutable diagnostics snapshot.
// How one acquire ended. The distinction matters because only ONE of these is a
// dropped frame.
//
// A keyed mutex does not follow the Win32 mutex rule that WAIT_ABANDONED hands
// the caller ownership to release: for IDXGIKeyedMutex::AcquireSync it means the
// shared surface and the mutex are no longer in a consistent state, and both are
// to be released and recreated. Treating it as another contention drop leaves a
// transport that can never recover, and releasing on it would be worse still.
enum class PreviewAcquireOutcome {
    Acquired,  // S_OK
    Contended, // WAIT_TIMEOUT: the other side holds it, drop this frame
    Abandoned, // WAIT_ABANDONED: this transport generation is poisoned
    Failed,    // any other HRESULT
};

// The WYSIWYG preview tap, counted at every branch it can leave through.
//
// The tap is observation-only and non-blocking by contract: a preview frame is
// dropped rather than allowed to stall the encode. That makes a permanently
// dead preview indistinguishable from a healthy one from the encoder's side —
// capture, composition, encode and mux stay perfect either way. These counters
// exist so "the preview showed nothing" resolves to ONE branch instead of five
// equally consistent stories.
//
// Read them as a funnel: each number is a subset of the one above it.
struct PreviewTapDiagnostics {
    // Ticks that reached the tap with a composited frame to offer. Zero means the
    // tap never ran at all — no consumer registered, the tap disabled for this
    // session, or the session never produced a frame the tap could see.
    uint64_t frames_seen = 0;
    // Ticks the publish gate let through (the tap throttles to ~30 Hz, so this is
    // legitimately far below frames_seen).
    uint64_t gate_passes = 0;
    // True once the shared texture exists and its handle has been handed to the
    // consumer. A permanent false with frames_seen > 0 is a creation failure.
    bool shared_texture_ready = false;
    // Publish attempts, and how they ended.
    // attempts == successes + contended + abandoned + failed.
    //
    // `contended` is the expected, harmless outcome of a 0 ms acquire and costs
    // one frame. `abandoned` is not: the keyed mutex reports the shared surface
    // as inconsistent, and this transport generation cannot recover on its own.
    // `release_failures` counts copies that were made and then failed to hand the
    // key over, which strands the mutex on the producer key.
    uint64_t publish_attempts = 0;
    uint64_t publish_successes = 0;
    uint64_t publish_mutex_misses = 0; // WAIT_TIMEOUT
    uint64_t publish_abandoned = 0;
    uint64_t publish_failures = 0;
    uint64_t publish_release_failures = 0;
    // Publish edges actually emitted to the consumer. Below publish_successes
    // means the notification path, not the GPU transport, is what broke.
    uint64_t published_edges = 0;
};

struct AudioClockReading {
    double raw_ms = 0;
    double residual_ms = 0;
    double ppm = 0;
    bool at_limit = false;
};

struct TrackClockEvidence {
    MetricAvailability availability = MetricAvailability::Unavailable;
    std::optional<AudioClockReading> last_valid;
    bool ever_at_limit = false;
};

struct RecordingDiagnosticsSnapshot {
    [[nodiscard]] uint64_t real_frame_loss() const noexcept {
        return capture.frames_dropped_problem() + video_encoder.undrained_frames;
    }
    PacingDiagnostics pacing;
    // Capture, processing and encoder adapters are different role facts even
    // when they are the same physical GPU (the only executable path in this
    // build): telemetry must be attributable to the role it describes, not to a
    // shared field. Consumers dedupe by LUID before polling.
    int64_t capture_adapter_luid = 0;
    uint32_t capture_adapter_vendor_id = 0;
    int64_t processing_adapter_luid = 0;
    uint32_t processing_adapter_vendor_id = 0;
    int64_t encoder_adapter_luid = 0;
    uint32_t encoder_adapter_vendor_id = 0;
    uint64_t session_generation = 0;
    DiagnosticsLifecycle lifecycle = DiagnosticsLifecycle::Idle;
    double elapsed_seconds = 0.0;
    bool valid = false; // false == idle / no data; UI shows neutral, never fake zeros

    CaptureDiagnostics capture;
    CompositorDiagnostics compositor;
    EncoderDiagnostics video_encoder;
    VideoTimingDiagnostics video_timing;
    AudioDiagnostics audio;
    QueueDiagnostics video_queue; // shared encoded audio/video mux queue
    QueueDiagnostics audio_queue; // audio premux (bounded)
    MuxDiagnostics mux;
    DiskDiagnostics disk;
    SplitDiagnostics split;
    PreviewTapDiagnostics preview_tap;

    // Host totals are sampled at the existing diagnostics cadence, or at final
    // freeze. Provider rows are copied separately on the app control thread.
    std::optional<VisualRuntimeCounters> visual_runtime;
    std::optional<VisualSamplerCounters> visual_sampler;
    std::optional<std::vector<VisualSourceDiagnostics>> visual_sources;

    // Retained-frame reuse counters (spec section 13)
    uint64_t screen_generation_changes = 0;
    uint64_t webcam_generation_changes = 0;
    uint64_t cursor_only_capture_events_ignored = 0;
    uint64_t phase_ring_cursor_only_events_ignored = 0;
    uint64_t full_compositions = 0;
    uint64_t reused_yuv_frames = 0;
    uint64_t yuv_slot_copies = 0;
    uint64_t yuv_slot_copies_skipped = 0;

    // A/V synchronization drift as it actually lands in the file — the RESIDUAL
    // after clock slaving. The audio device clock (WASAPI device-position/QPC
    // pairs) is measured against the QPC timeline video frames are paced on
    // (raw drift, av_drift_raw_ms); clock slaving then pulls the audio output
    // timeline back onto that axis, and this field is what remains (raw drift
    // minus the applied compensation). Positive = audio leads video. Unavailable
    // until a device-backed audio track has reported timing; a multi-source
    // merge mixes several device clocks and does not report. Deliberately NOT the
    // difference of the two pipelines' most recent output PTS — that only sees
    // encoder/queue latency. Division of labour: av_drift_ms / av_drift_raw_ms
    // describe clock timing. duration_skew_ms below compares mux progress.
    double av_drift_ms = 0.0;
    MetricAvailability av_drift_availability = MetricAvailability::Unavailable;

    // Raw measured device-clock-vs-QPC drift of the same track av_drift_ms is
    // taken from (before clock-slaving compensation). Equals av_drift_ms when
    // slaving has not engaged; diverges from it as the controller corrects.
    double av_drift_raw_ms = 0.0;

    // Current clock-slaving compensation rate of that same track, in ppm. 0.0 =
    // not compensating (below the engage threshold, or between quantized steps).
    double clock_slaving_ppm = 0.0;
    // Indexed by recording track, not endpoint. A mixed track has no single clock.
    std::array<TrackClockEvidence, kMaxAudioTracks> track_clocks{};
    // Any currently valid track at its limit, independent of the largest residual.
    bool clock_slaving_saturated = false;

    // True while any audio track's clock slaving has engaged (is actively pulling
    // its output timeline onto the QPC axis). Informational, not an alarm.
    bool clock_slaving_active = false;

    // Peak |av_drift_ms| observed this session (running maximum of the residual
    // magnitude). Accumulated in the engine aggregator so the live UI and the
    // on-disk session report read one authoritative value rather than each
    // maintaining its own. Unavailable until av_drift has been measured at least
    // once.
    double peak_av_drift_ms = 0.0;
    MetricAvailability peak_av_drift_availability = MetricAvailability::Unavailable;

    // Encoder initialization parameters, captured once at configure time.
    EncoderInitInfo encoder_init;

    // Worst difference in mux progress between the video timeline and an aligned
    // audio track (ms). Video progress includes committed static VFR holds.
    // Unavailable until both video and at least one audio track have progressed.
    double duration_skew_ms = 0.0;
    MetricAvailability duration_skew_availability = MetricAvailability::Unavailable;

    // Estimated seconds until the output drive fills at current sustained throughput.
    // Negative means unavailable (throughput unknown or free space not provided).
    double disk_fill_eta_seconds = -1.0;

    PipelineBottleneck bottleneck = PipelineBottleneck::None;
    std::string bottleneck_reason;
    PipelineHealth health = PipelineHealth::Idle;
};

// Delivered approximately every 200 ms (5 Hz) while diagnostics are active, from an
// internal worker thread. Implementations must be thread-safe. Must be set before Record().
using DiagnosticsCallback = std::function<void(const RecordingDiagnosticsSnapshot&)>;

// Monotonic session-generation guard. A stale recording's late snapshot (lower
// generation) can never update a newer recording's view. Used by the app sink on the
// UI thread; the generation is stamped per Record() by the engine.
class DiagnosticsSessionGuard {
  public:
    [[nodiscard]] bool Accept(const RecordingDiagnosticsSnapshot& snapshot) noexcept {
        if (snapshot.session_generation < max_generation_) {
            return false;
        }
        max_generation_ = snapshot.session_generation;
        return true;
    }

    [[nodiscard]] uint64_t max_generation() const noexcept {
        return max_generation_;
    }

    void Reset() noexcept {
        max_generation_ = 0;
    }

  private:
    uint64_t max_generation_ = 0;
};

// --- Stable, locale-independent names for logging and tests (UI-free) ---------

[[nodiscard]] constexpr const char* ToString(PipelineBottleneck b) noexcept {
    switch (b) {
    case PipelineBottleneck::None:
        return "None";
    case PipelineBottleneck::Capture:
        return "Capture";
    case PipelineBottleneck::Compositor:
        return "Compositor";
    case PipelineBottleneck::VideoEncoder:
        return "VideoEncoder";
    case PipelineBottleneck::Audio:
        return "Audio";
    case PipelineBottleneck::Muxer:
        return "Muxer";
    case PipelineBottleneck::Disk:
        return "Disk";
    case PipelineBottleneck::Gpu:
        return "Gpu";
    case PipelineBottleneck::Unknown:
        return "Unknown";
    }
    return "Unknown";
}

[[nodiscard]] constexpr const char* ToString(PipelineHealth h) noexcept {
    switch (h) {
    case PipelineHealth::Idle:
        return "Idle";
    case PipelineHealth::Good:
        return "Good";
    case PipelineHealth::Warning:
        return "Warning";
    case PipelineHealth::Critical:
        return "Critical";
    case PipelineHealth::Unavailable:
        return "Unavailable";
    }
    return "Unavailable";
}

} // namespace exosnap::engine
