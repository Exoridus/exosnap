#pragma once

#include <exosnap/engine/packet_types.h>
#include <exosnap/engine/split_trigger_source.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <variant>

namespace exosnap::engine {

struct VideoEosSentinel {};
struct VideoProgressSentinel {
    uint64_t safe_before_pts_ns = 0;
};
struct AudioEosSentinel {
    uint32_t track_id = 0;
};
struct SplitSentinel {
    uint32_t new_segment_index = 0;
    SplitTriggerSource trigger = SplitTriggerSource::ManualButton;
};
struct MuxItem {
    std::variant<EncodedVideoPacket, EncodedAudioPacket, VideoEosSentinel, AudioEosSentinel, SplitSentinel,
                 VideoProgressSentinel>
        payload;
};

enum class MuxQueueWait { Ready, Stopping, Failed, TimedOut };

class MuxQueue {
  public:
    struct Limits {
        size_t packets = 2048;
        size_t bytes = 256ull * 1024 * 1024;
        std::chrono::milliseconds timeout{10000};
    };

    struct Measurements {
        size_t packets = 0;
        size_t retained_bytes = 0;
        Limits limits;
        // Exact high-water marks since the last Reset(), including states that
        // existed only between two observations.
        size_t peak_packets = 0;
        size_t peak_retained_bytes = 0;
    };

    [[nodiscard]] Measurements ReadMeasurements() const {
        std::lock_guard lock(mutex_);
        return {queue_.size(), bytes_, limits_, peak_packets_, peak_bytes_};
    }

    void Configure(Limits limits) {
        std::lock_guard lock(mutex_);
        limits_ = limits;
    }

    // The bound is checked before a packet, as a large packet may itself cross
    // the byte limit. A split and its first keyframe are inserted under one lock.
    // Stop permits the bounded final drain; failure interrupts a full-queue wait.
    template <typename Failed, typename Stopping, typename OnWait>
    [[nodiscard]] MuxQueueWait Push(MuxItem item, Failed failed, Stopping stopping, OnWait on_wait,
                                    std::optional<SplitSentinel> split = std::nullopt) {
        std::unique_lock lock(mutex_);
        if (Full()) {
            const auto started = std::chrono::steady_clock::now();
            const auto deadline = started + limits_.timeout;
            const auto finish = [&](MuxQueueWait result) {
                const auto now = std::chrono::steady_clock::now();
                on_wait(now, std::chrono::duration<double, std::milli>(now - started).count());
                return result;
            };
            while (Full()) {
                if (failed()) {
                    return finish(MuxQueueWait::Failed);
                }
                ++waiting_producers_;
                waiting_cv_.notify_all();
                const auto status = space_cv_.wait_until(lock, deadline);
                --waiting_producers_;
                if (status == std::cv_status::timeout && Full()) {
                    if (failed()) {
                        return finish(MuxQueueWait::Failed);
                    }
                    return finish(stopping() ? MuxQueueWait::Stopping : MuxQueueWait::TimedOut);
                }
            }
            finish(MuxQueueWait::Ready);
        }
        if (split) {
            PushLocked(MuxItem{*split});
        }
        PushLocked(std::move(item));
        return MuxQueueWait::Ready;
    }

    // Only typed control records bypass capacity. Payload packets cannot use
    // this path, including packets whose encoded payload happens to be empty.
    void PushSentinel(VideoEosSentinel sentinel) {
        std::lock_guard lock(mutex_);
        PushLocked(MuxItem{sentinel});
    }
    void PushSentinel(AudioEosSentinel sentinel) {
        std::lock_guard lock(mutex_);
        PushLocked(MuxItem{sentinel});
    }
    void PushSentinel(VideoProgressSentinel sentinel) {
        std::lock_guard lock(mutex_);
        PushLocked(MuxItem{sentinel});
    }

    [[nodiscard]] std::optional<MuxItem> Pop() {
        std::lock_guard lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        return TakeLocked(queue_.begin());
    }

    struct AudioPosition {
        size_t index;
        uint32_t track;
        std::optional<uint64_t> pts_ns;
    };

    // The single consumer can inspect timing outside the lock. Producers only append,
    // so the position stays valid until the consumer removes an item.
    // A full queue must drain before the audio producer can make further progress.
    template <typename Failed>
    [[nodiscard]] std::optional<AudioPosition>
    FindAudioUntil(std::span<const bool> needed, std::chrono::steady_clock::time_point deadline, Failed failed) {
        std::unique_lock lock(mutex_);
        for (;;) {
            for (size_t i = 0; i < queue_.size(); ++i) {
                const auto& payload = queue_[i].payload;
                if (const auto* packet = std::get_if<EncodedAudioPacket>(&payload)) {
                    if (packet->track_id < needed.size() && needed[packet->track_id] && !packet->bytes.empty())
                        return AudioPosition{i, packet->track_id, packet->pts_ns};
                } else if (const auto* eos = std::get_if<AudioEosSentinel>(&payload)) {
                    if (eos->track_id < needed.size() && needed[eos->track_id])
                        return AudioPosition{i, eos->track_id, std::nullopt};
                }
            }
            if (Full() || failed() || items_cv_.wait_until(lock, deadline) == std::cv_status::timeout)
                return std::nullopt;
        }
    }

    [[nodiscard]] EncodedAudioPacket TakeAudio(AudioPosition position) {
        std::lock_guard lock(mutex_);
        auto item = TakeLocked(queue_.begin() + static_cast<std::ptrdiff_t>(position.index));
        return std::get<EncodedAudioPacket>(std::move(item.payload));
    }

    template <typename Stopping> size_t WaitForItems(Stopping stopping) {
        std::unique_lock lock(mutex_);
        items_cv_.wait_for(lock, std::chrono::milliseconds(5), [&] { return !queue_.empty() || stopping(); });
        return queue_.size();
    }

    void NotifyStop() noexcept {
        // Pair the wake with the waiter's mutex so a stop/failure cannot land
        // between its predicate check and the release-and-wait operation.
        std::lock_guard lock(mutex_);
        items_cv_.notify_all();
        space_cv_.notify_all();
    }

    void Reset() {
        std::lock_guard lock(mutex_);
        queue_.clear();
        bytes_ = 0;
        peak_packets_ = 0;
        peak_bytes_ = 0;
        space_cv_.notify_all();
    }

    [[nodiscard]] size_t Size() const {
        std::lock_guard lock(mutex_);
        return queue_.size();
    }

    [[nodiscard]] size_t Bytes() const {
        std::lock_guard lock(mutex_);
        return bytes_;
    }

    [[nodiscard]] std::deque<MuxItem> Snapshot() const {
        std::lock_guard lock(mutex_);
        return queue_;
    }

    // A synchronized observation of a producer entering the actual CV wait,
    // used by deterministic concurrency tests without scheduler sleeps.
    [[nodiscard]] bool WaitForBlockedProducer(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        return waiting_cv_.wait_for(lock, timeout, [&] { return waiting_producers_ != 0; });
    }

  private:
    MuxItem TakeLocked(std::deque<MuxItem>::iterator position) {
        MuxItem item = std::move(*position);
        queue_.erase(position);
        bytes_ -= PayloadBytes(item);
        space_cv_.notify_all();
        return item;
    }

    [[nodiscard]] bool Full() const {
        return queue_.size() >= limits_.packets || bytes_ >= limits_.bytes;
    }

    [[nodiscard]] static size_t PayloadBytes(const MuxItem& item) {
        if (const auto* video = std::get_if<EncodedVideoPacket>(&item.payload)) {
            return video->bytes.capacity();
        }
        if (const auto* audio = std::get_if<EncodedAudioPacket>(&item.payload)) {
            return audio->bytes.capacity();
        }
        return 0;
    }

    void PushLocked(MuxItem item) {
        const size_t bytes = PayloadBytes(item);
        queue_.push_back(std::move(item));
        bytes_ += bytes;
        peak_packets_ = (std::max)(peak_packets_, queue_.size());
        peak_bytes_ = (std::max)(peak_bytes_, bytes_);
        items_cv_.notify_one();
    }

    mutable std::mutex mutex_;
    std::condition_variable items_cv_;
    std::condition_variable space_cv_;
    std::condition_variable waiting_cv_;
    std::deque<MuxItem> queue_;
    size_t bytes_ = 0;
    size_t peak_packets_ = 0;
    size_t peak_bytes_ = 0;
    size_t waiting_producers_ = 0;
    Limits limits_;
};

} // namespace exosnap::engine
