#pragma once

// EditPlayerEngine -- demux/decode engine for the Edit-page video player.
// See docs/architecture/edit-and-export.md for the thread and decode contracts.
//
// UI-agnostic (no Qt types) per CLAUDE.md. Opens the MKV edit master
// (EditContext::mkv_master_path) and decodes video frames in TWO shapes,
// depending on the caller:
//
// - DecodeFrameAt returns a ready-to-paint BGRA frame (internally reusing
//   yuv_to_bgra.h -- a private engine header never exposed here, since
//   decoders emit fully-planar YUV420/YUV420P10LE that this engine converts
//   before handing anything to a caller). Used by the timeline thumbnail
//   strip (TimelineThumbnailSource), which needs a QImage and has no GPU
//   converter of its own.
// - DecodeFrameAtRaw/StartPlaybackDecode (this class's own scrub-seek and
//   continuous playback, driven by EditPlayerSession) instead return/deliver
//   RawDecodedVideoFrame -- unconverted decoder planes -- for the editor
//   player's GPU render path (docs/architecture/edit-and-export.md), which
//   does the colour conversion itself, on the GPU.
//
// Also decodes audio to a fixed 48 kHz stereo interleaved float32 PCM stream
// (matching the product's own internal mix-bus format). A recording carrying
// several audio tracks -- system and microphone sound kept separate -- plays
// ALL of them, summed into that one stream.
//
// This header covers Open/Close/stream-discovery/single-frame seek-decode
// (the scrub and trim-handle-drag path) as well as continuous playback decode
// (StartPlaybackDecode/StopPlaybackDecode).

#include <exosnap/engine/audio_media_manifest.h>
#include <exosnap/engine/color_metadata.h>
#include <exosnap/engine/edit_types.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11ShaderResourceView;

namespace exosnap::engine {

enum class PlaybackAudioMode { MonitorSelection, Disabled };

// One decoded video frame, ready to paint: top-down BGRA8888, already
// color-converted using the SOURCE FILE's own container color tags (falls
// back to ColorMetadata::Sdr709() when the container's tags are unspecified,
// matching the product's own SDR default).
struct DecodedVideoFrame {
    int64_t pts_us = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride_bytes = 0; // == width * 4, no padding
    // Shared (not unique) because frames cross from the engine's decode
    // thread to the UI thread via a queued call, which copies the callback's
    // arguments -- a shared_ptr avoids an extra full-frame copy on that hop.
    //
    // A raw array rather than a vector on purpose: the conversion overwrites
    // every byte immediately, so a vector's value-initialization would memset
    // the whole frame (~15 MB at 1440p) for nothing on every single frame.
    std::shared_ptr<const uint8_t[]> bgra;
};

// One block of decoded audio: 48 kHz stereo interleaved float32 PCM. When the
// file carries several audio tracks this is their MIX, not one of them -- the
// engine hands out a single stream whatever the recording's track count.
struct DecodedAudioBlock {
    int64_t pts_us = 0;
    uint32_t frame_count = 0; // sample frames (2 floats each)
    std::shared_ptr<const std::vector<float>> interleaved_stereo;
};

// One audio track of an open file. Recordings written before track names were
// muxed carry no name; a caller labels those positionally instead of inferring
// a source from the track order, which the container does not guarantee.
struct AudioTrackDescription {
    int stream_index = -1;
    std::string name;
    std::optional<AudioTrackId> track_id;
    std::string role;
};

using AudioBlockCallback = std::function<void(DecodedAudioBlock)>;

// Storage layout of a decoded frame before color conversion.
enum class DecodedPixelFormat : uint8_t {
    Yuv420P8,  // AV_PIX_FMT_YUV420P
    Yuv420P10, // AV_PIX_FMT_YUV420P10LE (10-bit codes in [0,1023], no P010 <<6 justification)
    Yuv444P8,  // AV_PIX_FMT_YUV444P
    Nv12,      // Interleaved 8-bit UV.
    P010,      // Interleaved UV and luma with 10-bit codes in the high bits.
};

struct DecodedGpuPlanes {
    ID3D11ShaderResourceView* y = nullptr;
    ID3D11ShaderResourceView* uv = nullptr;
};

// One decoded video frame, NOT yet color-converted: the raw planes plus enough
// metadata for a GPU converter to do it. Deliberately FFmpeg-free (no AVFrame*,
// no libavutil types) so this header stays includable from Qt/app code without
// pulling in FFmpeg headers -- see `backing_frame` below.
struct RawDecodedVideoFrame {
    int64_t pts_us = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    DecodedPixelFormat format = DecodedPixelFormat::Yuv420P8;
    // Row pitches in bytes, as reported by the decoder (may exceed the
    // tight width-derived size when the source buffer is padded) -- same
    // convention as FullPlanarYuv420Frame/FullPlanar444Frame in yuv_to_bgra.h.
    uint32_t y_stride_bytes = 0;
    uint32_t u_stride_bytes = 0;
    uint32_t v_stride_bytes = 0;
    const uint8_t* y_plane = nullptr;
    // For NV12 and P010, u_plane addresses the interleaved UV plane and v_plane is null.
    const uint8_t* u_plane = nullptr;
    const uint8_t* v_plane = nullptr;
    // True for a natively-HDR10 (PQ) source that needs the tone-map path
    // rather than the ordinary matrix/range conversion -- mirrors
    // IsPqTonemapSource in edit_player_engine.cpp. Only meaningful when
    // format is Yuv420P10 or P010.
    bool is_pq_source = false;
    // Color matrix/range to convert with (from the container's own tags, or
    // ColorMetadata::Sdr709() when unspecified) -- same meaning as today's
    // YuvToBgraParams-driven BGRA path.
    MatrixCoefficients matrix = MatrixCoefficients::Bt709;
    ColorRange range = ColorRange::Limited;
    ColorPrimaries primaries = ColorPrimaries::Unspecified;
    TransferCharacteristics transfer = TransferCharacteristics::Unspecified;
    // Owns the mapped CPU buffer or the app-owned GPU plane views. Keep a
    // frame copy alive whenever using its plane pointers.
    std::shared_ptr<void> backing_frame;
    // Present for same-device NV12/P010 GPU transfer. The CPU planes are null.
    std::optional<DecodedGpuPlanes> gpu_planes;
};

using VideoFrameCallback = std::function<void(RawDecodedVideoFrame)>;

enum class VideoReadMode { RandomAccess, Sequential };

enum class HardwareReadbackLayout { Planar, SemiPlanar };

struct VideoReadMeasurements {
    uint64_t seeks = 0;
    uint64_t flushes = 0;
    uint64_t decoded = 0;
    uint64_t selected = 0;
    uint64_t held = 0;
};

class EditPlayerEngine {
  public:
    // When supplied, the composition device is retained and receives hardware
    // frames in the raw APIs. The layout selects the CPU readback fallback.
    // BGRA decoding uses CPU conversion.
    explicit EditPlayerEngine(HardwareReadbackLayout readback_layout = HardwareReadbackLayout::Planar,
                              ID3D11Device* composition_device = nullptr);
    ~EditPlayerEngine();

    EditPlayerEngine(const EditPlayerEngine&) = delete;
    EditPlayerEngine& operator=(const EditPlayerEngine&) = delete;

    // Opens `path` (the MKV edit master) and locates its video/audio streams.
    // Returns false with a human-readable message in out_error on failure
    // (missing file, unreadable container, no decodable video stream).
    // Cancellation applies to opening. Playback is stopped separately.
    bool Open(const std::filesystem::path& path, std::string& out_error, const std::atomic<bool>* cancelled = nullptr);
    bool Open(const std::shared_ptr<const MediaReadCapability>& source, std::string& out_error,
              const std::atomic<bool>* cancelled = nullptr);

    // Opens the exact global container video stream. Refuses an absent/non-video index.
    bool OpenVideoStream(const std::filesystem::path& path, uint32_t container_index, std::string& out_error,
                         const std::atomic<bool>* cancelled = nullptr);
    bool OpenVideoStream(const std::shared_ptr<const MediaReadCapability>& source, uint32_t container_index,
                         std::string& out_error, const std::atomic<bool>* cancelled = nullptr);
    // Opens one global container audio stream without a video decoder.
    // The selected stream is independent of transient monitoring selection.
    bool OpenAudioStream(const std::filesystem::path& path, uint32_t container_index, std::string& out_error,
                         const std::atomic<bool>* cancelled = nullptr);
    bool OpenAudioStream(const std::shared_ptr<const MediaReadCapability>& source, uint32_t container_index,
                         std::string& out_error, const std::atomic<bool>* cancelled = nullptr);

    // Validates the bytes retained by the open source's immutable read lease.
    bool ValidateContentIdentity(const std::array<uint8_t, 32>& expected, std::string& error,
                                 const std::atomic<bool>* cancelled = nullptr) const;
    [[nodiscard]] uint64_t AudioSeekCount() const noexcept;
    [[nodiscard]] uint64_t AudioDecodedFrameCount() const noexcept;
    // Closes the file and stops any running playback decode (see Task 6).
    void Close();

    [[nodiscard]] bool HasVideoStream() const noexcept;
    // Whether the open file has AT LEAST ONE audio track whose decoder opened.
    // Says nothing about how many, nor about whether a given playback run
    // actually delivers audio -- see AudioTracks() and PlaybackDeliversAudio().
    [[nodiscard]] bool HasAudioStream() const noexcept;

    // The opened clip's own frame rate in frames per second, or 0.0 when it is
    // unknown (not open, no video stream, or a container that declares no
    // usable rate). Callers use it to pace presentation and to size buffers
    // that hold "some number of frames worth of time" -- neither may assume a
    // fixed rate, since ExoSnap records anything the user configures.
    [[nodiscard]] double VideoFrameRate() const noexcept;

    // The opened clip's coded frame size, or 0 when it is unknown (not open,
    // no video stream). Callers use it to size buffers by memory rather than
    // by frame count -- a depth that is sensible at 1080p can be a gigabyte at
    // 2160p once multiplied out.
    [[nodiscard]] int VideoWidth() const noexcept;
    [[nodiscard]] int VideoHeight() const noexcept;

    // Whether the CURRENT playback run produces audio blocks AT ALL. Valid
    // once StartPlaybackDecode() has returned; false before any run.
    //
    // Distinct from HasAudioStream(), which only says the file has a decodable
    // audio track: building a playback resampler happens per run and can fail
    // on its own, after which this engine delivers video only. A caller that
    // paces video off an audio clock MUST consult this rather than
    // HasAudioStream(), or it will wait forever on a clock nothing advances.
    //
    // With several audio tracks the answer is deliberately "at least one", not
    // "all of them": one track failing to build its resampler must not silence
    // the tracks that did, and the audio clock this exists to protect advances
    // just as well on one track as on three. The delivered blocks are then the
    // mix of the tracks that DID initialize -- the failing one is logged and
    // stays silent for the run. A caller cannot tell from this return value
    // how many tracks are audible, and does not need to: the question it
    // answers is only "will a clock advance if I start one".
    [[nodiscard]] bool PlaybackDeliversAudio() const noexcept;

    // Seeks to the keyframe at or before target_us and decodes forward to the
    // first frame at or after target_us. Synchronous; intended for the scrub
    // / trim-handle-drag path, called from a caller-owned worker thread (see
    // EditPlayerSession, Task 8) so it never blocks the UI thread. Returns
    // nullopt if not open, there is no video stream, or decode fails.
    [[nodiscard]] std::optional<DecodedVideoFrame> DecodeFrameAt(int64_t target_us);

    // Same contract as DecodeFrameAt, but returns the frame unconverted (raw
    // decoder planes) for the GPU conversion path
    // (docs/architecture/edit-and-export.md) instead of CPU-converted BGRA --
    // EditPlayerSession drives this one for
    // the editor player's own scrub/trim-handle-drag seeks, so its result can
    // go straight to EditFrameGpuConverter without an extra CPU round trip.
    // DecodeFrameAt above stays the one the timeline thumbnail strip uses
    // (TimelineThumbnailSource): a QImage tile needs BGRA either way, and
    // thumbnail decoding is off the playback critical path, so there is
    // nothing for a GPU hop to save there.
    [[nodiscard]] std::optional<RawDecodedVideoFrame> DecodeFrameAtRaw(int64_t target_us);
    [[nodiscard]] std::optional<RawDecodedVideoFrame> ReadFrameAtRaw(int64_t target_us, VideoReadMode mode,
                                                                     uint64_t generation = 0,
                                                                     const std::atomic<bool>* cancelled = nullptr);
    [[nodiscard]] const VideoReadMeasurements& VideoReadStats() const noexcept;

    // Synchronous, single-owner range decode for timeline rendering. The output
    // is exactly frame_count stereo Float32 frames at 48 kHz, with source gaps
    // filled by silence. Fails if any declared audio track cannot be decoded.
    bool DecodeAudioRange(int64_t first_sample, uint32_t frame_count, std::vector<float>& output, std::string& error,
                          const std::atomic<bool>* cancelled = nullptr);

    // Reads one global container audio stream at unity gain, independent of
    // monitor controls. first_sample is absolute media-local 48 kHz time.
    bool DecodeAudioStreamRange(uint32_t container_index, int64_t first_sample, uint32_t frame_count,
                                std::vector<float>& output, std::string& error);

    // Audio-only analysis cursor. Adjacent calls retain decoder/resampler state
    // and bounded frame tails. Discontinuous requests seek with normal preroll.
    bool ReadAudioStreamSequential(uint32_t container_index, int64_t first_sample, uint32_t frame_count,
                                   std::vector<float>& output, std::string& error,
                                   const std::atomic<bool>* cancelled = nullptr);
    // Sorted, disjoint half-open normalized 48 kHz spans copied from decoded
    // samples by the last audio range read. Excludes gap/tail padding and is
    // empty after a failed read.
    // Single-owner observation; invalidated by the next audio read or Close().
    [[nodiscard]] const std::vector<AudioSampleSpan>& AudioDecodedCoverage() const noexcept;
    // Every audio track the open file carries, in stream order. `name` comes
    // from the container's track name and is empty for recordings written
    // before names were muxed — callers fall back to a positional label rather
    // than guessing a source from the track order. An empty vector means the
    // file has no audio at all.
    //
    // A track whose decoder could not be opened is still listed: the question
    // is what the RECORDING carries, and leaving a track out would
    // misrepresent the recording rather than the failure. Such a track
    // contributes nothing to playback (HasAudioStream() answers that side).
    //
    // Returns a copy, not a reference to the member: callers read this from
    // another thread than the one running playback, and Close() clears the
    // member -- a reference handed across that boundary could outlive what it
    // points at. The vector holds at most a handful of entries.
    // cppcheck-suppress returnByReference
    [[nodiscard]] std::vector<AudioTrackDescription> AudioTracks() const;
    [[nodiscard]] AudioMetadataReadResult AudioMetadata() const;
    // Selection changes require a stopped decode run. The same snapshot is used
    // by continuous playback and range decoding for export.
    // Reusing an external legacy binding on a provisional lease can verify source bytes.
    bool SetMonitorSelection(MonitorSelectionSnapshot selection, std::string& error,
                             const std::atomic<bool>* cancelled = nullptr);

    // ---- Continuous playback decode ----

    // Starts decoding forward continuously from `start_us`, delivering frames
    // and audio via the callbacks below until StopPlaybackDecode() is called.
    // No-op if not open or already running.
    //
    // Runs on THREE threads -- demux, video decode+wrap, audio
    // decode+resample+mix -- so that audio never depends on video keeping up
    // (docs/architecture/edit-and-export.md).
    // Every audio track decodes on that one audio thread and is summed there,
    // so the track count changes what a block CONTAINS, never how many arrive.
    // Consequences for callers:
    //
    // - on_video and on_audio are invoked from two DIFFERENT threads and may
    //   run concurrently. Each is called serially with respect to itself.
    // - This engine paces ITSELF, on the demux thread: it stops reading packets
    //   once it has demuxed further ahead of current_media_time_us than the
    //   read-ahead window (ShouldDemuxMorePackets, edit_playback_pacing.h),
    //   which bounds how far ahead of the clock either decode thread can run.
    //   No caller is required to block a callback to achieve that -- and since
    //   the 2026-08-03 GPU render path removed EditPlayerSession's video frame
    //   queue, on_video no longer blocks at all: it hands the frame to the
    //   renderer's single-slot mailbox and returns.
    // - A callback MAY still block (on_audio does, on a full WASAPI ring). A
    //   caller whose callback can block must release it before calling
    //   StopPlaybackDecode(), or the join inside will hang: the engine can wake
    //   its own waits, not the caller's. See EditPlayerSession::Pause().
    //
    // current_media_time_us reports the playback clock in absolute media time
    // (the caller's audio clock), or any NEGATIVE value when no clock is
    // available. The video thread discards a decoded frame before wrapping it
    // (WrapRawDecodedFrame) when that clock has already passed the frame's
    // timestamp -- the caller's GPU colour conversion is the expensive part,
    // and the frame would only be dropped on presentation anyway, so there is
    // no point paying for the wrap either. With no clock, nothing is
    // discarded. An empty std::function is treated the same as "no clock".
    //
    // Delivers unconverted (RawDecodedVideoFrame) video for the editor
    // player's GPU render path (docs/architecture/edit-and-export.md) -- the
    // caller's own EditFrameGpuConverter does the colour conversion, not this
    // engine.
    // Disabled audio skips source-audio admission and creates no audio decode
    // queue or resamplers. It does not confirm or change the monitoring choice.
    void StartPlaybackDecode(int64_t start_us, VideoFrameCallback on_video, AudioBlockCallback on_audio,
                             std::function<int64_t()> current_media_time_us,
                             PlaybackAudioMode audio_mode = PlaybackAudioMode::MonitorSelection);

    // Stops and joins the playback decode threads, if running. Safe to call
    // even if not running (no-op). Called from Close() and the destructor.
    void StopPlaybackDecode();

  private:
    bool OpenSource(const std::filesystem::path& path, std::string& out_error, const std::atomic<bool>* cancelled,
                    std::optional<uint32_t> audio_stream, const std::shared_ptr<const MediaReadCapability>& source = {},
                    std::optional<uint32_t> video_stream = {});
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace exosnap::engine
