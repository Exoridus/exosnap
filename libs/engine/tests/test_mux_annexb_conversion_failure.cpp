// Annex-B -> avcC/hvcC sample conversion failures must fail the recording.
//
// The Matroska track header carries an avcC / hvcC CodecPrivate, so every
// H.264 / HEVC sample written into that track must be length-prefixed. When the
// per-packet conversion fails, the muxer used to fall back to the raw Annex-B
// bytes: the resulting file's samples contradict its own track header, players
// reject it, and the session still reported success. These tests pin the
// loud-failure behavior instead — a conversion failure is recorded as a Mux
// phase failure, exactly like a writer I/O error.

#include <gtest/gtest.h>

#include "annexb_to_avcc.h"
#include "exosnap/engine/codec_types.h"
#include "exosnap/engine/error_types.h"
#include "exosnap/engine/packet_types.h"
#include "exosnap/engine/pipeline_diagnostics.h"
#include "exosnap/engine/recorder_session.h"
#include "matroska_stream_writer.h"
#include "mux_queue.h"
#include "mux_thread.h"
#include "pipeline_diagnostics_aggregator.h"
#include "session_internal.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

#include "test_unique_temp.h"

namespace {

using exosnap::engine::EncodedVideoPacket;
using exosnap::engine::ErrorPhase;
using exosnap::engine::MuxItem;
using exosnap::engine::MuxThread;
using exosnap::engine::SessionState;
using exosnap::engine::VideoCodec;
using exosnap::engine::VideoEosSentinel;

// Minimal well-formed Annex-B access unit: SPS (type 7), PPS (type 8), IDR
// (type 5). Enough for both the avcC builder and the per-packet converter.
std::vector<uint8_t> MakeAnnexBAccessUnit() {
    return {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x28, // SPS
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80, // PPS
        0x00, 0x00, 0x00, 0x01, 0x65, 0x11, 0x22, 0x33, // IDR slice
    };
}

// Prepares an H.264 session state whose mux thread can open a real segment file.
std::shared_ptr<SessionState> MakeH264State(const std::filesystem::path& out_path) {
    auto state = std::make_shared<SessionState>();
    state->config.output_path = out_path;
    state->config.container = exosnap::engine::Container::Matroska; // H.264 is not a WebM codec
    state->config.video_codec = VideoCodec::H264;
    state->config.frame_rate_num = 60;
    state->config.frame_rate_den = 1;
    state->audio_track_count = 0;
    state->encode_width = 640;
    state->encode_height = 360;

    const std::vector<uint8_t> au = MakeAnnexBAccessUnit();
    std::vector<uint8_t> sps_pps;
    EXPECT_TRUE(exosnap::engine::annexb::ExtractH264SpsAndPps(au.data(), au.size(), sps_pps));
    state->premux.PublishVideo(VideoCodec::H264, sps_pps);
    return state;
}

void PushVideo(SessionState& state, std::vector<uint8_t> bytes, uint64_t pts_ns) {
    EncodedVideoPacket pkt;
    pkt.bytes = std::move(bytes);
    pkt.pts_ns = pts_ns;
    pkt.keyframe = true;
    MuxItem item;
    item.payload = std::move(pkt);
    ASSERT_EQ(state.PushMuxItem(std::move(item)), exosnap::engine::MuxQueueWait::Ready);
    state.mux_queue.NotifyStop();
}

void PushVideoEos(SessionState& state) {
    state.mux_queue.PushSentinel(VideoEosSentinel{});
}

auto Snapshot(SessionState& state) {
    using exosnap::engine::DiagnosticsLifecycle;
    return state.diagnostics.BuildSnapshot(
        std::chrono::steady_clock::now(), state.stats,
        state.HasFailure() ? DiagnosticsLifecycle::Failed : DiagnosticsLifecycle::Completed, 2.0);
}

void RemoveQuietly(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

TEST(MuxAnnexBConversionFailure, UnconvertibleH264PacketFailsTheRecording) {
    const std::filesystem::path out = exosnap_test::UniqueTempPath("mux_annexb_fail.mkv");
    auto state = MakeH264State(out);

    auto mux = std::make_shared<MuxThread>(state);
    mux->Start();

    // No start code anywhere: ConvertAnnexBToAvcc finds no NAL units and fails.
    PushVideo(*state, {0xDE, 0xAD, 0xBE, 0xEF}, 0);
    PushVideoEos(*state);

    ASSERT_TRUE(mux->Join(10000));

    ASSERT_TRUE(state->HasFailure());
    EXPECT_EQ(state->FailureSnapshot()->error_phase, ErrorPhase::Mux);
    EXPECT_NE(state->FailureSnapshot()->error_detail.find("Annex-B"), std::string::npos);
    const auto snapshot = Snapshot(*state);
    EXPECT_EQ(snapshot.mux.failures, 1u);
    EXPECT_EQ(snapshot.disk.write_failures, 0u);

    RemoveQuietly(out);
}

TEST(MuxAnnexBConversionFailure, ConvertibleH264PacketKeepsTheRecordingHealthy) {
    const std::filesystem::path out = exosnap_test::UniqueTempPath("mux_annexb_ok.mkv");
    auto state = MakeH264State(out);

    auto mux = std::make_shared<MuxThread>(state);
    mux->Start();

    PushVideo(*state, MakeAnnexBAccessUnit(), 0);
    PushVideoEos(*state);

    ASSERT_TRUE(mux->Join(10000));

    EXPECT_FALSE(state->HasFailure());

    RemoveQuietly(out);
}

TEST(MuxOutputFailure, HeaderWriteFailureIsCountedBeforeTheSegmentOpens) {
    using exosnap::engine::OutputIoOperation;
    const auto out = exosnap_test::UniqueTempPath("mux_header_failure.mkv");
    auto state = MakeH264State(out);
    state->output_io_failure = [](OutputIoOperation op) { return op == OutputIoOperation::PayloadWrite; };
    auto mux = std::make_shared<MuxThread>(state);
    mux->Start();
    PushVideoEos(*state);
    ASSERT_TRUE(mux->Join(10000));
    ASSERT_TRUE(state->HasFailure());
    const auto snapshot = Snapshot(*state);
    EXPECT_EQ(snapshot.mux.failures, 1u);
    EXPECT_EQ(snapshot.disk.write_failures, 1u);
    EXPECT_EQ(snapshot.disk.finalized_io_segments, 0u);
    RemoveQuietly(out);
}

TEST(MuxOutputFailure, MaterialFailuresReachTheSessionBeforeTheSegmentCallback) {
    using exosnap::engine::OutputIoOperation;
    struct Observations {
        bool failed_at_close = false;
        bool failed_at_callback = false;
        std::vector<exosnap::engine::CompletedSegment> segments;
    };
    for (const auto operation :
         {OutputIoOperation::ClusterWrite, OutputIoOperation::TrailerWrite, OutputIoOperation::CrtFlush,
          OutputIoOperation::Close, OutputIoOperation::DurabilityFlush}) {
        SCOPED_TRACE(static_cast<int>(operation));
        const auto out = exosnap_test::UniqueTempPath("mux_io_failure.mkv");
        auto state = MakeH264State(out);
        const auto observed = std::make_shared<Observations>();
        const std::weak_ptr<SessionState> session = state;
        state->output_io_failure = [operation, session, observed](OutputIoOperation actual) {
            if (actual == OutputIoOperation::Close) {
                if (const auto current = session.lock())
                    observed->failed_at_close = current->HasFailure();
            }
            return actual == operation;
        };
        state->segment_callback = [session, observed](const auto& segment) {
            if (const auto current = session.lock())
                observed->failed_at_callback = current->HasFailure();
            observed->segments.push_back(segment);
        };
        auto mux = std::make_shared<MuxThread>(state);
        PushVideo(*state, MakeAnnexBAccessUnit(), 0);
        if (operation == OutputIoOperation::ClusterWrite) {
            // Cross both the cluster boundary and reorder horizon so Push fails before Finalize.
            PushVideo(*state, MakeAnnexBAccessUnit(), 3'000'000'000);
            PushVideo(*state, MakeAnnexBAccessUnit(), 6'000'000'000);
        }
        PushVideoEos(*state);
        mux->Start();
        ASSERT_TRUE(mux->Join(10000));
        const bool material = operation != OutputIoOperation::DurabilityFlush;
        ASSERT_EQ(state->HasFailure(), material);
        const auto snapshot = Snapshot(*state);
        EXPECT_EQ(snapshot.mux.failures, material ? 1u : 0u);
        EXPECT_EQ(snapshot.disk.write_failures, material ? 1u : 0u);
        EXPECT_EQ(snapshot.disk.durability_flush_failures > 0, !material);
        if (operation == OutputIoOperation::ClusterWrite)
            EXPECT_TRUE(observed->failed_at_close);
        ASSERT_EQ(observed->segments.size(), 1u);
        EXPECT_EQ(observed->failed_at_callback, material);
        EXPECT_EQ(observed->segments[0].succeeded, !material);
        EXPECT_TRUE(std::filesystem::exists(out));
        EXPECT_GT(std::filesystem::file_size(out), 0u);
        if (material)
            EXPECT_EQ(state->FailureSnapshot()->error_phase, ErrorPhase::Mux);
        RemoveQuietly(out);
    }
}

} // namespace
