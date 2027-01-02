// Capture-backend timing and presentation-cadence regression.
//
// The removed WGC cadence tap used SystemRelativeTime delivery timestamps as
// present timestamps. These tests drive the same drain loops VideoThread uses
// for CFR and VFR with deterministic fake capture backends: WGC must deliver
// and coalesce frames without producing present-cadence samples, while the
// equivalent monitor target through DXGI OD must produce measured cadence from
// LastPresentTime. Source timestamps and output PTS stay in each backend's own
// timing domain.

#include <exosnap/engine/dxgi_od_capture_src.h>
#include <exosnap/engine/od_acquire_classify.h>
#include <exosnap/engine/pipeline_diagnostics.h>
#include <exosnap/engine/qpc_100ns.h>
#include <exosnap/engine/recorder_session.h>
#include <exosnap/engine/session_stats.h>
#include <gtest/gtest.h>

#include "av_epoch_align.h"
#include "pipeline_diagnostics_aggregator.h"
#include "source_capture_drain.h"
#include "vfr_encode_policy.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace {

using namespace exosnap::engine;

constexpr int kMonitorFrameCount = 12;
constexpr int64_t kFrameStep100ns = 80'000; // 8 ms in 100ns units
constexpr int64_t kSessionStart100ns = 50'000'000;
constexpr uint64_t kFakeQpcFrequency = 1'000'000;
constexpr uint64_t kCfrInterval100ns = CfrFrameInterval100ns(60, 1);
constexpr DrainBudget kTestDrainBudget{64u, std::chrono::microseconds{0}};

RecorderConfig MonitorConfig(CaptureBackend backend) {
    RecorderConfig config;
    config.target.kind = CaptureTarget::Kind::Monitor;
    config.target.description = "deterministic monitor fixture";
    config.capture_backend = backend;
    return config;
}

DiagnosticsStaticConfig StaticConfig(const RecorderConfig& config) {
    return MakeDiagnosticsStaticConfig(config);
}

SessionStats MakeStats(bool cfr) {
    SessionStats stats;
    stats.frame_rate_num = 60;
    stats.frame_rate_den = 1;
    stats.cfr = cfr;
    return stats;
}

struct FakeWgcFrame {
    int id = 0;
    int64_t system_relative_time_100ns = 0;
};

struct FakeDxgiFrame {
    int id = 0;
    DXGI_OUTDUPL_FRAME_INFO info{};
};

template <typename Frame> std::optional<Frame> Pop(std::deque<Frame>& queue) {
    if (queue.empty())
        return std::nullopt;
    Frame frame = queue.front();
    queue.pop_front();
    return frame;
}

TEST(VideoCaptureCadence, CfrPreservesUnsignedRecorderRates) {
    EXPECT_EQ(CfrFrameInterval100ns(3'000'000'000U, 100'000'000U), 333'333ULL);
    EXPECT_EQ(CfrFrameInterval100ns(0, 1), 166'667ULL);
}

TEST(VideoCaptureCadence, MonitorBackendAndSourceShapeStayDistinct) {
    const RecorderConfig dxgi = MonitorConfig(CaptureBackend::Default);
    const RecorderConfig wgc = MonitorConfig(CaptureBackend::WindowsGraphicsCapture);

    ASSERT_EQ(ResolveCaptureBackend(dxgi), EffectiveCaptureBackend::DxgiOutputDuplication);
    ASSERT_EQ(ResolveCaptureBackend(wgc), EffectiveCaptureBackend::WindowsGraphicsCapture);
    EXPECT_EQ(StaticConfig(dxgi).source_type, CaptureSourceType::Display);
    EXPECT_EQ(StaticConfig(wgc).source_type, CaptureSourceType::Display);
}

TEST(VideoCaptureCadence, WgcMonitorDrainsFramesWithoutPresentCadenceForCfrAndVfr) {
    for (const bool cfr : {true, false}) {
        SCOPED_TRACE(cfr ? "CFR" : "VFR");
        const RecorderConfig config = MonitorConfig(CaptureBackend::WindowsGraphicsCapture);
        PipelineDiagnosticsAggregator diagnostics;
        diagnostics.Reset(1, StaticConfig(config));

        std::deque<FakeWgcFrame> queue;
        for (int i = 0; i < kMonitorFrameCount; ++i)
            queue.push_back({i, kSessionStart100ns + 1'000'000 + i * kFrameStep100ns});

        std::vector<int> acquired;
        std::optional<int> delivered;
        int dropped = 0;
        std::atomic<bool> stop{false};
        const auto drain = [&] {
            return DrainWgcPool<FakeWgcFrame>(
                stop, kTestDrainBudget, diagnostics, /*has_unconsumed_frame=*/false, [] { return true; },
                [&]() {
                    auto next = Pop(queue);
                    if (next)
                        acquired.push_back(next->id);
                    return next;
                },
                [&](FakeWgcFrame& frame) {
                    delivered = frame.id;
                    return true;
                },
                [](const FakeWgcFrame& frame) { return frame.system_relative_time_100ns; }, [&] { ++dropped; },
                [](const char*, DrainContinuation, uint32_t) {});
        };
        const auto result = drain();
        ASSERT_TRUE(result.accepted);
        EXPECT_EQ(result.drained, static_cast<uint32_t>(kMonitorFrameCount));
        EXPECT_EQ(result.coalesced, static_cast<uint32_t>(kMonitorFrameCount - 1));
        EXPECT_EQ(dropped, static_cast<int>(result.coalesced));
        EXPECT_EQ(acquired.size(), static_cast<size_t>(kMonitorFrameCount));
        EXPECT_EQ(acquired.front(), 0);
        EXPECT_EQ(acquired.back(), kMonitorFrameCount - 1);
        ASSERT_TRUE(delivered.has_value());
        EXPECT_EQ(*delivered, kMonitorFrameCount - 1);
        EXPECT_EQ(result.source_ticks_100ns,
                  kSessionStart100ns + 1'000'000 + (kMonitorFrameCount - 1) * kFrameStep100ns);

        // A delivery-time tap needs multiple accepted drains to cross the cadence threshold.
        for (int i = 1; i < kMonitorFrameCount; ++i) {
            queue.push_back({kMonitorFrameCount - 1 + i, result.source_ticks_100ns + i * kFrameStep100ns});
            ASSERT_TRUE(drain().accepted);
        }
        const auto snapshot = diagnostics.BuildSnapshot(std::chrono::steady_clock::now(), MakeStats(cfr),
                                                        DiagnosticsLifecycle::Recording, 2.0);
        EXPECT_EQ(snapshot.capture.source_type, CaptureSourceType::Display);
        EXPECT_EQ(snapshot.capture.frames_captured, static_cast<uint64_t>(2 * kMonitorFrameCount - 1));
        EXPECT_EQ(snapshot.capture.frames_dropped_coalesced, static_cast<uint64_t>(kMonitorFrameCount - 1));
        // Enough frames and elapsed time have accumulated for cadence to be
        // Available if WGC delivery timestamps had been reported as presents.
        EXPECT_EQ(snapshot.capture.present_cadence_availability, MetricAvailability::Unavailable);
        EXPECT_DOUBLE_EQ(snapshot.capture.source_present_interval_ms, 0.0);
        EXPECT_DOUBLE_EQ(snapshot.capture.source_present_jitter_ms, 0.0);
    }
}

TEST(VideoCaptureCadence, WgcDrainCountsAnUnconsumedPendingFrameAsCoalesced) {
    const RecorderConfig config = MonitorConfig(CaptureBackend::WindowsGraphicsCapture);
    PipelineDiagnosticsAggregator diagnostics;
    diagnostics.Reset(1, StaticConfig(config));
    std::deque<FakeWgcFrame> queue;
    queue.push_back({0, kSessionStart100ns + 80'000});
    queue.push_back({1, kSessionStart100ns + 160'000});
    int dropped = 0;
    std::atomic<bool> stop{false};
    const WgcPoolDrainResult result = DrainWgcPool<FakeWgcFrame>(
        stop, kTestDrainBudget, diagnostics, /*has_unconsumed_frame=*/true, [] { return true; },
        [&]() { return Pop(queue); }, [](FakeWgcFrame&) { return true; },
        [](const FakeWgcFrame& frame) { return frame.system_relative_time_100ns; }, [&] { ++dropped; },
        [](const char*, DrainContinuation, uint32_t) {});

    ASSERT_TRUE(result.accepted);
    EXPECT_EQ(result.drained, 2u);
    EXPECT_EQ(result.coalesced, 2u);
    EXPECT_EQ(dropped, 2);
    const auto snapshot = diagnostics.BuildSnapshot(std::chrono::steady_clock::now(), MakeStats(/*cfr=*/true),
                                                    DiagnosticsLifecycle::Recording, 2.0);
    EXPECT_EQ(snapshot.capture.frames_captured, 2u);
    EXPECT_EQ(snapshot.capture.frames_dropped_coalesced, 2u);
    EXPECT_EQ(snapshot.capture.present_cadence_availability, MetricAvailability::Unavailable);
}

TEST(VideoCaptureCadence, DxgiMonitorPositiveControlEmitsMeasuredPresentCadenceForCfrAndVfr) {
    for (const bool cfr : {true, false}) {
        SCOPED_TRACE(cfr ? "CFR" : "VFR");
        const RecorderConfig config = MonitorConfig(CaptureBackend::Default);
        ASSERT_EQ(ResolveCaptureBackend(config), EffectiveCaptureBackend::DxgiOutputDuplication);
        PipelineDiagnosticsAggregator diagnostics;
        diagnostics.Reset(1, StaticConfig(config));

        constexpr int64_t kBasePresentQpc = 50'000'000;
        constexpr int64_t kPresentStepQpc = 10'000; // 10 ms at 1 MHz
        std::deque<FakeDxgiFrame> queue;
        for (int i = 0; i < kMonitorFrameCount; ++i) {
            FakeDxgiFrame frame;
            frame.id = i;
            frame.info.LastPresentTime.QuadPart = kBasePresentQpc + i * kPresentStepQpc;
            frame.info.AccumulatedFrames = 2;
            queue.push_back(frame);
        }

        std::vector<int> acquired;
        std::vector<int> processed;
        bool have_previous_frame = false;
        int coalesced = 0;
        std::atomic<bool> stop{false};
        SourcePresentCadenceTap cadence;
        const DxgiOdDrainResult result = DrainDxgiOdFrames<int>(
            stop, kTestDrainBudget, diagnostics, kFakeQpcFrequency, /*capture_cursor=*/false, cadence,
            [] { return true; },
            [&](DxgiAcquiredFrame<int>& frame) {
                auto next = Pop(queue);
                if (!next)
                    return false;
                frame.raw = next->id;
                frame.info = next->info;
                acquired.push_back(next->id);
                return true;
            },
            [](int) { return CaptureFrameCheck::Ok; },
            [](const DxgiAcquiredFrame<int>&) { FAIL() << "a valid frame must not be discarded"; },
            [&](const DxgiAcquiredFrame<int>& frame, OdAcquireKind kind, bool) {
                EXPECT_EQ(kind, OdAcquireKind::DesktopPresent);
                processed.push_back(frame.raw);
            },
            [&](const DxgiAcquiredFrame<int>&, bool recording) {
                if (have_previous_frame) {
                    ++coalesced;
                    if (recording)
                        diagnostics.OnFrameDroppedCoalesced();
                }
                have_previous_frame = true;
            },
            [](const char*, DrainContinuation, uint32_t) {});

        EXPECT_EQ(result.drained, static_cast<uint32_t>(kMonitorFrameCount));
        EXPECT_EQ(acquired.size(), static_cast<size_t>(kMonitorFrameCount));
        EXPECT_EQ(processed.size(), static_cast<size_t>(kMonitorFrameCount));
        EXPECT_EQ(acquired.front(), 0);
        EXPECT_EQ(processed.back(), kMonitorFrameCount - 1);
        EXPECT_EQ(coalesced, kMonitorFrameCount - 1);
        EXPECT_TRUE(result.has_desktop_timestamp);
        const int64_t last_present_qpc = kBasePresentQpc + (kMonitorFrameCount - 1) * kPresentStepQpc;
        EXPECT_EQ(result.desktop_ticks_100ns,
                  static_cast<int64_t>(QpcTicksTo100ns(static_cast<uint64_t>(last_present_qpc), kFakeQpcFrequency)));

        const auto snapshot = diagnostics.BuildSnapshot(std::chrono::steady_clock::now(), MakeStats(cfr),
                                                        DiagnosticsLifecycle::Recording, 2.0);
        EXPECT_EQ(snapshot.capture.source_type, CaptureSourceType::Display);
        EXPECT_EQ(snapshot.capture.frames_captured, static_cast<uint64_t>(kMonitorFrameCount));
        EXPECT_EQ(snapshot.capture.frames_dropped_coalesced, static_cast<uint64_t>(kMonitorFrameCount - 1));
        EXPECT_EQ(snapshot.capture.present_cadence_availability, MetricAvailability::Available);
        EXPECT_NEAR(snapshot.capture.source_present_interval_ms, 10.0, 0.001);
        EXPECT_NEAR(snapshot.capture.source_present_jitter_ms, 0.0, 0.001);
        EXPECT_NEAR(snapshot.capture.source_coalesce_ratio, 2.0, 0.001);
    }
}

struct TimelineCheck {
    bool cfr = false;
    bool vfr_epoch_set = false;
    int64_t vfr_epoch_100ns = 0;
    uint64_t emitted = 0;
    uint64_t last_pts_ns = 0;

    uint64_t PtsNs(int64_t source_ticks_100ns) {
        if (cfr)
            return emitted++ * kCfrInterval100ns * 100ULL;
        if (!vfr_epoch_set) {
            vfr_epoch_100ns = ClampedVfrVideoEpochTicks100ns(source_ticks_100ns, kSessionStart100ns);
            vfr_epoch_set = true;
        }
        int64_t delta = source_ticks_100ns - vfr_epoch_100ns;
        if (delta < 0)
            delta = 0;
        uint64_t pts_ns = static_cast<uint64_t>(delta) * 100ULL;
        if (emitted > 0)
            pts_ns = VfrPicturePts(pts_ns, last_pts_ns, 0);
        last_pts_ns = pts_ns;
        ++emitted;
        return pts_ns;
    }
};

const std::vector<int64_t> kTimelineSourceTicks = {
    kSessionStart100ns - 160'000, // stale pre-session timestamp clamps the VFR epoch
    kSessionStart100ns + 80'000,  // +8 ms
    kSessionStart100ns + 160'000, // +16 ms
};

TEST(VideoCaptureCadence, BothBackendsPreserveTimingDomainsAndPtsForCfrAndVfr) {
    const std::vector<uint64_t> expected_vfr_pts_ns = {0, 8'000'000, 16'000'000};
    const std::vector<uint64_t> expected_cfr_pts_ns = {0, 16'666'600, 33'333'200};

    for (const bool cfr : {true, false}) {
        const auto& expected = cfr ? expected_cfr_pts_ns : expected_vfr_pts_ns;
        SCOPED_TRACE(cfr ? "CFR" : "VFR");

        {
            const RecorderConfig config = MonitorConfig(CaptureBackend::WindowsGraphicsCapture);
            PipelineDiagnosticsAggregator diagnostics;
            diagnostics.Reset(1, StaticConfig(config));
            TimelineCheck timeline{cfr};
            std::deque<FakeWgcFrame> queue;
            for (int i = 0; i < static_cast<int>(kTimelineSourceTicks.size()); ++i) {
                queue.push_back({i, kTimelineSourceTicks[static_cast<size_t>(i)]});
                std::atomic<bool> stop{false};
                const WgcPoolDrainResult result = DrainWgcPool<FakeWgcFrame>(
                    stop, kTestDrainBudget, diagnostics, /*has_unconsumed_frame=*/false, [] { return true; },
                    [&]() { return Pop(queue); }, [](FakeWgcFrame&) { return true; },
                    [](const FakeWgcFrame& frame) { return frame.system_relative_time_100ns; }, [] {},
                    [](const char*, DrainContinuation, uint32_t) {});
                ASSERT_TRUE(result.accepted);
                ASSERT_EQ(result.source_ticks_100ns, kTimelineSourceTicks[static_cast<size_t>(i)]);
                EXPECT_EQ(timeline.PtsNs(result.source_ticks_100ns), expected[static_cast<size_t>(i)]);
            }
        }

        {
            const RecorderConfig config = MonitorConfig(CaptureBackend::Default);
            PipelineDiagnosticsAggregator diagnostics;
            diagnostics.Reset(1, StaticConfig(config));
            TimelineCheck timeline{cfr};
            SourcePresentCadenceTap cadence;
            for (int i = 0; i < static_cast<int>(kTimelineSourceTicks.size()); ++i) {
                const int64_t source_ticks = kTimelineSourceTicks[static_cast<size_t>(i)];
                ASSERT_EQ(source_ticks % 10, 0) << "fixture must map exactly to 1 MHz QPC ticks";
                const int64_t last_present_qpc = source_ticks / 10;
                std::deque<FakeDxgiFrame> queue;
                FakeDxgiFrame frame;
                frame.id = i;
                frame.info.LastPresentTime.QuadPart = last_present_qpc;
                frame.info.AccumulatedFrames = 1;
                queue.push_back(frame);
                std::atomic<bool> stop{false};
                const DxgiOdDrainResult result = DrainDxgiOdFrames<int>(
                    stop, kTestDrainBudget, diagnostics, kFakeQpcFrequency, /*capture_cursor=*/false, cadence,
                    [] { return true; },
                    [&](DxgiAcquiredFrame<int>& out) {
                        auto next = Pop(queue);
                        if (!next)
                            return false;
                        out.raw = next->id;
                        out.info = next->info;
                        return true;
                    },
                    [](int) { return CaptureFrameCheck::Ok; },
                    [](const DxgiAcquiredFrame<int>&) { FAIL() << "a valid frame must not be discarded"; },
                    [](const DxgiAcquiredFrame<int>&, OdAcquireKind, bool) {},
                    [](const DxgiAcquiredFrame<int>&, bool) {}, [](const char*, DrainContinuation, uint32_t) {});
                ASSERT_TRUE(result.has_desktop_timestamp);
                ASSERT_EQ(result.desktop_ticks_100ns, source_ticks);
                EXPECT_EQ(timeline.PtsNs(result.desktop_ticks_100ns), expected[static_cast<size_t>(i)]);
            }
        }
    }
}

} // namespace
