#include "ConfigSummary.h"

#include <capability/codec_selection.h>
#include <capability/config_types.h>

#include <algorithm>
#include <sstream>

namespace exosnap::diagnostics {

std::string PathAsUtf8(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
}

namespace {

std::string ContainerName(capability::Container c) {
    switch (c) {
    case capability::Container::Matroska:
        return "MKV";
    case capability::Container::Mp4:
        return "MP4";
    case capability::Container::WebM:
        return "WebM";
    }
    return "Unknown";
}

std::string VideoCodecName(capability::VideoCodec v) {
    switch (v) {
    case capability::VideoCodec::H264:
        return "H.264 (NVENC)";
    case capability::VideoCodec::Hevc:
        return "HEVC (NVENC)";
    case capability::VideoCodec::Av1:
        return "AV1 (NVENC)";
    }
    return "Unknown";
}

std::string AudioCodecName(capability::AudioCodec a) {
    switch (a) {
    case capability::AudioCodec::Opus:
        return "Opus";
    case capability::AudioCodec::Aac:
        return "AAC";
    case capability::AudioCodec::Pcm:
        return "PCM";
    case capability::AudioCodec::Flac:
        return "FLAC";
    }
    return "Unknown";
}

std::string AudioSourceKindName(exosnap::engine::AudioSourceKind k) {
    switch (k) {
    case exosnap::engine::AudioSourceKind::App:
        return "APP";
    case exosnap::engine::AudioSourceKind::Mic:
        return "MIC";
    case exosnap::engine::AudioSourceKind::Sys:
        return "SYS";
    case exosnap::engine::AudioSourceKind::SystemOutput:
        return "SYS";
    }
    return "Unknown";
}

std::string MicChannelModeName(exosnap::engine::MicChannelMode m) {
    switch (m) {
    case exosnap::engine::MicChannelMode::Auto:
        return "Auto";
    case exosnap::engine::MicChannelMode::PreserveStereo:
        return "Preserve Stereo";
    case exosnap::engine::MicChannelMode::MonoMix:
        return "Mono Mix";
    case exosnap::engine::MicChannelMode::LeftToStereo:
        return "Left to Stereo";
    case exosnap::engine::MicChannelMode::RightToStereo:
        return "Right to Stereo";
    }
    return "Auto";
}

std::string QualityPresetName(exosnap::engine::QualityPreset q) {
    switch (q) {
    case exosnap::engine::QualityPreset::Ultra:
        return "Ultra";
    case exosnap::engine::QualityPreset::High:
        return "High";
    case exosnap::engine::QualityPreset::Balanced:
        return "Balanced";
    case exosnap::engine::QualityPreset::Low:
        return "Low";
    case exosnap::engine::QualityPreset::Draft:
        return "Draft";
    }
    return "Balanced";
}

// "CQ 24 (Balanced), AV1 qindex 94" for a canonical value, "CQ 22 (~High), ..."
// for anything between. The quantizer is spelled out because the CQ number is a
// product scale: a support log that only carried it would not say what the
// encoder was actually configured with.
std::string QualityName(uint32_t cq, capability::VideoCodec codec) {
    const std::string tier = QualityPresetName(exosnap::engine::NearestQualityPreset(cq));
    const std::string approx = exosnap::engine::IsCanonicalCq(cq) ? "" : "~";
    const exosnap::engine::VideoCodec engine_codec =
        codec == capability::VideoCodec::H264   ? exosnap::engine::VideoCodec::H264
        : codec == capability::VideoCodec::Hevc ? exosnap::engine::VideoCodec::Hevc
                                                : exosnap::engine::VideoCodec::Av1;
    const std::string parameter = engine_codec == exosnap::engine::VideoCodec::Av1 ? " qindex " : " QP ";
    return "CQ " + std::to_string(cq) + " (" + approx + tier + "), " +
           std::string(capability::VisibleVideoCodecLabel(codec)) + parameter +
           std::to_string(exosnap::engine::NvencNativeQuantizer(engine_codec, cq));
}

std::string ResolutionName(const OutputResolutionSettings& resolution) {
    if (resolution.mode == OutputResolutionMode::Custom && resolution.custom_width > 0 &&
        resolution.custom_height > 0) {
        return std::to_string(resolution.custom_width) + "x" + std::to_string(resolution.custom_height);
    }
    switch (resolution.mode) {
    case OutputResolutionMode::Native:
        return "Native";
    case OutputResolutionMode::UHD2160:
        return "4K";
    case OutputResolutionMode::QHD1440:
        return "1440p";
    case OutputResolutionMode::FHD1080:
        return "1080p";
    case OutputResolutionMode::HD720:
        return "720p";
    case OutputResolutionMode::Custom:
        return "Custom";
    }
    return "Native";
}

std::string FrameRateName(uint32_t num, uint32_t den) {
    if (num == 0 || den == 0) {
        return "60";
    }
    if (den == 1) {
        return std::to_string(num);
    }
    return std::to_string(num) + "/" + std::to_string(den);
}

} // namespace

bool HasRecordingAudio(const capability::AudioUiState& audio, const std::optional<engine::AudioIntent>& intent) {
    if (!intent)
        return capability::BuildAudioPlan(audio).record_audio;
    // Resolve only the topology. Endpoint availability must not change which codecs are requested.
    const auto recorded = [](const engine::TrackGraph1Intent& graph) {
        return std::ranges::any_of(graph.tracks, [&](const auto& track) {
            return track.record_enabled && std::ranges::any_of(graph.routes, [&](const auto& route) {
                       return route.enabled && route.track_id == track.id;
                   });
        });
    };
    if (const auto* graph = std::get_if<engine::TrackGraph1Intent>(&*intent))
        return recorded(*graph);
    engine::AudioEnvironmentSnapshot environment;
    environment.window_target = audio.target_kind == capability::CaptureTargetKind::Window;
    const auto graph = engine::MaterializeLegacyIntent(std::get<engine::LegacyRows25Intent>(*intent), environment);
    return graph.succeeded() && recorded(*graph.value());
}

capability::UserRecorderConfig UserConfigFromSettings(const OutputSettingsModel& output,
                                                      const VideoSettingsModel& video) {
    capability::UserRecorderConfig config;
    config.container = output.container;
    config.video_codec = output.video_codec;
    config.audio_codec = output.audio_codec;
    config.chroma = output.chroma_subsampling;
    config.bit_depth = output.bit_depth;
    config.color_range = output.color_range;
    config.hdr_mode = output.hdr_mode;
    config.frame_rate_num = video.frame_rate_num == 0 ? 60 : video.frame_rate_num;
    config.frame_rate_den = video.frame_rate_den == 0 ? 1 : video.frame_rate_den;
    config.frame_pacing = video.frame_pacing;
    if (const auto fixed_size = PresetOutputSize(output.resolution.mode)) {
        config.output_width = fixed_size->width;
        config.output_height = fixed_size->height;
    } else if (output.resolution.mode == OutputResolutionMode::Custom) {
        if (const auto custom_size = ResolveRequestedOutputSize(
                output.resolution, {output.resolution.custom_width, output.resolution.custom_height})) {
            config.output_width = custom_size->width;
            config.output_height = custom_size->height;
        }
    }
    return config;
}

ConfigSummary ConfigSummary::FromCurrentSettings(const OutputSettingsModel& output, const VideoSettingsModel& video,
                                                 const capability::AudioUiState& audio,
                                                 const std::filesystem::path& settings_path,
                                                 const std::string& profile_name, const std::string& hotkeys_summary) {

    ConfigSummary summary;
    summary.settings_file_path = PathAsUtf8(settings_path);

    summary.entries.push_back({"Recording Profile", profile_name});
    summary.entries.push_back(
        {"Target", audio.target_kind == capability::CaptureTargetKind::Display ? "Display" : "Window"});

    summary.entries.push_back({"Container", ContainerName(output.container)});
    summary.entries.push_back({"Video Codec", VideoCodecName(output.video_codec)});
    summary.entries.push_back({"Audio Codec", AudioCodecName(output.audio_codec)});
    summary.entries.push_back({"Output Resolution", ResolutionName(output.resolution)});
    summary.entries.push_back({"Fit Mode", "Fit"});
    summary.entries.push_back({"FPS", FrameRateName(video.frame_rate_num, video.frame_rate_den)});
    summary.entries.push_back({"CFR/VFR", video.cfr ? "CFR" : "VFR"});
    summary.entries.push_back({"Quality", QualityName(video.cq, output.video_codec)});
    summary.entries.push_back({"Capture Cursor", video.capture_cursor ? "Yes" : "No"});

    // Audio routing
    std::string audio_routing;
    for (size_t i = 0; i < audio.source_rows.size(); ++i) {
        if (i > 0)
            audio_routing += ", ";
        const auto& row = audio.source_rows[i];
        audio_routing += AudioSourceKindName(row.kind);
        if (!row.enabled)
            audio_routing += " [OFF]";
        if (row.merge_with_above)
            audio_routing += " [MERGED]";
    }
    if (audio_routing.empty())
        audio_routing = "None";
    summary.entries.push_back({"Audio Routing", audio_routing});

    if (audio.selected_mic_device_id.has_value()) {
        summary.entries.push_back({"Mic Device ID", *audio.selected_mic_device_id});
    } else {
        summary.entries.push_back({"Mic Device ID", "Default"});
    }
    summary.entries.push_back({"Mic Channel Mode", MicChannelModeName(audio.mic_channel_mode)});
    summary.entries.push_back({"Mic Gain", std::to_string(audio.mic_gain_linear) + "x"});

    summary.entries.push_back({"Output Folder", PathAsUtf8(output.output_folder)});
    summary.entries.push_back({"Filename Pattern", PathAsUtf8(std::filesystem::path(output.naming_pattern))});

    summary.effective_output_path = PathAsUtf8(output.output_folder / output.naming_pattern);
    summary.entries.push_back({"Effective Output Path", summary.effective_output_path});

    summary.entries.push_back({"Hotkeys", hotkeys_summary});

    return summary;
}

} // namespace exosnap::diagnostics
