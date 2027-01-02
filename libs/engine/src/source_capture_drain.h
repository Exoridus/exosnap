#pragma once

// Capture drain loops shared by the CFR and VFR encode paths.
//
// The loops own frame draining, budget accounting, source timestamp conversion
// and presentation-cadence observation. Backend-specific GPU work stays in the
// caller's frame callback so these paths remain the production engine seam while
// a deterministic fake backend can drive the same code without a display.

#include "pipeline_diagnostics_aggregator.h"

#include <exosnap/engine/dxgi_od_capture_src.h>
#include <exosnap/engine/od_acquire_classify.h>
#include <exosnap/engine/qpc_100ns.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace exosnap::engine {

enum class CaptureFrameCheck { Ok, Skip, Fatal };

// DXGI LastPresentTime ticks and WGC SystemRelativeTime are both QPC-derived
// 100 ns readings, but only DXGI supplies a present timestamp that can feed
// presentation-cadence telemetry. WGC's value is a delivery timestamp used only
// for VFR PTS.
[[nodiscard]] inline int64_t DxgiPresentTicks100ns(int64_t last_present_qpc, uint64_t qpc_frequency_hz) noexcept {
    return static_cast<int64_t>(QpcTicksTo100ns(static_cast<uint64_t>(last_present_qpc), qpc_frequency_hz));
}

[[nodiscard]] inline int64_t WgcDeliveryTicks100ns(int64_t system_relative_ticks) noexcept {
    return system_relative_ticks;
}

// CFR output cadence comes from the configured target, never from source
// timestamps or transport cadence.
[[nodiscard]] inline constexpr uint64_t CfrFrameInterval100ns(uint32_t frame_rate_num,
                                                              uint32_t frame_rate_den) noexcept {
    return (frame_rate_den > 0 && frame_rate_num > 0)
               ? (10'000'000ULL * static_cast<uint64_t>(frame_rate_den) / static_cast<uint64_t>(frame_rate_num))
               : 166'667ULL; // 60 fps fallback
}

// Present-cadence tap for DXGI Output Duplication frames. There is deliberately
// no WGC entry point: WGC exposes no source-present timestamp, so accepting one
// would fabricate cadence from delivery times.
class SourcePresentCadenceTap {
  public:
    void ObserveDxgi(PipelineDiagnosticsAggregator& diagnostics, bool recording, int64_t last_present_qpc,
                     uint32_t accumulated_frames, uint64_t qpc_frequency_hz) noexcept {
        if (!recording || last_present_qpc == 0 || qpc_frequency_hz == 0)
            return;
        const auto present_qpc = static_cast<uint64_t>(last_present_qpc);
        if (last_present_qpc_ != 0 && present_qpc > last_present_qpc_) {
            const double interval_ms =
                static_cast<double>(present_qpc - last_present_qpc_) * 1000.0 / static_cast<double>(qpc_frequency_hz);
            diagnostics.OnSourcePresentInterval(std::chrono::steady_clock::now(), interval_ms, accumulated_frames);
        }
        last_present_qpc_ = present_qpc;
    }

  private:
    uint64_t last_present_qpc_ = 0;
};

struct WgcPoolDrainResult {
    bool accepted = false;
    int64_t source_ticks_100ns = 0;
    uint32_t drained = 0;
    uint32_t coalesced = 0;
};

template <typename Frame, typename TryGetNextFrame, typename ProcessLatest, typename TimestampOf, typename IsRecording,
          typename OnCoalescedFrame, typename ReportBudget>
WgcPoolDrainResult DrainWgcPool(const std::atomic<bool>& stop_requested, const DrainBudget& budget,
                                PipelineDiagnosticsAggregator& diagnostics, bool has_unconsumed_frame,
                                IsRecording&& is_recording, TryGetNextFrame&& try_get_next_frame,
                                ProcessLatest&& process_latest, TimestampOf&& timestamp_of,
                                OnCoalescedFrame&& on_coalesced_frame, ReportBudget&& report_budget) {
    const auto started = std::chrono::steady_clock::now();
    std::optional<Frame> latest;
    uint32_t drained = 0;
    uint32_t coalesced = 0;
    for (;;) {
        const DrainContinuation continuation = NextDrainContinuation(
            stop_requested.load(), drained, budget.frames,
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started),
            budget.time);
        if (continuation != DrainContinuation::Continue) {
            report_budget("wgc", continuation, drained);
            break;
        }
        auto next = try_get_next_frame();
        if (!next)
            break;
        ++drained;
        const bool recording = is_recording();
        if (recording)
            diagnostics.OnFrameCaptured();
        if (latest.has_value() || (drained == 1 && has_unconsumed_frame)) {
            ++coalesced;
            on_coalesced_frame();
            if (recording)
                diagnostics.OnFrameDroppedCoalesced();
        }
        latest = std::move(next);
    }

    WgcPoolDrainResult result;
    result.drained = drained;
    result.coalesced = coalesced;
    if (latest.has_value() && process_latest(*latest)) {
        result.accepted = true;
        result.source_ticks_100ns = WgcDeliveryTicks100ns(timestamp_of(*latest));
    }
    return result;
}

template <typename RawFrame> struct DxgiAcquiredFrame {
    RawFrame raw{};
    DXGI_OUTDUPL_FRAME_INFO info{};
};

struct DxgiOdDrainResult {
    uint32_t drained = 0;
    bool has_desktop_timestamp = false;
    int64_t desktop_ticks_100ns = 0;
};

template <typename RawFrame, typename TryAcquire, typename CheckFrame, typename DiscardFrame, typename ProcessFrame,
          typename AfterDesktopFrame, typename IsRecording, typename ReportBudget>
DxgiOdDrainResult DrainDxgiOdFrames(const std::atomic<bool>& stop_requested, const DrainBudget& budget,
                                    PipelineDiagnosticsAggregator& diagnostics, uint64_t qpc_frequency_hz,
                                    bool capture_cursor, SourcePresentCadenceTap& cadence, IsRecording&& is_recording,
                                    TryAcquire&& try_acquire, CheckFrame&& check_frame, DiscardFrame&& discard_frame,
                                    ProcessFrame&& process_frame, AfterDesktopFrame&& after_desktop_frame,
                                    ReportBudget&& report_budget) {
    const auto started = std::chrono::steady_clock::now();
    DxgiOdDrainResult result;
    for (;;) {
        const DrainContinuation continuation = NextDrainContinuation(
            stop_requested.load(), result.drained, budget.frames,
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started),
            budget.time);
        if (continuation != DrainContinuation::Continue) {
            report_budget("dxgi_od", continuation, result.drained);
            break;
        }
        DxgiAcquiredFrame<RawFrame> frame;
        if (!try_acquire(frame))
            break;
        ++result.drained;

        const CaptureFrameCheck check = check_frame(frame.raw);
        if (check != CaptureFrameCheck::Ok) {
            discard_frame(frame);
            if (check == CaptureFrameCheck::Fatal)
                break;
            continue;
        }

        const bool recording = is_recording();
        const OdAcquireKind acquire_kind = ClassifyOdAcquire(
            frame.info.LastPresentTime.QuadPart != 0, frame.info.LastMouseUpdateTime.QuadPart != 0, capture_cursor);
        if (acquire_kind == OdAcquireKind::Ignorable) {
            discard_frame(frame);
            if (recording)
                diagnostics.OnCursorOnlyCaptureEventIgnored();
            continue;
        }

        process_frame(frame, acquire_kind, recording);
        if (recording && acquire_kind == OdAcquireKind::DesktopPresent)
            diagnostics.OnFrameCaptured();
        cadence.ObserveDxgi(diagnostics, recording, frame.info.LastPresentTime.QuadPart, frame.info.AccumulatedFrames,
                            qpc_frequency_hz);
        if (acquire_kind == OdAcquireKind::DesktopPresent && frame.info.LastPresentTime.QuadPart != 0 &&
            qpc_frequency_hz != 0) {
            result.has_desktop_timestamp = true;
            result.desktop_ticks_100ns = DxgiPresentTicks100ns(frame.info.LastPresentTime.QuadPart, qpc_frequency_hz);
        }
        if (acquire_kind == OdAcquireKind::DesktopPresent)
            after_desktop_frame(frame, recording);
    }
    return result;
}

} // namespace exosnap::engine
