#include <exosnap/engine/audio_media_manifest.h>
#include <exosnap/engine/backend_tuning.h>
#include <exosnap/engine/codec_types.h>
#include <exosnap/engine/edit_automation.h>
#include <exosnap/engine/edit_export_plan.h>
#include <exosnap/engine/edit_gain_envelope.h>
#include <exosnap/engine/edit_player_engine.h>
#include <exosnap/engine/edit_timeline.h>
#include <exosnap/engine/edit_timeline_compositor.h>
#include <exosnap/engine/edit_timeline_export.h>
#include <exosnap/engine/edit_timeline_render.h>
#include <exosnap/engine/edit_types.h>
#include <exosnap/engine/mp4_remuxer.h>
#include <exosnap/engine/performance_measurements.h>
#include <exosnap/engine/recorder_session.h>
#include <exosnap/engine/recording_media_types.h>
#include <exosnap/engine/sdr_transfer.h>

#include "test_timestamp_media.h"
#include "test_unique_temp.h"

#include <gtest/gtest.h>

#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <ratio>
#include <system_error>
#include <vector>

using namespace exosnap::engine;

TEST(EditTimelineMedia, RenderUsesSourceRelativeTimeWithShiftedOrigins) {
    for (const int64_t offset : {0LL, 10'000'000LL}) {
        const auto source = exosnap_test::UniqueTempPath("origin-source.mkv");
        const auto output = exosnap_test::UniqueTempPath("origin-render.mkv");
        ASSERT_TRUE(RemuxTimestampMedia(source, offset));
        auto metadata = ProbeEditMedia(source);
        ASSERT_TRUE(metadata.error.empty()) << metadata.error;
        ASSERT_TRUE(metadata.render_color_supported) << metadata.render_color_reason;
        ASSERT_EQ(metadata.audio_metadata.actual_tracks.size(), 1u);
        const auto& audio = metadata.audio_metadata;
        TimelineRenderSnapshot snapshot;
        snapshot.sources = {{1, source, metadata}};
        snapshot.sources.front().monitor_selection =
            MonitorSelectionSnapshot{audio.selection_media_id,
                                     {1},
                                     {{audio.actual_tracks.front().track_id, 1.0f, false}},
                                     true,
                                     audio.unverified_asset_binding};
        snapshot.timeline = {
            {{1, 1, 1, false, 0, 200'000, 800'000}, {2, 1, 1, true, 0, 200'000, 800'000}}, {}, 600'000};
        snapshot.timeline.output_fps_num = 30;
        const auto plan = ClassifyEditExport(snapshot, {TimelineExportEligibility::RenderRequired, {}}, false);
        ASSERT_EQ(plan.path, EditExportPath::Render) << plan.reason;
        EditTimelineReader reader;
        std::string error;
        ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
        TimelineVideoFrame frame;
        ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
        ASSERT_EQ(frame.layers.size(), 1u);
        EXPECT_GE(frame.layers.front().frame.pts_us, 167'000);
        EXPECT_LE(frame.layers.front().frame.pts_us, 200'000);
        RecorderConfig config;
        config.video_codec = VideoCodec::H264;
        TimelineRenderMeasurements measurements;
        const auto result =
            RenderEditTimeline(snapshot, plan, config, output, false, RemuxNoopCallback(), &measurements);
        ASSERT_TRUE(result.success) << result.message;
        EXPECT_EQ(measurements.video_frames, 18u);
        EXPECT_EQ(measurements.audio_frames, 28'800u);
        EditPlayerEngine rendered;
        ASSERT_TRUE(rendered.Open(output, error)) << error;
        ASSERT_TRUE(rendered.DecodeFrameAtRaw(0));
        std::vector<float> actual, expected;
        ASSERT_TRUE(reader.AudioAt(0, 480, expected, error)) << error;
        EXPECT_TRUE(
            std::any_of(expected.begin(), expected.end(), [](float sample) { return std::abs(sample) > 0.02f; }));
        ASSERT_TRUE(rendered.DecodeAudioStreamRange(1, 0, 480, actual, error)) << error;
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i < actual.size(); ++i)
            ASSERT_NEAR(actual[i], expected[i], 0.0005f) << i;
        rendered.Close();
        std::error_code ignored;
        std::filesystem::remove(output, ignored);
        std::filesystem::remove(std::filesystem::path(output.wstring() + L".exosnap.json"), ignored);
        std::filesystem::remove(source, ignored);
    }
}

namespace {
TimelineRenderSnapshot Fixture(const std::filesystem::path& directory) {
    TimelineRenderSnapshot result;
    for (uint64_t id : {1ULL, 2ULL}) {
        const auto path = directory / (id == 1 ? L"red.mkv" : L"blue.mkv");
        result.sources.push_back({id, path, ProbeEditMedia(path)});
    }
    result.timeline = {{{1, 1, 1, false, 0, 0, 2'000'000},
                        {2, 2, 2, false, 1'500'000, 0, 2'000'000},
                        {3, 1, 1, true, 0, 0, 2'000'000},
                        {4, 2, 2, true, 1'500'000, 0, 2'000'000}},
                       {{1, 2, 500'000}},
                       3'500'000};
    return result;
}
} // namespace

class EditCopyBaseline : public testing::Test {
  protected:
    std::filesystem::path output = exosnap_test::UniqueTempPath("hdr-copy.mp4");
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove(output, error);
    }
};

TEST_F(EditCopyBaseline, BaselinePreviewFailureCopy) {
    const auto source = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto metadata = ProbeEditMedia(source);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    const TimelineExportClip clip{source, 0, metadata.duration_us, 0};
    ASSERT_EQ(AssessTimelineExport({clip}, true).eligibility, TimelineExportEligibility::StreamCopy);
    EditPlayerEngine player;
    std::string error;
    std::atomic<bool> cancelled{true};
    ASSERT_FALSE(player.Open(source, error, &cancelled));
    ASSERT_FALSE(error.empty());
    EXPECT_FALSE(player.HasVideoStream());
    const auto assessment = AssessTimelineExport({clip}, true);
    ASSERT_EQ(assessment.eligibility, TimelineExportEligibility::StreamCopy) << assessment.reason;
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, source, metadata}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    EXPECT_EQ(ClassifyEditExport(snapshot, assessment, true).path, EditExportPath::StreamCopy);
    const auto copied = ExportTimelineStreamCopy({clip}, output, true);
    ASSERT_TRUE(copied.success) << copied.message;
    ASSERT_TRUE(player.Open(output, error)) << error;
    EXPECT_TRUE(player.DecodeFrameAtRaw(0));
    EXPECT_TRUE(player.DecodeFrameAtRaw(metadata.duration_us / 2));
}

TEST_F(EditCopyBaseline, BaselineHdrCopy) {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
    const auto source = root / ".workspace" / "test-fixtures" / "hdr10_test_1080p60.mp4";
    if (!std::filesystem::exists(source))
        GTEST_SKIP() << "No native HDR10 fixture present: " << source.string();
    const auto metadata = ProbeEditMedia(source);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    ASSERT_FALSE(metadata.render_color_supported);
    ASSERT_FALSE(metadata.render_color_reason.empty());
    EditPlayerEngine original;
    std::string error;
    ASSERT_TRUE(original.Open(source, error)) << error;
    const auto original_frame = original.DecodeFrameAtRaw(0);
    ASSERT_TRUE(original_frame);
    ASSERT_TRUE(original_frame->is_pq_source);
    ASSERT_EQ(original_frame->format, DecodedPixelFormat::Yuv420P10);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, source, metadata}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    const TimelineExportClip clip{source, 0, metadata.duration_us, 0};
    const auto assessment = AssessTimelineExport({clip}, true);
    ASSERT_EQ(assessment.eligibility, TimelineExportEligibility::StreamCopy) << assessment.reason;
    EXPECT_EQ(ClassifyEditExport(snapshot, assessment, true).path, EditExportPath::StreamCopy);
    const auto rendered = ClassifyEditExport(snapshot, {TimelineExportEligibility::RenderRequired, {}}, false);
    EXPECT_EQ(rendered.path, EditExportPath::Unsupported);
    EXPECT_EQ(rendered.reason, metadata.render_color_reason);
    const auto result = ExportTimelineStreamCopy({clip}, output, true);
    ASSERT_TRUE(result.success) << result.message;
    EditPlayerEngine copied;
    ASSERT_TRUE(copied.Open(output, error)) << error;
    const auto copied_frame = copied.DecodeFrameAtRaw(0);
    ASSERT_TRUE(copied_frame);
    EXPECT_TRUE(copied_frame->is_pq_source);
    EXPECT_EQ(copied_frame->format, original_frame->format);
    EXPECT_EQ(copied_frame->primaries, original_frame->primaries);
    EXPECT_EQ(copied_frame->transfer, original_frame->transfer);
    EXPECT_EQ(copied_frame->matrix, original_frame->matrix);
    EXPECT_EQ(copied_frame->range, original_frame->range);
    EXPECT_EQ(copied_frame->width, original_frame->width);
    EXPECT_EQ(copied_frame->height, original_frame->height);
}

TEST(EditRenderPlan, StreamCopyRemainsIndependentOfRenderColorAndContainerLimits) {
    TimelineRenderSnapshot snapshot;
    const TimelineExportAssessment copy{TimelineExportEligibility::StreamCopy, {}};
    EXPECT_EQ(ClassifyEditExport(snapshot, copy, true).path, EditExportPath::StreamCopy);
    EXPECT_EQ(ClassifyEditExport(snapshot, {TimelineExportEligibility::RenderRequired, {}}, false).path,
              EditExportPath::Unsupported);
    snapshot.timeline.crossfades.push_back({1, 2, 500000});
    EXPECT_EQ(ClassifyEditExport(snapshot, copy, true).path, EditExportPath::Unsupported);
}

TEST(EditRenderPlan, CrossfadeRequiresHonestColorAndKeepsExactFrameRate) {
    TimelineRenderSnapshot snapshot;
    EditMediaMetadata metadata;
    metadata.duration_us = 2'000'000;
    metadata.width = 320;
    metadata.height = 180;
    metadata.fps_num = 30000;
    metadata.fps_den = 1001;
    metadata.render_color_supported = true;
    snapshot.sources = {{1, L"a.mkv", metadata}, {2, L"b.mkv", metadata}};
    snapshot.timeline = {
        {{1, 1, 1, false, 0, 0, 2'000'000}, {2, 2, 2, false, 1'500'000, 0, 2'000'000}}, {{1, 2, 500'000}}, 3'500'000};
    const TimelineExportAssessment copy{TimelineExportEligibility::RenderRequired, {}};
    const auto plan = ClassifyEditExport(snapshot, copy, false);
    EXPECT_EQ(plan.path, EditExportPath::Render);
    EXPECT_EQ(plan.fps_num, 30000);
    EXPECT_EQ(plan.fps_den, 1001);
    snapshot.sources[1].metadata.render_color_supported = false;
    snapshot.sources[1].metadata.render_color_reason = "HDR render is unsupported.";
    const auto unsupported = ClassifyEditExport(snapshot, copy, false);
    EXPECT_EQ(unsupported.path, EditExportPath::Unsupported);
    EXPECT_EQ(unsupported.reason, "HDR render is unsupported.");
}

TEST(EditTimelineMedia, SharedReaderSeeksAudioAndRealExportReopens) {
    wchar_t directory[32768]{};
    if (!GetEnvironmentVariableW(L"EXOSNAP_EDIT_RENDER_FIXTURES", directory, 32768))
        GTEST_SKIP() << "Set EXOSNAP_EDIT_RENDER_FIXTURES to generated red/blue media.";
    auto snapshot = Fixture(std::filesystem::path(directory));
    for (auto& source : snapshot.sources) {
        ASSERT_TRUE(source.metadata.error.empty()) << source.metadata.error;
        const auto& audio = source.metadata.audio_metadata;
        ASSERT_EQ(audio.actual_tracks.size(), 1u);
        ASSERT_TRUE(audio.unverified_asset_binding);
        const auto& track = audio.actual_tracks.front();
        ASSERT_EQ(track.stream_index.value, 0u);
        ASSERT_NE(track.track_id, AudioTrackId{});
        source.monitor_selection = MonitorSelectionSnapshot{
            audio.selection_media_id, {1}, {{track.track_id, 1.0f, false}}, true, audio.unverified_asset_binding};
    }
    const auto plan = ClassifyEditExport(snapshot, {TimelineExportEligibility::RenderRequired, {}}, false);
    ASSERT_EQ(plan.path, EditExportPath::Render) << plan.reason;
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    const auto begin = std::chrono::steady_clock::now();
    size_t delivered = 0;
    double maximum_seek_ms = 0;
    for (int64_t time :
         {0LL, 1'499'999LL, 1'500'000LL, 1'750'000LL, 1'999'999LL, 2'000'000LL, 3'000'000LL, 1'750'000LL, 0LL}) {
        const auto seek = std::chrono::steady_clock::now();
        TimelineVideoFrame frame;
        ASSERT_TRUE(reader.VideoAt(time, frame, error)) << error;
        const auto expected = EvaluateTimeline(snapshot.timeline, time);
        ASSERT_EQ(frame.layers.size(), expected.video.size());
        for (size_t i = 0; i < frame.layers.size(); ++i) {
            EXPECT_EQ(frame.layers[i].weight, expected.video[i].weight);
            EXPECT_GE(frame.layers[i].frame.pts_us, expected.video[i].source_us - 33334);
            EXPECT_LE(frame.layers[i].frame.pts_us, expected.video[i].source_us + 33334);
        }
        maximum_seek_ms =
            std::max(maximum_seek_ms,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - seek).count());
        ++delivered;
    }
    const double seek_elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::vector<float> samples;
    ASSERT_TRUE(reader.AudioAt(0, 48000, samples, error)) << error;
    for (size_t i = 0; i < samples.size(); ++i)
        ASSERT_NEAR(samples[i], 0.25, 0.0001) << "PCM continuity at sample " << i;
    ASSERT_TRUE(reader.AudioAt(84000, 480, samples, error)) << error;
    EXPECT_NEAR(samples[0], 0, 0.0001);
    EXPECT_NEAR(samples[958], -0.00998, 0.0001);
    ASSERT_TRUE(reader.AudioAt(84480, 480, samples, error)) << error;
    EXPECT_NEAR(samples[0], -0.01, 0.0001);
    // Two video cursors at most, plus one audio cursor per clip audible inside
    // the crossfade.
    EXPECT_LE(reader.PeakDecoders(), 4u);
    auto split = snapshot;
    split.timeline = {{{1, 1, 1, false, 0, 0, 1'000'000},
                       {2, 1, 2, false, 500'000, 1'000'000, 2'000'000},
                       {3, 1, 1, true, 0, 0, 1'000'000},
                       {4, 1, 2, true, 500'000, 1'000'000, 2'000'000}},
                      {{1, 2, 500'000}},
                      1'500'000};
    EditTimelineReader split_reader;
    ASSERT_TRUE(split_reader.Open(
        split, ClassifyEditExport(split, {TimelineExportEligibility::RenderRequired, {}}, false), error));
    TimelineVideoFrame split_frame;
    ASSERT_TRUE(split_reader.VideoAt(750000, split_frame, error)) << error;
    ASSERT_EQ(split_frame.layers.size(), 2u);
    EXPECT_NEAR(static_cast<double>(split_frame.layers[0].frame.pts_us), 750000, 33334);
    EXPECT_NEAR(static_cast<double>(split_frame.layers[1].frame.pts_us), 1250000, 33334);
    EXPECT_EQ(split_reader.PeakDecoders(), 2u);
    ASSERT_TRUE(split_reader.AudioAt(36000, 480, samples, error)) << error;
    EXPECT_NEAR(samples.front(), 0.25, 0.0001);
    RecorderConfig config;
    config.video_codec = VideoCodec::H264;
    NvencTuning tuning;
    tuning.bframes = 2;
    config.backend_tuning = tuning;
    const auto output = std::filesystem::path(directory) / L"crossfade.mkv";
    std::error_code ignored;
    std::filesystem::remove(output, ignored);
    TimelineRenderMeasurements stats;
    const auto copies = ReadPerformanceMeasurement(PerformanceStage::DecodeGpuCopy).calls;
    const auto readbacks = ReadPerformanceMeasurement(PerformanceStage::DecodeReadback).calls;
    const auto uploads = ReadPerformanceMeasurement(PerformanceStage::GpuUpload).calls;
    EnablePerformanceMeasurements(true);
    const auto result = RenderEditTimeline(snapshot, plan, config, output, false, RemuxNoopCallback(), &stats);
    EnablePerformanceMeasurements(false);
    std::cout << "export_video_transport copies="
              << ReadPerformanceMeasurement(PerformanceStage::DecodeGpuCopy).calls - copies
              << " readbacks=" << ReadPerformanceMeasurement(PerformanceStage::DecodeReadback).calls - readbacks
              << " upload_calls=" << ReadPerformanceMeasurement(PerformanceStage::GpuUpload).calls - uploads << '\n';
    ASSERT_TRUE(result.success) << result.message;
    EXPECT_EQ(stats.video_frames, 105u);
    EXPECT_EQ(stats.audio_frames, 168000u);
    EXPECT_LE(stats.peak_decoders, 4u);
    auto unavailable_device = config;
    unavailable_device.resolved_encoder_device.valid = true;
    unavailable_device.resolved_encoder_device.adapter_luid = -1;
    const auto unavailable_output = std::filesystem::path(directory) / L"unavailable-adapter.mkv";
    std::filesystem::remove(unavailable_output, ignored);
    const auto unavailable =
        RenderEditTimeline(snapshot, plan, unavailable_device, unavailable_output, false, RemuxNoopCallback());
    EXPECT_FALSE(unavailable.success);
    EXPECT_EQ(unavailable.message, "No supported encoder adapter is available for timeline rendering.");
    EXPECT_FALSE(std::filesystem::exists(unavailable_output));
    unavailable_device.resolved_encoder_device.valid = false;
    unavailable_device.resolved_encoder_device.reason = "The selected adapter capability probe did not complete.";
    const auto unprobed =
        RenderEditTimeline(snapshot, plan, unavailable_device, unavailable_output, false, RemuxNoopCallback());
    EXPECT_FALSE(unprobed.success);
    EXPECT_EQ(unprobed.message, unavailable_device.resolved_encoder_device.reason);
    EXPECT_FALSE(std::filesystem::exists(unavailable_output));
    EditPlayerEngine reopened;
    ASSERT_TRUE(reopened.Open(output, error)) << error;
    for (int64_t time : {500000LL, 1750000LL, 3000000LL}) {
        const auto frame = reopened.DecodeFrameAt(time);
        ASSERT_TRUE(frame.has_value());
        const auto* pixel = frame->bgra.get() + frame->stride_bytes * 90 + 160 * 4;
        if (time == 500000) {
            EXPECT_GT(pixel[2], 245);
            EXPECT_LT(pixel[0], 10);
        }
        if (time == 1750000) {
            const auto evaluated = EvaluateTimeline(snapshot.timeline, frame->pts_us);
            ASSERT_EQ(evaluated.video.size(), 2u);
            EXPECT_NEAR(pixel[2], LinearToBt709(static_cast<float>(evaluated.video[0].weight)) * 255, 5);
            EXPECT_NEAR(pixel[0], LinearToBt709(static_cast<float>(evaluated.video[1].weight)) * 255, 5);
        }
        if (time == 3000000) {
            EXPECT_GT(pixel[0], 245);
            EXPECT_LT(pixel[2], 10);
        }
    }
    const auto cancelled = std::filesystem::path(directory) / L"cancelled.mkv";
    std::filesystem::remove(cancelled, ignored);
    auto cancelled_at = std::chrono::steady_clock::now();
    const auto cancellation = RenderEditTimeline(snapshot, plan, config, cancelled, false, [&](float fraction) {
        if (fraction < 0.1f)
            return true;
        cancelled_at = std::chrono::steady_clock::now();
        return false;
    });
    const double cancel_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cancelled_at).count();
    EXPECT_FALSE(cancellation.success);
    EXPECT_FALSE(std::filesystem::exists(cancelled));
    std::cout << "timeline measurements: delivered=" << delivered << " seek_fps=" << delivered / seek_elapsed
              << " max_seek_ms=" << maximum_seek_ms << " render_fps=" << stats.video_frames * 1000 / stats.elapsed_ms
              << " compositor_textures=" << stats.compositor_texture_creations
              << " peak_decoders=" << stats.peak_decoders << " peak_encoder_backlog=" << stats.peak_encoder_backlog
              << " cancel_ms=" << cancel_ms << '\n';
}

static void CompareLayeredExport(bool animated, bool audio_automation = false) {
    wchar_t directory[32768]{};
    if (!GetEnvironmentVariableW(L"EXOSNAP_EDIT_RENDER_FIXTURES", directory, 32768))
        GTEST_SKIP() << "Set EXOSNAP_EDIT_RENDER_FIXTURES to generated red/blue media.";
    auto snapshot =
        Fixture(audio_automation ? std::filesystem::path(directory) / L"long" : std::filesystem::path(directory));
    // Red on the lower track for 2 s, half-transparent blue in front of it from
    // 0.5 s to 1.5 s, then one second of blank time before the timeline end.
    snapshot.timeline = {};
    snapshot.timeline.tracks = {{10, false}, {20, false}};
    TimelineClip red{1, 1, 0, false, 0, 0, 2'000'000};
    red.track = 20;
    TimelineClip blue{2, 2, 0, false, 500'000, 0, 1'000'000};
    blue.track = 10;
    blue.opacity = 0.5;
    if (animated) {
        blue.opacity_channel.keys = {{0, 0.2}, {500000, 0.8}, {900000, 0.4}};
        blue.transform = {0.1, 0, 0.5, 30};
        blue.transform_channels[0].keys = {{0, 0}, {500000, 0.1}};
        blue.transform_channels[3].keys = {{0, 0}, {500000, 30}};
    }
    if (audio_automation) {
        red.source_out_us = 11'000'000;
        blue.source_out_us = 9'000'000;
    }
    snapshot.timeline.clips = {red, blue};
    snapshot.timeline.duration_us = audio_automation ? 12'000'000 : 3'000'000;
    if (audio_automation) {
        for (auto& source : snapshot.sources) {
            const auto& audio = source.metadata.audio_metadata;
            ASSERT_EQ(audio.actual_tracks.size(), 1u);
            source.monitor_selection = MonitorSelectionSnapshot{audio.selection_media_id,
                                                                {1},
                                                                {{audio.actual_tracks.front().track_id, 1.0f, false}},
                                                                true,
                                                                audio.unverified_asset_binding};
        }
        const auto& metadata = snapshot.sources.front().metadata;
        const auto stream = std::find_if(metadata.streams.begin(), metadata.streams.end(),
                                         [](const auto& value) { return value.kind == TimelineStreamKind::Audio; });
        ASSERT_NE(stream, metadata.streams.end());
        snapshot.timeline.tracks.push_back({30, true, true, -3});
        TimelineClip audio{3, 1, 0, true, 0, 0, 11'000'000};
        audio.track = 30;
        audio.stream = TimelineStreamRef{1, metadata.audio_metadata.actual_tracks.front().track_id,
                                         stream->container_index, TimelineStreamKind::Audio};
        audio.gain_db = -3;
        audio.gain_envelope.channel.keys = {{0, 0, KeyInterpolation::Smooth}, {11'000'000, -6}};
        audio.gain_envelope.ranges = {{48000, 8 * 48000, 3840, -12}};
        snapshot.timeline.clips.push_back(audio);
    }
    const auto plan = ClassifyEditExport(snapshot, {TimelineExportEligibility::RenderRequired, {}}, false);
    ASSERT_EQ(plan.path, EditExportPath::Render) << plan.reason;
    RecorderConfig config;
    config.video_codec = VideoCodec::H264;
    const auto output = std::filesystem::path(directory) / (audio_automation ? L"layered-envelope.mkv"
                                                            : animated       ? L"layered-animated.mkv"
                                                                             : L"layered.mkv");
    std::error_code ignored;
    std::filesystem::remove(output, ignored);
    TimelineRenderMeasurements stats;
    const auto result = RenderEditTimeline(snapshot, plan, config, output, false, RemuxNoopCallback(), &stats);
    ASSERT_TRUE(result.success) << result.message;
    EXPECT_EQ(stats.video_frames, audio_automation ? 360u : 90u);

    // The preview path: the same reader and compositor on a separate device.
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    ASSERT_TRUE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                            nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put())));
    EditTimelineCompositor compositor;
    std::string error;
    ASSERT_TRUE(compositor.Init(device.get(), context.get(), plan.output, error)) << error;
    EditTimelineReader reader;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    const auto preview_pixel = [&](int64_t time_us) {
        TimelineVideoFrame frame;
        EXPECT_TRUE(reader.VideoAt(time_us, frame, error, VideoReadMode::RandomAccess)) << error;
        EXPECT_TRUE(compositor.Compose(frame.layers, error)) << error;
        D3D11_TEXTURE2D_DESC desc{};
        compositor.Result()->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        winrt::com_ptr<ID3D11Texture2D> staging;
        EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.put())));
        context->CopyResource(staging.get(), compositor.Result());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        EXPECT_TRUE(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)));
        std::array<uint8_t, 3> pixel{};
        std::memcpy(pixel.data(), static_cast<const uint8_t*>(mapped.pData) + mapped.RowPitch * 90 + 160 * 4, 3);
        context->Unmap(staging.get(), 0);
        return pixel;
    };
    EditPlayerEngine exported;
    ASSERT_TRUE(exported.Open(output, error)) << error;
    const auto linear = [](uint8_t code) { return Bt709ToLinear(code / 255.0f); };
    std::array<float, 3> red_linear{};
    const int64_t blank_time = audio_automation ? 11'500'000 : 2'500'000;
    for (const int64_t time :
         {int64_t{250'000}, int64_t{500'000}, int64_t{750'000}, int64_t{1'000'000}, int64_t{1'400'000}, blank_time}) {
        const auto decoded = exported.DecodeFrameAt(time);
        ASSERT_TRUE(decoded.has_value());
        const auto* pixel = decoded->bgra.get() + decoded->stride_bytes * 90 + 160 * 4;
        const auto preview = preview_pixel(decoded->pts_us);
        for (size_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(pixel[channel], preview[channel], 6) << "time " << time << " channel " << channel;
        if (time == 250'000) {
            EXPECT_GT(pixel[2], 245);
            EXPECT_LT(pixel[0], 10);
            for (size_t channel = 0; channel < 3; ++channel)
                red_linear[channel] = linear(preview[channel]);
        }
        if (time == 1'000'000) {
            // Source-over in linear light: half blue in front of red, not added.
            EditPlayerEngine source;
            ASSERT_TRUE(source.Open(snapshot.sources[1].path, error)) << error;
            const auto blue_frame = source.DecodeFrameAt(0);
            ASSERT_TRUE(blue_frame.has_value());
            const auto* blue_pixel = blue_frame->bgra.get() + blue_frame->stride_bytes * 90 + 160 * 4;
            const auto evaluated = EvaluateTimeline(snapshot.timeline, decoded->pts_us);
            const auto opacity = static_cast<float>(evaluated.video_layers.back().contributions.front().opacity);
            for (size_t channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(
                    preview[channel],
                    LinearToBt709(opacity * linear(blue_pixel[channel]) + (1 - opacity) * red_linear[channel]) * 255, 3)
                    << "channel " << channel;
        }
        if (time == blank_time)
            for (size_t channel = 0; channel < 3; ++channel)
                EXPECT_LT(pixel[channel], 6) << "blank time renders black";
    }
    if (audio_automation) {
        reader.ResetAudio();
        std::vector<float> continuous_preview;
        for (int64_t first = 0; first < 12 * 48000; first += 480) {
            std::vector<float> block;
            ASSERT_TRUE(reader.AudioAt(first, 480, block, error)) << error;
            continuous_preview.insert(continuous_preview.end(), block.begin(), block.end());
        }
        for (const int64_t sample :
             {47999LL, 48000LL, 48001LL, 51839LL, 51840LL, 380159LL, 380160LL, 383999LL, 384000LL, 384001LL}) {
            std::vector<float> preview;
            std::vector<float> actual;
            const auto begin = continuous_preview.begin() + static_cast<ptrdiff_t>(sample * 2);
            preview.assign(begin, begin + 480 * 2);
            ASSERT_TRUE(exported.DecodeAudioStreamRange(1, sample, 480, actual, error)) << error;
            ASSERT_EQ(actual.size(), preview.size());
            for (size_t i = 0; i < actual.size(); ++i)
                ASSERT_NEAR(actual[i], preview[i], 0.000002f) << "sample " << sample << " component " << i;
        }
    }
}

TEST(EditTimelineMedia, TwelveSecondAnimatedVideoAndGainEnvelopeExportMatchesPreview) {
    CompareLayeredExport(true, true);
}
TEST(EditTimelineMedia, LayeredExportMatchesPreviewCompositionAndRendersBlankTimeBlack) {
    CompareLayeredExport(false);
}

TEST(EditTimelineMedia, AnimatedOpacityAndTransformExportMatchesPreviewAtKeysAndBetween) {
    CompareLayeredExport(true);
}

TEST(EditTimelineReader, BlankTimeIsBlackSilenceAndAnEmptyUpperTrackRevealsTheLowerOne) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto metadata = ProbeEditMedia(path);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    const auto d = metadata.duration_us;
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata}};
    // Track 1 is drawn in front of track 2. Track 1 holds only a later clip, so
    // before it starts the lower track shows through; a gap follows both.
    snapshot.timeline.tracks = {{1, false}, {2, false}};
    TimelineClip lower{1, 1, 0, false, 0, 0, d};
    lower.track = 2;
    TimelineClip upper{2, 1, 0, false, d / 2, 0, d};
    upper.track = 1;
    TimelineClip after_gap{3, 1, 0, false, 2 * d + 1'000'000, 0, d};
    after_gap.track = 2;
    snapshot.timeline.clips = {lower, upper, after_gap};
    snapshot.timeline.duration_us = 3 * d + 1'000'000;
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(d / 4, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 1u);
    EXPECT_EQ(frame.layers.front().layer, 0u);
    ASSERT_TRUE(reader.VideoAt(d / 2 + d / 4, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 2u);
    // Back to front: the lower track's clip first, the upper track's last.
    EXPECT_NEAR(static_cast<double>(frame.layers[0].frame.pts_us), static_cast<double>(d / 2 + d / 4), 40'000);
    EXPECT_NEAR(static_cast<double>(frame.layers[1].frame.pts_us), static_cast<double>(d / 4), 40'000);
    EXPECT_LT(frame.layers[0].layer, frame.layers[1].layer);
    for (const int64_t blank : {d + d / 2, 2 * d + 500'000}) {
        ASSERT_TRUE(reader.VideoAt(blank, frame, error, VideoReadMode::RandomAccess)) << error;
        EXPECT_TRUE(frame.layers.empty());
        EXPECT_EQ(frame.time_us, blank);
        EXPECT_EQ(frame.output.width, 64u);
    }
    ASSERT_TRUE(reader.VideoAt(2 * d + 1'000'000 + d / 4, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 1u);
    std::vector<float> samples;
    ASSERT_TRUE(reader.AudioAt(AudioSampleIndex(2 * d + 100'000), 4800, samples, error)) << error;
    ASSERT_EQ(samples.size(), 9600u);
    EXPECT_TRUE(std::all_of(samples.begin(), samples.end(), [](float value) { return value == 0; }));
    EXPECT_LE(reader.PeakDecoders(), 2u);
}

TEST(EditTimelineReader, ThreeVisibleTracksDecodeAsThreeOrderedLayers) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto metadata = ProbeEditMedia(path);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata}};
    snapshot.timeline.tracks = {{1, false}, {2, false}, {3, false}};
    for (uint64_t id = 1; id <= 3; ++id) {
        TimelineClip clip{id, 1, 0, false, 0, 0, metadata.duration_us};
        clip.track = id;
        clip.opacity = 0.5;
        snapshot.timeline.clips.push_back(clip);
    }
    snapshot.timeline.duration_us = metadata.duration_us;
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 3u);
    for (uint32_t index = 0; index < 3; ++index) {
        EXPECT_EQ(frame.layers[index].layer, index);
        EXPECT_DOUBLE_EQ(frame.layers[index].opacity, 0.5);
        EXPECT_DOUBLE_EQ(frame.layers[index].weight, 1);
    }
    EXPECT_EQ(reader.PeakDecoders(), 3u);
    // Disabling the middle track leaves two layers and retires its cursor on
    // the next frame instead of holding it open.
    snapshot.timeline.tracks[1].enabled = false;
    snapshot.timeline.revision = 2;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(33'333, frame, error)) << error;
    EXPECT_EQ(frame.layers.size(), 2u);
}

TEST(EditTimelineReader, PresentationRevisionRetainsSourceCursor) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto metadata = ProbeEditMedia(path);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    ASSERT_TRUE(metadata.content_identity_valid);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame first;
    ASSERT_TRUE(reader.VideoAt(0, first, error)) << error;
    ASSERT_EQ(first.layers.size(), 1u);
    snapshot.timeline.revision = 2;
    snapshot.timeline.clips.front().gain_db = -6;
    snapshot.timeline.clips.front().opacity = 0.5;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    TimelineVideoFrame updated;
    ASSERT_TRUE(reader.VideoAt(0, updated, error)) << error;
    ASSERT_EQ(updated.layers.size(), 1u);
    EXPECT_EQ(first.layers.front().frame.backing_frame, updated.layers.front().frame.backing_frame);
    const auto stats = reader.VideoReadStats();
    EXPECT_EQ(stats.seeks, 1u);
    EXPECT_EQ(stats.selected, 2u);
    EXPECT_EQ(stats.held, 1u);
}

TEST(EditTimelineReader, MappingChangeRetiresCursorWithoutLosingMeasurements) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto metadata = ProbeEditMedia(path);
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    ASSERT_TRUE(metadata.content_identity_valid);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    snapshot.timeline.clips.front().source_in_us = 1'000'000;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 1u);
    EXPECT_EQ(frame.layers.front().frame.pts_us, 1'000'000);
    EXPECT_EQ(reader.VideoReadStats().seeks, 2u);
    EXPECT_EQ(reader.VideoReadStats().selected, 2u);
    snapshot.timeline.clips.clear();
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    EXPECT_EQ(reader.VideoReadStats().seeks, 2u);
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    EXPECT_EQ(reader.VideoReadStats().seeks, 0u);
}
TEST(EditTimelineReader, LiveCapabilityVerificationUpgradeRetainsVideoDecoder) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto access = AcquireMediaReadCapability(path);
    ASSERT_TRUE(access.succeeded());
    const auto provisional = ProbeEditMedia(*access.value(), {}, {}, nullptr, false);
    ASSERT_TRUE(provisional.error.empty()) << provisional.error;
    ASSERT_FALSE(provisional.content_identity_valid);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, provisional, {}, *access.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, provisional.duration_us}}, {}, provisional.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame first;
    ASSERT_TRUE(reader.VideoAt(0, first, error)) << error;
    ASSERT_EQ(reader.VideoDecoderOpens(), 1u);
    const auto verified = ProbeEditMedia(*access.value());
    ASSERT_TRUE(verified.error.empty()) << verified.error;
    ASSERT_TRUE(verified.content_identity_valid);
    const auto proof = VerifyMediaIdentity(*access.value(), verified.content_sha256);
    ASSERT_TRUE(proof.succeeded());
    snapshot.sources.front().metadata = verified;
    snapshot.sources.front().identity_proof = *proof.value();
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    TimelineVideoFrame updated;
    ASSERT_TRUE(reader.VideoAt(0, updated, error)) << error;
    EXPECT_EQ(reader.VideoDecoderOpens(), 1u);
    EXPECT_EQ(first.layers.front().frame.backing_frame, updated.layers.front().frame.backing_frame);
    snapshot.sources.front().metadata.content_sha256.front() ^= 1;
    snapshot.sources.front().identity_proof.reset();
    const bool installed = reader.UpdateSnapshot(snapshot, plan, error);
    EXPECT_FALSE(installed && reader.VideoAt(0, updated, error));
    EXPECT_FALSE(error.empty());
}

TEST(EditTimelineReader, AdjacentVideoSplitsReuseOneLiveSourceCursor) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto access = AcquireMediaReadCapability(path);
    ASSERT_TRUE(access.succeeded());
    const auto metadata = ProbeEditMedia(*access.value());
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    const auto split = metadata.duration_us / 2;
    ASSERT_GT(split, 0);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata, {}, *access.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, split}, {2, 1, 1, false, split, split, metadata.duration_us}},
                         {},
                         metadata.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_TRUE(reader.VideoAt(split, frame, error)) << error;
    EXPECT_EQ(reader.VideoDecoderOpens(), 1u);
    EXPECT_LE(frame.layers.front().frame.pts_us, split);
    EXPECT_GT(frame.layers.front().frame.pts_us, 0);
}
TEST(EditTimelineReader, LiveVideoSplitAndMoveRetainTheAdmittedSourceDecoder) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "reordered_h264.mp4";
    const auto access = AcquireMediaReadCapability(path);
    ASSERT_TRUE(access.succeeded());
    const auto metadata = ProbeEditMedia(*access.value());
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata, {}, *access.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    const auto split = metadata.duration_us / 2;
    snapshot.timeline.clips.front().source_out_us = split;
    snapshot.timeline.clips.push_back({2, 1, 1, false, split, split, metadata.duration_us});
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_TRUE(reader.VideoAt(split, frame, error)) << error;
    EXPECT_EQ(reader.VideoDecoderOpens(), 1u);
    snapshot.timeline.clips.back().start_us += 100000;
    snapshot.timeline.duration_us += 100000;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(split + 100000, frame, error)) << error;
    EXPECT_EQ(reader.VideoDecoderOpens(), 1u);
    EXPECT_LE(frame.layers.front().frame.pts_us, split);
    EXPECT_GT(frame.layers.front().frame.pts_us, 0);
}
TEST(EditTimelineReader, ExplicitVideoStreamSelectsActualContainerTrackAndRejectsWrongKind) {
    wchar_t* configured = nullptr;
    size_t length = 0;
    ASSERT_EQ(_wdupenv_s(&configured, &length, L"EXOSNAP_EDIT_MULTIVIDEO_FIXTURE"), 0);
    const std::unique_ptr<wchar_t, decltype(&std::free)> fixture(configured, &std::free);
    if (!fixture)
        GTEST_SKIP() << "No explicit multi-video fixture configured.";
    const std::filesystem::path path(fixture.get());
    const auto access = AcquireMediaReadCapability(path);
    ASSERT_TRUE(access.succeeded());
    const auto metadata = ProbeEditMedia(*access.value());
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    std::vector<EditSourceStream> videos;
    for (const auto& stream : metadata.streams)
        if (stream.kind == TimelineStreamKind::Video)
            videos.push_back(stream);
    ASSERT_EQ(videos.size(), 2u);
    ASSERT_NE(videos.front().width, videos.back().width);
    EditPlayerEngine selected;
    std::string error;
    ASSERT_TRUE(selected.OpenVideoStream(*access.value(), videos.back().container_index, error)) << error;
    EXPECT_EQ(selected.VideoWidth(), videos.back().width);
    const auto decoded = selected.DecodeFrameAt(0);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->width, videos.back().width);
    EXPECT_GT(decoded->bgra[0], decoded->bgra[2]);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, path, metadata, {}, *access.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    snapshot.timeline.clips.front().stream =
        TimelineStreamRef{1, {}, videos.back().container_index, TimelineStreamKind::Video};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_EQ(frame.layers.size(), 1u);
    EXPECT_EQ(frame.layers.front().frame.width, static_cast<uint32_t>(videos.back().width));
    snapshot.timeline.clips.front().stream->container_index = videos.front().container_index;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    EXPECT_EQ(frame.layers.front().frame.width, static_cast<uint32_t>(videos.front().width));
    snapshot.timeline.clips.front().stream->kind = TimelineStreamKind::Audio;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    EXPECT_FALSE(reader.VideoAt(0, frame, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(selected.OpenVideoStream(*access.value(), 999, error));
    EXPECT_FALSE(selected.HasVideoStream());
}
TEST(EditTimelineReader, ChangedClipAssetCannotRetainAnotherAssetsDecoder) {
    wchar_t* configured = nullptr;
    size_t length = 0;
    ASSERT_EQ(_wdupenv_s(&configured, &length, L"EXOSNAP_EDIT_MULTIVIDEO_FIXTURE"), 0);
    const std::unique_ptr<wchar_t, decltype(&std::free)> fixture(configured, &std::free);
    if (!fixture)
        GTEST_SKIP() << "No explicit multi-video fixture configured.";
    const std::filesystem::path first_path(fixture.get());
    const auto second_path = first_path.parent_path() / "single-video-source.mkv";
    const auto first_access = AcquireMediaReadCapability(first_path);
    const auto second_access = AcquireMediaReadCapability(second_path);
    ASSERT_TRUE(first_access.succeeded());
    ASSERT_TRUE(second_access.succeeded());
    const auto first = ProbeEditMedia(*first_access.value());
    const auto second = ProbeEditMedia(*second_access.value());
    ASSERT_TRUE(first.error.empty()) << first.error;
    ASSERT_TRUE(second.error.empty()) << second.error;
    ASSERT_NE(first.width, second.width);
    TimelineRenderSnapshot snapshot;
    snapshot.sources = {{1, first_path, first, {}, *first_access.value()},
                        {2, second_path, second, {}, *second_access.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, first.duration_us}, {2, 1, 2, false, 1000000, 0, first.duration_us}},
                         {},
                         1000000 + first.duration_us};
    const EditRenderPlan plan{EditExportPath::Render, {}, {64, 64}, 30, 1};
    EditTimelineReader reader;
    std::string error;
    ASSERT_TRUE(reader.Open(snapshot, plan, error)) << error;
    TimelineVideoFrame frame;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    ASSERT_EQ(frame.layers.front().frame.width, static_cast<uint32_t>(first.width));
    snapshot.timeline.clips.front().asset = 2;
    snapshot.timeline.clips.front().source_out_us = second.duration_us;
    ASSERT_TRUE(reader.UpdateSnapshot(snapshot, plan, error)) << error;
    ASSERT_TRUE(reader.VideoAt(0, frame, error)) << error;
    EXPECT_EQ(frame.layers.front().frame.width, static_cast<uint32_t>(second.width));
    EXPECT_EQ(reader.VideoDecoderOpens(), 2u);
}
TEST(EditTimelineReader, MultiVideoCopyCannotChooseAnotherStreamThanTheAuthoredClip) {
    wchar_t* configured = nullptr;
    size_t length = 0;
    ASSERT_EQ(_wdupenv_s(&configured, &length, L"EXOSNAP_EDIT_MULTIVIDEO_FIXTURE"), 0);
    const std::unique_ptr<wchar_t, decltype(&std::free)> fixture(configured, &std::free);
    if (!fixture)
        GTEST_SKIP() << "No explicit multi-video fixture configured.";
    const auto path = std::filesystem::path(fixture.get()).parent_path() / "multi-video-copy-streams.mkv";
    const auto access = AcquireMediaReadCapability(path);
    ASSERT_TRUE(access.succeeded());
    const auto metadata = ProbeEditMedia(*access.value());
    ASSERT_TRUE(metadata.error.empty()) << metadata.error;
    ASSERT_TRUE(metadata.render_color_supported) << metadata.render_color_reason;
    std::vector<EditSourceStream> videos;
    for (const auto& stream : metadata.streams)
        if (stream.kind == TimelineStreamKind::Video)
            videos.push_back(stream);
    ASSERT_EQ(videos.size(), 2u);
    TimelineRenderSnapshot snapshot;
    const auto proof = VerifyMediaIdentity(*access.value(), metadata.content_sha256);
    ASSERT_TRUE(proof.succeeded());
    snapshot.sources = {{1, path, metadata, {}, *access.value(), *proof.value()}};
    snapshot.timeline = {{{1, 1, 1, false, 0, 0, metadata.duration_us}}, {}, metadata.duration_us};
    snapshot.timeline.clips.front().track = 1;
    snapshot.timeline.tracks = {{1, false}};
    EditExportIntent intent;
    intent.span = EditExportSpan::EntireTimeline;
    intent.destination = exosnap_test::UniqueTempPath("video-stream-output.mkv");
    for (const auto& video : videos) {
        snapshot.timeline.clips.front().stream =
            TimelineStreamRef{1, {}, video.container_index, TimelineStreamKind::Video};
        const auto facts = AssessEditExportFacts(snapshot, intent, true);
        ASSERT_EQ(facts.copy_recipe.size(), 1u);
        const auto copy = AssessTimelineExport(facts.copy_recipe, false);
        ASSERT_EQ(copy.eligibility, TimelineExportEligibility::StreamCopy) << copy.reason;
        ASSERT_TRUE(HasUsableCopiedVideoTimestamps(facts.copy_recipe));
        EXPECT_FALSE(facts.video_copy_qualified) << "selected container stream " << video.container_index;
        EXPECT_TRUE(facts.video_render_available);
        const auto plan = PrepareEditExport(snapshot, intent, facts);
        EXPECT_EQ(plan->video_path, EditVideoPath::Render);
    }
    const auto single_path = path.parent_path() / "single-video-source.mkv";
    const auto single_access = AcquireMediaReadCapability(single_path);
    ASSERT_TRUE(single_access.succeeded());
    const auto single_metadata = ProbeEditMedia(*single_access.value());
    ASSERT_TRUE(single_metadata.error.empty()) << single_metadata.error;
    const auto single_proof = VerifyMediaIdentity(*single_access.value(), single_metadata.content_sha256);
    ASSERT_TRUE(single_proof.succeeded());
    snapshot.sources = {{1, single_path, single_metadata, {}, *single_access.value(), *single_proof.value()}};
    snapshot.timeline.clips.front().source_out_us = single_metadata.duration_us;
    snapshot.timeline.duration_us = single_metadata.duration_us;
    snapshot.timeline.clips.front().stream = TimelineStreamRef{1, {}, 0, TimelineStreamKind::Video};
    const auto single_facts = AssessEditExportFacts(snapshot, intent, true);
    EXPECT_TRUE(single_facts.video_copy_qualified);
    EXPECT_EQ(PrepareEditExport(snapshot, intent, single_facts)->video_path, EditVideoPath::Copy);
}
