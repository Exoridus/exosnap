#include "EditExportText.h"

#include <gtest/gtest.h>

namespace exosnap::quick {
namespace {

TEST(EditExportText, AudioReviewUsesTheCurrentPhysicalStreamAfterProbeIdentitiesChange) {
    engine::EditMediaMetadata metadata;
    engine::TimelineStreamRef authored;
    authored.kind = engine::TimelineStreamKind::Audio;
    authored.container_index = 7;
    authored.stream_identity.bytes[0] = 4;
    engine::EditSourceStream physical;
    physical.kind = engine::TimelineStreamKind::Audio;
    physical.container_index = 7;
    physical.stream_identity.emplace().bytes[0] = 9;
    metadata.streams.push_back(physical);
    engine::ContainerAudioTrack unrelated;
    unrelated.track_id = authored.stream_identity;
    unrelated.name = "Game";
    metadata.audio_metadata.actual_tracks.push_back(unrelated);
    engine::ContainerAudioTrack microphone;
    microphone.track_id = *physical.stream_identity;
    microphone.name = "Microphone";
    microphone.role = "voice";
    metadata.audio_metadata.actual_tracks.push_back(microphone);

    const auto* label = FindEditExportAudioTrack(metadata, authored);
    ASSERT_NE(label, nullptr);
    EXPECT_EQ(label->name, "Microphone");
    EXPECT_EQ(label->role, "voice");
}

TEST(EditExportText, AudioReviewDoesNotGuessWhenThePhysicalAudioStreamIsMissing) {
    engine::EditMediaMetadata metadata;
    engine::TimelineStreamRef authored;
    authored.kind = engine::TimelineStreamKind::Audio;
    authored.container_index = 3;
    authored.stream_identity.bytes[0] = 4;
    engine::ContainerAudioTrack stale;
    stale.track_id = authored.stream_identity;
    stale.name = "Microphone";
    metadata.audio_metadata.actual_tracks.push_back(stale);
    EXPECT_EQ(FindEditExportAudioTrack(metadata, authored), nullptr);

    engine::EditSourceStream video;
    video.kind = engine::TimelineStreamKind::Video;
    video.container_index = 3;
    video.stream_identity = authored.stream_identity;
    metadata.streams.push_back(video);
    EXPECT_EQ(FindEditExportAudioTrack(metadata, authored), nullptr);
    metadata.streams.back().kind = engine::TimelineStreamKind::Audio;
    metadata.streams.back().stream_identity.reset();
    EXPECT_EQ(FindEditExportAudioTrack(metadata, authored), nullptr);
}

TEST(EditExportText, VideoFailureDoesNotRecommendChangingTheContainer) {
    const engine::EditExportIssue issue{
        engine::EditExportIssueCode::UnsupportedProfile, engine::EditExportIssueScope::Video, {}};
    const auto message = TranslateEditExportIssue(issue, false);
    EXPECT_TRUE(message.contains(QStringLiteral("video")));
    EXPECT_FALSE(message.contains(QStringLiteral("MP4")));
    EXPECT_FALSE(message.contains(QStringLiteral("MKV")));
}

TEST(EditExportText, AudioFailureIsNotDescribedAsAVideoOrContainerFailure) {
    const engine::EditExportIssue issue{
        engine::EditExportIssueCode::UnsupportedProfile, engine::EditExportIssueScope::Audio, {}};
    const auto message = TranslateEditExportIssue(issue, true);
    EXPECT_TRUE(message.contains(QStringLiteral("audio")));
    EXPECT_FALSE(message.contains(QStringLiteral("source cut")));
    EXPECT_FALSE(message.contains(QStringLiteral("MP4")));
}

TEST(EditExportText, OriginalCopyAlternativeRequiresQualifiedFacts) {
    const engine::EditExportIssue issue{
        engine::EditExportIssueCode::UnsupportedProfile, engine::EditExportIssueScope::Video, {}};
    EXPECT_TRUE(TranslateEditExportIssue(issue, true).contains(QStringLiteral("original streams")));
    EXPECT_FALSE(TranslateEditExportIssue(issue, false).contains(QStringLiteral("original streams")));
}

TEST(EditExportText, Mp4AdviceRequiresTheSpecificCapabilityIssue) {
    const engine::EditExportIssue issue{
        engine::EditExportIssueCode::Mp4AudioUnavailable, engine::EditExportIssueScope::Audio, {}};
    const auto message = TranslateEditExportIssue(issue, false);
    EXPECT_TRUE(message.contains(QStringLiteral("MP4 audio")));
    EXPECT_TRUE(message.contains(QStringLiteral("MKV")));
}

} // namespace
} // namespace exosnap::quick
