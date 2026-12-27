#include "RecommendationEngine.h"
#include <QCoreApplication>

#include "DiskSpaceThresholds.h"

#include <capability/codec_selection.h>
#include <capability/container_compat_registry.h>
#include <capability/support_level.h>

#include <chrono>
#include <cmath>
#include <string>

namespace exosnap::diagnostics {

namespace {

uint64_t NowTimestamp() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// Every diagnostic declares its own tier here, at the diagnosis site — the tier
// is part of the diagnosis, never inferred downstream by an id allowlist. The
// bucketing + honesty rules (IsAlwaysVisible / BundlesIntoTipChip) read this field.
DiagnosticResult MakeResult(const std::string& id, DiagnosticGroup group, DiagnosticSeverity sev, DiagnosticTier tier,
                            const std::string& title, const std::string& summary, const std::string& detail = "",
                            const std::string& current_value = "", const std::string& recommendation = "") {
    DiagnosticResult r;
    r.id = id;
    r.group = group;
    r.severity = sev;
    r.tier = tier;
    r.title = title;
    r.summary = summary;
    r.detail = detail;
    r.current_value = current_value;
    r.recommendation = recommendation;
    r.timestamp = NowTimestamp();
    return r;
}

} // namespace

RecommendationEngine::RecommendationEngine(const capability::CapabilitySet& caps,
                                           const capability::UserRecorderConfig& config,
                                           std::optional<uint64_t> output_drive_free_bytes, bool is_profile_supported,
                                           std::string output_filesystem_name,
                                           const exosnap::engine::RecordingDiagnosticsSnapshot* live_snapshot,
                                           const PresentSample* present)
    : caps_(caps), config_(config), output_drive_free_bytes_(output_drive_free_bytes),
      is_profile_supported_(is_profile_supported), output_filesystem_name_(std::move(output_filesystem_name)) {
    // Consume the optional live snapshot only when it carries a real present-cadence
    // measurement (DXGI OD path, past warm-up). Everything else stays neutral.
    if (live_snapshot != nullptr && live_snapshot->valid &&
        live_snapshot->capture.present_cadence_availability == exosnap::engine::MetricAvailability::Available) {
        live_present_available_ = true;
        live_cfr_ = live_snapshot->video_encoder.cfr;
        live_present_jitter_ms_ = live_snapshot->capture.source_present_jitter_ms;
    }
    // Consume the optional present-mode sample only when the provider has a real observation.
    if (present != nullptr && present->available &&
        (present->metadata.observed_at == std::chrono::steady_clock::time_point{} ||
         present->metadata.Fresh(std::chrono::steady_clock::now()))) {
        present_ = *present;
    }
    // Consume live disk-write latency only when the writer reports it (streaming Matroska;
    // the MP4 post-stop remux marks it Unavailable rather than a fake zero).
    if (live_snapshot != nullptr && live_snapshot->valid &&
        live_snapshot->disk.latency_availability == exosnap::engine::MetricAvailability::Available) {
        live_disk_write_available_ = true;
        live_disk_peak_write_ms_ = live_snapshot->disk.peak_write_ms;
    }
    // Consume live audio health + format. Available only while an audio
    // track is actually capturing; idle/no-audio recordings leave it neutral.
    if (live_snapshot != nullptr && live_snapshot->valid &&
        live_snapshot->lifecycle == exosnap::engine::DiagnosticsLifecycle::Recording) {
        live_capture_available_ = true;
        live_cfr_ = live_snapshot->video_encoder.cfr;
        live_pacing_ = live_snapshot->pacing;
        live_disk_pressure_ = live_snapshot->bottleneck == exosnap::engine::PipelineBottleneck::Disk;
        live_capture_starved_ = live_snapshot->capture.capture_starved;
        live_frames_emitted_ = live_snapshot->capture.frames_emitted;
        live_frames_duplicated_ = live_snapshot->capture.frames_duplicated;
        live_target_fps_ = live_snapshot->capture.target_fps;
    }
    if (live_snapshot != nullptr && live_snapshot->valid &&
        live_snapshot->bottleneck == exosnap::engine::PipelineBottleneck::Gpu &&
        live_snapshot->compositor.gpu_exec_p99_ms) {
        live_gpu_contention_ = true;
        live_gpu_exec_p99_ms_ = *live_snapshot->compositor.gpu_exec_p99_ms;
        live_target_fps_for_gpu_ = live_snapshot->capture.target_fps;
    }
    if (live_snapshot != nullptr && live_snapshot->valid &&
        live_snapshot->av_drift_availability == exosnap::engine::MetricAvailability::Available) {
        live_clock_saturated_ = live_snapshot->clock_slaving_saturated;
        live_clock_ppm_ = live_snapshot->clock_slaving_ppm;
    }
    if (live_snapshot != nullptr && live_snapshot->valid && live_snapshot->audio.active) {
        live_audio_available_ = true;
        live_audio_degraded_sources_ = live_snapshot->audio.degraded_sources;
        live_audio_endpoint_in_use_ = live_snapshot->audio.degraded_endpoint_in_use;
        live_audio_track_count_ = live_snapshot->audio.track_count;
        if (live_snapshot->audio.sample_rate > 0 && live_snapshot->audio.channels > 0) {
            live_audio_format_available_ = true;
            live_audio_sample_rate_ = live_snapshot->audio.sample_rate;
            live_audio_channels_ = live_snapshot->audio.channels;
        }
    }
}

DiagnosticChecklist RecommendationEngine::Generate() const {
    DiagnosticChecklist checklist;
    if (live_pacing_.recent_frame_loss > 0) {
        auto impact = MakeResult(
            "rec.output.loss", DiagnosticGroup::Performance, DiagnosticSeverity::Notice,
            DiagnosticTier::MeasuredProblem,
            QCoreApplication::translate("Diagnostics", "Recording frames lost").toStdString(),
            QCoreApplication::translate("Diagnostics", "Real output frame loss was measured.").toStdString(),
            QCoreApplication::translate("Diagnostics", "Counts processing failures and skipped output slots; excludes "
                                                       "selection, coalescing and preview drops.")
                .toStdString(),
            std::to_string(live_pacing_.recent_frame_loss) + " frames lost");
        impact.impact = impact.current_value;
        impact.measured_value = static_cast<double>(live_pacing_.recent_frame_loss);
        impact.value_unit = "frames";
        impact.fix_action = FixAction{
            "settings/video/frame-rate", QCoreApplication::translate("Diagnostics", "Review frame rate").toStdString(),
            FixAction::Safety::Assisted, true,
            QCoreApplication::translate("Diagnostics", "Open the output frame-rate control.").toStdString()};
        checklist.has_notice = true;
        checklist.results.push_back(std::move(impact));
    }
    checkRefreshRateMismatch(checklist);
    checkExclusiveWindowTarget(checklist);
    checkExclusiveFullscreen(checklist);
    checkDiscardedPresents(checklist);
    checkPresentModeFlips(checklist);
    checkMp4CrashResilience(checklist);
    checkCodecAvailability(checklist);
    checkRecommendedCodec(checklist);
    checkColorRange(checklist);
    checkHdrH264Blocker(checklist);
    checkOutputDriveSpace(checklist);
    checkOutputFilesystem(checklist);
    checkProfileSupport(checklist);
    checkAudioContainerCompat(checklist);
    checkVideoBitDepthContainerCompat(checklist);
    checkDpcLatency(checklist);
    checkDiskWriteStall(checklist);
    checkUnresolvedSavedDisplay(checklist);
    checkAudioSourceDegraded(checklist);
    checkFramePacingDuplication(checklist);
    checkAudioClockSaturated(checklist);
    checkCaptureAdapterMismatch(checklist);
    checkOutputDriveKind(checklist);
    checkGpuContention(checklist);
    return checklist;
}

void RecommendationEngine::checkRefreshRateMismatch(DiagnosticChecklist& checklist) const {
    if (!live_cfr_)
        return;
    if (live_pacing_.recent_affected_slots == 0) {
        if (live_pacing_.selection_samples > 0 && live_present_jitter_ms_ > 8.0) {
            auto fact = MakeResult(
                "rec.pacing.compensated", DiagnosticGroup::Recommendation, DiagnosticSeverity::Pass,
                DiagnosticTier::Fact,
                QCoreApplication::translate("Diagnostics", "Source timing irregularity").toStdString(),
                QCoreApplication::translate("Diagnostics", "No output slots affected in the measured window.")
                    .toStdString(),
                QCoreApplication::translate("Diagnostics",
                                            "Source variation is retained as evidence, not recording loss.")
                    .toStdString(),
                std::to_string(live_present_jitter_ms_) + " ms source variation");
            fact.compensation =
                QCoreApplication::translate("Diagnostics", "Phase-correct selection remained within one output period.")
                    .toStdString();
            checklist.results.push_back(std::move(fact));
        }
        return;
    }
    const auto count = std::to_string(live_pacing_.recent_affected_slots);
    const bool delayed = live_pacing_.worker_lateness.samples > 0 && live_target_fps_ > 0 &&
                         live_pacing_.worker_lateness.p95_ms > 1000.0 / live_target_fps_;
    auto r = MakeResult(
        "rec.001", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "Frame pacing degraded").toStdString(),
        count + " output slots were affected.",
        QCoreApplication::translate("Diagnostics",
                                    "Fresh frame selection exceeded one output period, or output slots were skipped. "
                                    "Source variation and expected duplicate frames do not count as recording loss.")
            .toStdString(),
        count + " affected output slots",
        QCoreApplication::translate("Diagnostics", "Review frame pacing and recording frame rate.").toStdString());
    r.impact = r.summary;
    if (video_memory_.local && video_memory_.local->current_usage_bytes > video_memory_.local->budget_bytes)
        r.detail += QCoreApplication::translate(
                        "Diagnostics",
                        " Process video-memory usage exceeded its DXGI budget in the polling window; timing does not "
                        "establish causality.")
                        .toStdString();
    if (gpu_.encoder_utilization_percent)
        r.detail += QCoreApplication::translate("Diagnostics", " Device encoder utilization: ").toStdString() +
                    std::to_string(static_cast<int>(*gpu_.encoder_utilization_percent)) +
                    "%; utilization alone is not a bottleneck.";
    r.measured_value = static_cast<double>(live_pacing_.recent_affected_slots);
    r.value_unit = "slots";
    if (delayed)
        r.detail += QCoreApplication::translate("Diagnostics",
                                                " The recording worker also woke more than one output period late. "
                                                "This may include scheduling pressure or preceding recorder work; "
                                                "source jitter alone does not explain it.")
                        .toStdString();
    r.compensation =
        QCoreApplication::translate(
            "Diagnostics", "CFR frame selection remained active. Expected source-rate duplicates are excluded.")
            .toStdString();
    r.fix_action =
        FixAction{"fix.fps.cap", QCoreApplication::translate("Diagnostics", "Review frame pacing").toStdString(),
                  FixAction::Safety::Assisted, true,
                  QCoreApplication::translate("Diagnostics", "Opens the existing frame pacing control.").toStdString()};
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
    if (config_.frame_pacing == exosnap::engine::FramePacingMode::Newest) {
        auto hint = MakeResult(
            "rec.pacing.smooth", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice,
            DiagnosticTier::Optimisation,
            QCoreApplication::translate("Diagnostics", "Phase-correct pacing available").toStdString(),
            QCoreApplication::translate("Diagnostics", "Nearest-frame selection may reduce source timing error.")
                .toStdString());
        hint.fix_action =
            FixAction{"fix.frame_pacing.smooth",
                      QCoreApplication::translate("Diagnostics", "Use phase-correct pacing").toStdString(),
                      FixAction::Safety::Auto, true,
                      QCoreApplication::translate("Diagnostics", "Sets frame pacing to Phase-correct.").toStdString()};
        checklist.results.push_back(std::move(hint));
    }
}

void RecommendationEngine::checkMp4CrashResilience(DiagnosticChecklist& checklist) const {
    if (config_.container == capability::Container::Mp4) {
        DiagnosticResult r = MakeResult(
            "rec.002", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::Optimisation,
            "MP4 is less crash-resilient than MKV",
            "MP4 recordings may become unreadable if the app or system crashes during recording.",
            QCoreApplication::translate(
                "Diagnostics",
                "MP4 containers require finalization to write the moov atom. If recording is interrupted, "
                "the file may be unrecoverable.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Container: MP4").toStdString(),
            QCoreApplication::translate("Diagnostics", "Consider switching to MKV for long or critical recordings.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.container.mkv";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch to MKV").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics",
                "Opens Output settings to change the recording container to MKV for better crash resilience.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_notice = true;
        checklist.results.push_back(std::move(r));
    }
}

void RecommendationEngine::checkCodecAvailability(DiagnosticChecklist& checklist) const {
    const auto& v_ann = caps_.QueryVideoCodec(config_.video_codec);
    if (!capability::IsSelectable(v_ann.level)) {
        std::string fallback = "H.264 (NVENC)";
        DiagnosticResult r = MakeResult(
            "rec.003", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "Selected video codec is unavailable").toStdString(),
            QCoreApplication::translate("Diagnostics", "The selected video codec is not available on this system.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Codec: ").toStdString() +
                std::string(capability::ToString(config_.video_codec)) +
                QCoreApplication::translate("Diagnostics", ". Reason: ").toStdString() + v_ann.reason,
            "Unavailable",
            QCoreApplication::translate("Diagnostics", "Switch to ").toStdString() + fallback + " which is available.");
        FixAction fa;
        fa.id = "fix.codec.video.default";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch to H.264 (NVENC)").toStdString();
        fa.safety = FixAction::Safety::Auto;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate("Diagnostics",
                                        "Switches the video codec to H.264 (NVENC), which is available on this system.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
    }

    const auto& a_ann = caps_.QueryAudioCodec(config_.audio_codec);
    if (!capability::IsSelectable(a_ann.level)) {
        std::string fallback = "AAC";
        DiagnosticResult r = MakeResult(
            "rec.004", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "Selected audio codec is unavailable").toStdString(),
            QCoreApplication::translate("Diagnostics", "The selected audio codec is not available on this system.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Codec: ").toStdString() +
                std::string(capability::ToString(config_.audio_codec)) +
                QCoreApplication::translate("Diagnostics", ". Reason: ").toStdString() + a_ann.reason,
            "Unavailable",
            QCoreApplication::translate("Diagnostics", "Switch to ").toStdString() + fallback + " which is available.");
        FixAction fa;
        fa.id = "fix.codec.audio.default";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch to AAC").toStdString();
        fa.safety = FixAction::Safety::Auto;
        fa.reversible = true;
        fa.changes_summary = QCoreApplication::translate(
                                 "Diagnostics", "Switches the audio codec to AAC, which is available on this system.")
                                 .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
    }
}

void RecommendationEngine::checkRecommendedCodec(DiagnosticChecklist& checklist) const {
    // Capability-truthful "use the best codec your GPU supports" recommendation.
    // Shares the ONE resolver (BestAvailableVideoCodec) with the MainWindow FixAction
    // handler so the recommended codec can never drift from the applied one.
    const std::optional<capability::VideoCodec> best = capability::BestAvailableVideoCodec(caps_, config_.container);
    if (!best.has_value()) {
        return; // nothing GPU-supported + container-valid — the availability checks own this case
    }

    // Quality/efficiency rank (best first). Only recommend a STRICTLY better codec, so the
    // default (AV1 on a modern GPU) stays silent.
    const auto rank = [](capability::VideoCodec v) -> int {
        switch (v) {
        case capability::VideoCodec::Av1:
            return 0;
        case capability::VideoCodec::Hevc:
            return 1;
        case capability::VideoCodec::H264:
            return 2;
        }
        return 99;
    };
    if (*best == config_.video_codec || rank(*best) >= rank(config_.video_codec)) {
        return;
    }

    const std::string best_label(capability::VisibleVideoCodecLabel(*best));
    const std::string current_label(capability::VisibleVideoCodecLabel(config_.video_codec));

    DiagnosticResult r = MakeResult(
        "rec.profile.codec", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::Optimisation,
        "A better GPU-supported codec is available",
        QCoreApplication::translate("Diagnostics", "Your GPU supports ").toStdString() + best_label +
            ", which encodes with better quality and efficiency than " + current_label + " at the same bitrate.",
        QCoreApplication::translate("Diagnostics", "This GPU can hardware-encode ").toStdString() + best_label +
            " for the current container, but the profile is set to " + current_label + ". " + best_label +
            " produces smaller files at equal quality.",
        QCoreApplication::translate("Diagnostics", "Video codec: ").toStdString() + current_label,
        QCoreApplication::translate("Diagnostics", "Switch the video codec to ").toStdString() + best_label + ".");
    FixAction fa;
    fa.id = "fix.profile.codec.best";
    fa.label = QCoreApplication::translate("Diagnostics", "Switch to ").toStdString() + best_label;
    fa.safety = FixAction::Safety::Auto; // config-only, reversible
    fa.reversible = true;
    fa.changes_summary =
        QCoreApplication::translate("Diagnostics", "Video codec: ").toStdString() + current_label + " -> " + best_label;
    r.fix_action = fa;
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkColorRange(DiagnosticChecklist& checklist) const {
    // rec.color.range: Full (0-255) colour range is a technically valid, expert-only choice,
    // but widely-used players (e.g. VLC) ignore the range flag and always expand the picture
    // as Limited (16-235), so Full-range recordings can appear crushed/too dark there. Limited
    // is the industry-standard, compatible-everywhere choice (matching OBS et al.) and is the
    // recommended pick unless the whole downstream playback/edit chain is known to honour Full.
    if (config_.color_range != capability::ColorRange::Full) {
        return;
    }
    DiagnosticResult r = MakeResult(
        "rec.color.range", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::Optimisation,
        QCoreApplication::translate("Diagnostics", "Full color range is set").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "Common players such as VLC display full-range video too dark. Limited is the compatible choice.")
            .toStdString(),
        QCoreApplication::translate(
            "Diagnostics", "The recording is configured with Full (0-255) colour range. Several widely-used players, "
                           "including VLC, ignore the range flag and always expand playback as Limited (16-235), so "
                           "Full-range recordings can look crushed or too dark in those players. Limited range decodes "
                           "correctly everywhere, including players that do read the range flag.")
            .toStdString(),
        QCoreApplication::translate("Diagnostics", "Colour range: Full").toStdString(),
        QCoreApplication::translate(
            "Diagnostics", "Switch to Limited colour range for compatibility with players that ignore the range flag.")
            .toStdString());
    FixAction fa;
    fa.id = "fix.color.range";
    fa.label = QCoreApplication::translate("Diagnostics", "Switch to Limited").toStdString();
    fa.safety = FixAction::Safety::Auto; // config-only, reversible
    fa.reversible = true;
    fa.changes_summary = QCoreApplication::translate("Diagnostics", "Colour range: Full -> Limited").toStdString();
    r.fix_action = fa;
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkHdrH264Blocker(DiagnosticChecklist& checklist) const {
    // rec.hdr.h264: HDR10-native recording requires a 10-bit codec. H.264 has no
    // 10-bit/HDR10 path, so pairing it with HdrMode::Hdr10 would produce a broken
    // or silently-downgraded HDR output. This is a real, hard conflict — a blocker.
    //
    // Three gates, ALL required (calm-diagnostics line — only a real problem fires):
    //   1. HdrMode::Hdr10 selected (H.264 + TonemapSdr is explicitly NOT a conflict:
    //      that path outputs SDR 8-bit, which H.264 handles fine).
    //   2. The chosen codec is not HDR10-native — gated on the explicit capability
    //      annotation (caps_.QueryHdr10Native), never a codec-name compare.
    //   3. The capture target's display is HDR-active. HDR10 auto-detects: on an SDR
    //      desktop the native path never engages, so there is no real conflict. The
    //      caller supplies this via SetCaptureTargetHdrActive (default false).
    if (config_.hdr_mode != exosnap::engine::HdrMode::Hdr10) {
        return;
    }
    if (capability::IsSelectable(caps_.QueryHdr10Native(config_.video_codec).level)) {
        return; // codec can carry HDR10 (HEVC/AV1) — no conflict
    }
    if (!capture_target_hdr_active_) {
        return; // SDR desktop — HDR10-native path does not engage
    }

    // Prefer AV1 (best quality/efficiency); fall back to HEVC when AV1 is not a real
    // fix here. Both are hdr10_native-capable per the QueryHdr10Native gate above, so
    // either resolves the HDR conflict — but AV1 only qualifies when it is BOTH
    //   (a) GPU-selectable — otherwise applying it just lands the user in the
    //       codec-unavailable blocker (rec.003), and
    //   (b) a working combo in the current container — Recommended/Allowed, the same
    //       criterion ContainerCompatRegistry::ReconcileCodecs enforces. Without this,
    //       MP4 (where AV1+AAC is Experimental) confirms "H.264 -> AV1" and the
    //       MainWindow handler's ReconcileContainerCodecs silently reverts it to
    //       H.264 — the fix self-reverts and the blocker re-fires.
    const capability::ContainerCompatLevel av1_combo =
        capability::ContainerCompatRegistry::Query(config_.container, capability::VideoCodec::Av1, config_.audio_codec)
            .level;
    const bool av1_is_working_combo = av1_combo == capability::ContainerCompatLevel::Recommended ||
                                      av1_combo == capability::ContainerCompatLevel::Allowed;
    const capability::VideoCodec proposed_codec =
        capability::IsSelectable(caps_.QueryVideoCodec(capability::VideoCodec::Av1)) && av1_is_working_combo
            ? capability::VideoCodec::Av1
            : capability::VideoCodec::Hevc;
    const std::string current_label(capability::VisibleVideoCodecLabel(config_.video_codec));
    const std::string proposed_label(capability::VisibleVideoCodecLabel(proposed_codec));
    const std::string fix_id =
        proposed_codec == capability::VideoCodec::Av1 ? "fix.hdr.codec.av1" : "fix.hdr.codec.hevc";
    DiagnosticResult r = MakeResult(
        "rec.hdr.h264", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
        current_label + " cannot record HDR10",
        current_label +
            QCoreApplication::translate("Diagnostics", " has no 10-bit/HDR10 path. Switch to ").toStdString() +
            proposed_label + " to record the HDR signal.",
        "HDR10 recording is enabled and the capture target's display is in HDR, but " + current_label +
            " is an 8-bit-only codec with no HDR10 (10-bit/P010, PQ/BT.2020) path. AV1 and HEVC can "
            "carry the native HDR10 signal.",
        QCoreApplication::translate("Diagnostics", "Video codec: ").toStdString() + current_label +
            ", HDR: HDR10 (native)",
        QCoreApplication::translate("Diagnostics", "Switch the video codec to ").toStdString() + proposed_label + ".");
    FixAction fa;
    fa.id = fix_id;
    fa.label = QCoreApplication::translate("Diagnostics", "Switch to ").toStdString() + proposed_label;
    fa.safety = FixAction::Safety::Auto; // config-only, reversible
    fa.reversible = true;
    fa.changes_summary = QCoreApplication::translate("Diagnostics", "Video codec: ").toStdString() + current_label +
                         " -> " + proposed_label;
    r.fix_action = fa;
    checklist.has_blocker = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkOutputDriveSpace(DiagnosticChecklist& checklist) const {
    if (!output_path_writable_) {
        // Output folder cannot be written to — a hard blocker (the muxer can't produce a
        // file). Surfaced here as a COUNTED blocker so the Diagnostics header reflects it
        // (red container + Blockers count). Previously this only showed on the pipeline
        // Disk card and never propagated up to the verdict.
        DiagnosticResult r = MakeResult(
            "rec.output.writable", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker,
            DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "Output folder is not writable").toStdString(),
            QCoreApplication::translate("Diagnostics",
                                        "Recording cannot start — the selected output folder cannot be written to.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "The writability probe failed to create a file in the output folder. Choose a different "
                               "folder or fix the folder's permissions.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Not writable").toStdString(),
            QCoreApplication::translate("Diagnostics", "Change the output folder to a writable location.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.output.change_folder";
        fa.label = QCoreApplication::translate("Diagnostics", "Change output folder").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate("Diagnostics", "Opens Output settings to select a writable output folder.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
    }

    if (!output_drive_free_bytes_.has_value()) {
        // The volume could not be queried (unreachable share, access denied).
        // Stay silent rather than guess; a zero here would be a full disk.
        return;
    }

    const uint64_t free_bytes = *output_drive_free_bytes_;
    const double free_gb = static_cast<double>(free_bytes) / (1024.0 * 1024.0 * 1024.0);
    const std::string free_gb_str = std::to_string(free_gb).substr(0, 4);

    if (free_bytes <= kHardStopFreeBytes) {
        // rec.007: hard-stop blocker — recording is blocked until free space is recovered.
        DiagnosticResult r = MakeResult(
            "rec.007", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "Insufficient disk space — recording blocked").toStdString(),
            QCoreApplication::translate("Diagnostics",
                                        "Less than 500 MB free on the output drive. Recording cannot start.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Free space: ").toStdString() + free_gb_str +
                QCoreApplication::translate("Diagnostics",
                                            " GB. "
                                            "At least 500 MB must be available before recording can begin. "
                                            "Free up disk space or switch to a different output drive.")
                    .toStdString(),
            free_gb_str + " GB free",
            QCoreApplication::translate("Diagnostics",
                                        "Free up disk space or change the output folder to a drive with more space.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.output.change_folder";
        fa.label = QCoreApplication::translate("Diagnostics", "Change output folder").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics", "Opens Output settings to select an output folder on a drive with more free space.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
        return;
    }

    if (free_bytes < kWarnFreeBytes) {
        // rec.005: soft warning — recording is still allowed but space is getting low.
        DiagnosticResult r = MakeResult(
            "rec.005", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::MeasuredProblem,
            QCoreApplication::translate("Diagnostics", "Output drive is low on space").toStdString(),
            QCoreApplication::translate("Diagnostics", "Less than 2 GB free on the output drive.").toStdString(),
            QCoreApplication::translate("Diagnostics", "Free space: ").toStdString() + free_gb_str +
                QCoreApplication::translate("Diagnostics",
                                            " GB. "
                                            "Recording may stop automatically if space runs out during a session.")
                    .toStdString(),
            free_gb_str + " GB free",
            QCoreApplication::translate("Diagnostics", "Free up disk space or switch to a different output drive.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.output.change_folder";
        fa.label = QCoreApplication::translate("Diagnostics", "Change output folder").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics", "Opens Output settings to select an output folder on a drive with more free space.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_notice = true;
        checklist.results.push_back(std::move(r));
    }
}

void RecommendationEngine::checkOutputFilesystem(DiagnosticChecklist& checklist) const {
    if (output_filesystem_name_.empty()) {
        // Empty means "not queried" — skip to avoid false positives.
        return;
    }

    // Only FAT32 requires a warning.  NTFS, exFAT, and any other filesystem
    // pass silently.  Unknown filesystems (unexpected names) also pass silently
    // rather than emitting a spurious warning for network drives or future
    // filesystems.
    if (output_filesystem_name_ != "FAT32") {
        return;
    }

    // rec.008: FAT32 output volume — Notice (not Blocker).
    //
    // Rationale: recordings under 4 GiB succeed on FAT32 without any issue.
    // The limit only matters for long sessions.  Blocking recording start would
    // prevent legitimate use of FAT32 volumes for short clips.  The user is
    // informed and can act before starting a long recording.
    DiagnosticResult r = MakeResult(
        "rec.008", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::Optimisation,
        QCoreApplication::translate("Diagnostics", "Output volume uses FAT32 — 4 GiB file size limit").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "FAT32 volumes cannot store files larger than 4 GiB. Long recordings will fail when this limit is reached.")
            .toStdString(),
        QCoreApplication::translate(
            "Diagnostics", "The configured output folder is on a FAT32 volume. A single recording file cannot exceed "
                           "4,294,967,295 bytes "
                           "(~4 GiB). High-bitrate or long recordings will be cut off once the limit is reached.")
            .toStdString(),
        QCoreApplication::translate("Diagnostics", "Filesystem: FAT32").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "Move the output folder to an NTFS or exFAT volume to remove the 4 GiB per-file restriction.")
            .toStdString());
    FixAction fa;
    fa.id = "fix.output.fat32_folder";
    fa.label = QCoreApplication::translate("Diagnostics", "Change output folder").toStdString();
    fa.safety = FixAction::Safety::Assisted;
    fa.reversible = true;
    fa.changes_summary =
        QCoreApplication::translate(
            "Diagnostics",
            "Opens Output settings to move the output folder to an NTFS or exFAT volume (no 4 GiB file size limit).")
            .toStdString();
    r.fix_action = fa;
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkProfileSupport(DiagnosticChecklist& checklist) const {
    if (!is_profile_supported_) {
        DiagnosticResult r = MakeResult(
            "rec.006", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "Recording profile is not supported").toStdString(),
            QCoreApplication::translate("Diagnostics",
                                        "The current recording profile cannot be used with available hardware.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "Your selected profile requires codecs or features not available on this system.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Profile: unsupported").toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "Select an available profile or adjust settings to match available capabilities.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.profile.select";
        fa.label = QCoreApplication::translate("Diagnostics", "Choose a supported profile").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate("Diagnostics",
                                        "Opens Settings to select a recording profile supported by your hardware.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
    }
}

void RecommendationEngine::checkAudioContainerCompat(DiagnosticChecklist& checklist) const {
    if (config_.audio_codec == capability::AudioCodec::Flac && config_.container == capability::Container::Mp4) {
        DiagnosticResult r = MakeResult(
            "rec.009", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            "FLAC is not supported in MP4",
            QCoreApplication::translate(
                "Diagnostics", "FLAC audio cannot be muxed into an MP4 container. Switch to MKV or change the audio "
                               "codec to AAC.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "FLAC audio cannot be muxed into an MP4 container. Switch to MKV or change the audio "
                               "codec to AAC.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Audio: FLAC, Container: MP4").toStdString(),
            QCoreApplication::translate("Diagnostics", "Switch the container to MKV or select a different audio codec.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.audio.flac_to_mkv";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch container to MKV").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics",
                "Opens Output settings to change the recording container to MKV, which supports FLAC audio.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
        return;
    }

    if (config_.audio_codec == capability::AudioCodec::Opus && config_.container == capability::Container::Mp4) {
        DiagnosticResult r = MakeResult(
            "rec.009", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice, DiagnosticTier::Optimisation,
            QCoreApplication::translate("Diagnostics", "Opus in MP4 has limited player compatibility").toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "Opus audio in MP4 is not widely supported. AAC is the recommended audio codec for MP4.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "Opus audio in MP4 is not widely supported. AAC is the recommended audio codec for MP4.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Audio: Opus, Container: MP4").toStdString(),
            QCoreApplication::translate("Diagnostics",
                                        "Switch the audio codec to AAC for better compatibility with MP4 containers.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.audio.opus_to_aac";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch audio codec to AAC").toStdString();
        fa.safety = FixAction::Safety::Auto;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate("Diagnostics",
                                        "Switches the audio codec to AAC for better compatibility with MP4 containers.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_notice = true;
        checklist.results.push_back(std::move(r));
    }
}

void RecommendationEngine::checkVideoBitDepthContainerCompat(DiagnosticChecklist& checklist) const {
    if (config_.video_codec == capability::VideoCodec::Hevc && config_.container == capability::Container::WebM) {
        DiagnosticResult r = MakeResult(
            "rec.010", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "HEVC is not supported in WebM").toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "WebM only supports AV1 and VP9 video codecs. HEVC (H.265) cannot be muxed into a "
                               "WebM container.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "WebM only supports AV1 and VP9 video codecs. HEVC (H.265) cannot be muxed into a "
                               "WebM container.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Video: HEVC, Container: WebM").toStdString(),
            QCoreApplication::translate("Diagnostics", "Switch the container to MKV, which supports HEVC video.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.video.hevc_webm";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch container to MKV").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics",
                "Opens Output settings to change the recording container to MKV, which supports HEVC video.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
        return;
    }

    if (config_.video_codec == capability::VideoCodec::H264 && config_.container == capability::Container::WebM) {
        DiagnosticResult r = MakeResult(
            "rec.010", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker, DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "H.264 is not supported in WebM").toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "WebM only supports AV1 and VP9 video codecs. H.264 cannot be muxed into a WebM "
                               "container.")
                .toStdString(),
            QCoreApplication::translate(
                "Diagnostics", "WebM only supports AV1 and VP9 video codecs. H.264 cannot be muxed into a WebM "
                               "container.")
                .toStdString(),
            QCoreApplication::translate("Diagnostics", "Video: H.264, Container: WebM").toStdString(),
            QCoreApplication::translate("Diagnostics", "Switch the container to MKV, which supports H.264 video.")
                .toStdString());
        FixAction fa;
        fa.id = "fix.video.h264_webm";
        fa.label = QCoreApplication::translate("Diagnostics", "Switch container to MKV").toStdString();
        fa.safety = FixAction::Safety::Assisted;
        fa.reversible = true;
        fa.changes_summary =
            QCoreApplication::translate(
                "Diagnostics",
                "Opens Output settings to change the recording container to MKV, which supports H.264 video.")
                .toStdString();
        r.fix_action = fa;
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
    }
}

ExclusiveEvidence RecommendationEngine::exclusiveWindowEvidence() const {
    if (!capture_window_facts_.has_value()) {
        return ExclusiveEvidence::None;
    }
    const bool present_fse = present_.has_value() && present_->available && present_->attributed &&
                             present_->mode == PresentMode::ExclusiveFullscreen;
    return ResolveExclusiveEvidence(*capture_window_facts_, capture_window_hub_, present_fse);
}

void RecommendationEngine::checkExclusiveWindowTarget(DiagnosticChecklist& checklist) const {
    const ExclusiveEvidence ev = exclusiveWindowEvidence();
    if (ev == ExclusiveEvidence::None) {
        return;
    }
    const bool proven = ev == ExclusiveEvidence::ProvenBlack;

    DiagnosticResult r = MakeResult(
        "rec.capture.exclusive_window", DiagnosticGroup::Recommendation,
        proven ? DiagnosticSeverity::Blocker : DiagnosticSeverity::Pass,
        proven ? DiagnosticTier::Blocker : DiagnosticTier::Optimisation,
        proven ? QCoreApplication::translate("Diagnostics",
                                             "Selected window is in exclusive fullscreen and produces no frames")
                     .toStdString()
               : QCoreApplication::translate("Diagnostics", "Selected window may be in exclusive fullscreen")
                     .toStdString(),
        proven ? QCoreApplication::translate(
                     "Diagnostics",
                     "The selected window is in exclusive fullscreen; window capture records a black/frozen frame.")
                     .toStdString()
               : "A fullscreen hint was observed; no capture failure has been established.",
        proven ? QCoreApplication::translate(
                     "Diagnostics",
                     "The window capture API (WGC) produced no usable frame for the selected window — a legacy "
                     "exclusive-fullscreen application bypasses the desktop compositor, so window capture records "
                     "a black or frozen picture. Record the monitor instead (which can capture exclusive "
                     "fullscreen), or switch the game to borderless / windowed fullscreen.")
                     .toStdString()
               : QCoreApplication::translate(
                     "Diagnostics",
                     "The selected window covers its monitor with no border and a fullscreen signal is present, "
                     "which usually means legacy exclusive fullscreen. Window capture often records a black frame "
                     "in that mode. Record the monitor instead, or switch the game to borderless.")
                     .toStdString(),
        proven ? QCoreApplication::translate("Diagnostics", "Window capture: no frames (exclusive fullscreen)")
                     .toStdString()
               : QCoreApplication::translate("Diagnostics", "Window looks like exclusive fullscreen").toStdString(),
        QCoreApplication::translate("Diagnostics",
                                    "Set the game to Borderless / Windowed Fullscreen to capture the window directly.")
            .toStdString());

    FixAction fa;
    fa.id = "fix.capture.monitor_instead";
    fa.label = QCoreApplication::translate("Diagnostics", "Record the monitor instead").toStdString();
    // Auto (executable) but NEVER one-click: retargeting changes the recording
    // scope and track structure, so the confirm's changes_summary is mandatory.
    fa.safety = FixAction::Safety::Auto;
    fa.reversible = true;
    fa.changes_summary =
        QCoreApplication::translate(
            "Diagnostics", "Records the whole monitor that hosts this window instead of the window itself. "
                           "The recording will include everything on that monitor (other windows, notifications), "
                           "and the per-application (APP) audio row is removed — only System and Microphone audio "
                           "remain. You can switch back to window capture at any time.")
            .toStdString();
    r.fix_action = fa;

    if (proven) {
        checklist.has_blocker = true;
    }
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkExclusiveFullscreen(DiagnosticChecklist& checklist) const {
    if (!present_ || !present_->attributed || present_->mode != PresentMode::ExclusiveFullscreen) {
        return;
    }
    // Dedupe: while the selected-window card is speaking, suppress this generic
    // present-mode card so one problem raises exactly one card.
    if (exclusiveWindowEvidence() != ExclusiveEvidence::None) {
        return;
    }
    DiagnosticResult r;
    r.id = "rec.present.exclusive";
    r.group = DiagnosticGroup::Recommendation;
    r.severity = DiagnosticSeverity::Pass;
    r.tier = DiagnosticTier::Fact;
    r.title = QCoreApplication::translate("Diagnostics", "Captured source is in exclusive fullscreen").toStdString();
    r.summary = QCoreApplication::translate("Diagnostics", "Captured source is in exclusive fullscreen").toStdString();
    r.detail =
        QCoreApplication::translate(
            "Diagnostics", "The source presents in legacy exclusive fullscreen. Desktop/window capture often records "
                           "a black frame in this mode. Switch the game to borderless (windowed-fullscreen) so the "
                           "compositor can present it for capture.")
            .toStdString();
    r.current_value = QCoreApplication::translate("Diagnostics", "Present mode: Exclusive fullscreen").toStdString();
    r.recommendation =
        QCoreApplication::translate("Diagnostics", "Set the game to Borderless / Windowed Fullscreen.").toStdString();
    r.timestamp = NowTimestamp();

    FixAction fa;
    fa.id = "fix.present.borderless";
    fa.label = QCoreApplication::translate("Diagnostics", "How to switch to borderless").toStdString();
    fa.safety = FixAction::Safety::External; // Only the source application owns its display mode.
    fa.reversible = true;
    fa.changes_summary =
        QCoreApplication::translate(
            "Diagnostics", "Opens guidance for switching the captured game to borderless fullscreen (the app cannot "
                           "change another application's display mode for you).")
            .toStdString();
    r.fix_action = fa;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkDpcLatency(DiagnosticChecklist& checklist) const {
    if (!dpc_ || !dpc_->available || dpc_->max_latency_us <= 1000.0)
        return;
    auto r = MakeResult("rec.dpc.latency", DiagnosticGroup::Performance, DiagnosticSeverity::Pass, DiagnosticTier::Fact,
                        QCoreApplication::translate("Diagnostics", "Kernel latency evidence").toStdString(),
                        "A DPC/ISR latency peak was observed.",
                        "A cumulative peak cannot establish temporal correlation or the cause of recording impact.",
                        std::to_string(static_cast<long>(dpc_->max_latency_us)) + " us");
    r.measured_value = dpc_->max_latency_us;
    r.value_unit = "us";
    if (!dpc_->worst_driver.empty())
        r.detail +=
            QCoreApplication::translate("Diagnostics", " Peak driver: ").toStdString() + dpc_->worst_driver + ".";
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkDiscardedPresents(DiagnosticChecklist& checklist) const {
    if (!present_ || !present_->attributed || present_->present_count < 200)
        return;
    const double ratio = static_cast<double>(present_->discarded_count) / present_->present_count;
    if (ratio < 0.05)
        return;
    auto r = MakeResult(
        "rec.present.discarded", DiagnosticGroup::Display, DiagnosticSeverity::Pass, DiagnosticTier::Fact,
        QCoreApplication::translate("Diagnostics", "Discarded source presents").toStdString(),
        QCoreApplication::translate("Diagnostics", "Presentation evidence, independent of recording loss.")
            .toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "The compositor discarded source presents. These counts do not establish damage to recorded output.")
            .toStdString());
    r.measured_value = ratio * 100.0;
    r.value_unit = "%";
    r.current_value = std::to_string(static_cast<long>(ratio * 100.0)) + "% discarded";
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkPresentModeFlips(DiagnosticChecklist& checklist) const {
    if (!present_ || !present_->attributed || present_->mode_flip_count < 5)
        return;
    auto r = MakeResult(
        "rec.present.modeflip", DiagnosticGroup::Display, DiagnosticSeverity::Pass, DiagnosticTier::Fact,
        QCoreApplication::translate("Diagnostics", "Presentation mode changes").toStdString(),
        QCoreApplication::translate("Diagnostics", "The source changed presentation mode.").toStdString(),
        QCoreApplication::translate("Diagnostics", "Mode changes alone do not establish capture or recording impact.")
            .toStdString());
    r.measured_value = static_cast<double>(present_->mode_flip_count);
    r.current_value = std::to_string(present_->mode_flip_count) + " changes";
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkDiskWriteStall(DiagnosticChecklist& checklist) const {
    if (!live_disk_write_available_ || live_disk_peak_write_ms_ <= 100.0)
        return;
    auto r = MakeResult(
        "rec.disk.writestall", DiagnosticGroup::Storage,
        live_disk_pressure_ ? DiagnosticSeverity::Notice : DiagnosticSeverity::Pass,
        live_disk_pressure_ ? DiagnosticTier::MeasuredProblem : DiagnosticTier::Fact,
        live_disk_pressure_ ? QCoreApplication::translate("Diagnostics", "Storage backpressure").toStdString()
                            : QCoreApplication::translate("Diagnostics", "Storage latency spike").toStdString(),
        live_disk_pressure_
            ? QCoreApplication::translate("Diagnostics", "The recording output queue is under write pressure.")
                  .toStdString()
            : QCoreApplication::translate("Diagnostics", "No measured queue impact.").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "Buffered write latency is measured at the file writer. It does not measure physical disk latency.")
            .toStdString(),
        std::to_string(static_cast<long>(live_disk_peak_write_ms_)) + " ms peak write");
    r.measured_value = live_disk_peak_write_ms_;
    r.value_unit = "ms";
    if (live_disk_pressure_) {
        r.impact = r.summary;
        r.recommendation =
            QCoreApplication::translate("Diagnostics", "Review the recording folder and available drive throughput.")
                .toStdString();
        r.fix_action = FixAction{
            "fix.disk.writestall", QCoreApplication::translate("Diagnostics", "Review output folder").toStdString(),
            FixAction::Safety::Assisted, true,
            QCoreApplication::translate("Diagnostics", "Opens the output folder setting.").toStdString()};
        checklist.has_notice = true;
    } else {
        r.compensation =
            QCoreApplication::translate("Diagnostics", "The output buffers absorbed the measured write spike.")
                .toStdString();
    }
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkUnresolvedSavedDisplay(DiagnosticChecklist& checklist) const {
    if (!saved_display_unresolved_) {
        return;
    }

    const std::string which =
        saved_display_label_.empty()
            ? std::string(QCoreApplication::translate("Diagnostics", "The saved display").toStdString())
            : ("\"" + saved_display_label_ + "\"");

    DiagnosticResult r = MakeResult(
        "display.saved.unresolved", DiagnosticGroup::Display, DiagnosticSeverity::Notice,
        DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "Saved display not found").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "The display this preset recorded from is not currently connected, so no capture source is selected.")
            .toStdString(),
        which +
            QCoreApplication::translate(
                "Diagnostics",
                " could not be matched to any connected display. This happens after that monitor is unplugged, or "
                "after swapping cables between two identical monitors that report no serial number. Recording still "
                "works — choose a source to record now, and it will be remembered.")
                .toStdString(),
        which + " is unavailable",
        QCoreApplication::translate("Diagnostics", "Choose a capture source to record now.").toStdString());

    FixAction fa;
    fa.id = "fix.display.reselect";
    fa.label = QCoreApplication::translate("Diagnostics", "Choose a source").toStdString();
    fa.safety = FixAction::Safety::Assisted;
    fa.reversible = true;
    fa.changes_summary = QCoreApplication::translate(
                             "Diagnostics", "Opens the source picker so you can pick a display or window to record.")
                             .toStdString();
    r.fix_action = fa;

    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

// ---------------------------------------------------------------------------
// Audio device loss — calm Tier-2 measured problem. Fires ONLY while
// recording and at least one audio capture source is currently degraded (endpoint
// lost, contributing honest silence). NEVER a blocker: the recording keeps running
// and the source auto-reactivates when the device returns. The verdict must stay
// "recording" — this is measured, not predicted.
// ---------------------------------------------------------------------------
void RecommendationEngine::checkAudioSourceDegraded(DiagnosticChecklist& checklist) const {
    if (!live_audio_available_ || live_audio_degraded_sources_ == 0) {
        return;
    }
    const std::string n = std::to_string(live_audio_degraded_sources_);
    const bool plural = live_audio_degraded_sources_ != 1;
    const std::string source_word =
        plural ? "audio sources are" : QCoreApplication::translate("Diagnostics", "An audio source is").toStdString();
    if (live_audio_endpoint_in_use_) {
        // The endpoint is still there; another application holds it exclusively.
        // "Reconnect the device" would send the user to the wrong place.
        DiagnosticResult taken = MakeResult(
            "rec.audio.endpoint_taken", DiagnosticGroup::Audio, DiagnosticSeverity::Notice,
            DiagnosticTier::MeasuredProblem,
            QCoreApplication::translate("Diagnostics", "Another application took the audio device").toStdString(),
            source_word + " silent because another application holds the audio device in exclusive mode.",
            QCoreApplication::translate(
                "Diagnostics",
                "The device is still present but refused ExoSnap when it tried to reopen it, which is what happens "
                "while another application has taken exclusive control of it. Video and every other audio source "
                "are untouched; the source resumes on its own the moment the device is released.")
                .toStdString(),
            n + " audio source" + (plural ? "s" : "") + " refused as in use",
            QCoreApplication::translate(
                "Diagnostics",
                "Close the application that has taken the device, or in Windows Sound open the device's Properties, "
                "Advanced tab, and clear \"Allow applications to take exclusive control of this device\".")
                .toStdString());
        FixAction taken_fix;
        taken_fix.id = "fix.audio.check_devices";
        taken_fix.label = QCoreApplication::translate("Diagnostics", "Check audio devices").toStdString();
        taken_fix.safety = FixAction::Safety::Assisted;
        taken_fix.reversible = true;
        taken_fix.changes_summary =
            QCoreApplication::translate("Diagnostics", "Opens Audio settings so you can reselect the capture device.")
                .toStdString();
        taken.fix_action = taken_fix;
        checklist.has_notice = true;
        checklist.results.push_back(std::move(taken));
        return;
    }
    DiagnosticResult r = MakeResult(
        "rec.audio.degraded", DiagnosticGroup::Audio, DiagnosticSeverity::Notice, DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "Audio device lost — recording continues").toStdString(),
        source_word + QCoreApplication::translate(
                          "Diagnostics", " silent because the capture device dropped out. The recording keeps running.")
                          .toStdString(),
        n + " of " +
            std::to_string(live_audio_track_count_ == 0 ? live_audio_degraded_sources_ : live_audio_track_count_) +
            QCoreApplication::translate(
                "Diagnostics",
                " audio track(s) lost their capture device mid-recording and are contributing honest silence. Video "
                "and "
                "every other audio source are untouched; the source reactivates automatically the moment the device "
                "returns.")
                .toStdString(),
        n + " audio source" + (plural ? "s" : "") + " degraded to silence",
        QCoreApplication::translate("Diagnostics", "Reconnect the audio device (or check Windows Sound settings). No "
                                                   "action is required to keep recording — the "
                                                   "gap is filled with silence and the source recovers on its own.")
            .toStdString());
    FixAction fa;
    fa.id = "fix.audio.check_devices";
    fa.label = QCoreApplication::translate("Diagnostics", "Check audio devices").toStdString();
    fa.safety = FixAction::Safety::Assisted; // app cannot re-plug a device for the user
    fa.reversible = true;
    fa.changes_summary = QCoreApplication::translate(
                             "Diagnostics", "Opens Audio settings so you can reselect or reconnect the capture device.")
                             .toStdString();
    r.fix_action = fa;
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

// ---------------------------------------------------------------------------
// Tier-4 environment facts. Capability/environment facts run through the model as
// real Fact-tier results (never inline hard-coded UI), but on a separate producer
// so they never pollute the recommendation checklist or the verdict. Neutral and
// Expert-only. Elevation baseline is always a fact; the audio format is a fact
// once a live audio track reports its rate/channels.
// ---------------------------------------------------------------------------
std::vector<DiagnosticResult> RecommendationEngine::GenerateEnvironmentFacts() const {
    std::vector<DiagnosticResult> facts;
    // The process's own measured elevation, stated as a fact and nothing more. It
    // is NOT a prediction about which optional traces can start: a standard token
    // may hold the trace right and an elevated one can still be refused, which is
    // why the provider's own state is reported separately.
    const std::string elevation_summary =
        elevated_ ? "Elevated"
                  : QCoreApplication::translate(
                        "Diagnostics",
                        "Standard - core recording health available; optional traces depend on the token's rights")
                        .toStdString();
    facts.push_back(MakeResult("fact.elevation", DiagnosticGroup::ConfigSnapshot, DiagnosticSeverity::Pass,
                               DiagnosticTier::Fact, "Elevation", elevation_summary));
    if (live_audio_format_available_) {
        const std::string value = std::to_string(live_audio_sample_rate_) +
                                  QCoreApplication::translate("Diagnostics", " Hz · ").toStdString() +
                                  std::to_string(live_audio_channels_) + " ch";
        facts.push_back(MakeResult("fact.audio.format", DiagnosticGroup::Audio, DiagnosticSeverity::Pass,
                                   DiagnosticTier::Fact,
                                   QCoreApplication::translate("Diagnostics", "Audio format").toStdString(), value));
    }
    return facts;
}

void RecommendationEngine::checkFramePacingDuplication(DiagnosticChecklist& checklist) const {
    if (!live_capture_available_ || !live_cfr_ || live_frames_emitted_ < 300 || live_frames_duplicated_ == 0)
        return;
    const double ratio = static_cast<double>(live_frames_duplicated_) / live_frames_emitted_;
    if (ratio < 0.25 || live_capture_starved_)
        return;
    auto r = MakeResult(
        "rec.pacing.duplication", DiagnosticGroup::Performance, DiagnosticSeverity::Pass, DiagnosticTier::Fact,
        QCoreApplication::translate("Diagnostics", "Source frames held for CFR").toStdString(),
        QCoreApplication::translate("Diagnostics", "Expected for static or slower sources.").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "Repeating the previous picture preserves output cadence. Duplicate frames are not encoder loss.")
            .toStdString());
    r.measured_value = ratio * 100.0;
    r.value_unit = "%";
    r.current_value = std::to_string(live_frames_duplicated_) + " repeated frames";
    r.compensation = "CFR output continued using the most recent picture.";
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkAudioClockSaturated(DiagnosticChecklist& checklist) const {
    if (!live_clock_saturated_) {
        return;
    }
    // ppm is parts per million of playback rate: 1 ppm is 3.6 ms per hour.
    const double ms_per_hour = std::abs(live_clock_ppm_) * 3.6;
    const std::string rate = std::to_string(static_cast<long>(ms_per_hour + 0.5));
    DiagnosticResult r = MakeResult(
        "rec.audio.clock_saturated", DiagnosticGroup::Audio, DiagnosticSeverity::Notice,
        DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "Audio clock drifts faster than correction can absorb")
            .toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "The audio device's clock runs away from the system clock by more than the recorder can compensate.")
            .toStdString(),
        QCoreApplication::translate("Diagnostics", "Clock correction is at its limit (about ").toStdString() + rate +
            QCoreApplication::translate(
                "Diagnostics",
                " ms per hour) and the remaining offset keeps growing, so audio and video separate over a long "
                "recording. This is the device's clock, not the recording settings.")
                .toStdString(),
        QCoreApplication::translate("Diagnostics", "Clock slaving saturated at ").toStdString() + rate + " ms/h",
        QCoreApplication::translate(
            "Diagnostics",
            "Keep recordings shorter, or use a different audio device (USB and Bluetooth devices with their own "
            "clock are the usual cause).")
            .toStdString());
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkCaptureAdapterMismatch(DiagnosticChecklist& checklist) const {
    // Two things were wrong here, and they pointed in opposite directions.
    //
    // The card declared severity Blocker with tier MeasuredProblem and set
    // has_blocker. ComputeVerdict counts by TIER, so the verdict read "Recording
    // works -- 1 thing could hurt the result" directly above a card saying the
    // encoder cannot record this display. One of the two was lying either way.
    //
    // And the claim itself was not measured. The facts come from a DXGI
    // enumeration: this display is on another adapter, and an NVIDIA adapter
    // exists somewhere. That is the ordinary hybrid-GPU machine, and many of them
    // record perfectly well -- the display can be on the iGPU while the encode
    // runs on the NVIDIA device. So the unmeasured case is a warning that says
    // what to look at, and only a measured failure blocks.
    constexpr uint32_t kNvidiaVendorId = 0x10DE;
    const auto& a = capture_target_adapter_;
    if (!a.known || a.vendor_id == kNvidiaVendorId || !a.nvidia_adapter_present) {
        return;
    }
    if (a.encoder_reachability == CaptureTargetAdapterFacts::EncoderReachability::Reachable) {
        return; // measured: it works on this machine. Nothing to report.
    }
    const std::string driver = a.adapter_name.empty() ? std::string("another graphics adapter") : a.adapter_name;
    const bool proven_unable = a.encoder_reachability == CaptureTargetAdapterFacts::EncoderReachability::Failed;

    if (proven_unable) {
        DiagnosticResult r = MakeResult(
            "rec.capture.adapter_mismatch", DiagnosticGroup::Recommendation, DiagnosticSeverity::Blocker,
            DiagnosticTier::Blocker,
            QCoreApplication::translate("Diagnostics", "The NVIDIA encoder cannot record this display").toStdString(),
            QCoreApplication::translate("Diagnostics", "This display is driven by ").toStdString() + driver +
                ", and opening the encoder for it failed.",
            QCoreApplication::translate(
                "Diagnostics",
                "Capture opens on the adapter that owns the display, and the hardware encoder has to be reachable "
                "from that device. On this machine it was tried and it failed, so a recording started now would "
                "fail with an error that reads like a codec or driver problem.")
                .toStdString(),
            a.encoder_failure_detail.empty()
                ? QCoreApplication::translate("Diagnostics", "Display adapter: ").toStdString() + driver
                : QCoreApplication::translate("Diagnostics", "Display adapter: ").toStdString() + driver + " -- " +
                      a.encoder_failure_detail,
            QCoreApplication::translate(
                "Diagnostics",
                "In NVIDIA Control Panel, Manage 3D settings, set the preferred graphics processor to the NVIDIA "
                "GPU, or connect the display to the NVIDIA outputs, or record a display the NVIDIA GPU drives.")
                .toStdString());
        checklist.has_blocker = true;
        checklist.results.push_back(std::move(r));
        return;
    }

    DiagnosticResult r = MakeResult(
        "rec.capture.adapter_mismatch", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice,
        DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "The captured display is not driven by the NVIDIA GPU")
            .toStdString(),
        QCoreApplication::translate("Diagnostics", "This display is driven by ").toStdString() + driver +
            "; the NVIDIA encoder may not be reachable from it.",
        QCoreApplication::translate(
            "Diagnostics",
            "Capture opens on the adapter that owns the display, and the hardware encoder has to be reachable from "
            "that device. Many hybrid-GPU machines manage that and record fine, so this is not a verdict on yours "
            "-- but if a recording of this display fails with what looks like a codec or driver error, this is the "
            "first thing to check.")
            .toStdString(),
        QCoreApplication::translate("Diagnostics", "Display adapter: ").toStdString() + driver +
            " (encoder reachability not measured)",
        QCoreApplication::translate(
            "Diagnostics",
            "If a recording of this display fails: in NVIDIA Control Panel, Manage 3D settings, set the preferred "
            "graphics processor to the NVIDIA GPU, or connect the display to the NVIDIA outputs, or record a "
            "display the NVIDIA GPU drives.")
            .toStdString());
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkOutputDriveKind(DiagnosticChecklist& checklist) const {
    const char* kind = nullptr;
    switch (output_drive_kind_) {
    case DriveKind::Remote:
        kind = "a network drive";
        break;
    case DriveKind::Removable:
        kind = "a removable drive";
        break;
    case DriveKind::CdRom:
        kind = "an optical drive";
        break;
    default:
        return;
    }
    DiagnosticResult r = MakeResult(
        "rec.output.drive_kind", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice,
        DiagnosticTier::Optimisation,
        QCoreApplication::translate("Diagnostics", "The output folder is on ").toStdString() + std::string(kind),
        QCoreApplication::translate("Diagnostics", "Writes there can stall long enough to drop frames.").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "The recorder writes the file as it records; a volume whose write latency spikes (network shares, USB "
            "sticks, SD cards) back-pressures the capture. This is a property of the drive, not of the settings.")
            .toStdString(),
        std::string(QCoreApplication::translate("Diagnostics", "Output volume: ").toStdString()) + kind,
        QCoreApplication::translate("Diagnostics", "Record to a local SSD and copy the file afterwards.")
            .toStdString());
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

void RecommendationEngine::checkGpuContention(DiagnosticChecklist& checklist) const {
    if (!live_gpu_contention_) {
        return;
    }
    const std::string gpu_ms = std::to_string(live_gpu_exec_p99_ms_).substr(0, 4);
    const std::string budget =
        live_target_fps_for_gpu_ > 0.0 ? std::to_string(1000.0 / live_target_fps_for_gpu_).substr(0, 4) : "the";
    DiagnosticResult r = MakeResult(
        "rec.gpu.contention", DiagnosticGroup::Recommendation, DiagnosticSeverity::Notice,
        DiagnosticTier::MeasuredProblem,
        QCoreApplication::translate("Diagnostics", "Recorder GPU work exceeded its frame budget").toStdString(),
        QCoreApplication::translate(
            "Diagnostics",
            "The GPU finishes the recorder's frame work later than the frame budget while the recorder's own "
            "submissions stay cheap.")
            .toStdString(),
        QCoreApplication::translate("Diagnostics",
                                    "Measured on the GPU with timestamp queries: the recorder's passes take ")
                .toStdString() +
            gpu_ms + " ms (p99) against " + budget +
            QCoreApplication::translate(
                "Diagnostics",
                " ms per frame. Recorder GPU timestamps do not identify which application or driver caused the delay.")
                .toStdString(),
        "GPU frame work " + gpu_ms + " ms p99 vs " + budget + " ms budget",
        QCoreApplication::translate(
            "Diagnostics", "Cap the game's frame rate, lower its graphics settings, or lower the recording resolution.")
            .toStdString());
    r.measured_value = live_gpu_exec_p99_ms_;
    if (live_target_fps_for_gpu_ > 0.0)
        r.budget_value = 1000.0 / live_target_fps_for_gpu_;
    r.value_unit = "ms";
    checklist.has_notice = true;
    checklist.results.push_back(std::move(r));
}

std::vector<std::string> RecommendationEngine::GetAllRecommendationCodes() {
    return {"rec.001",
            "rec.002",
            "rec.003",
            "rec.004",
            "rec.005",
            "rec.006",
            "rec.007",
            "rec.008",
            "rec.009",
            "rec.010",
            "rec.color.range",
            "rec.hdr.h264",
            "rec.audio.degraded",
            "rec.audio.endpoint_taken",
            "rec.pacing.duplication",
            "rec.audio.clock_saturated",
            "rec.capture.adapter_mismatch",
            "rec.output.drive_kind",
            "rec.gpu.contention",
            "rec.capture.exclusive_window",
            "display.saved.unresolved"};
}

bool RecommendationEngine::IsLiveMeasuredCheck(std::string_view id) noexcept {
    // An allow-list rather than a deny-list: a check that is forgotten here stays
    // out of the session ledger, which understates one recording. Forgetting it in
    // a deny-list would put a static readiness condition on the record as a problem
    // the recording caused, which is a claim about something that did not happen.
    //
    // The test for admission is whether the check can only fire because something
    // was measured during this recording. The Tier-2 ids deliberately absent all
    // fail it -- rec.005 (free space), rec.pacing.smooth (a pacing-mode
    // recommendation), display.saved.unresolved and rec.capture.adapter_mismatch
    // are answered by a readiness pass, before Record was ever pressed.
    //
    // The two exclusive-fullscreen ids are admitted despite describing the
    // target's present mode: both are raised from the live present sample and the
    // window hub evidence accumulated while recording. A source that flips into
    // exclusive fullscreen mid-run is the black-or-frozen-picture case, and the
    // readiness surface could not have shown it -- the window was borderless when
    // the recording started.
    static constexpr std::string_view kLiveMeasuredIds[] = {
        "rec.output.loss",              // canonical real output loss
        "rec.001",                      // measured CFR outcome
        "rec.gpu.contention",           // recorder GPU delay correlated with output impact
        "rec.disk.writestall",          // write stalls during the run
        "rec.dpc.latency",              // kernel DPC/ISR latency during the run
        "rec.present.discarded",        // compositor discarding presents
        "rec.present.modeflip",         // source changing present mode
        "rec.present.exclusive",        // source presenting in exclusive fullscreen
        "rec.capture.exclusive_window", // captured window taken over by exclusive fullscreen
        "rec.audio.degraded",           // audio device lost mid-recording
        "rec.audio.endpoint_taken",     // audio device taken mid-recording
        "rec.audio.clock_saturated",    // audio clock drifting faster than correction
        "rec.pacing.duplication",       // source delivering fewer frames than the rate
    };
    for (const std::string_view live : kLiveMeasuredIds) {
        if (live == id)
            return true;
    }
    return false;
}

} // namespace exosnap::diagnostics
