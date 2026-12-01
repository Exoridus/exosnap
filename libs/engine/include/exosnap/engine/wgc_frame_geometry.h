#pragma once
#include <chrono>
#include <cstdint>
#include <optional>

namespace exosnap::engine {

struct CaptureContentSize {
    int32_t width = 0;
    int32_t height = 0;

    friend constexpr bool operator==(CaptureContentSize, CaptureContentSize) = default;
};

// What the recording does with a Windows.Graphics.Capture frame, judged by its
// ContentSize against the size the encoder was configured for.
enum class WgcFrameGeometry : uint8_t {
    Encode,
    // The frame shows the window in its minimized (iconic) state, or is a stale
    // frame from that state. The recording keeps its last encoded frame.
    HoldLastFrame,
    // WGC disagrees with the unchanged visible window. Restart capture at the
    // same pool size without submitting the mismatched frame to the encoder.
    RefreshCapture,
    IncompatibleContent,
    // The source really changed size. The encoder is fixed at session start, so
    // the recording ends with an explicit size-changed failure.
    SourceResized,
};

// Distinguishes a minimized window from a resized one for one recording session.
//
// A minimized window still yields WGC frames, sized to its iconic caption. That
// size says nothing about the recorded source, so it must not end the recording.
// A frame rendered while minimized may also be dequeued after the window is
// restored; its size matches the iconic size seen during the minimized episode.
// A stale frame can also report a different size on restore. Refresh capture
// once if native visible bounds independently confirm the original size.
class WgcFrameGeometryTracker {
  public:
    explicit constexpr WgcFrameGeometryTracker(CaptureContentSize session,
                                               std::optional<CaptureContentSize> initial_visible_window = {}) noexcept
        : session_(session), initial_visible_window_(initial_visible_window) {
    }

    // `window_minimized` is IsIconic() for the captured window at the time the
    // frame is examined; always false for a monitor target.
    [[nodiscard]] constexpr WgcFrameGeometry Classify(CaptureContentSize content, bool window_minimized,
                                                      std::optional<CaptureContentSize> visible_window = {},
                                                      std::chrono::steady_clock::time_point observed_at = {}) noexcept {
        if (content == session_) {
            encoded_any_ = true;
            iconic_ = std::nullopt;
            recovery_started_.reset();
            return WgcFrameGeometry::Encode;
        }
        if (!encoded_any_)
            return WgcFrameGeometry::SourceResized;
        if (window_minimized) {
            iconic_ = content;
            recovery_started_.reset();
            return WgcFrameGeometry::HoldLastFrame;
        }
        if (visible_window && initial_visible_window_ && visible_window != initial_visible_window_)
            return WgcFrameGeometry::SourceResized;
        if (iconic_ == content)
            return WgcFrameGeometry::HoldLastFrame;
        if (!visible_window || !initial_visible_window_)
            return WgcFrameGeometry::SourceResized;
        if (!recovery_started_) {
            recovery_started_ = observed_at;
            return WgcFrameGeometry::RefreshCapture;
        }
        return observed_at - *recovery_started_ < std::chrono::seconds(5) ? WgcFrameGeometry::HoldLastFrame
                                                                          : WgcFrameGeometry::IncompatibleContent;
    }

  private:
    CaptureContentSize session_;
    std::optional<CaptureContentSize> initial_visible_window_;
    std::optional<CaptureContentSize> iconic_;
    std::optional<std::chrono::steady_clock::time_point> recovery_started_;
    bool encoded_any_ = false;
};

} // namespace exosnap::engine
