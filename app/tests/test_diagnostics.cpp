#include <gtest/gtest.h>

#include <QTemporaryDir>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "diagnostics/CapabilitySummary.h"
#include "diagnostics/ConfigSummary.h"
#include "diagnostics/DiagnosticResult.h"
#include "diagnostics/DiagnosticsPresentation.h"
#include "diagnostics/RecommendationEngine.h"
#include "diagnostics/SelfTestRunner.h"

#include "models/OutputSettingsModel.h"
#include "models/VideoSettingsModel.h"
#include "observability/DiagnosticsResultsJson.h"

#include <capability/capability_builder.h>
#include <capability/capability_set.h>
#include <capability/resolver.h>
#include <capability/user_config.h>
#include <optional>

namespace exosnap::diagnostics {
namespace {

// --- DiagnosticResult tests ---

TEST(DiagnosticsTest, DiagnosticChecklist_Empty_HasNoBlocker) {
    DiagnosticChecklist checklist;
    EXPECT_FALSE(checklist.has_blocker);
    EXPECT_FALSE(checklist.has_notice);
    EXPECT_EQ(checklist.worst_severity(), DiagnosticSeverity::Pass);
}

TEST(DiagnosticsTest, DiagnosticChecklist_WithBlocker) {
    DiagnosticChecklist checklist;
    DiagnosticResult r;
    r.severity = DiagnosticSeverity::Blocker;
    r.title = "Test blocker";
    checklist.results.push_back(r);
    checklist.has_blocker = true;

    EXPECT_TRUE(checklist.has_blocker);
    EXPECT_EQ(checklist.worst_severity(), DiagnosticSeverity::Blocker);
}

TEST(DiagnosticsTest, DiagnosticChecklist_WithNotice) {
    DiagnosticChecklist checklist;
    DiagnosticResult r;
    r.severity = DiagnosticSeverity::Notice;
    r.title = "Test notice";
    checklist.results.push_back(r);
    checklist.has_notice = true;

    EXPECT_TRUE(checklist.has_notice);
    EXPECT_EQ(checklist.worst_severity(), DiagnosticSeverity::Notice);
}

// --- CapabilitySummary tests ---

TEST(CapabilitySummaryTest, FromCapabilitySet_HasOsInfo) {
    capability::CapabilitySet caps;
    caps.runtime.os.version_string = "Windows 10 Pro";
    caps.runtime.os.build_number = 19045;

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    EXPECT_GE(summary.entries.size(), 1u);
}

TEST(CapabilitySummaryTest, FromCapabilitySet_ReportsNvenc) {
    capability::CapabilitySet caps;
    caps.nvenc_dll_present = true;
    caps.runtime.nvidia.nvenc_api_version = 1200;

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    bool found_nvenc = false;
    for (const auto& entry : summary.entries) {
        if (entry.label == "NVENC Available") {
            found_nvenc = true;
            EXPECT_EQ(entry.value, "Yes");
            EXPECT_TRUE(entry.available);
        }
    }
    EXPECT_TRUE(found_nvenc);
}

TEST(CapabilitySummaryTest, FromCapabilitySet_ReportsPerDisplayHdr) {
    capability::CapabilitySet caps;
    capability::DisplayHdrFacts disp;
    disp.name = "\\\\.\\DISPLAY7";
    disp.hdr_active = false;
    disp.bits_per_color = 10;
    disp.max_luminance_nits = 1499.0f;
    caps.runtime.displays.push_back(disp);

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    bool found = false;
    for (const auto& entry : summary.entries) {
        if (entry.label == "\\\\.\\DISPLAY7") {
            found = true;
            EXPECT_NE(entry.value.find("HDR off"), std::string::npos);
            EXPECT_NE(entry.value.find("10-bit"), std::string::npos);
            EXPECT_NE(entry.value.find("1499 nits"), std::string::npos);
        }
    }
    EXPECT_TRUE(found);
}

TEST(CapabilitySummaryTest, FromCapabilitySet_ReportsVideoCodecs) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::Hevc] = {capability::SupportLevel::NotImplemented, "No HEVC support"};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Invalid, "NVENC missing"};

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    int video_count = 0;
    for (const auto& entry : summary.entries) {
        if (entry.label.find("H.264") != std::string::npos || entry.label.find("HEVC") != std::string::npos ||
            entry.label.find("AV1") != std::string::npos) {
            ++video_count;
        }
    }
    EXPECT_GE(video_count, 3);
}

TEST(CapabilitySummaryTest, FromCapabilitySet_ReportsAudioCodecs) {
    capability::CapabilitySet caps;
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Aac] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Pcm] = {capability::SupportLevel::NotImplemented, ""};

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    int audio_count = 0;
    for (const auto& entry : summary.entries) {
        if (entry.label.find("Opus") != std::string::npos || entry.label.find("AAC") != std::string::npos ||
            entry.label.find("PCM") != std::string::npos) {
            ++audio_count;
        }
    }
    EXPECT_GE(audio_count, 3);
}

TEST(CapabilitySummaryTest, FromCapabilitySet_ReportsContainers) {
    capability::CapabilitySet caps;
    caps.containers[capability::Container::Matroska] = {capability::SupportLevel::Available, ""};
    caps.containers[capability::Container::Mp4] = {capability::SupportLevel::Available, ""};
    caps.containers[capability::Container::WebM] = {capability::SupportLevel::Available, ""};

    auto summary = CapabilitySummary::FromCapabilitySet(caps);
    int container_count = 0;
    for (const auto& entry : summary.entries) {
        if (entry.label.find("MKV") != std::string::npos || entry.label.find("MP4") != std::string::npos ||
            entry.label.find("WebM") != std::string::npos) {
            ++container_count;
        }
    }
    EXPECT_GE(container_count, 3);
}

// --- ConfigSummary tests ---

TEST(ConfigSummaryTest, UnicodeOutputPathsUseUtf8RatherThanTheActiveWindowsCodepage) {
    const std::filesystem::path native(L"C:/Videos/\u8981");
    const std::string utf8 = "C:/Videos/\xE8\xA6\x81";
    OutputSettingsModel output;
    output.output_folder = native;
    output.naming_pattern = L"\u8981.mkv";
    const auto summary = ConfigSummary::FromCurrentSettings(output, VideoSettingsModel{}, capability::AudioUiState{},
                                                            native / L"settings.ini", "UTF-8", "");
    EXPECT_EQ(summary.settings_file_path, utf8 + "\\settings.ini");
    EXPECT_EQ(summary.effective_output_path, utf8 + "\\\xE8\xA6\x81.mkv");
    const auto folder = std::find_if(summary.entries.begin(), summary.entries.end(),
                                     [](const ConfigEntry& entry) { return entry.label == "Output Folder"; });
    ASSERT_NE(folder, summary.entries.end());
    EXPECT_EQ(folder->value, utf8);
}

TEST(ConfigSummaryTest, FromCurrentSettings_HasExpectedFields) {
    OutputSettingsModel output;
    output.container = capability::Container::Matroska;
    output.video_codec = capability::VideoCodec::H264;
    output.audio_codec = capability::AudioCodec::Aac;
    output.output_folder = std::filesystem::path(L"C:/Videos/ExoSnap");
    output.naming_pattern = L"{datetime}_{app}";

    VideoSettingsModel video;
    video.cfr = true;
    video.capture_cursor = true;

    capability::AudioUiState audio;
    audio.source_rows = {
        {exosnap::engine::AudioSourceKind::SystemOutput, true, false},
        {exosnap::engine::AudioSourceKind::Mic, true, true},
    };

    auto summary = ConfigSummary::FromCurrentSettings(output, video, audio, std::filesystem::path(L"C:/settings.ini"),
                                                      "MKV H.264 AAC", "Start/Stop: Alt+F9");

    // Verify key fields exist
    bool has_container = false, has_video = false, has_audio = false, has_cfr = false, has_path = false,
         has_profile = false;
    for (const auto& entry : summary.entries) {
        if (entry.label == "Container") {
            has_container = true;
            EXPECT_EQ(entry.value, "MKV");
        }
        if (entry.label == "Video Codec") {
            has_video = true;
        }
        if (entry.label == "Audio Codec") {
            has_audio = true;
        }
        if (entry.label == "CFR/VFR") {
            has_cfr = true;
            EXPECT_EQ(entry.value, "CFR");
        }
        if (entry.label == "Output Folder") {
            has_path = true;
        }
        if (entry.label == "Recording Profile") {
            has_profile = true;
        }
    }
    EXPECT_TRUE(has_container);
    EXPECT_TRUE(has_video);
    EXPECT_TRUE(has_audio);
    EXPECT_TRUE(has_cfr);
    EXPECT_TRUE(has_path);
    EXPECT_TRUE(has_profile);
}

TEST(ConfigSummaryTest, QualityNamesTheQuantizerTheSelectedCodecActuallyGets) {
    // The CQ number alone is an ExoSnap scale. A support log that only carried
    // it would not say what the encoder was configured with, and the answer is
    // different for every codec at the same CQ.
    const auto quality_entry = [](capability::VideoCodec codec, uint32_t cq) {
        OutputSettingsModel output;
        output.video_codec = codec;
        VideoSettingsModel video;
        video.cq = cq;
        const auto summary = ConfigSummary::FromCurrentSettings(output, video, capability::AudioUiState{},
                                                                std::filesystem::path(L"C:/settings.ini"), "", "");
        for (const auto& entry : summary.entries) {
            if (entry.label == "Quality") {
                return entry.value;
            }
        }
        return std::string{};
    };

    EXPECT_EQ(quality_entry(capability::VideoCodec::H264, 19), "CQ 19 (High), H.264 QP 19");
    EXPECT_EQ(quality_entry(capability::VideoCodec::Av1, 19), "CQ 19 (High), AV1 qindex 65");
    EXPECT_EQ(quality_entry(capability::VideoCodec::Hevc, 19), "CQ 19 (High), HEVC QP 19");
    EXPECT_EQ(quality_entry(capability::VideoCodec::Av1, 22), "CQ 22 (~Balanced), AV1 qindex 82");
}

TEST(ConfigSummaryTest, FromCurrentSettings_VfrReportsCorrectly) {
    OutputSettingsModel output;
    VideoSettingsModel video;
    video.cfr = false;

    capability::AudioUiState audio;
    auto summary = ConfigSummary::FromCurrentSettings(output, video, audio, std::filesystem::path(), "test", "");

    for (const auto& entry : summary.entries) {
        if (entry.label == "CFR/VFR") {
            EXPECT_EQ(entry.value, "VFR");
            return;
        }
    }
    FAIL() << "CFR/VFR entry not found";
}

TEST(ConfigSummaryTest, FromCurrentSettings_AudioRoutingWithMerge) {
    OutputSettingsModel output;
    VideoSettingsModel video;

    capability::AudioUiState audio;
    audio.source_rows = {
        {exosnap::engine::AudioSourceKind::SystemOutput, true, false},
        {exosnap::engine::AudioSourceKind::Mic, false, false},
        {exosnap::engine::AudioSourceKind::Sys, true, true},
    };

    auto summary = ConfigSummary::FromCurrentSettings(output, video, audio, std::filesystem::path(), "test", "");

    for (const auto& entry : summary.entries) {
        if (entry.label == "Audio Routing") {
            EXPECT_NE(entry.value.find("MERGED"), std::string::npos);
            EXPECT_NE(entry.value.find("OFF"), std::string::npos);
            return;
        }
    }
    FAIL() << "Audio Routing entry not found";
}

TEST(ConfigSummaryTest, UserConfigFromSettings_UsesActiveOutputSelection) {
    OutputSettingsModel output;
    output.container = capability::Container::WebM;
    output.video_codec = capability::VideoCodec::Av1;
    output.audio_codec = capability::AudioCodec::Opus;
    output.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    VideoSettingsModel video;
    video.cfr = false;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    EXPECT_EQ(config.container, capability::Container::WebM);
    EXPECT_EQ(config.video_codec, capability::VideoCodec::Av1);
    EXPECT_EQ(config.audio_codec, capability::AudioCodec::Opus);
    EXPECT_EQ(config.chroma, capability::ChromaSubsampling::Cs420);
    EXPECT_EQ(config.bit_depth, capability::BitDepth::Bit8);
    EXPECT_EQ(config.frame_rate_num, 60u);
    EXPECT_EQ(config.frame_rate_den, 1u);
    // hdr_mode must be carried at this seam; dropping it silently resets the
    // Diagnostics config summary to TonemapSdr regardless of the actual selection.
    EXPECT_EQ(config.hdr_mode, exosnap::engine::HdrMode::Hdr10)
        << "UserConfigFromSettings must carry hdr_mode through like every other output field";
}

// 0.7.0 — S7: the selected video bit depth flows into UserRecorderConfig.bit_depth
// (was hardcoded to Bit8 before this slice).
TEST(ConfigSummaryTest, UserConfigFromSettings_UsesSelectedVideoBitDepth) {
    OutputSettingsModel output;
    output.container = capability::Container::Matroska;
    output.video_codec = capability::VideoCodec::Hevc;
    output.audio_codec = capability::AudioCodec::Opus;
    output.bit_depth = capability::BitDepth::Bit10;

    VideoSettingsModel video;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    EXPECT_EQ(config.video_codec, capability::VideoCodec::Hevc);
    EXPECT_EQ(config.bit_depth, capability::BitDepth::Bit10);
}

TEST(ConfigSummaryTest, UserConfigFromSettings_MapsMp4H264AacProfileSelection) {
    OutputSettingsModel output;
    output.container = capability::Container::Mp4;
    output.video_codec = capability::VideoCodec::H264;
    output.audio_codec = capability::AudioCodec::Aac;

    VideoSettingsModel video;
    video.cfr = true;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    EXPECT_EQ(config.container, capability::Container::Mp4);
    EXPECT_EQ(config.video_codec, capability::VideoCodec::H264);
    EXPECT_EQ(config.audio_codec, capability::AudioCodec::Aac);
    EXPECT_EQ(config.frame_rate_num, 60u);
    EXPECT_EQ(config.frame_rate_den, 1u);
}

// --- DiagnosticsPresentation tests ---

TEST(DiagnosticsPresentationTest, InvalidFieldMappings_ReturnExpectedDisplayNamesAndActionHints) {
    EXPECT_EQ(InvalidFieldDisplayName("container"), "Container");
    EXPECT_EQ(InvalidFieldDisplayName("video_codec"), "Video codec");
    EXPECT_EQ(InvalidFieldDisplayName("audio_codec"), "Audio codec");
    EXPECT_EQ(InvalidFieldDisplayName("frame_rate"), "Frame rate");
    EXPECT_EQ(InvalidFieldDisplayName("output_width"), "Output width");
    EXPECT_EQ(InvalidFieldDisplayName("output_height"), "Output height");
    EXPECT_EQ(InvalidFieldDisplayName("config"), "Setting combination");
    EXPECT_EQ(InvalidFieldDisplayName("unknown_field"), "Configuration");

    EXPECT_EQ(InvalidFieldActionHint("frame_rate"), "Adjust this value in Format & Encoding settings.");
    EXPECT_EQ(InvalidFieldActionHint("output_width"), "Adjust this value in Output settings.");
    EXPECT_EQ(InvalidFieldActionHint("output_height"), "Adjust this value in Output settings.");
    EXPECT_EQ(InvalidFieldActionHint("video_codec"), "Adjust the selected profile in Output or Video settings.");
}

TEST(DiagnosticsPresentationTest, ResolverInvalidityField_MapsToSpecificFrameRateGuidance) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::SettingsResolver resolver(caps);

    capability::UserRecorderConfig invalid_config;
    invalid_config.frame_rate_num = 0;
    invalid_config.frame_rate_den = 1;

    const capability::ResolveResult result = resolver.ValidateConfig(invalid_config);
    ASSERT_FALSE(result.succeeded);
    ASSERT_FALSE(result.invalidity.empty());
    EXPECT_EQ(result.invalidity.front().field, "frame_rate");
    EXPECT_EQ(InvalidFieldDisplayName(result.invalidity.front().field), "Frame rate");
    EXPECT_EQ(InvalidFieldActionHint(result.invalidity.front().field),
              "Adjust this value in Format & Encoding settings.");
}

TEST(DiagnosticsPresentationTest, BuildTopIssueRecommendations_BlockerFirstAndRec006SuppressedWhenInvalidityExists) {
    DiagnosticChecklist recommendations;

    DiagnosticResult notice_one;
    notice_one.id = "rec.001";
    notice_one.severity = DiagnosticSeverity::Notice;
    recommendations.results.push_back(notice_one);

    DiagnosticResult blocker_video;
    blocker_video.id = "rec.003";
    blocker_video.severity = DiagnosticSeverity::Blocker;
    recommendations.results.push_back(blocker_video);

    DiagnosticResult blocker_audio;
    blocker_audio.id = "rec.004";
    blocker_audio.severity = DiagnosticSeverity::Blocker;
    recommendations.results.push_back(blocker_audio);

    DiagnosticResult blocker_profile;
    blocker_profile.id = "rec.006";
    blocker_profile.severity = DiagnosticSeverity::Blocker;
    recommendations.results.push_back(blocker_profile);

    DiagnosticResult notice_two;
    notice_two.id = "rec.005";
    notice_two.severity = DiagnosticSeverity::Notice;
    recommendations.results.push_back(notice_two);

    DiagnosticResult pass_item;
    pass_item.id = "rec.pass";
    pass_item.severity = DiagnosticSeverity::Pass;
    recommendations.results.push_back(pass_item);

    const std::vector<DiagnosticResult> ordered_without_suppression =
        BuildTopIssueRecommendations(recommendations, false);
    ASSERT_EQ(ordered_without_suppression.size(), 5u);
    EXPECT_EQ(ordered_without_suppression[0].id, "rec.003");
    EXPECT_EQ(ordered_without_suppression[1].id, "rec.004");
    EXPECT_EQ(ordered_without_suppression[2].id, "rec.006");
    EXPECT_EQ(ordered_without_suppression[3].id, "rec.001");
    EXPECT_EQ(ordered_without_suppression[4].id, "rec.005");

    const std::vector<DiagnosticResult> ordered_with_suppression = BuildTopIssueRecommendations(recommendations, true);
    ASSERT_EQ(ordered_with_suppression.size(), 4u);
    EXPECT_EQ(ordered_with_suppression[0].id, "rec.003");
    EXPECT_EQ(ordered_with_suppression[1].id, "rec.004");
    EXPECT_EQ(ordered_with_suppression[2].id, "rec.001");
    EXPECT_EQ(ordered_with_suppression[3].id, "rec.005");
}

// --- RecommendationEngine tests ---

TEST(RecommendationEngineTest, Generate_EmptyNoFlag) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited; // Full would fire rec.color.range

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();
    // MKV selected, no rate mismatch, no drive space warning, profile supported
    // Should have zero results
    EXPECT_TRUE(checklist.results.empty());
}

TEST(RecommendationEngineTest, Generate_OutputNotWritable_Blocks) {
    // #7 blocker propagation: a non-writable output folder must surface as a COUNTED
    // Blocker (rec.output.writable) so the Diagnostics verdict header reflects it (red),
    // not just the pipeline Disk card.
    capability::CapabilitySet caps;
    caps.containers[capability::Container::Matroska] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    engine.SetOutputPathWritable(false);
    auto checklist = engine.Generate();

    EXPECT_TRUE(checklist.has_blocker);
    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.output.writable") {
            EXPECT_EQ(r.severity, diagnostics::DiagnosticSeverity::Blocker);
            found = true;
        }
    }
    EXPECT_TRUE(found) << "Expected rec.output.writable blocker when the output folder is not writable";
}

TEST(RecommendationEngineTest, Generate_Mp4_Warns) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Aac] = {capability::SupportLevel::Available, ""};
    caps.containers[capability::Container::Mp4] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Aac;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool found_mp4_warning = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.002") {
            found_mp4_warning = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Notice);
        }
    }
    EXPECT_TRUE(found_mp4_warning);
}

TEST(RecommendationEngineTest, Generate_Mp4_HasFixAction_Assisted) {
    // rec.002 must carry a typed FixAction with Safety::Assisted — the UI will offer
    // a one-click path that opens Output settings (user still performs the last step).
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Aac] = {capability::SupportLevel::Available, ""};
    caps.containers[capability::Container::Mp4] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Aac;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.002") {
            found = true;
            EXPECT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.container.mkv");
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Assisted);
            EXPECT_TRUE(r.fix_action->reversible);
            EXPECT_FALSE(r.fix_action->changes_summary.empty());
        }
    }
    EXPECT_TRUE(found);
}

TEST(RecommendationEngineTest, Generate_StaticRefreshMismatch_NoLongerWarns) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // 144 Hz monitor + 60 fps, no live measurement. The Smooth phase-correct resampler (default)
    // handles this case, so the old static "mismatch" warning no longer fires — rec.001 is now a
    // measured-judder-only check.
    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.001"; }));
}

TEST(RecommendationEngineTest, Generate_RefreshRateMatch_NoWarn) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // 60 Hz monitor + 60 fps = no warn
    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool found_mismatch = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.001")
            found_mismatch = true;
    }
    EXPECT_FALSE(found_mismatch);
}

// --- Live present-cadence correlation  ---

namespace {
exosnap::engine::RecordingDiagnosticsSnapshot MakeJudderSnapshot(bool cfr, double jitter_ms, double coalesce_ratio) {
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.video_encoder.cfr = cfr;
    live.capture.present_cadence_availability = exosnap::engine::MetricAvailability::Available;
    live.capture.source_present_jitter_ms = jitter_ms;
    live.capture.source_coalesce_ratio = coalesce_ratio;
    return live;
}
} // namespace

TEST(RecommendationEngineTest, Generate_LiveJitter_HighConfidenceJudder) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // monitor_refresh = 0 (unknown) → static arm suppressed; the live judder arm fires alone.
    auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/9.0, /*coalesce_ratio=*/1.0);
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.pacing.recent_affected_slots = 3;
    live.pacing.affected_slots = 3;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.001") {
            found = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Notice);
            EXPECT_NE(r.title.find("pacing"), std::string::npos);
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.fps.cap");
        }
    }
    EXPECT_TRUE(found);
}

// --- 4-tier honesty model (diag-model.jsx DTIER) ---

TEST(DiagnosticTierTest, HonestyHelpers_VisibilityAndBundling) {
    // Tier 1 + 2 are always visible; Tier 3 + 4 may be hidden. Only Tier 3 bundles.
    EXPECT_TRUE(IsAlwaysVisible(DiagnosticTier::Blocker));
    EXPECT_TRUE(IsAlwaysVisible(DiagnosticTier::MeasuredProblem));
    EXPECT_FALSE(IsAlwaysVisible(DiagnosticTier::Optimisation));
    EXPECT_FALSE(IsAlwaysVisible(DiagnosticTier::Fact));

    EXPECT_TRUE(BundlesIntoTipChip(DiagnosticTier::Optimisation));
    EXPECT_FALSE(BundlesIntoTipChip(DiagnosticTier::Blocker));
    EXPECT_FALSE(BundlesIntoTipChip(DiagnosticTier::MeasuredProblem));
    EXPECT_FALSE(BundlesIntoTipChip(DiagnosticTier::Fact));
}

TEST(DiagnosticTierTest, EachCheckDeclaresItsTier) {
    // A single config that fires a blocker (FLAC+MP4 → rec.009) and an optimisation
    // (MP4 crash resilience → rec.002). Each result must carry its own declared tier.
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Flac;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool saw_blocker = false, saw_optimisation = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.009") {
            saw_blocker = true;
            EXPECT_EQ(r.tier, DiagnosticTier::Blocker);
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
        }
        if (r.id == "rec.002") {
            saw_optimisation = true;
            EXPECT_EQ(r.tier, DiagnosticTier::Optimisation);
        }
        // Honesty rule: no Tier-3 optimisation ever carries a Blocker severity/verdict.
        if (r.tier == DiagnosticTier::Optimisation)
            EXPECT_NE(r.severity, DiagnosticSeverity::Blocker);
    }
    EXPECT_TRUE(saw_blocker) << "FLAC+MP4 must declare a Tier-1 blocker";
    EXPECT_TRUE(saw_optimisation) << "MP4 crash-resilience must declare a Tier-3 optimisation";
}

TEST(DiagnosticTierTest, MeasuredJudderIsTier2) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited;
    auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/11.4, /*coalesce_ratio=*/1.0);
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.pacing.recent_affected_slots = 3;
    live.pacing.affected_slots = 3;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.001") {
            found = true;
            EXPECT_EQ(r.tier, DiagnosticTier::MeasuredProblem);
        }
    }
    EXPECT_TRUE(found);
}

namespace {
exosnap::engine::RecordingDiagnosticsSnapshot MakeDegradedAudioSnapshot(uint32_t degraded, uint32_t tracks) {
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.audio.active = true;
    live.audio.sample_rate = 48000;
    live.audio.channels = 2;
    live.audio.track_count = tracks;
    live.audio.degraded_sources = degraded;
    live.audio.source_degraded = degraded > 0;
    return live;
}
} // namespace

TEST(DiagnosticTierTest, AudioDeviceLoss_FiresCalmTier2NeverBlocker) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited;
    const auto live = MakeDegradedAudioSnapshot(/*degraded=*/1, /*tracks=*/2);
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.audio.degraded") {
            found = true;
            EXPECT_EQ(r.tier, DiagnosticTier::MeasuredProblem);
            EXPECT_EQ(r.severity, DiagnosticSeverity::Notice) << "device loss is calm, never a blocker";
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Assisted);
        }
    }
    EXPECT_TRUE(found) << "a degraded audio source must surface a Tier-2 measured problem";
    EXPECT_FALSE(checklist.has_blocker) << "audio device loss must never block the recording";
}

TEST(DiagnosticTierTest, AudioDeviceLoss_SilentWhenNoLoss) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited;
    const auto live = MakeDegradedAudioSnapshot(/*degraded=*/0, /*tracks=*/2);
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.audio.degraded"; }));
}

TEST(DiagnosticTierTest, EnvironmentFacts_ElevationAlways_AudioFormatWhenLive) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;

    // No live snapshot: only the elevation baseline fact, and it must NOT leak into
    // the recommendation checklist (keeps "clean == empty" for the verdict).
    RecommendationEngine idle(caps, config, std::nullopt, true);
    auto idle_checklist = idle.Generate();
    EXPECT_TRUE(std::none_of(idle_checklist.results.begin(), idle_checklist.results.end(),
                             [](const DiagnosticResult& r) { return r.tier == DiagnosticTier::Fact; }))
        << "facts must not pollute the recommendation checklist";
    auto idle_facts = idle.GenerateEnvironmentFacts();
    ASSERT_FALSE(idle_facts.empty());
    EXPECT_EQ(idle_facts.front().id, "fact.elevation");
    EXPECT_EQ(idle_facts.front().tier, DiagnosticTier::Fact);
    EXPECT_TRUE(std::none_of(idle_facts.begin(), idle_facts.end(),
                             [](const DiagnosticResult& r) { return r.id == "fact.audio.format"; }));

    // With a live audio track, the audio-format fact appears.
    const auto live = MakeDegradedAudioSnapshot(/*degraded=*/0, /*tracks=*/1);
    RecommendationEngine rec(caps, config, std::nullopt, true, "", &live);
    auto facts = rec.GenerateEnvironmentFacts();
    bool saw_audio = false;
    for (const auto& f : facts) {
        EXPECT_EQ(f.tier, DiagnosticTier::Fact);
        if (f.id == "fact.audio.format")
            saw_audio = true;
    }
    EXPECT_TRUE(saw_audio) << "a live audio track must produce a Tier-4 audio-format fact";
}

TEST(DiagnosticTierTest, ElevationFactReflectsMeasuredState) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;

    // Default (no SetElevated): the honest Standard baseline.
    RecommendationEngine standard(caps, config, std::nullopt, true);
    auto standard_facts = standard.GenerateEnvironmentFacts();
    ASSERT_FALSE(standard_facts.empty());
    EXPECT_EQ(standard_facts.front().id, "fact.elevation");
    EXPECT_NE(standard_facts.front().summary.find("Standard"), std::string::npos);
    EXPECT_EQ(standard_facts.front().summary.find("Elevated"), std::string::npos);

    // Measured elevated: the fact must report "Elevated", not a hard-coded baseline.
    RecommendationEngine elevated(caps, config, std::nullopt, true);
    elevated.SetElevated(true);
    auto elevated_facts = elevated.GenerateEnvironmentFacts();
    ASSERT_FALSE(elevated_facts.empty());
    EXPECT_EQ(elevated_facts.front().id, "fact.elevation");
    EXPECT_NE(elevated_facts.front().summary.find("Elevated"), std::string::npos);
}

TEST(RecommendationEngineTest, Generate_LiveCoalesceAlone_NoLongerFires) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // High coalescing with low jitter is NORMAL for a high-refresh source (it presents faster
    // than the CFR tick) and is exactly what the Smooth resampler handles — no longer a judder
    // trigger. Only measured present-time jitter fires rec.001 now.
    const auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/1.0, /*coalesce_ratio=*/2.5);
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.001"; }));
}

TEST(RecommendationEngineTest, Generate_LiveJudder_VfrDoesNotFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // VFR capture: present jitter is expected and not a CFR-judder signal. monitor=0 → no
    // static arm either, so rec.001 must not appear.
    const auto live = MakeJudderSnapshot(/*cfr=*/false, /*jitter_ms=*/9.0, /*coalesce_ratio=*/3.0);
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    for (const auto& r : checklist.results)
        EXPECT_NE(r.id, "rec.001");
}

TEST(RecommendationEngineTest, Generate_LiveBelowThreshold_DoesNotFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    // CFR with sub-threshold jitter (<= 8 ms) → no diagnosis: the Smooth resampler absorbs
    // moderate jitter, so 7 ms is below the raised bar. Coalescing is no longer a trigger.
    const auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/7.0, /*coalesce_ratio=*/2.5);
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    auto checklist = engine.Generate();

    for (const auto& r : checklist.results)
        EXPECT_NE(r.id, "rec.001");
}

TEST(RecommendationEngineTest, Generate_CodecUnavailable_Blocker) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Invalid, "NVENC not found"};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::WebM;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool found_blocker = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.003") {
            found_blocker = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
            EXPECT_FALSE(r.fix_action.has_value());
        }
    }
    EXPECT_TRUE(found_blocker);
}

TEST(RecommendationEngineTest, Generate_Rec009_FlacMp4_Blocker) {
    capability::CapabilitySet caps;
    caps.audio_codecs[capability::AudioCodec::Flac] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Flac;

    RecommendationEngine engine(caps, config, 10ULL * 1024 * 1024 * 1024, true);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.009") {
            found = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.audio.flac_to_mkv");
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Assisted);
            EXPECT_TRUE(r.fix_action->reversible);
            EXPECT_FALSE(r.fix_action->changes_summary.empty());
        }
    }
    EXPECT_TRUE(found);
    EXPECT_TRUE(checklist.has_blocker);
}

TEST(RecommendationEngineTest, InactiveAudioHasNoCodecAction) {
    auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.audio_codecs.clear();
    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.audio_codec = capability::AudioCodec::Opus;
    RecommendationEngine engine(caps, config);
    engine.SetRecordingAudio(false);
    const auto list = engine.Generate();
    EXPECT_FALSE(std::any_of(list.results.begin(), list.results.end(),
                             [](const auto& result) { return result.id == "rec.004" || result.id == "rec.009"; }));
}

TEST(RecommendationEngineTest, Generate_Rec009_OpusMp4_Notice) {
    auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.audio_codecs[capability::AudioCodec::Aac] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.containers[capability::Container::Mp4] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Mp4;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.009") {
            found = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Notice);
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.audio.opus_to_aac");
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Auto);
            EXPECT_TRUE(r.fix_action->reversible);
        }
    }
    EXPECT_TRUE(found);
}

TEST(RecommendationEngineTest, Generate_Rec009_OpusMkv_NoFire) {
    capability::CapabilitySet caps;
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    for (const auto& r : checklist.results) {
        EXPECT_NE(r.id, "rec.009") << "rec.009 must not fire for Opus+MKV";
    }
}

TEST(RecommendationEngineTest, Generate_Rec010_HevcWebm_Blocker) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Hevc] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::WebM;
    config.video_codec = capability::VideoCodec::Hevc;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, 10ULL * 1024 * 1024 * 1024, true);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.010") {
            found = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.video.hevc_webm");
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Assisted);
            EXPECT_TRUE(r.fix_action->reversible);
            EXPECT_FALSE(r.fix_action->changes_summary.empty());
        }
    }
    EXPECT_TRUE(found);
    EXPECT_TRUE(checklist.has_blocker);
}

TEST(RecommendationEngineTest, Generate_Rec010_H264Webm_Blocker) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::WebM;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, 10ULL * 1024 * 1024 * 1024, true);
    auto checklist = engine.Generate();

    bool found = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.010") {
            found = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
            ASSERT_TRUE(r.fix_action.has_value());
            EXPECT_EQ(r.fix_action->id, "fix.video.h264_webm");
            EXPECT_EQ(r.fix_action->safety, FixAction::Safety::Assisted);
            EXPECT_TRUE(r.fix_action->reversible);
            EXPECT_FALSE(r.fix_action->changes_summary.empty());
        }
    }
    EXPECT_TRUE(found);
    EXPECT_TRUE(checklist.has_blocker);
}

TEST(RecommendationEngineTest, Generate_Rec010_Av1Webm_NoFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::WebM;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    auto checklist = engine.Generate();

    for (const auto& r : checklist.results) {
        EXPECT_NE(r.id, "rec.010") << "rec.010 must not fire for AV1+WebM";
    }
}

TEST(RecommendationEngineTest, Generate_LowDiskSpace_Warns) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;

    // 1 GB free: above the 500 MB hard-stop, below the 2 GB soft-warn → rec.005 Notice.
    // (LOW-DISK-GUARD-R1: 100 MB would now produce a rec.007 Blocker instead.)
    RecommendationEngine engine(caps, config, 1ULL * 1024 * 1024 * 1024, true);
    auto checklist = engine.Generate();

    bool found_space = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.005") {
            found_space = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Notice);
        }
    }
    EXPECT_TRUE(found_space);
}

TEST(RecommendationEngineTest, Generate_UnsupportedProfile_Blocker) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;

    RecommendationEngine engine(caps, config, std::nullopt, false);
    auto checklist = engine.Generate();

    bool found_blocker = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.006") {
            found_blocker = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
        }
    }
    EXPECT_TRUE(found_blocker);
}

// --- rec.profile.codec: recommend the best GPU-supported codec ---

TEST(RecommendationEngineTest, RecProfileCodec_H264WithAv1Available_FiresNamingAv1) {
    auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::Hevc] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::H264; // worse than the available AV1
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    const auto checklist = engine.Generate();

    const auto it = std::find_if(checklist.results.begin(), checklist.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.profile.codec"; });
    ASSERT_NE(it, checklist.results.end())
        << "rec.profile.codec must fire when AV1 is available but H.264 is configured";
    EXPECT_EQ(it->severity, DiagnosticSeverity::Notice);
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.codec.video.av1");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(it->fix_action->reversible);
    EXPECT_NE(it->fix_action->label.find("AV1"), std::string::npos) << "fix label must name the recommended AV1 codec";
    engine.SetEncoderKnown(false);
    const auto pending = engine.Generate();
    EXPECT_FALSE(std::ranges::any_of(pending.results, [](const auto& r) { return r.id == "rec.profile.codec"; }));
    EXPECT_TRUE(checklist.has_notice);
}

TEST(RecommendationEngineTest, RecProfileCodec_AlreadyBestAv1_DoesNotFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::Hevc] = {capability::SupportLevel::Available, ""};
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1; // already the best
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    const auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.profile.codec";
    })) << "rec.profile.codec must stay silent when the configured codec is already the best";
}

TEST(RecommendationEngineTest, RecProfileCodec_WebmAv1OnlyConfiguredAv1_DoesNotFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::WebM;
    config.video_codec = capability::VideoCodec::Av1; // best & only valid WebM codec
    config.audio_codec = capability::AudioCodec::Opus;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    const auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.profile.codec"; }));
}

TEST(RecommendationEngineTest, GetAllRecommendationCodes_ReturnsExpected) {
    auto codes = RecommendationEngine::GetAllRecommendationCodes();
    // v0.8.0-D added rec.009 (audio/container compat) and rec.010 (video/container compat); the
    // color-range compatibility guard added rec.color.range; the H.264 + HDR10-native
    // blocker added rec.hdr.h264; stable display identity added display.saved.unresolved;
    // Audio device loss uses rec.audio.degraded; the exclusive-window pre-flight
    // check added rec.capture.exclusive_window — expect 15 codes now.
    // v0.9 measured cards: rec.audio.endpoint_taken, rec.pacing.duplication, rec.audio.clock_saturated.
    EXPECT_EQ(codes.size(), 21u);
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.001"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.005"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.006"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.007"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.008"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.009"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.010"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.color.range"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.hdr.h264"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.audio.degraded"), codes.end());
    EXPECT_NE(std::find(codes.begin(), codes.end(), "rec.capture.exclusive_window"), codes.end());
}

// --- rec.color.range: Full color range warns about players that render it too dark ---

TEST(RecommendationEngineTest, RecColorRange_Full_FiresNoticeWithAutoFix) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Full;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    const auto checklist = engine.Generate();

    const auto it = std::find_if(checklist.results.begin(), checklist.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.color.range"; });
    ASSERT_NE(it, checklist.results.end()) << "rec.color.range must fire when Full range is configured";
    EXPECT_EQ(it->severity, DiagnosticSeverity::Notice);
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.color.range");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(it->fix_action->reversible);
    EXPECT_EQ(it->fix_action->label, "Switch to Limited");
    EXPECT_EQ(it->fix_action->changes_summary, "Colour range: Full -> Limited");
    EXPECT_TRUE(checklist.has_notice);
}

// Pins the UI→engine propagation chain that was silently broken: MainWindow's
// formatSettingsChanged handler used ad-hoc per-field copies that dropped
// color_range (and bit_depth), so a Full selection in the Expert combo never
// reached output_settings_ — the recording stayed on the old range and
// rec.color.range could never fire from a combo change. The handler now routes
// through MergeFormatSelection; this test drives the same merge → UserConfig →
// engine chain the app uses.
TEST(RecommendationEngineTest, MergeFormatSelection_FullRange_ReachesEngineAndFires) {
    // Live settings as MainWindow holds them (Limited: nothing to report).
    OutputSettingsModel live;
    live.container = capability::Container::Matroska;
    live.video_codec = capability::VideoCodec::Av1;
    live.audio_codec = capability::AudioCodec::Opus;
    live.color_range = capability::ColorRange::Limited;
    live.bit_depth = capability::BitDepth::Bit8;

    // The formatSettingsChanged payload after the user picks Full (+ 10-bit) in
    // the Expert combos (ConfigPage emits its full format_settings_).
    OutputSettingsModel incoming = live;
    incoming.color_range = capability::ColorRange::Full;
    incoming.bit_depth = capability::BitDepth::Bit10;

    MergeFormatSelection(live, incoming);
    EXPECT_EQ(live.color_range, capability::ColorRange::Full)
        << "MergeFormatSelection must carry color_range into the live output settings";
    EXPECT_EQ(live.bit_depth, capability::BitDepth::Bit10)
        << "MergeFormatSelection must carry bit_depth into the live output settings";

    // Same downstream path the app takes: live settings → UserRecorderConfig → engine.
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    const VideoSettingsModel video;
    const capability::UserRecorderConfig cfg = UserConfigFromSettings(live, video);
    EXPECT_EQ(cfg.color_range, capability::ColorRange::Full);

    RecommendationEngine engine(caps, cfg, true);
    const auto checklist = engine.Generate();
    EXPECT_TRUE(std::any_of(checklist.results.begin(), checklist.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.color.range";
    })) << "A Full selection merged from the format editor must reach the pre-flight check";
}

TEST(RecommendationEngineTest, RecColorRange_Limited_DoesNotFire) {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited;

    RecommendationEngine engine(caps, config, std::nullopt, true);
    const auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.color.range";
    })) << "rec.color.range must stay silent when Limited range is configured";
}

// ─── REC-R10: Active output config → ValidateConfig wiring ───────────────────
//
// Verifies the data path used by RevalidateCapabilities(): UserConfigFromSettings()
// produces a config that, when fed to ValidateConfig(), yields the correct Ready/Blocked
// result for the active profile.

TEST(ConfigSummaryTest, UserConfigFromSettings_DefaultMkvH264Aac_MatchesPrimaryConfig) {
    // The default profile (MKV + H264 + AAC) must produce a UserRecorderConfig that
    // matches the hardcoded primaryRecorderConfig() used at startup, so startup validation
    // and post-setOutputSettings revalidation produce consistent results.
    OutputSettingsModel output;
    output.container = capability::Container::Matroska;
    output.video_codec = capability::VideoCodec::H264;
    output.audio_codec = capability::AudioCodec::Aac;
    VideoSettingsModel video;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    EXPECT_EQ(config.container, capability::Container::Matroska);
    EXPECT_EQ(config.video_codec, capability::VideoCodec::H264);
    EXPECT_EQ(config.audio_codec, capability::AudioCodec::Aac);
    EXPECT_EQ(config.chroma, capability::ChromaSubsampling::Cs420);
    EXPECT_EQ(config.bit_depth, capability::BitDepth::Bit8);
    EXPECT_EQ(config.frame_rate_num, 60u);
    EXPECT_EQ(config.frame_rate_den, 1u);
}

TEST(BlockedScenarioTest, FailedStartupValidation_ResolvedConfig_HasSafeDimensionsForRevalidation) {
    // When startup validation fails (NVENC unavailable), validation.resolved_config must not carry
    // problematic output_width/output_height values that would mask the real codec blocker in
    // subsequent RevalidateCapabilities() calls (REC-R10 follow-up fix).
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    const std::string nvenc_reason = "NVENC unavailable: simulated";
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    const capability::ComboKey mkv_h264{capability::Container::Matroska, capability::VideoCodec::H264,
                                        capability::AudioCodec::Aac, capability::ChromaSubsampling::Cs420,
                                        capability::BitDepth::Bit8};
    caps.combo_overrides[mkv_h264] = {capability::SupportLevel::NotImplemented, nvenc_reason};

    capability::SettingsResolver resolver(caps);
    capability::UserRecorderConfig primary;
    primary.container = capability::Container::Matroska;
    primary.video_codec = capability::VideoCodec::H264;
    primary.audio_codec = capability::AudioCodec::Aac;
    primary.chroma = capability::ChromaSubsampling::Cs420;
    primary.bit_depth = capability::BitDepth::Bit8;
    primary.frame_rate_num = 60;
    primary.frame_rate_den = 1;

    const capability::ResolveResult result = resolver.ValidateConfig(primary);
    ASSERT_FALSE(result.succeeded);

    // resolved_config dimensions must remain safe (native-resolution 0/0) so that
    // OnCapabilitiesReady's resolved_user_config_ assignment does not introduce dimension
    // blockers that would shadow the video_codec root-cause in later revalidation.
    EXPECT_EQ(result.resolved_config.output_width, 0u);
    EXPECT_EQ(result.resolved_config.output_height, 0u);
    EXPECT_EQ(result.resolved_config.frame_rate_num, 60u);
    EXPECT_EQ(result.resolved_config.frame_rate_den, 1u);
}

TEST(BlockedScenarioTest, ActiveOutputConfig_WebmAv1Opus_ValidatesSuccessfullyOnCapableHardware) {
    // When the user selects WebM + AV1 + Opus and NVENC is available,
    // UserConfigFromSettings + ValidateConfig must succeed — mirrors RevalidateCapabilities().
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();

    OutputSettingsModel output;
    output.container = capability::Container::WebM;
    output.video_codec = capability::VideoCodec::Av1;
    output.audio_codec = capability::AudioCodec::Opus;
    VideoSettingsModel video;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    capability::SettingsResolver resolver(caps);
    const capability::ResolveResult result = resolver.ValidateConfig(config);

    EXPECT_TRUE(result.succeeded);
    EXPECT_TRUE(result.invalidity.empty());
}

TEST(BlockedScenarioTest, ActiveOutputConfig_Av1WhenNvencUnavailable_ValidateFails_VideoCodecBlocker) {
    // When AV1 (NVENC) is selected but NVENC is unavailable, UserConfigFromSettings +
    // ValidateConfig must fail and report video_codec as the blocker.
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    const std::string nvenc_reason = "NVENC unavailable: simulated";
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::NotImplemented, nvenc_reason};

    OutputSettingsModel output;
    output.container = capability::Container::WebM;
    output.video_codec = capability::VideoCodec::Av1;
    output.audio_codec = capability::AudioCodec::Opus;
    VideoSettingsModel video;

    const capability::UserRecorderConfig config = UserConfigFromSettings(output, video);
    capability::SettingsResolver resolver(caps);
    const capability::ResolveResult result = resolver.ValidateConfig(config);

    EXPECT_FALSE(result.succeeded);
    ASSERT_FALSE(result.invalidity.empty());
    EXPECT_EQ(result.invalidity.front().field, "video_codec");
    EXPECT_EQ(result.invalidity.front().message, nvenc_reason);
}

// --- SelfTestRunner tests ---

TEST(SelfTestTest, SelfTest_Run_ReturnsAllResults) {
    SelfTestRunner runner;
    auto checklist = runner.Run();
    // Always returns exactly 5 results; pass/fail mix is hardware-dependent.
    EXPECT_EQ(checklist.results.size(), 5u);
}

// Integration smoke: verify the probe runs without crashing and returns a coherent result.
// DXGI is available on any DirectX-capable Windows system, so pass is expected,
// but the assertion is on structure rather than hardware outcome.
TEST(SelfTestTest, SelfTest_CaptureAvailable_Smoke) {
    auto result = SelfTestRunner::CheckCaptureAvailability();
    EXPECT_EQ(result.category, "Capture");
    EXPECT_FALSE(result.detail.empty());
}

// Encoder probe depends on NVENC hardware; do not assert passed=true/false here.
TEST(SelfTestTest, SelfTest_EncoderAvailable_Smoke) {
    auto result = SelfTestRunner::CheckEncoderAvailability();
    EXPECT_EQ(result.category, "Encoder");
    EXPECT_FALSE(result.detail.empty());
}

// Muxer probe writes to the OS temp directory, which is always writable.
TEST(SelfTestTest, SelfTest_MuxerAvailable_PassesOnWritableTemp) {
    auto result = SelfTestRunner::CheckMuxerAvailability();
    EXPECT_TRUE(result.passed);
    EXPECT_EQ(result.category, "Muxer");
}

// Output path probe with empty path falls back to the temp directory (always writable).
TEST(SelfTestTest, SelfTest_OutputPathWritable_EmptyPath_Passes) {
    auto result = SelfTestRunner::CheckOutputPathWritable("");
    EXPECT_TRUE(result.passed);
    EXPECT_EQ(result.category, "Output Path");
}

// Output path probe with an explicit, known-writable temp directory.
TEST(SelfTestTest, SelfTest_OutputPath_ValidTempPath_Passes) {
    std::string tmp = std::filesystem::temp_directory_path().string();
    auto result = SelfTestRunner::CheckOutputPathWritable(tmp);
    EXPECT_TRUE(result.passed);
    EXPECT_EQ(result.category, "Output Path");
    EXPECT_NE(result.detail.find("Output path is writable"), std::string::npos);
}

TEST(SelfTestTest, SelfTest_OutputPath_PreservesExistingFile) {
    const QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    const std::filesystem::path path(temp_dir.path().toStdWString());
    const auto existing = path / L"exosnap_selftest_write_check.tmp";
    {
        std::ofstream file(existing);
        file << "keep";
        file.close();
        ASSERT_TRUE(file);
    }

    EXPECT_TRUE(SelfTestRunner::CheckOutputPathWritable(path).passed);

    std::ifstream file(existing);
    std::string contents;
    ASSERT_TRUE(file >> contents);
    EXPECT_EQ(contents, "keep");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(path), std::filesystem::directory_iterator()), 1);
}

// Output path probe with a path that cannot exist — must fail gracefully, never throw.
TEST(SelfTestTest, SelfTest_OutputPath_InvalidPath_FailsGracefully) {
    auto result = SelfTestRunner::CheckOutputPathWritable("Z:\\nonexistent\\xyzzy\\selftest\\abc");
    EXPECT_FALSE(result.passed);
    EXPECT_EQ(result.category, "Output Path");
    EXPECT_FALSE(result.detail.empty());
}

// Audio device probe is hardware-dependent; just verify it returns a coherent result.
TEST(SelfTestTest, SelfTest_AudioDeviceAvailable_Smoke) {
    auto result = SelfTestRunner::CheckAudioDeviceAvailability();
    EXPECT_EQ(result.category, "Audio Devices");
    EXPECT_FALSE(result.detail.empty());
}

// --- Display name helper tests ---

TEST(DisplayNameTest, VideoCodecDisplayNames) {
    EXPECT_EQ(VideoCodecDisplayName(capability::VideoCodec::H264), "H.264 (NVENC)");
    EXPECT_EQ(VideoCodecDisplayName(capability::VideoCodec::Hevc), "HEVC (NVENC)");
    EXPECT_EQ(VideoCodecDisplayName(capability::VideoCodec::Av1), "AV1 (NVENC)");
}

TEST(DisplayNameTest, AudioCodecDisplayNames) {
    EXPECT_EQ(AudioCodecDisplayName(capability::AudioCodec::Opus), "Opus");
    EXPECT_EQ(AudioCodecDisplayName(capability::AudioCodec::Aac), "AAC");
    EXPECT_EQ(AudioCodecDisplayName(capability::AudioCodec::Pcm), "PCM");
}

TEST(DisplayNameTest, ContainerDisplayNames) {
    EXPECT_EQ(ContainerDisplayName(capability::Container::Matroska), "MKV / Matroska");
    EXPECT_EQ(ContainerDisplayName(capability::Container::Mp4), "MP4");
    EXPECT_EQ(ContainerDisplayName(capability::Container::WebM), "WebM");
}

TEST(DisplayNameTest, SupportLevelStrings) {
    EXPECT_EQ(SupportLevelString(capability::SupportLevel::Available), "Available");
    EXPECT_EQ(SupportLevelString(capability::SupportLevel::NotImplemented), "Not implemented");
    EXPECT_EQ(SupportLevelString(capability::SupportLevel::Invalid), "Invalid");
}

// ─── Blocked Scenario Tests ───────────────────────────────────────────────────
//
// BLOCKED state sources:
//   1. Startup: RecordingCoordinator::OnCapabilitiesReady() validates resolved_user_config_
//      (the settings already applied via SetOutputSettings/SetVideoSettings during
//      RecordPage::initCoordinator() — always before the async hardware probe resolves) —
//      fails when the selected codec is unavailable on this hardware.
//   2. Post-profile-change (REC-R10): RecordingCoordinator::RevalidateCapabilities() is called
//      from RecordPage::setOutputSettings() whenever the active profile or output settings
//      change. It validates the current resolved_user_config_ too.
//
// Both paths validate resolved_user_config_ via the same ValidateConfig() call — neither
// is handed a separately-computed stand-in config (a prior version of OnCapabilitiesReady
// was, and that mismatch silently discarded the real settings; see
// CapabilitiesReadyTest.DoesNotOverwriteAlreadyAppliedOutputSettings in
// test_output_settings.cpp). These tests below exercise the resolver directly with the
// MKV + H264 + AAC + Cs420 + Bit8 + 60fps shape as a representative config, via synthetic
// CapabilitySets that mirror NVENC absence or codec unavailability.

TEST(BlockedScenarioTest, StartupConfig_NvencUnavailable_ValidateFails) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    const std::string nvenc_reason = "NVENC unavailable: simulated";
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    const capability::ComboKey mkv_h264{capability::Container::Matroska, capability::VideoCodec::H264,
                                        capability::AudioCodec::Aac, capability::ChromaSubsampling::Cs420,
                                        capability::BitDepth::Bit8};
    caps.combo_overrides[mkv_h264] = {capability::SupportLevel::NotImplemented, nvenc_reason};

    capability::SettingsResolver resolver(caps);

    // A representative MKV + H264 + AAC config — the shape OnCapabilitiesReady
    // validates in production is whatever resolved_user_config_ already holds.
    capability::UserRecorderConfig primary;
    primary.container = capability::Container::Matroska;
    primary.video_codec = capability::VideoCodec::H264;
    primary.audio_codec = capability::AudioCodec::Aac;
    primary.chroma = capability::ChromaSubsampling::Cs420;
    primary.bit_depth = capability::BitDepth::Bit8;
    primary.frame_rate_num = 60;
    primary.frame_rate_den = 1;

    const capability::ResolveResult result = resolver.ValidateConfig(primary);
    // Validation failure drives state_ = Blocked in RecordingCoordinator::OnCapabilitiesReady().
    EXPECT_FALSE(result.succeeded);
    ASSERT_FALSE(result.invalidity.empty());
    // Must report video_codec as the root cause — not audio_codec via fallback path.
    EXPECT_EQ(result.invalidity.front().field, "video_codec");
}

TEST(BlockedScenarioTest, StartupConfig_NvencAvailable_ValidateSucceeds) {
    // Regression canary: NVENC-capable hardware must stay READY, not BLOCKED.
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::SettingsResolver resolver(caps);

    capability::UserRecorderConfig primary;
    primary.container = capability::Container::Matroska;
    primary.video_codec = capability::VideoCodec::H264;
    primary.audio_codec = capability::AudioCodec::Aac;
    primary.chroma = capability::ChromaSubsampling::Cs420;
    primary.bit_depth = capability::BitDepth::Bit8;
    primary.frame_rate_num = 60;
    primary.frame_rate_den = 1;

    const capability::ResolveResult result = resolver.ValidateConfig(primary);
    EXPECT_TRUE(result.succeeded);
    EXPECT_TRUE(result.invalidity.empty());
}

TEST(BlockedScenarioTest, StartupConfig_NvencUnavailable_InvalidityDisplayMapsToVideoCodec) {
    // End-to-end check: the invalidity field reported when NVENC is missing must map to
    // the "Video codec" display name and the Output/Video settings action hint — not
    // "Audio codec", which was the previous misleading message (REC-R7 fix).
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    const std::string nvenc_reason = "NVENC unavailable: simulated";
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::NotImplemented, nvenc_reason};
    const capability::ComboKey mkv_h264{capability::Container::Matroska, capability::VideoCodec::H264,
                                        capability::AudioCodec::Aac, capability::ChromaSubsampling::Cs420,
                                        capability::BitDepth::Bit8};
    caps.combo_overrides[mkv_h264] = {capability::SupportLevel::NotImplemented, nvenc_reason};

    capability::SettingsResolver resolver(caps);
    capability::UserRecorderConfig primary;
    primary.container = capability::Container::Matroska;
    primary.video_codec = capability::VideoCodec::H264;
    primary.audio_codec = capability::AudioCodec::Aac;
    primary.chroma = capability::ChromaSubsampling::Cs420;
    primary.bit_depth = capability::BitDepth::Bit8;
    primary.frame_rate_num = 60;
    primary.frame_rate_den = 1;

    const capability::ResolveResult result = resolver.ValidateConfig(primary);
    ASSERT_FALSE(result.succeeded);
    ASSERT_FALSE(result.invalidity.empty());

    const std::string& field = result.invalidity.front().field;
    EXPECT_EQ(field, "video_codec");
    // Diagnostics card title: "Video codec is not supported" (not "Audio codec is not supported").
    EXPECT_EQ(InvalidFieldDisplayName(field), "Video codec");
    // Action hint must point to Output/Video settings.
    const std::string hint = InvalidFieldActionHint(field);
    EXPECT_NE(hint.find("settings"), std::string::npos);
    // The message should carry the NVENC reason.
    EXPECT_EQ(result.invalidity.front().message, nvenc_reason);
}

TEST(BlockedScenarioTest, RecommendationEngine_H264WhenNvencUnavailable_ProducesVideoCodecBlocker) {
    // When H264 is not selectable, DiagnosticsPage's RecommendationEngine should
    // produce a rec.003 (video codec unavailable) Blocker that appears in Top Issues.
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.video_codecs[capability::VideoCodec::H264] = {capability::SupportLevel::NotImplemented, "NVENC unavailable"};

    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Aac;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;

    RecommendationEngine engine(caps, config, std::nullopt, /*is_profile_supported=*/true);
    const DiagnosticChecklist checklist = engine.Generate();

    bool found_rec003 = false;
    for (const auto& r : checklist.results) {
        if (r.id == "rec.003") {
            found_rec003 = true;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Blocker);
        }
    }
    EXPECT_TRUE(found_rec003);
    EXPECT_TRUE(checklist.has_blocker);
}

TEST(RecommendationEngineTest, ExclusiveFullscreenRaisesBorderlessFixAction) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::ExclusiveFullscreen;

    RecommendationEngine engine(caps, config, /*output_drive_free_bytes=*/0, /*is_profile_supported=*/true,
                                /*output_filesystem_name=*/"NTFS",
                                /*live_snapshot=*/nullptr, /*present=*/&present);
    const DiagnosticChecklist list = engine.Generate();

    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.present.exclusive"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.present.borderless");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::External);
}

TEST(RecommendationEngineTest, ComposedPresentRaisesNoExclusiveCheck) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::Composed;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, &present);
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.present.exclusive"; }));
}

TEST(RecommendationEngineTest, HighDiscardRatioIsNeutralEvidence) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::Composed;
    present.present_count = 1000;
    present.discarded_count = 100; // 10% > 5% threshold
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, &present);
    const DiagnosticChecklist list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.present.discarded"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_FALSE(it->fix_action);
}

TEST(RecommendationEngineTest, LowDiscardRatioAndTinySampleRaiseNoDiscardedNotice) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    // Below-threshold ratio with a large sample.
    PresentSample low;
    low.available = true;
    low.mode = PresentMode::Composed;
    low.present_count = 1000;
    low.discarded_count = 10; // 1% < 5%
    const DiagnosticChecklist low_list = RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &low).Generate();
    EXPECT_TRUE(std::none_of(low_list.results.begin(), low_list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.present.discarded"; }));
    // High ratio but below the minimum-sample gate must also stay silent.
    PresentSample tiny;
    tiny.available = true;
    tiny.mode = PresentMode::Composed;
    tiny.present_count = 50; // < kMinSamples (200)
    tiny.discarded_count = 40;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &tiny).Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.present.discarded"; }));
}

TEST(RecommendationEngineTest, RepeatedModeFlipsRaiseModeFlipNotice) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::Composed;
    present.mode_flip_count = 6; // >= threshold (5)
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, &present);
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_TRUE(std::any_of(list.results.begin(), list.results.end(),
                            [](const DiagnosticResult& r) { return r.id == "rec.present.modeflip"; }));
}

TEST(RecommendationEngineTest, FewModeFlipsRaiseNoModeFlipNotice) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::Composed;
    present.mode_flip_count = 2; // < threshold
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, &present);
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.present.modeflip"; }));
}

TEST(RecommendationEngineTest, HighDiskWriteLatencyRaisesWriteStallNotice) {
    using namespace exosnap::diagnostics;
    exosnap::engine::RecordingDiagnosticsSnapshot snap;
    snap.valid = true;
    snap.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    snap.bottleneck = exosnap::engine::PipelineBottleneck::Disk;
    snap.disk.latency_availability = exosnap::engine::MetricAvailability::Available;
    snap.disk.peak_write_ms = 150.0; // > 100 ms threshold
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", &snap, nullptr);
    const DiagnosticChecklist list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.disk.writestall"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.disk.writestall");
}

TEST(RecommendationEngineTest, LowOrUnavailableDiskWriteRaisesNoWriteStallNotice) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    // Below threshold, available.
    exosnap::engine::RecordingDiagnosticsSnapshot low;
    low.valid = true;
    low.disk.latency_availability = exosnap::engine::MetricAvailability::Available;
    low.disk.peak_write_ms = 20.0;
    const DiagnosticChecklist low_list = RecommendationEngine(caps, config, 0, true, "NTFS", &low, nullptr).Generate();
    EXPECT_TRUE(std::none_of(low_list.results.begin(), low_list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.disk.writestall"; }));
    // High latency but Unavailable (e.g. MP4 remux) must stay silent.
    exosnap::engine::RecordingDiagnosticsSnapshot unavail;
    unavail.valid = true;
    unavail.disk.latency_availability = exosnap::engine::MetricAvailability::Unavailable;
    unavail.disk.peak_write_ms = 500.0;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &unavail, nullptr).Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.disk.writestall"; }));
}

TEST(RecommendationEngineTest, PresentModeDoesNotProvePacingImpact) {
    using namespace exosnap::diagnostics;
    exosnap::engine::RecordingDiagnosticsSnapshot snap;
    snap.valid = true;
    snap.video_encoder.cfr = true;
    snap.capture.present_cadence_availability = exosnap::engine::MetricAvailability::Available;
    snap.capture.source_present_jitter_ms = 9.0; // > kJitterMs (8 ms)
    snap.capture.source_coalesce_ratio = 2.0;    // no longer a trigger; present here but ignored
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::IndependentFlip;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", &snap, &present);
    const DiagnosticChecklist list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.001"; });
    EXPECT_EQ(it, list.results.end());
}

TEST(RecommendationEngineTest, HighDpcLatencyNamesDriverWithoutCausalClaim) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    DpcLatencyReading dpc{/*max*/ 2500.0, /*avg*/ 180.0, "nvlddmkm.sys", /*available*/ true};
    engine.SetDpcLatency(dpc);
    const DiagnosticChecklist list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.dpc.latency"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_NE(it->detail.find("nvlddmkm.sys"), std::string::npos);
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_FALSE(it->fix_action);
}

TEST(RecommendationEngineTest, LowDpcLatencyRaisesNothing) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetDpcLatency({200.0, 60.0, "", true});
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.dpc.latency"; }));
}

// --- Smooth pacing Auto FixAction when judder fires + Newest pacing ---

TEST(RecommendationEngineTest, JudderInNewestOffersSmoothPacingAutoFix) {
    // Live judder + config.frame_pacing = Newest → rec.pacing.smooth result
    // with fix_action id=="fix.frame_pacing.smooth", safety==Auto.
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;
    config.frame_pacing = exosnap::engine::FramePacingMode::Newest; // triggers the pacing result

    auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/9.0, /*coalesce_ratio=*/1.0);
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.pacing.recent_affected_slots = 3;
    live.pacing.affected_slots = 3;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    const auto checklist = engine.Generate();

    const auto it = std::find_if(checklist.results.begin(), checklist.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.pacing.smooth"; });
    ASSERT_NE(it, checklist.results.end()) << "rec.pacing.smooth must be emitted for judder+Newest";
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.frame_pacing.smooth");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(it->fix_action->reversible);
    EXPECT_FALSE(it->fix_action->changes_summary.empty());
}

TEST(RecommendationEngineTest, JudderInSmoothOffersNoPacingFix) {
    // Live judder + config.frame_pacing = Smooth → NO rec.pacing.smooth result
    // (pacing is already correct — nothing to fix).
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};

    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;
    config.frame_pacing = exosnap::engine::FramePacingMode::Smooth; // already correct — no fix offered

    auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/9.0, /*coalesce_ratio=*/1.0);
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.pacing.recent_affected_slots = 3;
    live.pacing.affected_slots = 3;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", &live);
    const auto checklist = engine.Generate();

    EXPECT_TRUE(std::none_of(checklist.results.begin(), checklist.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.pacing.smooth";
    })) << "rec.pacing.smooth must NOT be emitted when pacing is already Smooth";
}

// --- H.264 + HDR10-native pre-flight blocker (rec.hdr.h264) ---

namespace {
// A default H.264 config on the primary MKV path; the HDR blocker only turns on
// the additional (hdr_mode, target-display-HDR) gates.
capability::UserRecorderConfig MakeH264Config() {
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::H264;
    config.audio_codec = capability::AudioCodec::Aac;
    return config;
}
} // namespace

TEST(RecommendationEngineTest, NoHdrActionWithoutASelectableTenBitCodec) {
    auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.hdr10_native.clear();
    auto config = MakeH264Config();
    config.hdr_mode = exosnap::engine::HdrMode::Hdr10;
    RecommendationEngine engine(caps, config);
    engine.SetCaptureTargetHdrActive(true);
    const auto list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const auto& result) { return result.id == "rec.hdr.h264"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_FALSE(it->fix_action.has_value());
}

TEST(RecommendationEngineTest, Hdr10PlusH264OnActiveHdrDisplayRaisesBlocker) {
    const capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config = MakeH264Config();
    config.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetCaptureTargetHdrActive(true); // the capture-target display is HDR-active
    const DiagnosticChecklist list = engine.Generate();

    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.hdr.h264"; });
    ASSERT_NE(it, list.results.end()) << "H.264 + HDR10-native on an HDR display must block recording.";
    EXPECT_EQ(it->severity, DiagnosticSeverity::Blocker);
    EXPECT_TRUE(list.has_blocker);
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.hdr.codec.av1");
    EXPECT_EQ(it->fix_action->label, "Switch to AV1");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(it->fix_action->reversible);
}

// The fix must not hardcode AV1 — on a GPU with HEVC but no AV1 encode,
// proposing AV1 would land the user in the codec-unavailable blocker. Both AV1
// and HEVC are hdr10_native-capable, so prefer AV1 when it is
// GPU-selectable, else fall back to HEVC.
TEST(RecommendationEngineTest, Hdr10PlusH264OnActiveHdrDisplay_Av1UnavailableProposesHevc) {
    capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::NotImplemented,
                                                      "AV1 NVENC not supported on this GPU"};
    capability::UserRecorderConfig config = MakeH264Config();
    config.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetCaptureTargetHdrActive(true);
    const DiagnosticChecklist list = engine.Generate();

    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.hdr.h264"; });
    ASSERT_NE(it, list.results.end()) << "H.264 + HDR10-native on an HDR display must block recording.";
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.hdr.codec.hevc")
        << "AV1 is unavailable on this GPU — the fix must propose HEVC, not AV1.";
    EXPECT_EQ(it->fix_action->label, "Switch to HEVC");
    EXPECT_EQ(it->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(it->fix_action->reversible);
}

// The codec pick must also respect container compatibility.
// MP4 + H.264 + AAC is the Recommended MP4 path, so MP4 + Hdr10 is a legal config —
// but MP4 + AV1 + AAC is Experimental, which ReconcileCodecs fixes back to H.264.
// Proposing AV1 there would make the applied fix silently self-revert (user confirms
// "H.264 -> AV1", ReconcileContainerCodecs undoes it, blocker re-fires). On MP4 the
// fix must propose HEVC (MP4 + HEVC + AAC is Allowed) even when the GPU has AV1.
TEST(RecommendationEngineTest, Hdr10PlusH264OnMp4ProposesHevcDespiteAv1CapableGpu) {
    const capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config = MakeH264Config();
    config.container = capability::Container::Mp4;
    config.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetCaptureTargetHdrActive(true);
    const DiagnosticChecklist list = engine.Generate();

    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.hdr.h264"; });
    ASSERT_NE(it, list.results.end()) << "H.264 + HDR10-native on an HDR display must block recording.";
    ASSERT_TRUE(it->fix_action.has_value());
    EXPECT_EQ(it->fix_action->id, "fix.hdr.codec.hevc")
        << "MP4 + AV1 + AAC is Experimental (ReconcileCodecs reverts it) — the fix must propose HEVC.";
    EXPECT_EQ(it->fix_action->label, "Switch to HEVC");
}

TEST(RecommendationEngineTest, Hdr10PlusH264OnSdrDisplayRaisesNoBlocker) {
    // Auto-detect: on an SDR desktop the HDR10-native path never engages, so there
    // is no real conflict — the calm-diagnostics line means no blocker.
    const capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config = MakeH264Config();
    config.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetCaptureTargetHdrActive(false); // SDR desktop
    const DiagnosticChecklist list = engine.Generate();

    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.hdr.h264";
    })) << "No HDR10-native conflict on an SDR display.";
}

TEST(RecommendationEngineTest, TonemapSdrPlusH264OnActiveHdrDisplayRaisesNoBlocker) {
    // H.264 + Tone-Map-to-SDR is explicitly NOT a conflict (SDR 8-bit output).
    const capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config = MakeH264Config();
    config.hdr_mode = exosnap::engine::HdrMode::TonemapSdr;

    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetCaptureTargetHdrActive(true);
    const DiagnosticChecklist list = engine.Generate();

    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.hdr.h264";
    })) << "H.264 + Tone-Map-to-SDR is not a conflict.";
}

TEST(RecommendationEngineTest, Hdr10PlusAv1OrHevcOnActiveHdrDisplayRaisesNoBlocker) {
    const capability::CapabilitySet caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    for (const auto codec : {capability::VideoCodec::Av1, capability::VideoCodec::Hevc}) {
        capability::UserRecorderConfig config;
        config.container = capability::Container::Matroska;
        config.video_codec = codec;
        config.audio_codec = capability::AudioCodec::Opus;
        config.hdr_mode = exosnap::engine::HdrMode::Hdr10;

        RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
        engine.SetCaptureTargetHdrActive(true);
        const DiagnosticChecklist list = engine.Generate();

        EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(), [](const DiagnosticResult& r) {
            return r.id == "rec.hdr.h264";
        })) << "HDR10-native codecs (AV1/HEVC) must not trigger the H.264 blocker.";
    }
}

// --- rec.capture.exclusive_window (S2b): pre-flight exclusive-fullscreen card ---

namespace {

capability::CapabilitySet ExclusiveCaps() {
    capability::CapabilitySet caps;
    caps.video_codecs[capability::VideoCodec::Av1] = {capability::SupportLevel::Available, ""};
    caps.audio_codecs[capability::AudioCodec::Opus] = {capability::SupportLevel::Available, ""};
    return caps;
}

capability::UserRecorderConfig ExclusiveConfig() {
    capability::UserRecorderConfig config;
    config.container = capability::Container::Matroska;
    config.video_codec = capability::VideoCodec::Av1;
    config.audio_codec = capability::AudioCodec::Opus;
    config.color_range = capability::ColorRange::Limited;
    return config;
}

WindowTargetFacts FullscreenShapedFacts() {
    WindowTargetFacts f;
    f.valid = true;
    f.visible = true;
    f.window_rect = RECT{0, 0, 1920, 1080};
    f.monitor_rect = RECT{0, 0, 1920, 1080};
    f.style = WS_POPUP | WS_VISIBLE;
    return f;
}

const DiagnosticResult* FindResult(const DiagnosticChecklist& list, const std::string& id) {
    for (const auto& r : list.results) {
        if (r.id == id)
            return &r;
    }
    return nullptr;
}

} // namespace

TEST(ExclusiveWindowCard, NoWindowFactsIsSilent) {
    // The engine holds caps/config by reference — keep them alive as named locals.
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true);
    // No SetCaptureWindowEvidence: monitor target / no selection.
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_EQ(FindResult(list, "rec.capture.exclusive_window"), nullptr);
}

TEST(ExclusiveWindowCard, MissingFramesCannotRaiseAFullscreenBlocker) {
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true);
    engine.SetCaptureWindowEvidence(FullscreenShapedFacts(),
                                    WindowHubEvidence{exosnap::engine::HubFrameKind::None, 3.0, 0.0, false});
    EXPECT_EQ(FindResult(engine.Generate(), "rec.capture.exclusive_window"), nullptr);
}

TEST(ExclusiveWindowCard, CorroboratedHintOffersMonitorFixWithoutBlocking) {
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true);
    WindowTargetFacts facts = FullscreenShapedFacts();
    facts.is_foreground = true;
    facts.quns_d3d_fullscreen = true;
    engine.SetCaptureWindowEvidence(facts, WindowHubEvidence{exosnap::engine::HubFrameKind::None, 3.0, 0.0, false});
    const DiagnosticChecklist list = engine.Generate();
    const DiagnosticResult* r = FindResult(list, "rec.capture.exclusive_window");
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->severity, DiagnosticSeverity::Pass);
    EXPECT_EQ(r->tier, DiagnosticTier::Optimisation);
    ASSERT_TRUE(r->fix_action.has_value());
    EXPECT_EQ(r->fix_action->id, "fix.capture.monitor_instead");
    EXPECT_EQ(r->fix_action->safety, FixAction::Safety::Auto);
    EXPECT_TRUE(r->fix_action->reversible);
    // The changes_summary must name the scope + APP-audio consequences.
    EXPECT_NE(r->fix_action->changes_summary.find("APP"), std::string::npos);
    EXPECT_FALSE(r->fix_action->changes_summary.empty());
}

TEST(ExclusiveWindowCard, HealthyCaptureSuppressesFullscreenHint) {
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true);
    WindowTargetFacts facts = FullscreenShapedFacts();
    facts.quns_d3d_fullscreen = true;
    facts.is_foreground = true;
    engine.SetCaptureWindowEvidence(facts, WindowHubEvidence{exosnap::engine::HubFrameKind::Live, 5.0, 0.0, true});
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_EQ(FindResult(list, "rec.capture.exclusive_window"), nullptr);
}

TEST(ExclusiveWindowCard, BorderlessThatWorksIsSilent) {
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true);
    // FullscreenShaped, producing frames, no signal: the normal borderless case.
    engine.SetCaptureWindowEvidence(FullscreenShapedFacts(),
                                    WindowHubEvidence{exosnap::engine::HubFrameKind::Live, 5.0, 0.1, true});
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_EQ(FindResult(list, "rec.capture.exclusive_window"), nullptr);
}

TEST(ExclusiveWindowCard, UnattributedPresentSignalDoesNotDescribeTheTarget) {
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    PresentSample present;
    present.available = true;
    present.mode = PresentMode::ExclusiveFullscreen;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", nullptr, &present);
    engine.SetCaptureWindowEvidence(FullscreenShapedFacts(),
                                    WindowHubEvidence{exosnap::engine::HubFrameKind::None, 3.0, 0.0, false});
    const auto checklist = engine.Generate();
    EXPECT_EQ(FindResult(checklist, "rec.capture.exclusive_window"), nullptr);
    EXPECT_EQ(FindResult(checklist, "rec.present.exclusive"), nullptr);
}

TEST(ExclusiveWindowCard, UnavailablePresentSampleDoesNotDescribeTheTarget) {
    PresentSample present;
    present.attributed = true;
    present.mode = PresentMode::ExclusiveFullscreen;
    const auto caps = ExclusiveCaps();
    const auto config = ExclusiveConfig();
    RecommendationEngine engine(caps, config, std::nullopt, true, "", nullptr, &present);
    const auto checklist = engine.Generate();
    EXPECT_EQ(FindResult(checklist, "rec.capture.exclusive_window"), nullptr);
    EXPECT_EQ(FindResult(checklist, "rec.present.exclusive"), nullptr);
}

TEST(ExclusiveWindowCard, DedupesGenericPresentExclusiveCard) {
    // A PresentMon ExclusiveFullscreen sample would normally raise rec.present.exclusive.
    // While the selected-window card fires, the generic card is suppressed.
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::ExclusiveFullscreen;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", nullptr, &present);
    engine.SetCaptureWindowEvidence(FullscreenShapedFacts(),
                                    WindowHubEvidence{exosnap::engine::HubFrameKind::None, 3.0, 0.0, false});
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_NE(FindResult(list, "rec.capture.exclusive_window"), nullptr);
    EXPECT_EQ(FindResult(list, "rec.present.exclusive"), nullptr) << "one problem must raise exactly one card";
}

TEST(ExclusiveWindowCard, PresentExclusiveStillFiresWithoutWindowEvidence) {
    // Without window facts (monitor target), the generic present card is unaffected.
    const capability::CapabilitySet caps = ExclusiveCaps();
    const capability::UserRecorderConfig config = ExclusiveConfig();
    PresentSample present;
    present.available = true;
    present.attributed = true; // a window target
    present.mode = PresentMode::ExclusiveFullscreen;
    RecommendationEngine engine(caps, config, std::nullopt, true, "", nullptr, &present);
    const DiagnosticChecklist list = engine.Generate();
    EXPECT_NE(FindResult(list, "rec.present.exclusive"), nullptr);
}

} // namespace
namespace {

constexpr uint64_t kIntelLuid = 0x1111;
constexpr uint64_t kNvidiaLuid = 0x2222;
constexpr uint64_t kOtherDisplayLuid = 0x3333;
constexpr uint64_t kSwappedGpuLuid = 0x4444;

RecommendationEngine::CaptureTargetAdapterFacts IntelDisplayWithNvidiaPresent() {
    RecommendationEngine::CaptureTargetAdapterFacts facts;
    facts.known = true;
    facts.vendor_id = 0x8086; // Intel
    facts.adapter_name = "Intel(R) UHD Graphics";
    facts.nvidia_adapter_present = true;
    facts.capture_adapter_luid = kIntelLuid;
    facts.encoder_adapter_luid = kNvidiaLuid;
    return facts;
}

RecommendationEngine::EncoderReachabilityEvidence UnreachableOn(uint64_t capture_luid, uint64_t encoder_luid) {
    RecommendationEngine::EncoderReachabilityEvidence evidence;
    evidence.known = true;
    evidence.capture_adapter_luid = capture_luid;
    evidence.encoder_adapter_luid = encoder_luid;
    evidence.reachable = false;
    evidence.failure_detail = "nvEncOpenEncodeSessionEx: NV_ENC_ERR_NO_ENCODE_DEVICE";
    return evidence;
}

const DiagnosticResult* FindAdapterMismatch(const DiagnosticChecklist& list) {
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.capture.adapter_mismatch"; });
    return it == list.results.end() ? nullptr : &*it;
}

// Whether any card OTHER than the adapter mismatch blocks. An empty
// CapabilitySet has no NVENC, which blocks on its own -- so checklist.has_blocker
// cannot be read as a statement about this card.
bool BlocksAsideFromAdapterMismatch(const DiagnosticChecklist& list) {
    return std::any_of(list.results.begin(), list.results.end(), [](const DiagnosticResult& r) {
        return r.id != "rec.capture.adapter_mismatch" && r.tier == DiagnosticTier::Blocker;
    });
}

} // namespace

TEST(RecommendationEngineTest, AnUnmeasuredAdapterMismatchWarnsAndDoesNotBlock) {
    // The defect had two halves pointing opposite ways: the card declared
    // severity Blocker with tier MeasuredProblem, and ComputeVerdict counts by
    // TIER -- so the verdict read "Recording works" above a card saying the
    // encoder cannot record this display. And the claim was never measured: the
    // facts are a DXGI enumeration, which describes the ordinary hybrid-GPU
    // machine, and many of those record fine.
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    engine.SetCaptureTargetAdapter(IntelDisplayWithNvidiaPresent());

    const DiagnosticChecklist list = engine.Generate();
    const DiagnosticResult* card = FindAdapterMismatch(list);
    ASSERT_NE(card, nullptr);
    EXPECT_EQ(card->severity, DiagnosticSeverity::Notice) << "an unmeasured mismatch is not a proven failure";
    EXPECT_EQ(card->tier, DiagnosticTier::MeasuredProblem);
    EXPECT_NE(card->tier, DiagnosticTier::Blocker)
        << "a hybrid-GPU machine must not be blocked on an enumeration alone";
    EXPECT_NE(card->summary.find("Intel"), std::string::npos);
    EXPECT_NE(card->summary.find("may not"), std::string::npos) << "the wording must not claim what was not measured";
}

TEST(RecommendationEngineTest, SeverityAndTierAgreeSoTheVerdictCannotContradictTheCard) {
    // The rail: ComputeVerdict reads the tier, the card shows the severity. A
    // Blocker severity on a non-Blocker tier is what produced "Recording works"
    // above a blocking card, so the two must agree in both directions.
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;

    for (const bool measured_failure : {false, true}) {
        RecommendationEngine engine(caps, config);
        RecommendationEngine::CaptureTargetAdapterFacts facts = IntelDisplayWithNvidiaPresent();
        if (measured_failure) {
            facts.encoder_reachability = RecommendationEngine::CaptureTargetAdapterFacts::EncoderReachability::Failed;
            facts.encoder_failure_detail = "NVENC open failed: no capable device";
        }
        engine.SetCaptureTargetAdapter(facts);
        const DiagnosticChecklist list = engine.Generate();
        const DiagnosticResult* card = FindAdapterMismatch(list);
        ASSERT_NE(card, nullptr);
        const bool severity_blocks = card->severity == DiagnosticSeverity::Blocker;
        const bool tier_blocks = card->tier == DiagnosticTier::Blocker;
        EXPECT_EQ(severity_blocks, tier_blocks)
            << "severity and tier disagreed, so the card and the verdict tell different stories";
        // has_blocker is the checklist's flag and other cards set it too (an empty
        // CapabilitySet has no NVENC), so it is only conclusive when this card is
        // the only possible source of it.
        if (!BlocksAsideFromAdapterMismatch(list))
            EXPECT_EQ(tier_blocks, list.has_blocker) << "has_blocker must follow the tier the verdict counts";
    }
}

TEST(RecommendationEngineTest, AMeasuredEncoderFailureIsABlockerAndNamesWhatFailed) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    engine.SetCaptureTargetAdapter(IntelDisplayWithNvidiaPresent());
    engine.SetEncoderReachabilityEvidence(UnreachableOn(kIntelLuid, kNvidiaLuid));

    const DiagnosticChecklist list = engine.Generate();
    const DiagnosticResult* card = FindAdapterMismatch(list);
    ASSERT_NE(card, nullptr);
    EXPECT_EQ(card->severity, DiagnosticSeverity::Blocker);
    EXPECT_EQ(card->tier, DiagnosticTier::Blocker);
    EXPECT_TRUE(list.has_blocker);
    EXPECT_NE(card->current_value.find("NV_ENC_ERR_NO_ENCODE_DEVICE"), std::string::npos)
        << "a blocker has to say what was tried: " << card->current_value;
}

TEST(RecommendationEngineTest, AMeasuredReachableEncoderSaysNothingAtAll) {
    // Measured working. A warning here would be a nag about a machine that has
    // already been shown to record.
    //
    // Set through the evidence, not by writing the facts field: the engine derives
    // that field from the latched evidence on every update, so a value written
    // directly would be overwritten -- which is the point. Reachability is only
    // ever what a measurement bound to these adapters says.
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    engine.SetCaptureTargetAdapter(IntelDisplayWithNvidiaPresent());

    RecommendationEngine::EncoderReachabilityEvidence reachable;
    reachable.known = true;
    reachable.capture_adapter_luid = kIntelLuid;
    reachable.encoder_adapter_luid = kNvidiaLuid;
    reachable.reachable = true;
    engine.SetEncoderReachabilityEvidence(reachable);

    EXPECT_EQ(FindAdapterMismatch(engine.Generate()), nullptr);
}

TEST(RecommendationEngineTest, AReachabilityWrittenIntoTheFactsDirectlyIsIgnored) {
    // The facts field is derived, not an input. Letting a caller set it would be a
    // second way to produce a blocker -- one with no measurement behind it, which
    // is exactly what this package removed.
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    RecommendationEngine::CaptureTargetAdapterFacts forged = IntelDisplayWithNvidiaPresent();
    forged.encoder_reachability = RecommendationEngine::CaptureTargetAdapterFacts::EncoderReachability::Failed;
    forged.encoder_failure_detail = "invented";
    engine.SetCaptureTargetAdapter(forged);

    const DiagnosticResult* card = FindAdapterMismatch(engine.Generate());
    ASSERT_NE(card, nullptr);
    EXPECT_NE(card->tier, DiagnosticTier::Blocker) << "a blocker must come from evidence, not from a written field";
}

TEST(RecommendationEngineTest, AnNvidiaDisplayOrNoNvidiaAdapterSaysNothing) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    RecommendationEngine::CaptureTargetAdapterFacts facts = IntelDisplayWithNvidiaPresent();

    facts.vendor_id = 0x10DE;
    engine.SetCaptureTargetAdapter(facts);
    const DiagnosticChecklist nvidia = engine.Generate();
    EXPECT_TRUE(std::none_of(nvidia.results.begin(), nvidia.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.capture.adapter_mismatch"; }));
    facts.vendor_id = 0x8086;
    facts.nvidia_adapter_present = false;
    engine.SetCaptureTargetAdapter(facts);
    const DiagnosticChecklist no_nvidia = engine.Generate();
    EXPECT_TRUE(std::none_of(no_nvidia.results.begin(), no_nvidia.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.capture.adapter_mismatch"; }));
}

TEST(RecommendationEngineTest, NetworkOrRemovableOutputDriveRaisesNotice) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config);
    engine.SetOutputDriveKind(DriveKind::Remote);
    const DiagnosticChecklist remote = engine.Generate();
    EXPECT_TRUE(std::any_of(remote.results.begin(), remote.results.end(),
                            [](const DiagnosticResult& r) { return r.id == "rec.output.drive_kind"; }));
    engine.SetOutputDriveKind(DriveKind::Fixed);
    const DiagnosticChecklist fixed = engine.Generate();
    EXPECT_TRUE(std::none_of(fixed.results.begin(), fixed.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.output.drive_kind"; }));
}

TEST(RecommendationEngineTest, GpuBottleneckRaisesContentionCard) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.bottleneck = exosnap::engine::PipelineBottleneck::Gpu;
    live.compositor.gpu_exec_p99_ms = 24.0;
    live.capture.target_fps = 60.0;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.gpu.contention"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_NE(it->current_value.find("24.0"), std::string::npos) << it->current_value;
}

} // namespace exosnap::diagnostics

namespace exosnap::diagnostics {

TEST(RecommendationEngineTest, SteadyDuplicateShareIsNeutralSourceEvidence) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.video_encoder.cfr = true;
    live.capture.target_fps = 60.0;
    live.capture.frames_emitted = 600;
    live.capture.frames_duplicated = 240; // 40 %
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.pacing.duplication"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);

    // A full stall is the stall notice's story, not a pacing card.
    live.capture.capture_starved = true;
    const DiagnosticChecklist starved = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    EXPECT_TRUE(std::none_of(starved.results.begin(), starved.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.pacing.duplication"; }));

    // Below the share, or before warm-up, nothing.
    live.capture.capture_starved = false;
    live.capture.frames_duplicated = 60;
    const DiagnosticChecklist quiet = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    EXPECT_TRUE(std::none_of(quiet.results.begin(), quiet.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.pacing.duplication"; }));
}

TEST(RecommendationEngineTest, SaturatedClockSlavingRaisesNotice) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.av_drift_availability = exosnap::engine::MetricAvailability::Available;
    live.clock_slaving_saturated = true;
    live.clock_slaving_ppm = 100.0;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.audio.clock_saturated"; });
    ASSERT_NE(it, list.results.end());
    EXPECT_EQ(it->current_value.find("ms/h"), std::string::npos) << it->current_value;
}

TEST(RecommendationEngineTest, EndpointInUseGetsItsOwnCardNotTheReconnectOne) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.audio.active = true;
    live.audio.track_count = 1;
    live.audio.degraded_sources = 1;
    live.audio.degraded_endpoint_in_use = true;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    EXPECT_TRUE(std::any_of(list.results.begin(), list.results.end(),
                            [](const DiagnosticResult& r) { return r.id == "rec.audio.endpoint_taken"; }));
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(),
                             [](const DiagnosticResult& r) { return r.id == "rec.audio.degraded"; }));
}

TEST(RecommendationEngineTest, UnattributedPresentSampleRaisesNoPerSourceCards) {
    using namespace exosnap::diagnostics;
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = false; // display capture: every process on the desktop
    present.present_count = 1000;
    present.discarded_count = 500;
    present.mode_flip_count = 50;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &present).Generate();
    EXPECT_TRUE(std::none_of(list.results.begin(), list.results.end(), [](const DiagnosticResult& r) {
        return r.id == "rec.present.discarded" || r.id == "rec.present.modeflip";
    }));
    present.attributed = true;
    const DiagnosticChecklist attributed =
        RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &present).Generate();
    EXPECT_TRUE(std::any_of(attributed.results.begin(), attributed.results.end(),
                            [](const DiagnosticResult& r) { return r.id == "rec.present.discarded"; }));
}

} // namespace exosnap::diagnostics

namespace exosnap::diagnostics {

// --- Numeric measurement + budget on the live measured problems ---
//
// Every Tier-2 check that compares a measurement against a budget carries both as
// numbers, not only inside the rendered current_value string. A consumer that has
// to rank, tint or accumulate the measurement must never parse the sentence back.

TEST(RecommendationEngineLive, JudderCarriesNumericMeasurementAndBudget) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    config.frame_rate_num = 60;
    config.frame_rate_den = 1;
    auto live = MakeJudderSnapshot(/*cfr=*/true, /*jitter_ms=*/9.0, /*coalesce_ratio=*/1.0);
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.pacing.recent_affected_slots = 3;
    live.pacing.affected_slots = 3;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, std::nullopt, true, "", &live).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.001"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 3.0);
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_EQ(it->value_unit, "slots");
}

TEST(RecommendationEngineLive, GpuContentionCarriesP99AgainstTheFrameBudget) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.bottleneck = exosnap::engine::PipelineBottleneck::Gpu;
    live.compositor.gpu_exec_p99_ms = 24.0;
    live.capture.target_fps = 60.0;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.gpu.contention"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 24.0);
    ASSERT_TRUE(it->budget_value.has_value());
    EXPECT_DOUBLE_EQ(*it->budget_value, 1000.0 / 60.0);
    EXPECT_EQ(it->value_unit, "ms");
}

TEST(RecommendationEngineLive, DiskWriteStallCarriesPeakWriteAgainstItsThreshold) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot snap;
    snap.valid = true;
    snap.disk.latency_availability = exosnap::engine::MetricAvailability::Available;
    snap.disk.peak_write_ms = 150.0;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, std::nullopt, true, "NTFS", &snap).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.disk.writestall"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 150.0);
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_EQ(it->value_unit, "ms");
}

TEST(RecommendationEngineLive, DpcLatencyCarriesMicrosecondsAgainstOneMillisecond) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", nullptr, nullptr);
    engine.SetDpcLatency({/*max*/ 2500.0, /*avg*/ 180.0, "nvlddmkm.sys", /*available*/ true});
    const DiagnosticChecklist list = engine.Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.dpc.latency"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 2500.0);
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_EQ(it->value_unit, "us");
}

TEST(RecommendationEngineLive, DiscardedPresentsCarryAPercentageAgainstItsThreshold) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true;
    present.present_count = 1000;
    present.discarded_count = 500;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &present).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.present.discarded"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 50.0);
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_EQ(it->value_unit, "%");
}

TEST(RecommendationEngineLive, PresentModeFlipsCarryACountAndNoBudget) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    PresentSample present;
    present.available = true;
    present.attributed = true;
    present.mode_flip_count = 12;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", nullptr, &present).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.present.modeflip"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 12.0);
    // A count of mode changes is not measured against a budget: five is the entry
    // threshold for the card, not a headroom the recording is spending.
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_TRUE(it->value_unit.empty());
}

TEST(RecommendationEngineLive, PacingDuplicationCarriesTheRepeatShareAgainstItsThreshold) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.video_encoder.cfr = true;
    live.capture.target_fps = 60.0;
    live.capture.frames_emitted = 600;
    live.capture.frames_duplicated = 240;
    const DiagnosticChecklist list = RecommendationEngine(caps, config, 0, true, "NTFS", &live, nullptr).Generate();
    const auto it = std::find_if(list.results.begin(), list.results.end(),
                                 [](const DiagnosticResult& r) { return r.id == "rec.pacing.duplication"; });
    ASSERT_NE(it, list.results.end());
    ASSERT_TRUE(it->measured_value.has_value());
    EXPECT_DOUBLE_EQ(*it->measured_value, 40.0);
    EXPECT_FALSE(it->budget_value.has_value());
    EXPECT_EQ(it->tier, DiagnosticTier::Fact);
    EXPECT_EQ(it->value_unit, "%");
}

} // namespace exosnap::diagnostics

namespace exosnap::diagnostics {
TEST(RecordingOutcome, RawAnomaliesWithHealthyOutputNeverCreateMeasuredIncidents) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.video_encoder.cfr = true;
    live.capture.present_cadence_availability = exosnap::engine::MetricAvailability::Available;
    live.capture.source_present_jitter_ms = 30.0;
    live.capture.frames_emitted = 600;
    live.capture.frames_duplicated = 300;
    live.capture.target_fps = 60;
    live.disk.latency_availability = exosnap::engine::MetricAvailability::Available;
    live.disk.peak_write_ms = 120;
    PresentSample present;
    present.available = present.attributed = true;
    present.present_count = 1000;
    present.discarded_count = 500;
    present.mode_flip_count = 20;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", &live, &present);
    engine.SetDpcLatency({2500, 100, "driver.sys", true});
    const auto result = engine.Generate();
    for (const auto& r : result.results) {
        if (r.id == "rec.001" || r.id == "rec.present.discarded" || r.id == "rec.present.modeflip" ||
            r.id == "rec.disk.writestall" || r.id == "rec.dpc.latency" || r.id == "rec.pacing.duplication") {
            EXPECT_NE(r.tier, DiagnosticTier::MeasuredProblem) << r.id;
            EXPECT_EQ(r.severity, DiagnosticSeverity::Pass) << r.id;
        }
    }
}
} // namespace exosnap::diagnostics

namespace exosnap::diagnostics {
TEST(RecordingOutcome, SchedulerLatenessEnrichesMeasuredPacingWithoutBlamingSource) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    live.video_encoder.cfr = true;
    live.capture.target_fps = 60;
    live.pacing.recent_affected_slots = 4;
    live.pacing.worker_lateness.samples = 10;
    live.pacing.worker_lateness.p95_ms = 40;
    const auto result = RecommendationEngine(caps, config, std::nullopt, true, "NTFS", &live).Generate();
    const auto it =
        std::find_if(result.results.begin(), result.results.end(), [](const auto& r) { return r.id == "rec.001"; });
    ASSERT_NE(it, result.results.end());
    EXPECT_EQ(it->tier, DiagnosticTier::MeasuredProblem);
    EXPECT_NE(it->detail.find("schedul"), std::string::npos);
    EXPECT_TRUE(it->likely_cause.empty());
}
TEST(RecordingOutcome, RealLossIsIndependentOfPresentationTelemetry) {
    const auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    const auto healthy = RecommendationEngine(caps, config, std::nullopt, true, "NTFS", &live).Generate();
    ASSERT_FALSE(healthy.has_notice);
    ASSERT_FALSE(healthy.has_blocker);
    live.pacing.recent_frame_loss = 2;
    const auto result = RecommendationEngine(caps, config, std::nullopt, true, "NTFS", &live).Generate();
    const auto it = std::find_if(result.results.begin(), result.results.end(),
                                 [](const auto& r) { return r.id == "rec.output.loss"; });
    ASSERT_NE(it, result.results.end());
    EXPECT_EQ(it->measured_value, 2);
    EXPECT_EQ(it->tier, DiagnosticTier::MeasuredProblem);
    EXPECT_TRUE(result.has_notice);
    const auto json = observability::DiagnosticsResultsToJson(result, {}, true, false, false);
    EXPECT_TRUE(json.value(QStringLiteral("hasNotice")).toBool());
    EXPECT_EQ(json.value(QStringLiteral("worstSeverity")).toString(), QStringLiteral("notice"));

    const auto blocked = RecommendationEngine(caps, config, 0, true, "NTFS", &live).Generate();
    EXPECT_TRUE(blocked.has_blocker);
    EXPECT_TRUE(blocked.has_notice);
}
TEST(RecordingOutcome, MemoryPressureWithoutOutputImpactAddsNoWarning) {
    capability::CapabilitySet caps;
    capability::UserRecorderConfig config;
    exosnap::engine::RecordingDiagnosticsSnapshot live;
    live.valid = true;
    live.lifecycle = exosnap::engine::DiagnosticsLifecycle::Recording;
    RecommendationEngine engine(caps, config, std::nullopt, true, "NTFS", &live);
    const auto before = engine.Generate();
    VideoMemoryReading memory;
    memory.local = VideoMemoryBudget{200, 100, 0, 0};
    GpuTelemetryReading gpu;
    gpu.encoder_utilization_percent = 100;
    engine.SetGpuEvidence(gpu, memory);
    const auto after = engine.Generate();
    ASSERT_EQ(after.results.size(), before.results.size());
    for (size_t i = 0; i < after.results.size(); ++i) {
        EXPECT_EQ(after.results[i].id, before.results[i].id);
        EXPECT_EQ(after.results[i].severity, before.results[i].severity);
    }
}
} // namespace exosnap::diagnostics
