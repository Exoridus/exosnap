#include "FixActionDispatcher.h"

#include "ConfigSummary.h"
#include "RecommendationEngine.h"

namespace exosnap::diagnostics {

FixResult ApplyAutoFix(std::string_view fix_id, const capability::CapabilitySet& caps, OutputSettingsModel& output,
                       VideoSettingsModel& video, bool record_audio) {
    if (fix_id == "fix.capture.monitor_instead") {
        // rec.capture.exclusive_window: the selected window is in exclusive
        // fullscreen and cannot be captured. Retargeting to the hosting monitor is
        // a capture-selection change, not a settings change, so the host performs it.
        return {FixOutcome::RetargetToHostingMonitor};
    }

    if (fix_id == "fix.frame_pacing.smooth") {
        video.frame_pacing = exosnap::engine::FramePacingMode::Smooth;
        return {FixOutcome::SettingsChanged};
    }

    const bool hdr = fix_id == "fix.hdr.codec.av1" || fix_id == "fix.hdr.codec.hevc";
    if (hdr || fix_id == "fix.codec.video.default" || fix_id == "fix.codec.video.av1" ||
        fix_id == "fix.codec.video.hevc") {
        const auto codec = fix_id.ends_with(".av1")    ? capability::VideoCodec::Av1
                           : fix_id.ends_with(".hevc") ? capability::VideoCodec::Hevc
                                                       : capability::VideoCodec::H264;
        if (codec == output.video_codec || (hdr && output.hdr_mode != engine::HdrMode::Hdr10) ||
            !CanSwitchCodec(caps, UserConfigFromSettings(output, video), codec, output.audio_codec))
            return {FixOutcome::Unknown};
        output.video_codec = codec;
        return {FixOutcome::SettingsChanged};
    }

    if (fix_id == "fix.codec.audio.default" || fix_id == "fix.audio.opus_to_aac") {
        if (!record_audio || output.audio_codec == capability::AudioCodec::Aac ||
            (fix_id == "fix.audio.opus_to_aac" &&
             (output.audio_codec != capability::AudioCodec::Opus || output.container != capability::Container::Mp4)) ||
            !CanSwitchCodec(caps, UserConfigFromSettings(output, video), output.video_codec,
                            capability::AudioCodec::Aac))
            return {FixOutcome::Unknown};
        output.audio_codec = capability::AudioCodec::Aac;
        return {FixOutcome::SettingsChanged};
    }

    if (fix_id == "fix.color.range") {
        // rec.color.range: Full range is crushed in players that ignore the range
        // flag, so Limited is the compatible-everywhere choice.
        output.color_range = capability::ColorRange::Limited;
        return {FixOutcome::SettingsChanged};
    }

    return {FixOutcome::Unknown};
}

FixResult ResolveAssistedFix(std::string_view fix_id) {
    if (fix_id == "fix.display.reselect")
        return {FixOutcome::NavigateSourcePicker};
    if (fix_id.empty())
        return {FixOutcome::Unknown};
    if (fix_id == "fix.output.change_folder" || fix_id == "fix.output.fat32_folder" || fix_id == "fix.disk.writestall")
        return {FixOutcome::NavigateSettingsOutput};
    if (fix_id == "fix.fps.cap")
        return {FixOutcome::NavigateFramePacing};
    if (fix_id == "settings/video/frame-rate")
        return {FixOutcome::NavigateFrameRate};
    if (fix_id == "settings/video/frame-pacing")
        return {FixOutcome::NavigateFramePacing};
    if (fix_id == "settings/video/resolution")
        return {FixOutcome::NavigateResolution};
    if (fix_id == "settings/video/quality")
        return {FixOutcome::NavigateQuality};
    if (fix_id == "settings/audio/clock-slaving")
        return {FixOutcome::NavigateClockSlaving};
    if (fix_id == "fix.audio.check_devices" || fix_id == "settings/audio/microphone")
        return {FixOutcome::NavigateMicrophone};
    if (fix_id == "settings/output/folder")
        return {FixOutcome::NavigateSettingsOutput};
    if (fix_id == "fix.container.mkv" || fix_id == "fix.profile.select" || fix_id == "fix.audio.flac_to_mkv" ||
        fix_id == "fix.video.hevc_webm" || fix_id == "fix.video.h264_webm")
        return {FixOutcome::NavigateSettingsFormat};
    return {FixOutcome::Unknown};
}

std::string_view SettingsSectionFor(FixOutcome outcome) noexcept {
    switch (outcome) {
    case FixOutcome::NavigateSettingsOutput:
        return "settings/output/folder";
    case FixOutcome::NavigateSettingsFormat:
        return "settings/format";
    case FixOutcome::NavigateFramePacing:
        return "settings/video/frame-pacing";
    case FixOutcome::NavigateFrameRate:
        return "settings/video/frame-rate";
    case FixOutcome::NavigateResolution:
        return "settings/video/resolution";
    case FixOutcome::NavigateQuality:
        return "settings/video/quality";
    case FixOutcome::NavigateMicrophone:
        return "settings/audio/microphone";
    case FixOutcome::NavigateClockSlaving:
        return "settings/audio/clock-slaving";
    case FixOutcome::Unknown:
    case FixOutcome::SettingsChanged:
    case FixOutcome::RetargetToHostingMonitor:
    case FixOutcome::NavigateSourcePicker:
        break;
    }
    return "";
}

} // namespace exosnap::diagnostics
