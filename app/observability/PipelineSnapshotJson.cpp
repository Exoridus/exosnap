#include "observability/PipelineSnapshotJson.h"

#include "observability/ObservabilityJson.h"
#include "observability/ProtocolNames.h"

#include <QJsonArray>
#include <exosnap/engine/visual_diagnostics.h>

namespace exosnap::observability {
namespace {

using exosnap::engine::RecordingDiagnosticsSnapshot;

QJsonObject SummaryJson(const RecordingDiagnosticsSnapshot& s) {
    QJsonObject json;
    json.insert(QStringLiteral("valid"), s.valid);
    json.insert(QStringLiteral("sessionGeneration"), Count(s.session_generation));
    json.insert(QStringLiteral("lifecycle"), LifecycleName(s.lifecycle));
    json.insert(QStringLiteral("elapsedSeconds"), Metric(s.elapsed_seconds, s.valid));
    json.insert(QStringLiteral("health"), QString::fromLatin1(exosnap::engine::ToString(s.health)));
    json.insert(QStringLiteral("bottleneck"), QString::fromLatin1(exosnap::engine::ToString(s.bottleneck)));
    json.insert(QStringLiteral("bottleneckReason"), TextOrNull(s.bottleneck_reason));
    return json;
}

QJsonObject CaptureJson(const exosnap::engine::CaptureDiagnostics& c) {
    QJsonObject json;
    json.insert(QStringLiteral("targetFps"), c.target_fps);
    json.insert(QStringLiteral("actualFps"), c.actual_fps);
    json.insert(QStringLiteral("framesCaptured"), Count(c.frames_captured));
    json.insert(QStringLiteral("framesEmitted"), Count(c.frames_emitted));

    // The drop taxonomy, with the engine's own aggregate alongside the parts.
    // `problemDrops` is what every user-facing drop surface reads; the four
    // categories are here so a diagnosis can say WHICH kind was lost, and
    // `totalDrops` so nobody has to re-add them and get it wrong.
    json.insert(QStringLiteral("problemDrops"), Count(c.frames_dropped_problem()));
    json.insert(QStringLiteral("totalDrops"), Count(c.frames_dropped_total()));
    json.insert(QStringLiteral("coalescedDrops"), Count(c.frames_dropped_coalesced));
    json.insert(QStringLiteral("cfrDrops"), Count(c.frames_dropped_cfr));
    json.insert(QStringLiteral("backpressureDrops"), Count(c.frames_dropped_backpressure));
    json.insert(QStringLiteral("processingFailures"), Count(c.frames_dropped_processing_failure));

    json.insert(QStringLiteral("duplicates"), Count(c.frames_duplicated));
    json.insert(QStringLiteral("vfrEncoderHeartbeats"), Count(c.vfr_encoder_heartbeats));

    // Both derived from frames_captured, and the only fields here that answer
    // "is the capture producing anything right now". `actualFps` cannot: it is
    // derived from EMITTED frames, so the CFR pacer holds it at the target rate
    // through a total stall. A harness without these two has to difference
    // `framesCaptured` across samples to learn what the engine already knows.
    json.insert(QStringLiteral("secondsWithoutCapture"), c.seconds_without_capture);
    json.insert(QStringLiteral("captureStarved"), c.capture_starved);

    json.insert(QStringLiteral("sourceLoss"), c.source_loss);
    json.insert(QStringLiteral("sourceType"), CaptureSourceTypeName(c.source_type));

    // Only observed on VFR: on a CFR session the interval IS the target, so
    // reporting it as a measurement would be reporting the setting back.
    json.insert(QStringLiteral("frameIntervalMs"), Metric(c.frame_interval_ms, c.interval_observed));
    json.insert(QStringLiteral("frameIntervalAvailability"), AvailabilityKey(c.interval_observed));
    return json;
}

// Source present cadence + present mode. Two DIFFERENT providers with two
// different availability stories, deliberately kept apart:
//
//   cadence    -- DXGI Output Duplication only, from LastPresentTime deltas.
//                 Structurally absent under WGC, which exposes no present
//                 timestamp at all -- hence `unsupported` for Window/Region
//                 sources. A WGC monitor override remains Display and reports
//                 `unavailable` with null values.
//   mode       -- PresentMon ETW, elevation- and opt-in-gated. The pipeline
//                 snapshot cannot tell WHY it is off; environment.snapshot can,
//                 and says so there.
QJsonObject SourcePresentationJson(const exosnap::engine::CaptureDiagnostics& c) {
    const bool cadence_available = IsAvailable(c.present_cadence_availability);
    const bool wgc_source = c.source_type == exosnap::engine::CaptureSourceType::Window ||
                            c.source_type == exosnap::engine::CaptureSourceType::Region;

    QJsonObject json;
    json.insert(QStringLiteral("presentIntervalMs"), Metric(c.source_present_interval_ms, cadence_available));
    json.insert(QStringLiteral("presentJitterMs"), Metric(c.source_present_jitter_ms, cadence_available));
    json.insert(QStringLiteral("coalesceRatio"), Metric(c.source_coalesce_ratio, cadence_available));
    json.insert(QStringLiteral("cadenceAvailability"), cadence_available ? QString::fromLatin1(availability::kAvailable)
                                                       : wgc_source ? QString::fromLatin1(availability::kUnsupported)
                                                                    : QString::fromLatin1(availability::kUnavailable));

    const bool mode_available = IsAvailable(c.present_mode_availability);
    json.insert(QStringLiteral("presentMode"),
                mode_available ? QJsonValue(PresentModeName(c.source_present_mode)) : QJsonValue(QJsonValue::Null));
    json.insert(QStringLiteral("tearing"),
                mode_available ? QJsonValue(c.source_tearing) : QJsonValue(QJsonValue::Null));
    json.insert(QStringLiteral("modeAvailability"), AvailabilityKey(c.present_mode_availability));
    return json;
}

QJsonObject CaptureTimingJson(const exosnap::engine::CaptureDiagnostics& c) {
    QJsonObject json;
    json.insert(QStringLiteral("acquireLatestMs"), Metric(c.acquire_latest_ms, c.acquire_availability));
    json.insert(QStringLiteral("acquireAverageMs"), Metric(c.acquire_average_ms, c.acquire_availability));
    json.insert(QStringLiteral("acquirePeakMs"), Metric(c.acquire_peak_ms, c.acquire_availability));
    json.insert(QStringLiteral("availability"), AvailabilityKey(c.acquire_availability));
    // Stated, not implied: this brackets the backend acquire + copy on the CPU.
    json.insert(QStringLiteral("semantics"), QStringLiteral("cpuAcquireAndCopy"));
    return json;
}

QJsonObject CompositorJson(const exosnap::engine::CompositorDiagnostics& c) {
    QJsonObject json;
    json.insert(QStringLiteral("active"), c.active);
    json.insert(QStringLiteral("latestMs"), Metric(c.latest_ms, c.timing_availability));
    json.insert(QStringLiteral("averageMs"), Metric(c.average_ms, c.timing_availability));
    json.insert(QStringLiteral("peakMs"), Metric(c.peak_ms, c.timing_availability));
    json.insert(QStringLiteral("availability"), AvailabilityKey(c.timing_availability));
    json.insert(QStringLiteral("framesComposed"), Count(c.frames_composed));

    json.insert(QStringLiteral("vpBltLatestMs"), Metric(c.vpblt_latest_ms, c.vpblt_availability));
    json.insert(QStringLiteral("vpBltAverageMs"), Metric(c.vpblt_average_ms, c.vpblt_availability));
    json.insert(QStringLiteral("vpBltPeakMs"), Metric(c.vpblt_peak_ms, c.vpblt_availability));
    json.insert(QStringLiteral("vpBltAvailability"), AvailabilityKey(c.vpblt_availability));

    json.insert(QStringLiteral("timingSemantics"), QStringLiteral("cpuSubmission"));
    return json;
}

QJsonObject EncoderJson(const exosnap::engine::EncoderDiagnostics& e) {
    QJsonObject json;
    json.insert(QStringLiteral("latestMs"), Metric(e.latest_ms, e.timing_availability));
    json.insert(QStringLiteral("averageMs"), Metric(e.average_ms, e.timing_availability));
    json.insert(QStringLiteral("peakMs"), Metric(e.peak_ms, e.timing_availability));
    json.insert(QStringLiteral("p50Ms"), Metric(e.p50_ms, e.timing_availability));
    json.insert(QStringLiteral("p99Ms"), Metric(e.p99_ms, e.timing_availability));
    json.insert(QStringLiteral("availability"), AvailabilityKey(e.timing_availability));
    json.insert(QStringLiteral("outputFps"), e.output_fps);
    json.insert(QStringLiteral("framesSubmitted"), Count(e.frames_submitted));
    json.insert(QStringLiteral("framesEncoded"), Count(e.frames_encoded));
    json.insert(QStringLiteral("backlog"), Count(e.backlog));
    json.insert(QStringLiteral("forcedKeyframes"), Count(e.forced_keyframes));
    json.insert(QStringLiteral("flushIncomplete"), e.flush_incomplete);
    json.insert(QStringLiteral("undrainedFrames"), Count(e.undrained_frames));
    json.insert(QStringLiteral("audioPacketsTrimmedAtSplit"), Count(e.audio_packets_trimmed_at_split));
    json.insert(QStringLiteral("timestampMismatches"), Count(e.output_ts_mismatches));
    json.insert(QStringLiteral("keyframeMismatches"), Count(e.keyframe_prediction_mismatches));
    json.insert(QStringLiteral("codec"), ui::videoCodecLabel(e.codec));
    json.insert(QStringLiteral("width"), static_cast<int>(e.width));
    json.insert(QStringLiteral("height"), static_cast<int>(e.height));
    json.insert(QStringLiteral("cfr"), e.cfr);
    // Submit -> bitstream-ready, per frame. Named so nobody reads it as the time
    // the GPU spent encoding.
    json.insert(QStringLiteral("timingSemantics"), QStringLiteral("submitToBitstreamReady"));
    return json;
}

// The authoritative answer to "what is actually running in the encoder". Emitted
// only when the encoder was configured: an EncoderInitInfo with valid == false is
// a session that failed before configure, and its defaults are not a measurement.
QJsonObject EncoderInitJson(const exosnap::engine::EncoderInitInfo& init) {
    QJsonObject json;
    json.insert(QStringLiteral("valid"), init.valid);
    if (!init.valid)
        return json;
    json.insert(QStringLiteral("codec"), ui::videoCodecLabel(init.codec));
    json.insert(QStringLiteral("backendId"), QString::fromUtf8(init.backend_id));
    json.insert(QStringLiteral("preset"),
                QString::fromUtf8(init.backend_preset.data(), static_cast<qsizetype>(init.backend_preset.size())));
    json.insert(QStringLiteral("rateControl"), RateControlName(init.rc_mode));
    json.insert(QStringLiteral("targetBitrateKbps"), static_cast<double>(init.target_bitrate_kbps));
    json.insert(QStringLiteral("maxBitrateKbps"), static_cast<double>(init.max_bitrate_kbps));
    json.insert(QStringLiteral("cq"), static_cast<double>(init.cq));
    json.insert(QStringLiteral("gopLength"), static_cast<double>(init.gop_length));
    json.insert(QStringLiteral("bframes"), static_cast<double>(init.bframes));
    json.insert(QStringLiteral("backendBRefMode"), QString::fromUtf8(init.backend_b_ref_mode));
    json.insert(QStringLiteral("backendMultipass"), QString::fromUtf8(init.backend_multipass));
    json.insert(QStringLiteral("inputSlots"), static_cast<double>(init.input_slots));
    json.insert(QStringLiteral("outputDepth"), static_cast<double>(init.output_depth));
    json.insert(QStringLiteral("lookaheadFrames"), static_cast<double>(init.lookahead_frames));
    json.insert(QStringLiteral("temporalAQ"), init.temporal_aq);
    json.insert(QStringLiteral("spatialAQ"), init.spatial_aq);
    json.insert(QStringLiteral("bitDepth"), BitDepthValue(init.bit_depth));
    json.insert(QStringLiteral("chroma"), ChromaName(init.chroma));
    json.insert(QStringLiteral("colorRange"), ColorRangeName(init.color_full_range));
    json.insert(QStringLiteral("hdrMode"), HdrModeName(init.hdr_mode));
    return json;
}

QJsonObject VideoTimingJson(const exosnap::engine::VideoTimingDiagnostics& t) {
    QJsonObject json;
    json.insert(QStringLiteral("tickP50Ms"), Metric(t.tick_p50_ms, t.availability));
    json.insert(QStringLiteral("tickP99Ms"), Metric(t.tick_p99_ms, t.availability));
    json.insert(QStringLiteral("tickPeakMs"), Metric(t.tick_peak_ms, t.availability));
    // The frame budget is 1000 / target fps and is known from configuration, not
    // from a sample -- it is the one value in this group that is real before the
    // first frame. Diagnostics reads it from here rather than recomputing it.
    json.insert(QStringLiteral("budgetMs"), Metric(t.budget_ms, t.budget_ms > 0.0));
    json.insert(QStringLiteral("availability"), AvailabilityKey(t.availability));
    json.insert(QStringLiteral("semantics"), QStringLiteral("wholeVideoTick"));
    return json;
}

QJsonArray ResamplerDrainJson(const exosnap::engine::AudioDiagnostics& a) {
    QJsonArray tracks;
    for (std::size_t i = 0; i < a.resampler_drain_recorded.size(); ++i) {
        // A track that never reached its drain leaves the counters at 0, and 0
        // there is not a measurement. Only recorded tracks are reported at all.
        if (!a.resampler_drain_recorded[i])
            continue;
        QJsonObject track;
        track.insert(QStringLiteral("track"), static_cast<int>(i));
        track.insert(QStringLiteral("drainedFrames"), Count(a.resampler_drained_frames[i]));
        track.insert(QStringLiteral("undrainedFrames"), Count(a.resampler_undrained_frames[i]));
        tracks.append(track);
    }
    return tracks;
}

QJsonObject AudioJson(const exosnap::engine::AudioDiagnostics& a) {
    QJsonObject json;
    json.insert(QStringLiteral("active"), a.active);
    json.insert(QStringLiteral("packetsEncoded"), Count(a.packets_encoded));
    json.insert(QStringLiteral("bytesEncoded"), Count(a.bytes_encoded));
    json.insert(QStringLiteral("queueDepth"), static_cast<double>(a.queue_depth));
    json.insert(QStringLiteral("queuePeak"), static_cast<double>(a.queue_peak));
    json.insert(QStringLiteral("discontinuities"),
                Metric(static_cast<double>(a.discontinuities), a.discontinuity_availability));
    json.insert(QStringLiteral("discontinuityAvailability"), AvailabilityKey(a.discontinuity_availability));
    json.insert(QStringLiteral("sampleRate"), static_cast<double>(a.sample_rate));
    json.insert(QStringLiteral("channels"), static_cast<double>(a.channels));
    json.insert(QStringLiteral("codec"), ui::audioCodecLabel(a.codec));
    json.insert(QStringLiteral("trackCount"), static_cast<double>(a.track_count));
    json.insert(QStringLiteral("degradedSources"), static_cast<double>(a.degraded_sources));
    json.insert(QStringLiteral("sourceDegraded"), a.source_degraded);
    // Latched post-flight fact: at least one source was lost at SOME point, even
    // if all of them are healthy again now. Distinct from sourceDegraded, and the
    // difference is the whole value of it.
    json.insert(QStringLiteral("sourceDegradedOccurred"), a.source_degraded_occurred);
    // Terminal-snapshot only; an empty array means no track has drained yet, not
    // that nothing was dropped.
    json.insert(QStringLiteral("resamplerDrain"), ResamplerDrainJson(a));
    return json;
}

// The three A/V facts that must never be collapsed into one number:
//   raw       -- measured device-clock vs QPC drift, BEFORE compensation
//   residual  -- what is left after clock slaving, i.e. what lands in the file
//   skew      -- accumulated |video duration - audio duration|, a starving encoder
QJsonObject AvTimingJson(const exosnap::engine::RecordingDiagnosticsSnapshot& s) {
    const bool drift_available = IsAvailable(s.av_drift_availability);
    QJsonObject json;
    json.insert(QStringLiteral("avDriftMs"), Metric(s.av_drift_ms, drift_available));
    json.insert(QStringLiteral("avDriftAvailability"), AvailabilityKey(s.av_drift_availability));
    json.insert(QStringLiteral("rawAvDriftMs"), Metric(s.av_drift_raw_ms, drift_available));
    json.insert(QStringLiteral("peakAvDriftMs"), Metric(s.peak_av_drift_ms, s.peak_av_drift_availability));
    json.insert(QStringLiteral("peakAvailability"), AvailabilityKey(s.peak_av_drift_availability));
    QJsonArray tracks;
    for (std::size_t i = 0; i < s.track_clocks.size(); ++i) {
        const auto& track = s.track_clocks[i];
        if (!track.last_valid && track.availability == engine::MetricAvailability::Unavailable)
            continue;
        QJsonObject row{{QStringLiteral("trackIndex"), Count(i)},
                        {QStringLiteral("availability"), AvailabilityKey(track.availability)},
                        {QStringLiteral("everAtLimit"), track.ever_at_limit}};
        if (track.last_valid) {
            const auto& last = *track.last_valid;
            row.insert(QStringLiteral("lastValid"), QJsonObject{{QStringLiteral("rawMs"), last.raw_ms},
                                                                {QStringLiteral("residualMs"), last.residual_ms},
                                                                {QStringLiteral("ppm"), last.ppm},
                                                                {QStringLiteral("atLimit"), last.at_limit}});
        }
        tracks.append(row);
    }
    json.insert(QStringLiteral("trackClocks"), tracks);
    json.insert(QStringLiteral("clockSlavingActive"), s.clock_slaving_active);
    json.insert(QStringLiteral("clockSlavingPpm"), Metric(s.clock_slaving_ppm, drift_available));
    json.insert(QStringLiteral("durationSkewMs"), Metric(s.duration_skew_ms, s.duration_skew_availability));
    json.insert(QStringLiteral("durationSkewAvailability"), AvailabilityKey(s.duration_skew_availability));
    return json;
}

QJsonObject QueueJson(const exosnap::engine::QueueDiagnostics& q, const char* identity) {
    const bool available = IsAvailable(q.availability);
    QJsonObject json;
    json.insert(QStringLiteral("identity"), QString::fromLatin1(identity));
    json.insert(QStringLiteral("currentDepth"), Metric(static_cast<double>(q.current_depth), available));
    json.insert(QStringLiteral("peakDepth"), Metric(static_cast<double>(q.peak_depth), available));
    json.insert(QStringLiteral("capacity"), static_cast<double>(q.capacity));
    json.insert(QStringLiteral("bounded"), q.bounded);
    json.insert(QStringLiteral("retainedBytes"),
                Metric(static_cast<double>(q.retained_bytes.value_or(0)), available && q.retained_bytes.has_value()));
    json.insert(QStringLiteral("peakRetainedBytes"), Metric(static_cast<double>(q.peak_retained_bytes.value_or(0)),
                                                            available && q.peak_retained_bytes.has_value()));
    json.insert(QStringLiteral("byteCapacity"),
                Metric(static_cast<double>(q.byte_capacity.value_or(0)), q.byte_capacity.has_value()));
    json.insert(QStringLiteral("droppedItems"), Count(q.dropped_items));
    json.insert(QStringLiteral("availability"), AvailabilityKey(q.availability));
    return json;
}

QJsonObject MuxJson(const exosnap::engine::RecordingDiagnosticsSnapshot& s) {
    const auto& m = s.mux;
    const bool available = IsAvailable(m.availability);
    QJsonObject json;
    json.insert(QStringLiteral("packetsProcessed"), Count(m.packets_processed));
    json.insert(QStringLiteral("bytesWritten"), Count(m.bytes_written));
    json.insert(QStringLiteral("throughputMiBs"), m.throughput_mib_s);

    json.insert(QStringLiteral("latestWriteMs"), Metric(m.latest_write_ms, s.disk.latency_availability));
    json.insert(QStringLiteral("averageWriteMs"), Metric(m.average_write_ms, s.disk.latency_availability));
    json.insert(QStringLiteral("peakWriteMs"), Metric(m.peak_write_ms, s.disk.latency_availability));
    json.insert(QStringLiteral("writeAvailability"), AvailabilityKey(s.disk.latency_availability));

    // Segment-local streaming Matroska reorder window. Unavailable for MP4, which
    // is what `availability` reports.
    json.insert(QStringLiteral("reorderPackets"), Metric(static_cast<double>(m.reorder_packets), available));
    json.insert(QStringLiteral("reorderPacketsPeak"), Metric(static_cast<double>(m.reorder_packets_peak), available));
    json.insert(QStringLiteral("reorderBytes"), Metric(static_cast<double>(m.reorder_bytes), available));
    json.insert(QStringLiteral("reorderBytesPeak"), Metric(static_cast<double>(m.reorder_bytes_peak), available));

    json.insert(QStringLiteral("currentSegment"), static_cast<double>(m.current_segment_index));
    json.insert(QStringLiteral("segmentCount"), static_cast<double>(m.segment_count));
    json.insert(QStringLiteral("splitTransitions"), Count(m.split_transitions));
    json.insert(QStringLiteral("finalizations"), Count(m.finalizations));
    json.insert(QStringLiteral("latestFinalizeMs"), Metric(m.latest_finalize_ms, m.finalizations > 0));
    json.insert(QStringLiteral("failures"), Count(m.failures));

    json.insert(QStringLiteral("processLatestMs"), Metric(m.process_latest_ms, m.process_availability));
    json.insert(QStringLiteral("processAverageMs"), Metric(m.process_average_ms, m.process_availability));
    json.insert(QStringLiteral("processPeakMs"), Metric(m.process_peak_ms, m.process_availability));
    json.insert(QStringLiteral("processAvailability"), AvailabilityKey(m.process_availability));

    json.insert(QStringLiteral("availability"), AvailabilityKey(m.availability));
    return json;
}

QJsonObject DiskJson(const exosnap::engine::RecordingDiagnosticsSnapshot& s) {
    const exosnap::engine::DiskDiagnostics& d = s.disk;
    const bool latency_available = IsAvailable(d.latency_availability);
    QJsonObject json;
    json.insert(QStringLiteral("bytesWritten"), Count(d.bytes_written));
    json.insert(QStringLiteral("throughputMiBs"), d.throughput_mib_s);
    const bool finalized_io = d.finalized_io_segments > 0;
    json.insert(QStringLiteral("finalizedIoSegments"), Count(d.finalized_io_segments));
    json.insert(QStringLiteral("crtWriteTotalMs"), Metric(d.crt_write_total_ms, finalized_io));
    json.insert(QStringLiteral("crtFlushTotalMs"), Metric(d.crt_flush_total_ms, finalized_io));
    json.insert(QStringLiteral("durabilityFlushTotalMs"), Metric(d.durability_flush_total_ms, finalized_io));
    json.insert(QStringLiteral("durabilityFlushFailures"),
                finalized_io ? Count(d.durability_flush_failures) : QJsonValue());
    json.insert(QStringLiteral("latestWriteMs"), Metric(d.latest_write_ms, latency_available));
    json.insert(QStringLiteral("averageWriteMs"), Metric(d.average_write_ms, latency_available));
    json.insert(QStringLiteral("peakWriteMs"), Metric(d.peak_write_ms, latency_available));
    json.insert(QStringLiteral("availability"), AvailabilityKey(d.latency_availability));
    // Drive/root only -- the engine already scrubs the path, and the full output
    // path is not needed to diagnose a slow or full volume.
    json.insert(QStringLiteral("outputTarget"), TextOrNull(d.output_target));
    json.insert(QStringLiteral("writeFailures"), Count(d.write_failures));
    // Negative means unavailable (throughput or free space unknown), which is a
    // real answer and must not serialize as "0 seconds left".
    json.insert(QStringLiteral("fillEtaSeconds"), Metric(s.disk_fill_eta_seconds, s.disk_fill_eta_seconds >= 0.0));
    json.insert(QStringLiteral("latencySemantics"), QStringLiteral("bufferedWriteCall"));
    return json;
}

QJsonObject SplitJson(const exosnap::engine::SplitDiagnostics& sp) {
    QJsonObject json;
    json.insert(QStringLiteral("supported"), sp.split_supported);
    json.insert(QStringLiteral("currentSegment"), static_cast<double>(sp.current_segment));
    json.insert(QStringLiteral("completedSegments"), static_cast<double>(sp.completed_segments));
    json.insert(QStringLiteral("pending"), sp.split_pending);
    json.insert(QStringLiteral("lastTrigger"), SplitTriggerName(sp.last_trigger));
    json.insert(QStringLiteral("lastFinalizeMs"), Metric(sp.last_finalize_ms, sp.completed_segments > 0));
    json.insert(QStringLiteral("failures"), Count(sp.split_failures));
    json.insert(QStringLiteral("secondsUntilAutoSplit"),
                Metric(sp.seconds_until_auto_split, sp.seconds_until_auto_split >= 0.0));
    json.insert(QStringLiteral("availability"), AvailabilityKey(sp.availability));
    return json;
}

QJsonObject NativeTimingJson(const exosnap::engine::VisualStageTiming& timing) {
    const bool available = timing.samples != 0;
    return {{QStringLiteral("availability"),
             QString::fromLatin1(available ? availability::kAvailable : availability::kUnavailable)},
            {QStringLiteral("samples"), Count(timing.samples)},
            {QStringLiteral("latestMs"), Metric(timing.latest_ms, available)},
            {QStringLiteral("averageMs"), available ? QJsonValue(timing.total_ms / timing.samples) : QJsonValue()},
            {QStringLiteral("maximumMs"), Metric(timing.maximum_ms, available)},
            {QStringLiteral("totalMs"), Metric(timing.total_ms, available)}};
}

QJsonObject NativeGamepadJson(const std::optional<exosnap::engine::NativeGamepadDiagnostics>& native) {
    QJsonObject json;
    json.insert(QStringLiteral("availability"),
                QString::fromLatin1(native ? availability::kAvailable : availability::kUnavailable));
    json.insert(QStringLiteral("scope"), QStringLiteral("currentNativeProducerGeneration"));
    json.insert(QStringLiteral("cadence"), QStringLiteral("GUI producer attempts; asynchronous GPU completion"));
    json.insert(QStringLiteral("cpuSemantics"),
                QStringLiteral("GUI elapsed render/update and publication calls, including timestamp submission"));
    json.insert(QStringLiteral("gpuSemantics"),
                QStringLiteral("D3D11 timestamp spans including CPU submission gaps; not isolated GPU busy time"));
    json.insert(QStringLiteral("publishSemantics"),
                QStringLiteral(
                    "All consumer-lane attempts; accepted means at least one lane accepted, not recording delivery"));
    if (!native)
        return json;
    json.insert(QStringLiteral("generation"), Count(native->generation));
    json.insert(QStringLiteral("latestSample100ns"),
                native->render_cpu.samples ? Count(native->latest_sample_100ns) : QJsonValue());
    json.insert(QStringLiteral("renderCpu"), NativeTimingJson(native->render_cpu));
    json.insert(QStringLiteral("renderGpuSpan"), NativeTimingJson(native->render_gpu_span));
    json.insert(QStringLiteral("publishCpu"), NativeTimingJson(native->publish_cpu));
    json.insert(QStringLiteral("publishGpuSpan"), NativeTimingJson(native->publish_gpu_span));
    json.insert(QStringLiteral("acceptedPublications"), Count(native->accepted_publications));
    json.insert(QStringLiteral("noFreeSlotPublications"), Count(native->no_free_slot_publications));
    return json;
}

QJsonObject VisualJson(const RecordingDiagnosticsSnapshot& s) {
    QJsonObject host;
    host.insert(QStringLiteral("availability"),
                QString::fromLatin1(s.visual_runtime ? availability::kAvailable : availability::kUnavailable));
    host.insert(QStringLiteral("scope"), QStringLiteral("runtimeLifetimeAllSourcesAndConsumers"));
    host.insert(QStringLiteral("acceptedCpuImages"),
                s.visual_runtime ? Count(s.visual_runtime->accepted_publications) : QJsonValue());
    host.insert(QStringLiteral("droppedCpuImageAttempts"),
                s.visual_runtime ? Count(s.visual_runtime->dropped_publications) : QJsonValue());
    host.insert(QStringLiteral("busyHostReads"), s.visual_runtime ? Count(s.visual_runtime->busy_reads) : QJsonValue());

    host.insert(QStringLiteral("reservedGpuBytes"), s.visual_runtime && s.visual_runtime->reserved_gpu_bytes
                                                        ? Count(*s.visual_runtime->reserved_gpu_bytes)
                                                        : QJsonValue());
    host.insert(QStringLiteral("reservedGpuBytesScope"),
                QStringLiteral("Logical producer/shared/consumer texture reservations, including pinned retired "
                               "generations; excludes Qt internal textures and driver overhead"));

    QJsonObject sampler;
    sampler.insert(QStringLiteral("availability"),
                   QString::fromLatin1(s.visual_sampler ? availability::kAvailable : availability::kUnavailable));
    sampler.insert(QStringLiteral("scope"), QStringLiteral("recordingSessionVisibleItems"));
    sampler.insert(QStringLiteral("historySamples"),
                   s.visual_sampler ? Count(s.visual_sampler->history_samples) : QJsonValue());
    sampler.insert(QStringLiteral("busyHistoryReads"),
                   s.visual_sampler ? Count(s.visual_sampler->history_busy_reads) : QJsonValue());
    sampler.insert(QStringLiteral("missingHistoryReads"),
                   s.visual_sampler ? Count(s.visual_sampler->history_missing_reads) : QJsonValue());

    QJsonObject sources;
    sources.insert(QStringLiteral("availability"),
                   QString::fromLatin1(s.visual_sources ? availability::kAvailable : availability::kUnavailable));
    sources.insert(QStringLiteral("scope"), QStringLiteral("currentAcceptedScene"));
    QJsonValue rows;
    if (s.visual_sources) {
        QJsonArray entries;
        for (const auto& source : *s.visual_sources) {
            QJsonObject entry;
            entry.insert(QStringLiteral("sourceId"), TextOrNull(source.source_id));
            entry.insert(QStringLiteral("typeId"), TextOrNull(source.type_id));
            QJsonArray items;
            for (const auto& id : source.item_ids)
                items.push_back(QString::fromStdString(id));
            entry.insert(QStringLiteral("itemIds"), items);
            entry.insert(QStringLiteral("runtimeGeneration"),
                         source.runtime_generation ? Count(*source.runtime_generation) : QJsonValue());
            entry.insert(QStringLiteral("requestRevision"),
                         source.request_revision ? Count(*source.request_revision) : QJsonValue());
            QJsonObject provider;
            provider.insert(
                QStringLiteral("availability"),
                QString::fromLatin1(source.provider_phase ? availability::kAvailable : availability::kUnavailable));
            provider.insert(QStringLiteral("phase"),
                            source.provider_phase ? TextOrNull(*source.provider_phase) : QJsonValue());
            provider.insert(QStringLiteral("errorCode"),
                            source.provider_error_code ? Count(*source.provider_error_code) : QJsonValue());
            entry.insert(QStringLiteral("provider"), provider);
            entry.insert(QStringLiteral("nativeGamepad"), NativeGamepadJson(source.native_gamepad));
            entries.push_back(entry);
        }
        rows = entries;
    }
    sources.insert(QStringLiteral("rows"), rows);

    QJsonObject json;
    json.insert(QStringLiteral("host"), host);
    json.insert(QStringLiteral("recordingSampler"), sampler);
    json.insert(QStringLiteral("providerSources"), sources);
    return json;
}

QJsonObject RetainedFramesJson(const exosnap::engine::RecordingDiagnosticsSnapshot& s) {
    QJsonObject json;
    json.insert(QStringLiteral("screenGenerationChanges"), Count(s.screen_generation_changes));
    json.insert(QStringLiteral("webcamGenerationChanges"), Count(s.webcam_generation_changes));
    json.insert(QStringLiteral("cursorOnlyEventsIgnored"), Count(s.cursor_only_capture_events_ignored));
    json.insert(QStringLiteral("phaseRingCursorOnlyEventsIgnored"), Count(s.phase_ring_cursor_only_events_ignored));
    json.insert(QStringLiteral("fullCompositions"), Count(s.full_compositions));
    json.insert(QStringLiteral("reusedYuvFrames"), Count(s.reused_yuv_frames));
    json.insert(QStringLiteral("yuvSlotCopies"), Count(s.yuv_slot_copies));
    json.insert(QStringLiteral("yuvSlotCopiesSkipped"), Count(s.yuv_slot_copies_skipped));
    return json;
}

} // namespace

QJsonObject PipelineSnapshotToJson(const RecordingDiagnosticsSnapshot& snapshot) {
    QJsonObject json = SummaryJson(snapshot);
    if (!snapshot.valid) {
        // Nothing has been measured. Emitting the measurement groups here would
        // hand a reader a complete, entirely zero pipeline -- which reads as a
        // healthy recording that dropped nothing, not as an idle process.
        return json;
    }

    json.insert(QStringLiteral("realFrameLoss"), Count(snapshot.real_frame_loss()));
    QJsonObject pacing;
    pacing.insert(QStringLiteral("outputSlots"), Count(snapshot.pacing.output_slots));
    pacing.insert(QStringLiteral("selectionSamples"), Count(snapshot.pacing.selection_samples));
    pacing.insert(QStringLiteral("affectedSlots"),
                  Metric(static_cast<double>(snapshot.pacing.affected_slots),
                         snapshot.pacing.selection_samples || snapshot.pacing.affected_slots));
    pacing.insert(QStringLiteral("skippedSlots"), Count(snapshot.pacing.skipped_output_slots));
    pacing.insert(QStringLiteral("recentFrameLoss"), Count(snapshot.pacing.recent_frame_loss));
    pacing.insert(QStringLiteral("longestDuplicateRun"), Count(snapshot.pacing.longest_duplicate_run));
    pacing.insert(QStringLiteral("ringMisses"), Count(snapshot.pacing.ring_misses));
    pacing.insert(QStringLiteral("ringOccupancy"), Count(snapshot.pacing.ring_occupancy));
    const auto distribution = [&pacing](const char* name, const exosnap::engine::TimingDistribution& d) {
        if (d.samples == 0) {
            pacing.insert(QLatin1String(name), QStringLiteral("unavailable"));
            return;
        }
        QJsonObject value;
        value.insert(QStringLiteral("p50Ms"), d.p50_ms);
        value.insert(QStringLiteral("p95Ms"), d.p95_ms);
        value.insert(QStringLiteral("p99Ms"), d.p99_ms);
        value.insert(QStringLiteral("samples"), Count(d.samples));
        pacing.insert(QLatin1String(name), value);
    };
    distribution("selectionResidual", snapshot.pacing.selection_residual);
    distribution("absoluteResidual", snapshot.pacing.absolute_residual);
    distribution("selectedFrameAge", snapshot.pacing.selected_frame_age);
    distribution("workerLateness", snapshot.pacing.worker_lateness);
    distribution("submissionCadence", snapshot.pacing.output_cadence);
    json.insert(QStringLiteral("pacingOutcome"), pacing);
    json.insert(QStringLiteral("capture"), CaptureJson(snapshot.capture));
    json.insert(QStringLiteral("sourcePresentation"), SourcePresentationJson(snapshot.capture));
    json.insert(QStringLiteral("captureTiming"), CaptureTimingJson(snapshot.capture));
    json.insert(QStringLiteral("compositor"), CompositorJson(snapshot.compositor));
    json.insert(QStringLiteral("encoder"), EncoderJson(snapshot.video_encoder));
    json.insert(QStringLiteral("encoderInit"), EncoderInitJson(snapshot.encoder_init));
    json.insert(QStringLiteral("videoTiming"), VideoTimingJson(snapshot.video_timing));
    json.insert(QStringLiteral("audio"), AudioJson(snapshot.audio));
    json.insert(QStringLiteral("avTiming"), AvTimingJson(snapshot));
    json.insert(QStringLiteral("videoQueue"), QueueJson(snapshot.video_queue, "encodedMux"));
    json.insert(QStringLiteral("audioQueue"), QueueJson(snapshot.audio_queue, "audioPremux"));
    json.insert(QStringLiteral("mux"), MuxJson(snapshot));
    json.insert(QStringLiteral("disk"), DiskJson(snapshot));
    json.insert(QStringLiteral("split"), SplitJson(snapshot.split));
    const auto& producer = snapshot.video_queue.producer_wait;
    json.insert(QStringLiteral("muxProducerWaitP99Ms"), Metric(producer.p99_ms, producer.samples > 0));
    json.insert(QStringLiteral("retainedFrames"), RetainedFramesJson(snapshot));
    json.insert(QStringLiteral("visual"), VisualJson(snapshot));
    return json;
}

} // namespace exosnap::observability
