#include "models/EditClipboard.h"
#include "models/EditWorkspace.h"
#include <gtest/gtest.h>

using namespace exosnap::edit;

namespace {
constexpr Time Second = 1'000'000;

Id AddSource(Workspace& workspace, const wchar_t* path) {
    Asset asset;
    asset.path = path;
    asset.duration = Second;
    asset.fps_num = 30;
    asset.fps_den = 1;
    asset.width = 1920;
    asset.height = 1080;
    return workspace.addAsset(std::move(asset));
}

void PrepareOffsetLinkedWorkspace(Workspace& workspace, Time group_start, Id& video, Id& audio, Id& selected) {
    ASSERT_TRUE(workspace.insert(AddSource(workspace, L"offset.mkv"), group_start));
    video = workspace.clips().front().id;
    audio = workspace.clips().back().id;
    Move separate{{audio}, 2 * Second};
    separate.expand_linked = false;
    ASSERT_EQ(workspace.apply(separate, workspace.revision()).status, CommandStatus::Applied);
    ASSERT_EQ(workspace.apply(Relink{{video, audio}}, workspace.revision()).status, CommandStatus::Applied);
    const auto selected_audio = workspace.addTrack(TrackType::Audio);
    const auto selected_asset = AddSource(workspace, L"selected.mkv");
    ASSERT_EQ(workspace.apply(AddAssetGroup{selected_asset, Second, 0, {selected_audio}}, workspace.revision()).status,
              CommandStatus::Applied);
    selected = workspace.selection();
}

void ExpectUnchanged(const Workspace& workspace, const EditSnapshot& before, size_t history) {
    const auto after = workspace.snapshot();
    EXPECT_EQ(after->revision, before.revision);
    EXPECT_EQ(after->tracks, before.tracks);
    EXPECT_EQ(after->clips, before.clips);
    EXPECT_EQ(after->junctions, before.junctions);
    EXPECT_EQ(after->spacers, before.spacers);
    EXPECT_EQ(after->result_range, before.result_range);
    EXPECT_EQ(after->timeline_end, before.timeline_end);
    EXPECT_EQ(after->id_high_watermark, before.id_high_watermark);
    EXPECT_EQ(workspace.historyBytes(), history);
}

enum class RippleGesture { Move, TrimLeft, TrimRight, Remove };

class EditLinkedRipple : public ::testing::TestWithParam<RippleGesture> {
  protected:
    EditCommand command(Id selected) const {
        if (GetParam() == RippleGesture::TrimLeft)
            return Trim{selected, TrimEdge::Left, Second / 2, TrimMode::Ripple};
        if (GetParam() == RippleGesture::TrimRight)
            return Trim{selected, TrimEdge::Right, -Second / 2, TrimMode::Ripple};
        if (GetParam() == RippleGesture::Remove)
            return RippleRemoveClips{{selected}};
        Move move{{selected}, Second};
        move.ripple = true;
        return move;
    }

    Time expectedShift() const {
        switch (GetParam()) {
        case RippleGesture::Move:
            return Second;
        case RippleGesture::Remove:
            return -Second;
        default:
            return -Second / 2;
        }
    }
};
TEST_P(EditLinkedRipple, RefusesToShiftOnlyPartOfAnUnselectedLinkedGroup) {
    Workspace workspace;
    Id video = 0, audio = 0, selected = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareOffsetLinkedWorkspace(workspace, 0, video, audio, selected));
    ASSERT_EQ(workspace.clip(audio)->start - workspace.clip(video)->start, 2 * Second);
    const auto selected_audio = workspace.tracks().back().id;
    ASSERT_EQ(workspace.apply(SetGain{GainTarget::Track, selected_audio, -6.0}, workspace.revision()).status,
              CommandStatus::Applied);
    ASSERT_TRUE(workspace.undo());
    ASSERT_TRUE(workspace.canRedo());
    const auto before = workspace.snapshot();
    const auto history = workspace.historyBytes();

    const auto preview = PreviewEdit(*before, command(selected));
    EXPECT_FALSE(preview.valid);
    const auto result = workspace.apply(command(selected), before->revision);
    ASSERT_EQ(result.status, CommandStatus::Rejected);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(result.error->code, EditErrorCode::LinkedScopeRequired);
    ASSERT_TRUE(preview.error);
    EXPECT_EQ(preview.error->code, result.error->code);
    ExpectUnchanged(workspace, *before, history);
    EXPECT_TRUE(workspace.canRedo());
    ASSERT_TRUE(workspace.redo());
    EXPECT_EQ(workspace.tracks().back().gain_db, -6.0);
}

TEST_P(EditLinkedRipple, MovesACompleteLinkedSuffixWithAtomicLocksAndOneUndo) {
    Workspace workspace;
    Id video = 0, audio = 0, selected = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareOffsetLinkedWorkspace(workspace, 5 * Second, video, audio, selected));
    const auto before = workspace.snapshot();
    const auto history = workspace.historyBytes();
    ASSERT_TRUE(workspace.setTrackLocked(workspace.clip(audio)->track, true));
    EXPECT_FALSE(PreviewEdit(*workspace.snapshot(), command(selected)).valid);
    const auto locked = workspace.apply(command(selected), before->revision);
    ASSERT_EQ(locked.status, CommandStatus::Rejected);
    ASSERT_TRUE(locked.error);
    EXPECT_EQ(locked.error->code, EditErrorCode::TrackLocked);
    ExpectUnchanged(workspace, *before, history);
    ASSERT_TRUE(workspace.setTrackLocked(workspace.clip(audio)->track, false));

    const auto preview = PreviewEdit(*workspace.snapshot(), command(selected));
    ASSERT_TRUE(preview.valid);
    ASSERT_EQ(workspace.apply(command(selected), before->revision).status, CommandStatus::Applied);
    const auto shift = expectedShift();
    EXPECT_EQ(workspace.clip(video)->start, 5 * Second + shift);
    EXPECT_EQ(workspace.clip(audio)->start, 7 * Second + shift);
    EXPECT_EQ(workspace.clips(), preview.clips);
    const auto after = workspace.clips();
    ASSERT_TRUE(workspace.undo());
    EXPECT_EQ(workspace.clips(), before->clips);
    ASSERT_TRUE(workspace.redo());
    EXPECT_EQ(workspace.clips(), after);
}

TEST_P(EditLinkedRipple, ExplicitlyUnlinkedSuffixMembersCanMoveIndependently) {
    Workspace workspace;
    Id video = 0, audio = 0, selected = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareOffsetLinkedWorkspace(workspace, 0, video, audio, selected));
    ASSERT_EQ(workspace.apply(Unlink{{audio}}, workspace.revision()).status, CommandStatus::Applied);
    const auto before = workspace.clips();
    ASSERT_TRUE(PreviewEdit(*workspace.snapshot(), command(selected)).valid);
    ASSERT_EQ(workspace.apply(command(selected), workspace.revision()).status, CommandStatus::Applied);
    const auto shift = expectedShift();
    EXPECT_EQ(workspace.clip(video)->start, 0);
    EXPECT_EQ(workspace.clip(audio)->start, 2 * Second + shift);
    EXPECT_EQ(workspace.clip(audio)->group, 0U);
    ASSERT_TRUE(workspace.undo());
    EXPECT_EQ(workspace.clips(), before);
}

INSTANTIATE_TEST_SUITE_P(EveryGesture, EditLinkedRipple,
                         ::testing::Values(RippleGesture::Move, RippleGesture::TrimLeft, RippleGesture::TrimRight,
                                           RippleGesture::Remove),
                         [](const auto& test) {
                             switch (test.param) {
                             case RippleGesture::Move:
                                 return "Move";
                             case RippleGesture::TrimLeft:
                                 return "TrimLeft";
                             case RippleGesture::TrimRight:
                                 return "TrimRight";
                             case RippleGesture::Remove:
                                 return "Remove";
                             }
                             return "Unknown";
                         });

TEST(EditLinkedRippleVertical, ChangingTracksDoesNotMoveAnOffsetLinkedSuffix) {
    Workspace workspace;
    Id video = 0, audio = 0, selected = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareOffsetLinkedWorkspace(workspace, 0, video, audio, selected));
    const auto destination = workspace.addTrack(TrackType::Video);
    const auto before = workspace.clips();
    Move move{{selected}, 0, {{selected, destination}}};
    move.ripple = true;
    ASSERT_TRUE(PreviewEdit(*workspace.snapshot(), move).valid);
    ASSERT_EQ(workspace.apply(move, workspace.revision()).status, CommandStatus::Applied);
    EXPECT_EQ(workspace.clip(selected)->track, destination);
    EXPECT_EQ(workspace.clip(video)->start, 0);
    EXPECT_EQ(workspace.clip(audio)->start, 2 * Second);
    ASSERT_TRUE(workspace.undo());
    EXPECT_EQ(workspace.clips(), before);
}

TEST(EditLinkedRippleInsertion, InsertPasteStillRefusesAPartialLinkedSuffix) {
    Workspace workspace;
    Id video = 0, audio = 0, selected = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareOffsetLinkedWorkspace(workspace, 0, video, audio, selected));
    const auto copied = CopyClips(*workspace.snapshot(), {selected});
    ASSERT_TRUE(copied);
    const auto before = workspace.snapshot();
    const auto history = workspace.historyBytes();
    const PasteClips paste{copied, Second, workspace.clip(selected)->track, true};
    EXPECT_FALSE(PreviewEdit(*before, paste).valid);
    const auto result = workspace.apply(paste, before->revision);
    ASSERT_EQ(result.status, CommandStatus::Rejected);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(result.error->code, EditErrorCode::LinkedScopeRequired);
    ExpectUnchanged(workspace, *before, history);
}
} // namespace
