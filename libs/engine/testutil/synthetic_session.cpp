#include "synthetic_session.h"
#include "synthetic_audio_source.h"

#include "audio_thread.h"
#include "exosnap/engine/codec_types.h"
#include "exosnap/engine/error_types.h"
#include "exosnap/engine/packet_types.h"
#include "exosnap/engine/pipeline_diagnostics.h"
#include "exosnap/engine/session_stats.h"
#include "matroska_stream_writer.h"
#include "mux_queue.h"
#include "mux_thread.h"
#include "premux_state.h"
#include "session_internal.h"
#include "session_stats_collector.h"
#include "synthetic_output_fault.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace exosnap::engine::testutil {

namespace {

std::vector<uint8_t> FakeH264AnnexbSpsPps() {
    return {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F, 0xAC, 0xD9, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80};
}
std::vector<uint8_t> MakeH264AnnexbAu(bool keyframe, size_t payload_bytes) {
    std::vector<uint8_t> au = {0x00, 0x00, 0x00, 0x01, static_cast<uint8_t>(keyframe ? 0x65 : 0x41)};
    au.insert(au.end(), payload_bytes, 0xAB);
    return au;
}
std::vector<uint8_t> FakeAv1CodecPrivate() {
    return {0x81, 0x0C, 0x00, 0x00};
}

} // namespace

bool SyntheticSessionConfig::validTiming() const noexcept {
    // Check the exclusive upper bounds before narrowing the packet and frame counts.
    return fps > 0 && fps <= 1'000'000'000 && gop > 0 && std::isfinite(target_seconds) && target_seconds > 0 &&
           target_seconds * fps < static_cast<double>(std::numeric_limits<uint32_t>::max()) + 1.0 &&
           target_seconds * 50.0 < static_cast<double>(std::numeric_limits<size_t>::max());
}

struct SyntheticSession::Impl {
    SyntheticSessionConfig cfg;
    std::shared_ptr<SessionState> state = std::make_shared<SessionState>();
    StatsCallback stats_cb;
    DiagnosticsCallback diag_cb;
};

SyntheticSession::SyntheticSession(SyntheticSessionConfig config) : impl_(std::make_unique<Impl>()) {
    impl_->cfg = std::move(config);
}

SyntheticSession::~SyntheticSession() = default;

void SyntheticSession::SetStatsCallback(StatsCallback cb) {
    impl_->stats_cb = std::move(cb);
}
void SyntheticSession::SetDiagnosticsCallback(DiagnosticsCallback cb) {
    impl_->diag_cb = std::move(cb);
}

void SyntheticSession::RequestStop() {
    if (impl_ && impl_->state)
        impl_->state->RequestCleanStop();
}

SyntheticSessionResult SyntheticSession::Run() {
    SyntheticSessionResult result;
    const SyntheticSessionConfig& cfg = impl_->cfg;
    if (!cfg.validTiming()) {
        result.error = "Synthetic session timing is out of range";
        return result;
    }
    auto state_ptr = impl_->state;
    SessionState& state = *state_ptr;
    std::shared_ptr<SyntheticOutputFault> output_fault;
    if (cfg.output_fault) {
        output_fault = std::make_shared<SyntheticOutputFault>(*cfg.output_fault);
        state.output_io_failure = [output_fault](OutputIoOperation operation) {
            switch (operation) {
            case OutputIoOperation::PayloadWrite:
                return output_fault->Visit(SyntheticOutputFaultPoint::Payload);
            case OutputIoOperation::ClusterWrite:
                return output_fault->Visit(SyntheticOutputFaultPoint::Cluster);
            case OutputIoOperation::TrailerWrite:
                return output_fault->Visit(SyntheticOutputFaultPoint::Trailer);
            case OutputIoOperation::CrtFlush:
                return output_fault->Visit(SyntheticOutputFaultPoint::Flush);
            case OutputIoOperation::Close:
                return output_fault->Visit(SyntheticOutputFaultPoint::Close);
            case OutputIoOperation::DurabilityFlush:
                return output_fault->Visit(SyntheticOutputFaultPoint::Durability);
            }
            return false;
        };
    }

    state.config.output_path = cfg.output_path;
    state.config.recording_session_id = cfg.recording_session_id;
    state.config.container = Container::Matroska;
    state.config.video_codec = cfg.video_codec;
    state.config.audio_codec = cfg.audio_codec;
    state.config.audio_channels = 2;
    state.config.audio_sample_rate = 48000;
    state.config.audio_bit_depth = 16;
    state.config.frame_rate_num = static_cast<int>(cfg.fps);
    state.config.frame_rate_den = 1;
    state.audio_track_count = 1;

    state.session_start_qpc_100ns = 1000;
    state.video_epoch_qpc_100ns.store(1000);
    {
        std::lock_guard lk(state.stats_mutex);
        state.encode_width = cfg.width;
        state.encode_height = cfg.height;
    }

    // Wire the public callbacks through the shared state so a self-owned
    // SessionStatsCollector (below) delivers them — the same lifecycle Record()
    // uses, but without a RecorderSession.
    if (cfg.drive_stats_collector) {
        state.stats_callback = impl_->stats_cb;
        state.diagnostics_callback = impl_->diag_cb;
    }

    const size_t audio_packets = static_cast<size_t>(cfg.target_seconds * 50.0); // 20 ms packets
    auto audio_drained = std::make_shared<std::atomic<bool>>(false);
    auto source = std::make_unique<SyntheticAudioSource>(audio_drained, audio_packets, cfg.realtime_pace);
    auto audio_thread = std::make_shared<AudioThread>(state_ptr, std::move(source), /*track_id=*/0);
    auto mux_thread = std::make_shared<MuxThread>(state_ptr);

    const uint64_t frame_dur_ns = 1000000000ULL / cfg.fps;
    const uint32_t frame_count = static_cast<uint32_t>(cfg.target_seconds * cfg.fps);
    const bool is_h264 = (cfg.video_codec == VideoCodec::H264);
    const bool realtime = cfg.realtime_pace;

    std::thread video_feeder([&, state_ptr] {
        SessionState& st = *state_ptr;
        {
            if (is_h264) {
                st.premux.PublishVideo(VideoCodec::H264, FakeH264AnnexbSpsPps());
            } else {
                st.premux.PublishVideo(VideoCodec::Av1, FakeAv1CodecPrivate());
            }
        }

        // A real 60 fps capture delivers frames slowly enough (~16 ms apart) that
        // the audio codec-private is ready long before the video pre-mux buffer
        // (120 packets) fills. The as-fast-as-possible feeder has no such pacing,
        // so for anything past ~2 s it would overrun the buffer before AudioThread
        // publishes its codec-private. Wait for audio readiness first (it is
        // independent of video and arrives within ms) so the pre-mux never overflows.
        {
            st.premux.WaitAudioReady(st.audio_track_count, std::chrono::seconds(15),
                                     [&] { return st.HasFailure() || st.stop_requested.load(); });
        }

        auto route_video = [&](EncodedVideoPacket&& pkt) -> bool {
            const auto route = st.premux.Route(pkt, st.config.video_codec, st.audio_track_count);
            if (route != PremuxRoute::Mux) {
                if (route == PremuxRoute::Full) {
                    st.RecordFailure(E_OUTOFMEMORY, ErrorPhase::Mux, "video pre-mux overflow (synthetic)");
                    return false;
                }
                return true;
            }
            MuxItem mi;
            mi.payload = std::move(pkt);
            const MuxQueueWait room = st.PushMuxItem(std::move(mi));
            if (room != MuxQueueWait::Ready) {
                // Mirrors the real producers: only a genuine timeout is backpressure.
                if (room == MuxQueueWait::TimedOut) {
                    st.RecordFailure(E_OUTOFMEMORY, ErrorPhase::Mux, "mux queue overflow (synthetic)");
                }
                return false;
            }
            return true;
        };

        const auto wall_start = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < frame_count; ++i) {
            if (st.HasFailure() || st.stop_requested.load())
                break;
            if (realtime) {
                const auto target = wall_start + std::chrono::nanoseconds(static_cast<int64_t>(i) * frame_dur_ns);
                std::this_thread::sleep_until(target);
            }
            EncodedVideoPacket vp;
            vp.pts_ns = static_cast<uint64_t>(i) * frame_dur_ns;
            vp.keyframe = (i % cfg.gop == 0);
            vp.bytes =
                is_h264 ? MakeH264AnnexbAu(vp.keyframe, 256) : std::vector<uint8_t>(256, static_cast<uint8_t>(0xAB));
            if (!route_video(std::move(vp)))
                break;
        }

        while (!audio_drained->load() && !st.stop_requested.load())
            std::this_thread::yield();
        if (!st.stop_requested.load())
            st.RequestCleanStop();

        // Even on an early cooperative stop we still enqueue EOS so the mux thread
        // finalizes what it has (an ordered stop). A "killed mid-recording" partial
        // is modelled by truncating the finalized file, not by abandoning threads.
        st.mux_queue.PushSentinel(VideoEosSentinel{});
    });

    std::unique_ptr<SessionStatsCollector> collector;
    if (cfg.drive_stats_collector) {
        collector = std::make_unique<SessionStatsCollector>(state);
        collector->Start();
    }

    mux_thread->Start();
    audio_thread->Start();

    video_feeder.join();

    const bool audio_joined = audio_thread->Join(30000);
    const bool mux_joined = mux_thread->Join(60000);
    if (collector)
        collector->Stop();
    if (output_fault) {
        result.output_fault_triggered = output_fault->triggered();
        result.output_fault_visits = output_fault->visits();
    }

    if (!audio_joined) {
        result.error = "audio thread did not join";
        return result;
    }
    if (!mux_joined) {
        result.error = "mux thread did not join (finalize hang)";
        return result;
    }
    if (state.HasFailure()) {
        result.error = "session failure: " + state.FailureSnapshot()->error_detail;
        return result;
    }
    std::error_code ec;
    if (!std::filesystem::exists(cfg.output_path, ec) || std::filesystem::file_size(cfg.output_path, ec) == 0) {
        result.error = "output file missing or empty";
        return result;
    }
    result.success = true;
    result.finalized = true;
    result.output_bytes = std::filesystem::file_size(cfg.output_path, ec);
    return result;
}

} // namespace exosnap::engine::testutil
