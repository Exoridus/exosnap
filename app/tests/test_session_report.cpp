// The session report is the on-disk support artifact for one recording. These
// tests pin the pure builder (deterministic JSON, honest "unavailable" instead of
// fabricated zeros, segment list, error phase, peak drift) and the writer's prune.

#include <gtest/gtest.h>

#include "diagnostics/SessionReport.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace exosnap::diagnostics {
namespace {

SessionReportInputs MakeInputs() {
    SessionReportInputs in;
    in.recording_session_id = QStringLiteral("rec-1234");
    in.launch_session_id = QStringLiteral("launch-abcd");
    in.capture_backend = QStringLiteral("dxgi-od");
    in.bit_depth = 10;
    in.chroma = QStringLiteral("4:2:0");
    in.color_range = QStringLiteral("limited");
    in.hdr_mode = QStringLiteral("tonemap-sdr");

    in.result.succeeded = true;
    in.result.output_path = L"C:/Users/somebody/Videos/ExoSnap_2026.mkv";
    in.result.output_file_bytes = 123456;
    in.result.elapsed_seconds = 42.5;
    in.result.output_width = 1920;
    in.result.output_height = 1080;
    in.result.frame_rate_num = 60;
    in.result.frame_rate_den = 1;
    in.result.cfr = true;
    in.result.container = exosnap::engine::Container::Matroska;
    in.result.video_codec = exosnap::engine::VideoCodec::Av1;
    in.result.audio_codec = exosnap::engine::AudioCodec::Opus;
    in.output_filename = QStringLiteral("ExoSnap_2026.mkv");

    in.has_snapshot = true;
    auto& s = in.snapshot;
    s.capture.frames_dropped_cfr = 3;
    s.capture.frames_dropped_processing_failure = 7;
    s.capture.frames_duplicated = 5;
    s.video_encoder.frames_submitted = 2540;
    s.video_encoder.frames_encoded = 2540;
    s.duration_skew_ms = 12.0;
    s.duration_skew_availability = exosnap::engine::MetricAvailability::Available;
    s.av_drift_ms = -4.0;
    s.av_drift_availability = exosnap::engine::MetricAvailability::Available;
    s.peak_av_drift_ms = 9.0;
    s.peak_av_drift_availability = exosnap::engine::MetricAvailability::Available;
    s.av_drift_raw_ms = -14.0;
    s.clock_slaving_ppm = 120.0;
    s.clock_slaving_active = true;
    s.elapsed_seconds = 42.5;
    s.capture.target_fps = 60.0;
    s.capture.frames_emitted = 2540;
    s.capture.frame_interval_ms = 16.7;
    s.capture.interval_observed = exosnap::engine::MetricAvailability::Unavailable;
    s.audio.track_count = 2;
    s.audio.degraded_sources = 1;
    s.audio.source_degraded = true;
    s.audio.source_degraded_occurred = true;
    s.audio.resampler_drain_recorded = {true, true, false};
    s.audio.resampler_drained_frames = {441, 0, 0};
    s.audio.resampler_undrained_frames = {0, 0, 0};
    s.encoder_init.valid = true;
    s.encoder_init.codec = exosnap::engine::VideoCodec::Av1;
    s.encoder_init.backend_preset = "P5";
    s.encoder_init.rc_mode = exosnap::engine::RateControlMode::VariableBitrate;
    s.encoder_init.target_bitrate_kbps = 20000;
    s.encoder_init.gop_length = 120;
    return in;
}

QJsonObject Parse(const QByteArray& bytes) {
    return QJsonDocument::fromJson(bytes).object();
}

TEST(SessionReport, CarriesIdsFormatAndConfig) {
    const QJsonObject o = Parse(BuildSessionReportJson(MakeInputs()));
    EXPECT_EQ(o[QStringLiteral("recording_session_id")].toString(), QStringLiteral("rec-1234"));
    EXPECT_EQ(o[QStringLiteral("launch_session_id")].toString(), QStringLiteral("launch-abcd"));
    EXPECT_TRUE(o[QStringLiteral("succeeded")].toBool());
    EXPECT_EQ(o[QStringLiteral("output_filename")].toString(), QStringLiteral("ExoSnap_2026.mkv"));

    const QJsonObject fmt = o[QStringLiteral("output_format")].toObject();
    EXPECT_EQ(fmt[QStringLiteral("container")].toString(), QStringLiteral("MKV"));
    EXPECT_EQ(fmt[QStringLiteral("video_codec")].toString(), QStringLiteral("AV1"));
    EXPECT_EQ(fmt[QStringLiteral("audio_codec")].toString(), QStringLiteral("Opus"));

    const QJsonObject cfg = o[QStringLiteral("config")].toObject();
    EXPECT_EQ(cfg[QStringLiteral("capture_backend")].toString(), QStringLiteral("dxgi-od"));
    EXPECT_EQ(cfg[QStringLiteral("bit_depth")].toInt(), 10);
}

TEST(SessionReport, PreservesWriteFailuresSeparatelyFromMuxFailures) {
    auto in = MakeInputs();
    in.snapshot.disk.write_failures = 2;
    in.snapshot.mux.failures = 3;
    const auto counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("write_failures")].toInt(), 2);
    EXPECT_EQ(counters[QStringLiteral("mux_failures")].toInt(), 3);
}

TEST(SessionReport, CarriesEncoderInitAndPeakDrift) {
    const QJsonObject o = Parse(BuildSessionReportJson(MakeInputs()));
    const QJsonObject enc = o[QStringLiteral("encoder_init")].toObject();
    EXPECT_EQ(enc[QStringLiteral("preset")].toString(), QStringLiteral("P5"));
    EXPECT_EQ(enc[QStringLiteral("rate_control")].toString(), QStringLiteral("VBR"));
    EXPECT_EQ(enc[QStringLiteral("gop_length")].toInt(), 120);

    const QJsonObject counters = o[QStringLiteral("counters")].toObject();
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("peak_av_drift_ms")].toDouble(), 9.0);
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("duration_skew_ms")].toDouble(), 12.0);
}

TEST(SessionReport, ACutShortEncoderFlushIsReportedWithTheFramesItLeftBehind) {
    // A file finalised after a partial drain plays, seeks and looks complete; the
    // report is the only place the missing tail is visible at all.
    SessionReportInputs in = MakeInputs();
    in.snapshot.video_encoder.flush_incomplete = true;
    in.snapshot.video_encoder.undrained_frames = 5;
    in.snapshot.video_encoder.audio_packets_trimmed_at_split = 3;
    const QJsonObject counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_TRUE(counters[QStringLiteral("encoder_flush_incomplete")].toBool());
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("encoder_undrained_frames")].toDouble(), 5.0);
    // Audio a split could not place. The file plays and looks whole, so the
    // report is the only place this is visible.
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("audio_packets_trimmed_at_split")].toDouble(), 3.0);

    // And the ordinary case is an explicit false with zero, not an absent key: a
    // reader must be able to tell "complete" from "nobody recorded the outcome".
    const QJsonObject clean = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("counters")].toObject();
    ASSERT_TRUE(clean.contains(QStringLiteral("encoder_flush_incomplete")));
    EXPECT_FALSE(clean[QStringLiteral("encoder_flush_incomplete")].toBool());
    EXPECT_DOUBLE_EQ(clean[QStringLiteral("encoder_undrained_frames")].toDouble(), 0.0);
    ASSERT_TRUE(clean.contains(QStringLiteral("audio_packets_trimmed_at_split")));
    EXPECT_DOUBLE_EQ(clean[QStringLiteral("audio_packets_trimmed_at_split")].toDouble(), 0.0);
}

TEST(SessionReport, UnavailableInsteadOfFakeZero) {
    SessionReportInputs in = MakeInputs();
    in.snapshot.duration_skew_availability = exosnap::engine::MetricAvailability::Unavailable;
    in.snapshot.peak_av_drift_availability = exosnap::engine::MetricAvailability::Unavailable;
    const QJsonObject counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("duration_skew_ms")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(counters[QStringLiteral("peak_av_drift_ms")].toString(), QStringLiteral("unavailable"));
}

TEST(SessionReport, FaultedDriftIsNotReportedAsMerelyUnavailable) {
    // The soak gate reads these counters. "unavailable" for a measurement that
    // arrived and was impossible would hide exactly the fault the gate exists
    // to notice, and every drift-derived counter must carry the same word --
    // they all come from the same track.
    SessionReportInputs in = MakeInputs();
    in.snapshot.av_drift_availability = exosnap::engine::MetricAvailability::Faulted;
    const QJsonObject counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("av_drift_ms")].toString(), QStringLiteral("faulted"));
    EXPECT_EQ(counters[QStringLiteral("av_drift_raw_ms")].toString(), QStringLiteral("faulted"));
    EXPECT_EQ(counters[QStringLiteral("clock_slaving_ppm")].toString(), QStringLiteral("faulted"));
    EXPECT_EQ(counters[QStringLiteral("clock_slaving_compensation_ms")].toString(), QStringLiteral("faulted"));
}

TEST(SessionReport, NoSnapshotYieldsUnavailableSections) {
    SessionReportInputs in = MakeInputs();
    in.has_snapshot = false;
    const QJsonObject o = Parse(BuildSessionReportJson(in));
    EXPECT_EQ(o[QStringLiteral("counters")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(o[QStringLiteral("encoder_init")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(o[QStringLiteral("audio")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(o[QStringLiteral("video_pacing")].toString(), QStringLiteral("unavailable"));
}

TEST(SessionReport, CarriesWindowCaptureStallEpisodes) {
    // QCR-804: after the recording ended, the file itself cannot tell its owner
    // that the picture was frozen for part of it. The report can.
    SessionReportInputs in = MakeInputs();
    in.window_capture_stall_episodes = 2;
    const QJsonObject stall = Parse(BuildSessionReportJson(in))[QStringLiteral("window_capture_stall")].toObject();
    EXPECT_EQ(stall[QStringLiteral("episodes")].toInt(), 2);
    EXPECT_TRUE(stall[QStringLiteral("detected")].toBool());
}

TEST(SessionReport, CleanSessionStatesTheAbsenceOfACaptureStall) {
    // The zero is emitted too: an absent key would read as "this build cannot
    // check", which is a different (and wrong) answer.
    const QJsonObject o = Parse(BuildSessionReportJson(MakeInputs()));
    ASSERT_TRUE(o.contains(QStringLiteral("window_capture_stall")));
    const QJsonObject stall = o[QStringLiteral("window_capture_stall")].toObject();
    EXPECT_EQ(stall[QStringLiteral("episodes")].toInt(), 0);
    EXPECT_FALSE(stall[QStringLiteral("detected")].toBool());
}

TEST(SessionReport, CaptureStallIsReportedWithoutASnapshot) {
    // The stall count is independent of the engine snapshot, so a session that
    // failed before producing one still reports it.
    SessionReportInputs in = MakeInputs();
    in.has_snapshot = false;
    in.window_capture_stall_episodes = 1;
    const QJsonObject stall = Parse(BuildSessionReportJson(in))[QStringLiteral("window_capture_stall")].toObject();
    EXPECT_TRUE(stall[QStringLiteral("detected")].toBool());
}

TEST(SessionReport, CarriesRawDriftAndClockSlaving) {
    // A soak run has to be able to tell "slaving corrected a lot, little residual
    // remained" from "nothing was corrected": raw drift, the ppm the controller
    // ended on, and the applied compensation (raw - residual) are all reported.
    const QJsonObject counters = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("counters")].toObject();
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("av_drift_raw_ms")].toDouble(), -14.0);
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("clock_slaving_ppm")].toDouble(), 120.0);
    EXPECT_DOUBLE_EQ(counters[QStringLiteral("clock_slaving_compensation_ms")].toDouble(), -10.0); // -14 - (-4)
    EXPECT_TRUE(counters[QStringLiteral("clock_slaving_active")].toBool());
}

TEST(SessionReport, PhysicalClockReadingsKeepIndependentAvailabilityAndMeasuredZero) {
    auto in = MakeInputs();
    auto& meters = in.last_audio_meters.physical;
    meters.resize(3);
    meters[0].clock_id.bytes[0] = 1;
    auto& sources = in.last_audio_meters.sources;
    sources.resize(3);
    sources[0].clock_id = sources[2].clock_id = meters[0].clock_id;
    meters[0].available = true;
    meters[0].clock_quality = engine::AudioMeterClockQuality::Measured;
    meters[0].compensation_ppm = 55;
    meters[1].clock_quality = engine::AudioMeterClockQuality::Degraded;
    meters[1].residual_ms = 35;
    const auto counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    const auto rows = counters[QStringLiteral("last_physical_clock_readings")].toArray();
    ASSERT_EQ(rows.size(), 3);
    EXPECT_EQ(rows[0].toObject()["source_indices"].toArray(), (QJsonArray{0, 2}));
    EXPECT_TRUE(rows[1].toObject()["source_indices"].toArray().isEmpty());
    EXPECT_EQ(rows[0].toObject()["residual_ms"].toDouble(-1), 0);
    EXPECT_EQ(rows[0].toObject()["compensation_ppm"].toDouble(), 55);
    EXPECT_EQ(rows[1].toObject()["residual_ms"].toString(), "faulted");
    EXPECT_EQ(rows[2].toObject()["compensation_ppm"].toString(), "unavailable");
}

TEST(SessionReport, ClockSlavingFollowsDriftAvailability) {
    // Raw drift and ppm come from the same track av_drift_ms is taken from, so an
    // unmeasured drift must not be published as a fabricated 0 ppm.
    SessionReportInputs in = MakeInputs();
    in.snapshot.av_drift_availability = exosnap::engine::MetricAvailability::Unavailable;
    const QJsonObject counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("av_drift_ms")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(counters[QStringLiteral("av_drift_raw_ms")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(counters[QStringLiteral("clock_slaving_ppm")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(counters[QStringLiteral("clock_slaving_compensation_ms")].toString(), QStringLiteral("unavailable"));
}

TEST(SessionReport, CarriesAudioDegradationAndResamplerDrain) {
    const QJsonObject audio = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("audio")].toObject();
    EXPECT_EQ(audio[QStringLiteral("track_count")].toInt(), 2);
    EXPECT_EQ(audio[QStringLiteral("degraded_sources_at_end")].toInt(), 1);
    EXPECT_TRUE(audio[QStringLiteral("degraded_occurred")].toBool());

    // One entry per configured track, never per array slot.
    const QJsonArray drain = audio[QStringLiteral("resampler_drain")].toArray();
    ASSERT_EQ(drain.size(), 2);
    EXPECT_EQ(drain[0].toObject()[QStringLiteral("track")].toInt(), 0);
    EXPECT_EQ(drain[0].toObject()[QStringLiteral("drained_frames")].toInt(), 441);
    EXPECT_EQ(drain[0].toObject()[QStringLiteral("undrained_frames")].toInt(), 0);
    EXPECT_EQ(drain[1].toObject()[QStringLiteral("drained_frames")].toInt(), 0);
}

TEST(SessionReport, ResamplerDrainIsUnavailableWhenTheDrainNeverRan) {
    // A failed session (or a worker that missed its join) never reaches the drain,
    // so its counters sit at their initial 0. Printing 0/0 would claim a clean
    // drain that never happened — same honest-diagnostics rule as the metrics above.
    SessionReportInputs in = MakeInputs();
    in.result.succeeded = false;
    in.snapshot.audio.resampler_drain_recorded = {false, false, false};
    const QJsonArray drain = Parse(BuildSessionReportJson(in))[QStringLiteral("audio")]
                                 .toObject()[QStringLiteral("resampler_drain")]
                                 .toArray();
    ASSERT_EQ(drain.size(), 2);
    for (const auto& entry : drain) {
        EXPECT_EQ(entry.toObject()[QStringLiteral("drained_frames")].toString(), QStringLiteral("unavailable"));
        EXPECT_EQ(entry.toObject()[QStringLiteral("undrained_frames")].toString(), QStringLiteral("unavailable"));
    }
}

TEST(SessionReport, ResamplerDrainIsPerTrackAvailable) {
    // One track drained, the other died before its drain: the healthy track keeps
    // its figure instead of being suppressed with the broken one.
    SessionReportInputs in = MakeInputs();
    in.snapshot.audio.resampler_drain_recorded = {true, false, false};
    const QJsonArray drain = Parse(BuildSessionReportJson(in))[QStringLiteral("audio")]
                                 .toObject()[QStringLiteral("resampler_drain")]
                                 .toArray();
    ASSERT_EQ(drain.size(), 2);
    EXPECT_EQ(drain[0].toObject()[QStringLiteral("drained_frames")].toInt(), 441);
    EXPECT_EQ(drain[1].toObject()[QStringLiteral("drained_frames")].toString(), QStringLiteral("unavailable"));
}

TEST(SessionReport, ResamplerDrainReportsUndrainedTail) {
    SessionReportInputs in = MakeInputs();
    in.snapshot.audio.resampler_undrained_frames = {17, 0, 0};
    const QJsonArray drain = Parse(BuildSessionReportJson(in))[QStringLiteral("audio")]
                                 .toObject()[QStringLiteral("resampler_drain")]
                                 .toArray();
    ASSERT_GE(drain.size(), 1);
    EXPECT_EQ(drain[0].toObject()[QStringLiteral("undrained_frames")].toInt(), 17);
}

TEST(SessionReport, AudioSectionSurvivesAnUnconfiguredTrackCount) {
    // A failure before the audio plan reached the engine leaves track_count 0 —
    // the section must then be empty, not a fabricated three-track list.
    SessionReportInputs in = MakeInputs();
    in.snapshot.audio.track_count = 0;
    const QJsonObject audio = Parse(BuildSessionReportJson(in))[QStringLiteral("audio")].toObject();
    EXPECT_EQ(audio[QStringLiteral("track_count")].toInt(), 0);
    EXPECT_TRUE(audio[QStringLiteral("resampler_drain")].toArray().isEmpty());
}

TEST(SessionReport, CarriesVideoPacing) {
    const QJsonObject pacing = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("video_pacing")].toObject();
    EXPECT_TRUE(pacing[QStringLiteral("cfr")].toBool());
    EXPECT_DOUBLE_EQ(pacing[QStringLiteral("target_fps")].toDouble(), 60.0);
    // Whole-session average (2540 emitted / 42.5 s), not the terminal snapshot's
    // instantaneous rate — that one would measure the finalize gap.
    EXPECT_NEAR(pacing[QStringLiteral("average_emitted_fps")].toDouble(), 2540.0 / 42.5, 1e-9);
    // CFR capture observes no interval; it must say so instead of echoing the target.
    EXPECT_EQ(pacing[QStringLiteral("frame_interval_ms")].toString(), QStringLiteral("unavailable"));

    // The pacing outcome keeps its existing home (no renames, no duplication).
    const QJsonObject counters = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("frames_duplicated")].toInt(), 5);
    EXPECT_EQ(counters[QStringLiteral("frames_dropped")].toObject()[QStringLiteral("cfr")].toInt(), 3);
    // Frames lost to a failed conversion are their own bucket, so a report can tell
    // benign pacing apart from picture the session actually lost.
    EXPECT_EQ(counters[QStringLiteral("frames_dropped")].toObject()[QStringLiteral("processing_failure")].toInt(), 7);
}

TEST(SessionReport, VfrEncoderHeartbeatsStaySeparateFromCfrDuplicates) {
    auto inputs = MakeInputs();
    inputs.snapshot.capture.vfr_encoder_heartbeats = 72;
    const auto counters = Parse(BuildSessionReportJson(inputs))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("frames_duplicated")].toInt(), 5);
    EXPECT_EQ(counters[QStringLiteral("vfr_encoder_heartbeats")].toInt(), 72);
}

TEST(SessionReport, KeyframePredictionMismatchesAreReported) {
    // Warn-only during the recording, so the end-of-session total is the only
    // place a soak run can see the enforced keyframe cadence diverged at all.
    SessionReportInputs in = MakeInputs();
    in.snapshot.video_encoder.keyframe_prediction_mismatches = 7;
    const QJsonObject counters = Parse(BuildSessionReportJson(in))[QStringLiteral("counters")].toObject();
    EXPECT_EQ(counters[QStringLiteral("encoder_keyframe_prediction_mismatches")].toInt(), 7);
}

TEST(SessionReport, CleanSessionReportsZeroKeyframePredictionMismatches) {
    // A clean session must print an explicit 0, not omit the key: a missing key
    // is indistinguishable from an older report that never carried the counter.
    const QJsonObject counters = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("counters")].toObject();
    ASSERT_TRUE(counters.contains(QStringLiteral("encoder_keyframe_prediction_mismatches")));
    EXPECT_EQ(counters[QStringLiteral("encoder_keyframe_prediction_mismatches")].toInt(), 0);
}

TEST(SessionReport, OutputTsMismatchesAreNotReportedUnderAnyName) {
    // The outputTimeStamp check aborts the encode before the packet is filled
    // in, so its counter is structurally always 0. Reporting it would advertise
    // a check that had a chance to fire. Scan every counter key rather than
    // guessing one spelling, so the omission holds however it gets named.
    const QJsonObject counters = Parse(BuildSessionReportJson(MakeInputs()))[QStringLiteral("counters")].toObject();
    for (auto it = counters.begin(); it != counters.end(); ++it) {
        EXPECT_FALSE(it.key().contains(QStringLiteral("output_ts"), Qt::CaseInsensitive))
            << "counters key '" << it.key().toStdString()
            << "' reports the outputTimeStamp mismatch counter, which can never be non-zero "
               "(the mismatch aborts the encode).";
    }
}

TEST(SessionReport, PacingAverageIsUnavailableWithoutElapsedTime) {
    // An immediate failure has no elapsed time to divide by — no fabricated 0 fps.
    SessionReportInputs in = MakeInputs();
    in.snapshot.elapsed_seconds = 0.0;
    const QJsonObject pacing = Parse(BuildSessionReportJson(in))[QStringLiteral("video_pacing")].toObject();
    EXPECT_EQ(pacing[QStringLiteral("average_emitted_fps")].toString(), QStringLiteral("unavailable"));
}

TEST(SessionReport, ObservedFrameIntervalIsReportedOnVfr) {
    SessionReportInputs in = MakeInputs();
    in.snapshot.capture.interval_observed = exosnap::engine::MetricAvailability::Available;
    const QJsonObject pacing = Parse(BuildSessionReportJson(in))[QStringLiteral("video_pacing")].toObject();
    EXPECT_DOUBLE_EQ(pacing[QStringLiteral("frame_interval_ms")].toDouble(), 16.7);
}

TEST(SessionReport, SegmentsAndErrorPhase) {
    SessionReportInputs in = MakeInputs();
    in.result.succeeded = false;
    in.result.error_phase = L"VideoEncode";
    in.result.hresult_text = L"0x80004005";
    in.result.error_detail = L"Output open failed: \"D:/Private Folder/\u00e9tude.mkv\"";
    CompletedRecordingSegment seg;
    seg.index = 0;
    seg.duration_seconds = 30.0;
    seg.file_size_bytes = 5000;
    seg.succeeded = true;
    in.result.segments.push_back(seg);

    const QJsonObject o = Parse(BuildSessionReportJson(in));
    const QJsonArray segments = o[QStringLiteral("segments")].toArray();
    ASSERT_EQ(segments.size(), 1);
    EXPECT_DOUBLE_EQ(segments[0].toObject()[QStringLiteral("duration_seconds")].toDouble(), 30.0);
    EXPECT_TRUE(segments[0].toObject()[QStringLiteral("finalized")].toBool());

    const QJsonObject err = o[QStringLiteral("error")].toObject();
    EXPECT_EQ(err[QStringLiteral("phase")].toString(), QStringLiteral("VideoEncode"));
    EXPECT_EQ(err[QStringLiteral("hresult")].toString(), QStringLiteral("0x80004005"));
    EXPECT_FALSE(err.contains(QStringLiteral("detail")));
}

TEST(SessionReport, DeterministicForFixedInputs) {
    const auto a = BuildSessionReportJson(MakeInputs());
    const auto b = BuildSessionReportJson(MakeInputs());
    EXPECT_EQ(a, b);
}

TEST(SessionReport, WriterUsesTheSessionIdAndPrunesToKeepN) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString reports_dir = tmp.path() + QStringLiteral("/reports");

    // The writer names the file after the provided id (no store involved), so the
    // id set unconditionally by the coordinator is what identifies the report.
    SessionReportInputs in = MakeInputs();
    in.recording_session_id = QStringLiteral("only-id");
    QString written;
    ASSERT_TRUE(WriteSessionReport(reports_dir, in, /*keep_n=*/10, &written));
    EXPECT_TRUE(written.endsWith(QStringLiteral("session-only-id.json")));

    // Write 12 distinct reports; prune must leave exactly keep_n = 10.
    for (int i = 0; i < 12; ++i) {
        SessionReportInputs each = MakeInputs();
        each.recording_session_id = QStringLiteral("rec-%1").arg(i);
        ASSERT_TRUE(WriteSessionReport(reports_dir, each, /*keep_n=*/10));
    }
    const int remaining = QDir(reports_dir).entryList({QStringLiteral("session-*.json")}, QDir::Files).size();
    EXPECT_EQ(remaining, 10);
}

// ── The frozen session ledger ───────────────────────────────────────────────────

namespace {

LedgerEntry MakeLedgerEntry() {
    LedgerEntry entry;
    entry.id = "rec.001";
    entry.title = "VRR / refresh-induced judder detected";
    entry.worst = 11.4;
    entry.budget = 8.0;
    entry.unit = "ms";
    entry.worst_text = "Measured present jitter 11.4 ms during CFR capture";
    entry.count = 2;
    entry.first_seen_s = 12.0;
    entry.last_seen_s = 38.5;
    entry.total_active_s = 9.5;
    entry.occurrences = {{12.0, 18.0, 11.4}, {35.0, 38.5, 9.2}};
    return entry;
}

} // namespace

TEST(SessionReport, CarriesTheFrozenLedgerWithItsOccurrences) {
    SessionReportInputs in = MakeInputs();
    in.ledger = {MakeLedgerEntry()};
    const QJsonObject o = Parse(BuildSessionReportJson(in));

    const QJsonArray ledger = o[QStringLiteral("ledger")].toArray();
    ASSERT_EQ(ledger.size(), 1);
    const QJsonObject e = ledger.at(0).toObject();
    EXPECT_EQ(e[QStringLiteral("id")].toString(), QStringLiteral("rec.001"));
    EXPECT_EQ(e[QStringLiteral("title")].toString(), QStringLiteral("VRR / refresh-induced judder detected"));
    EXPECT_EQ(e[QStringLiteral("count")].toInt(), 2);
    EXPECT_DOUBLE_EQ(e[QStringLiteral("first_seen_s")].toDouble(), 12.0);
    EXPECT_DOUBLE_EQ(e[QStringLiteral("last_seen_s")].toDouble(), 38.5);
    EXPECT_DOUBLE_EQ(e[QStringLiteral("total_active_s")].toDouble(), 9.5);
    EXPECT_DOUBLE_EQ(e[QStringLiteral("worst")].toDouble(), 11.4);
    EXPECT_DOUBLE_EQ(e[QStringLiteral("budget")].toDouble(), 8.0);
    EXPECT_EQ(e[QStringLiteral("unit")].toString(), QStringLiteral("ms"));

    const QJsonArray occurrences = e[QStringLiteral("occurrences")].toArray();
    ASSERT_EQ(occurrences.size(), 2);
    EXPECT_DOUBLE_EQ(occurrences.at(0).toObject()[QStringLiteral("start_s")].toDouble(), 12.0);
    EXPECT_DOUBLE_EQ(occurrences.at(0).toObject()[QStringLiteral("end_s")].toDouble(), 18.0);
    EXPECT_DOUBLE_EQ(occurrences.at(1).toObject()[QStringLiteral("worst")].toDouble(), 9.2);
}

TEST(SessionReport, ACleanSessionCarriesNoLedgerKeyAtAll) {
    // An empty array and "this build has no ledger" would read the same to a
    // support reader; the absent key is the honest one.
    const QJsonObject o = Parse(BuildSessionReportJson(MakeInputs()));
    EXPECT_FALSE(o.contains(QStringLiteral("ledger")));
}

TEST(SessionReport, ALedgerEntryWithoutANumberReportsTheWordAndNotAZero) {
    SessionReportInputs in = MakeInputs();
    LedgerEntry entry = MakeLedgerEntry();
    entry.worst.reset();
    entry.budget.reset();
    entry.occurrences = {{1.0, 2.0, {}}};
    in.ledger = {entry};
    const QJsonObject e = Parse(BuildSessionReportJson(in))[QStringLiteral("ledger")].toArray().at(0).toObject();
    EXPECT_EQ(e[QStringLiteral("worst")].toString(), QStringLiteral("unavailable"));
    EXPECT_EQ(e[QStringLiteral("budget")].toString(), QStringLiteral("unavailable"));
    const auto occurrence = e[QStringLiteral("occurrences")].toArray().at(0).toObject();
    EXPECT_EQ(occurrence[QStringLiteral("worst")].toString(), QStringLiteral("unavailable"));
}

} // namespace
} // namespace exosnap::diagnostics

TEST(SessionReportOutcomes, PacingAndCompensationAreSeparateFromIncidents) {
    using namespace exosnap::diagnostics;
    SessionReportInputs in;
    in.has_snapshot = true;
    in.snapshot.valid = true;
    in.snapshot.pacing.output_slots = 120;
    in.snapshot.pacing.affected_slots = 0;
    in.snapshot.capture.frames_dropped_coalesced = 200;
    in.snapshot.capture.frames_dropped_ring_eviction = 3;
    LedgerEntry fact;
    fact.id = "rec.pacing.compensated";
    fact.compensation = "Output slots unaffected";
    fact.count = 2;
    in.compensated.push_back(fact);
    const auto json = QJsonDocument::fromJson(BuildSessionReportJson(in)).object();
    EXPECT_FALSE(json.contains("ledger"));
    EXPECT_EQ(json.value("compensated_conditions").toArray().size(), 1);
    EXPECT_EQ(json.value("counters").toObject().value("real_frame_loss").toInt(), 0);
    EXPECT_EQ(json.value("video_pacing").toObject().value("affected_slots").toString(), "unavailable");
    in.snapshot.pacing.selection_samples = 1;
    const auto measured = QJsonDocument::fromJson(BuildSessionReportJson(in)).object();
    EXPECT_EQ(measured.value("video_pacing").toObject().value("affected_slots").toInt(-1), 0);
    EXPECT_EQ(json.value("video_pacing").toObject().value("selection_residual").toString(), "unavailable");
}
