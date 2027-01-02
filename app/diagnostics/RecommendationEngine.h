#pragma once

#include "DiagnosticResult.h"
#include "DpcLatencyProvider.h"
#include "FilesystemProvider.h"
#include "GpuTelemetryProvider.h"
#include "PresentProvider.h"
#include "VideoMemoryProvider.h"
#include "WindowTargetFacts.h"

#include <capability/capability_set.h>
#include <capability/user_config.h>
#include <exosnap/engine/pipeline_diagnostics.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace exosnap::diagnostics {

[[nodiscard]] bool CanSwitchCodec(const capability::CapabilitySet& caps, const capability::UserRecorderConfig& config,
                                  capability::VideoCodec video, capability::AudioCodec audio);

class RecommendationEngine {
  public:
    // output_drive_free_bytes: nullopt when the volume could not be queried, in
    // which case the disk checks stay silent rather than guessing. A queried 0
    // is a full disk and raises the blocker.
    RecommendationEngine(const capability::CapabilitySet& caps, const capability::UserRecorderConfig& config,
                         std::optional<uint64_t> output_drive_free_bytes = std::nullopt,
                         bool is_profile_supported = true, std::string output_filesystem_name = {},
                         const exosnap::engine::RecordingDiagnosticsSnapshot* live_snapshot = nullptr,
                         const PresentSample* present = nullptr);

    DiagnosticChecklist Generate() const;
    [[nodiscard]] static DiagnosticResult OutputLoss(uint64_t lost_frames);

    // Tier-4 environment facts (elevation baseline, live audio format). Kept on a
    // separate producer so facts never mix into the recommendation checklist or the
    // verdict count — they flow through the DiagnosticResult model but render only
    // in the Expert Environment panel.
    std::vector<DiagnosticResult> GenerateEnvironmentFacts() const;

    void SetEncoderKnown(bool known) {
        encoder_known_ = known;
    }

    void SetRecordingAudio(bool enabled) {
        record_audio_ = enabled;
    }

    void SetDpcLatency(DpcLatencyReading reading) {
        dpc_ = std::move(reading);
    }

    // Output-folder writability is probed by the caller (DiagnosticsPage runs the actual
    // I/O probe) so the engine stays pure; it just emits the blocker when this is false.
    void SetOutputPathWritable(bool writable) {
        output_path_writable_ = writable;
    }

    // Real process-elevation status, queried by the caller from IElevationProvider (the
    // same source PresentMonProvider::GateOpen() gates on). Feeds the Tier-4 "Elevation"
    // environment fact so it reports the measured "Elevated" vs "Standard" state instead
    // of a hard-coded string. Default false (Standard) mirrors SetOutputPathWritable — the
    // engine stays pure and reports the truthful baseline until the caller supplies the fact.
    void SetElevated(bool elevated) {
        elevated_ = elevated;
    }

    // Whether the selected capture target's display currently has Windows HDR ON
    // (resolved by the caller from the selected target's HMONITOR ->
    // DisplayHdrFacts via capability::FindDisplayByName). Feeds the H.264 + HDR10
    // pre-flight blocker: on an SDR desktop the HDR10-native path never engages,
    // so the blocker stays silent. Default false (SDR) mirrors the SetOutputPathWritable
    // pattern — the engine stays pure and only emits when the caller supplies the fact.
    // The adapter that drives the captured display, against the encoder the
    // product needs. A display on another adapter is a reason to look, not a
    // proof of anything: hybrid-GPU machines are the common case, and plenty of
    // them record fine. Only a measurement can say a setup cannot.
    struct CaptureTargetAdapterFacts {
        bool known = false;
        uint32_t vendor_id = 0; // PCI vendor of the adapter owning the display
        std::string adapter_name;
        bool nvidia_adapter_present = false;
        // Identity of the adapter that owns the display, and of the NVIDIA adapter
        // an encode would run on. Reachability evidence is bound to this pair, so
        // a display change or a GPU swap stops it from applying.
        uint64_t capture_adapter_luid = 0;
        uint64_t encoder_adapter_luid = 0;

        // What is actually known about encoding THIS capture on THIS adapter.
        // Unknown is the honest default: the adapter facts above come from a DXGI
        // enumeration, which cannot answer it. Nothing may be blocked on Unknown.
        enum class EncoderReachability {
            Unknown,   // Not measured. A warning at most.
            Reachable, // An encode on this capture's adapter has succeeded.
            Failed,    // An encode on this capture's adapter has been tried and failed.
        };
        EncoderReachability encoder_reachability = EncoderReachability::Unknown;
        // What was tried and what it said, for the card's evidence line. Empty
        // unless encoder_reachability is Failed.
        std::string encoder_failure_detail;
    };

    // Evidence that an encode on a specific pair of adapters could or could not
    // be reached, latched from a real recording attempt.
    //
    // Bound to the adapter pair, not to the machine: a measurement about the
    // display on the integrated GPU says nothing about the one on the discrete
    // card, and a verdict that outlived a display change would be shown for a
    // setup it was never about. Both LUIDs are compared, so a GPU swap, a
    // hot-plug onto another adapter or a driver reinstall that renumbers them all
    // invalidate it by simply not matching any more.
    //
    // Only a failure the driver classified as being about the DEVICE may be
    // latched as Failed (nvenc_encoder.h: IsEncoderUnreachableStatus). A TDR, a
    // transient device loss and a driver reset all fail an encode and all
    // recover; a blocker latched from one of those would be wrong for the rest of
    // the session and the user could not clear it.
    struct EncoderReachabilityEvidence {
        bool known = false;
        // LUID of the adapter that owns the captured display, and of the adapter
        // the encoder was opened on. Compared as opaque values.
        uint64_t capture_adapter_luid = 0;
        uint64_t encoder_adapter_luid = 0;
        bool reachable = false;
        std::string failure_detail;
    };

    // Whether `evidence` is about the adapters in `facts`, and therefore may be
    // applied to them at all. Pure so the invalidation rule is testable without a
    // recording: the interesting cases are the ones where it must NOT apply.
    [[nodiscard]] static bool EvidenceAppliesTo(const EncoderReachabilityEvidence& evidence,
                                                uint64_t capture_adapter_luid, uint64_t encoder_adapter_luid) noexcept {
        return evidence.known && capture_adapter_luid != 0 && encoder_adapter_luid != 0 &&
               evidence.capture_adapter_luid == capture_adapter_luid &&
               evidence.encoder_adapter_luid == encoder_adapter_luid;
    }
    void SetGpuEvidence(GpuTelemetryReading gpu, VideoMemoryReading memory) {
        gpu_ = std::move(gpu);
        video_memory_ = std::move(memory);
    }
    void SetCaptureTargetAdapter(CaptureTargetAdapterFacts facts) {
        capture_target_adapter_ = std::move(facts);
        ApplyReachabilityEvidence();
    }

    // Latch what a real recording attempt established. Called with a failure only
    // when the driver classified it as being about the device; the caller owns
    // that classification (nvenc_encoder.h: IsEncoderUnreachableStatus), because
    // only it has the status.
    void SetEncoderReachabilityEvidence(EncoderReachabilityEvidence evidence) {
        reachability_evidence_ = std::move(evidence);
        ApplyReachabilityEvidence();
    }

    // Fold the latched evidence into the facts, or leave them Unknown when it is
    // about other adapters. Re-run whenever either side changes, so a display
    // change clears a verdict that was never about this display.
    void ApplyReachabilityEvidence() {
        capture_target_adapter_.encoder_reachability = CaptureTargetAdapterFacts::EncoderReachability::Unknown;
        capture_target_adapter_.encoder_failure_detail.clear();
        if (!EvidenceAppliesTo(reachability_evidence_, capture_target_adapter_.capture_adapter_luid,
                               capture_target_adapter_.encoder_adapter_luid)) {
            return;
        }
        capture_target_adapter_.encoder_reachability = reachability_evidence_.reachable
                                                           ? CaptureTargetAdapterFacts::EncoderReachability::Reachable
                                                           : CaptureTargetAdapterFacts::EncoderReachability::Failed;
        if (!reachability_evidence_.reachable)
            capture_target_adapter_.encoder_failure_detail = reachability_evidence_.failure_detail;
    }

    void SetOutputDriveKind(DriveKind kind) {
        output_drive_kind_ = kind;
    }

    void SetCaptureTargetHdrActive(bool active) {
        capture_target_hdr_active_ = active;
    }

    // Whether a concretely-saved capture target could not be resolved to any
    // connected display at restore/re-resolve time (e.g. that monitor is
    // unplugged, or identical monitors were cable-swapped). Emits a calm Display
    // notice with a "choose a source" assisted fix. label describes the saved
    // (missing) display. Default false — the engine only emits when the caller
    // supplies the fact (mirrors SetOutputPathWritable).
    void SetSavedDisplayUnresolved(bool unresolved, std::string label = {}) {
        saved_display_unresolved_ = unresolved;
        saved_display_label_ = std::move(label);
    }

    // Honest, elevation-free exclusive-fullscreen facts for the SELECTED window
    // capture target, supplied by the caller from WindowEvidenceProbe (S2a). facts
    // == nullopt when no window target is selected (a monitor target, or nothing),
    // in which case the exclusive-window check stays silent. The engine combines
    // the window shape, the measured hub evidence and its own present sample into
    // the severity ladder (Suspected -> Notice, ProvenBlack -> Blocker). Default
    // silent, mirroring the other caller-supplied facts.
    void SetCaptureWindowEvidence(std::optional<WindowTargetFacts> facts, const WindowHubEvidence& hub) {
        capture_window_facts_ = std::move(facts);
        capture_window_hub_ = hub;
    }

    static std::vector<std::string> GetAllRecommendationCodes();

    // True for the Tier-2 checks that measure something WHILE a recording runs,
    // as opposed to the ones that report a property of the configuration or of
    // the machine and would fire identically before Record was pressed.
    //
    // The session ledger admits these and nothing else, so a condition the
    // readiness surface already showed cannot be re-reported as a problem the
    // recording ran into. A new live check registers itself in the list next to
    // this declaration's definition; anything not listed stays out of the ledger.
    [[nodiscard]] static bool IsLiveMeasuredCheck(std::string_view id) noexcept;

  private:
    void checkRefreshRateMismatch(DiagnosticChecklist& checklist) const;
    void checkMp4CrashResilience(DiagnosticChecklist& checklist) const;
    void checkCodecAvailability(DiagnosticChecklist& checklist) const;
    void checkRecommendedCodec(DiagnosticChecklist& checklist) const;
    void checkColorRange(DiagnosticChecklist& checklist) const;
    void checkHdrH264Blocker(DiagnosticChecklist& checklist) const;
    void checkOutputDriveSpace(DiagnosticChecklist& checklist) const;
    void checkOutputFilesystem(DiagnosticChecklist& checklist) const;
    void checkProfileSupport(DiagnosticChecklist& checklist) const;
    void checkAudioContainerCompat(DiagnosticChecklist& checklist) const;
    void checkVideoBitDepthContainerCompat(DiagnosticChecklist& checklist) const;
    void checkExclusiveFullscreen(DiagnosticChecklist& checklist) const;
    void checkExclusiveWindowTarget(DiagnosticChecklist& checklist) const;
    // The combined exclusive-fullscreen verdict for the selected window (None when
    // no window target / no evidence). Shared by checkExclusiveWindowTarget and the
    // dedupe in checkExclusiveFullscreen so one problem raises exactly one card.
    ExclusiveEvidence exclusiveWindowEvidence() const;
    void checkDiscardedPresents(DiagnosticChecklist& checklist) const;
    void checkPresentModeFlips(DiagnosticChecklist& checklist) const;
    void checkDpcLatency(DiagnosticChecklist& checklist) const;
    void checkDiskWriteStall(DiagnosticChecklist& checklist) const;
    void checkUnresolvedSavedDisplay(DiagnosticChecklist& checklist) const;
    void checkAudioSourceDegraded(DiagnosticChecklist& checklist) const;
    void checkFramePacingDuplication(DiagnosticChecklist& checklist) const;
    void checkAudioClockSaturated(DiagnosticChecklist& checklist) const;
    void checkCaptureAdapterMismatch(DiagnosticChecklist& checklist) const;
    void checkOutputDriveKind(DiagnosticChecklist& checklist) const;
    void checkGpuContention(DiagnosticChecklist& checklist) const;

    const capability::CapabilitySet& caps_;
    const capability::UserRecorderConfig& config_;
    std::optional<uint64_t> output_drive_free_bytes_; // nullopt = volume not queryable
    bool is_profile_supported_;
    std::string output_filesystem_name_; // e.g. "FAT32", "NTFS"; empty = not queried
    bool output_path_writable_ = true;   // false => emit the not-writable blocker (set by caller)
    bool elevated_ = false;              // true => process runs elevated (set by caller); Tier-4 fact
    CaptureTargetAdapterFacts capture_target_adapter_;
    EncoderReachabilityEvidence reachability_evidence_;
    DriveKind output_drive_kind_ = DriveKind::Unknown;
    exosnap::engine::PacingDiagnostics live_pacing_;
    GpuTelemetryReading gpu_;
    VideoMemoryReading video_memory_;
    bool live_disk_pressure_ = false;
    bool live_gpu_contention_ = false;
    double live_gpu_exec_p99_ms_ = 0.0;
    double live_target_fps_for_gpu_ = 0.0;
    bool capture_target_hdr_active_ = false; // true => capture target's display has Windows HDR ON (set by caller)
    bool saved_display_unresolved_ = false;  // true => saved capture target could not be matched (set by caller)
    std::string saved_display_label_;        // friendly name / label of the saved (missing) display

    // Selected-window exclusive-fullscreen facts (S2a probe). nullopt => no window
    // target selected: the exclusive-window check stays silent.
    std::optional<WindowTargetFacts> capture_window_facts_;
    WindowHubEvidence capture_window_hub_;

    // Live present-cadence correlation. Extracted from an optional live
    // RecordingDiagnosticsSnapshot; all false/neutral when no live measurement is available
    // (e.g. idle, or WGC capture which has no present timestamp).
    bool live_present_available_ = false;
    bool live_cfr_ = true;
    double live_present_jitter_ms_ = 0.0;
    // Live frame-delivery facts for the pacing check: repeats the CFR pacer had
    // to emit because the source produced nothing new, against what it emitted.
    bool live_capture_available_ = false;
    bool live_capture_starved_ = false;
    uint64_t live_frames_emitted_ = 0;
    uint64_t live_frames_duplicated_ = 0;
    double live_target_fps_ = 0.0;
    bool record_audio_ = true;
    bool encoder_known_ = true;
    bool live_clock_saturated_ = false;
    // A degraded source whose endpoint refused reactivation as in use.
    bool live_audio_endpoint_in_use_ = false;

    // Live disk-write latency. Extracted from the live snapshot's
    // DiskDiagnostics; available only for the streaming Matroska writer (MP4 remux is post-stop).
    bool live_disk_write_available_ = false;
    double live_disk_peak_write_ms_ = 0.0;

    // Live audio device-loss health. Extracted from the live snapshot's
    // AudioDiagnostics: how many capture sources are currently degraded (endpoint
    // lost, contributing honest silence) out of the total. A calm Tier-2 measured
    // problem while recording — NEVER a blocker; the recording keeps running and the
    // source auto-reactivates when the device returns.
    bool live_audio_available_ = false;
    uint32_t live_audio_degraded_sources_ = 0;
    uint32_t live_audio_track_count_ = 0;
    // Live audio format (Tier-4 environment fact): sample rate / channels / codec.
    uint32_t live_audio_sample_rate_ = 0;
    uint32_t live_audio_channels_ = 0;
    bool live_audio_format_available_ = false;

    // Present-mode observation. Available only when the present provider
    // is active (elevation + ETW session open). Empty when not available.
    std::optional<PresentSample> present_;

    // DPC/ISR latency reading. Populated via SetDpcLatency() before Generate().
    // Empty when not yet measured.
    std::optional<DpcLatencyReading> dpc_;

    // rec.007: hard-stop blocker threshold (500 MB).
    // rec.005: soft warning threshold (2 GB).
    // Both are defined in DiskSpaceThresholds.h.
    //
    // rec.008: FAT32 output volume — 4 GiB max file size warning.
};

} // namespace exosnap::diagnostics
