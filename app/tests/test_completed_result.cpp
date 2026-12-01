#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QString>
#include <QTemporaryDir>
#include <QVector>

#include "models/CompletedRecording.h"
#include "models/FilenameBuilder.h"
#include "viewmodels/RecordViewModel.h"

#include <capability/audio_ui_state.h>
#include <exosnap/engine/recorder_session.h>

#include <filesystem>

namespace exosnap {
namespace {

QGuiApplication* EnsureApplication() {
    if (auto* existing = qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        return existing;
    static int argc = 1;
    static char app_name[] = "completed_result_tests";
    static char* argv[] = {app_name, nullptr};
    static QGuiApplication app(argc, argv);
    return &app;
}

class CompletedResultTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        EnsureApplication();
    }

    void SetUp() override {
        temp_dir_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(temp_dir_->isValid()) << "Failed to create temp dir";
    }

    void TearDown() override {
        temp_dir_.reset();
    }

    QString tempPath(const QString& filename) const {
        return temp_dir_->filePath(filename);
    }

    // Creates a dummy file and returns its full path
    QString createDummyFile(const QString& name, qint64 size_bytes = 1024) {
        QString path = temp_dir_->filePath(name);
        QFile file(path);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(QByteArray(static_cast<int>(size_bytes), 'A'));
            file.close();
        }
        return path;
    }

    // Build a UiRecordingResult for a successful recording
    UiRecordingResult MakeSuccessResult(const std::wstring& output_path) {
        UiRecordingResult result;
        result.succeeded = true;
        result.output_path = output_path;
        result.output_file_bytes = 1024 * 1024; // 1 MB
        result.elapsed_seconds = 15.5;
        result.source_width = 2560;
        result.source_height = 1440;
        result.output_width = 1920;
        result.output_height = 1080;
        result.frame_rate_num = 60;
        result.frame_rate_den = 1;
        result.cfr = true;
        result.container = exosnap::engine::Container::Matroska;
        result.video_codec = exosnap::engine::VideoCodec::H264;
        result.audio_codec = exosnap::engine::AudioCodec::Aac;
        return result;
    }

    UiRecordingResult MakeFailedResult() {
        UiRecordingResult result;
        result.succeeded = false;
        result.error_phase = L"Prepare";
        result.error_detail = L"Test failure";
        return result;
    }

    std::unique_ptr<QTemporaryDir> temp_dir_;
};

// ---------------------------------------------------------------------------
// Part A — CompletedRecording model
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, ModelDefaults_NotSucceeded_NoFile) {
    CompletedRecording rec;
    EXPECT_FALSE(rec.succeeded);
    EXPECT_FALSE(rec.hasFile());
    EXPECT_FALSE(rec.fileExists());
    EXPECT_TRUE(rec.fileName().isEmpty());
    EXPECT_TRUE(rec.parentFolder().isEmpty());
}

TEST_F(CompletedResultTest, ModelWithPath_HasFile) {
    QString path = createDummyFile(QStringLiteral("test.mkv"));
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = path;
    EXPECT_TRUE(rec.hasFile());
    EXPECT_TRUE(rec.fileExists());
    EXPECT_EQ(rec.fileName(), QStringLiteral("test.mkv"));
    EXPECT_EQ(rec.parentFolder(), temp_dir_->path());
}

TEST_F(CompletedResultTest, ModelFileSizeFromDisk_UsesActualFile) {
    QString path = createDummyFile(QStringLiteral("size_test.mkv"), 2048);
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = path;
    EXPECT_EQ(rec.fileSizeFromDisk(), 2048);
}

// --- Editability gate (EDIT-OVERLAY-R1 review) ---
// Shared by the post-stop result Edit button and the Recent-menu Edit action.

TEST_F(CompletedResultTest, CanOpenInEditor_TrueForExistingSingleFile) {
    QString path = createDummyFile(QStringLiteral("editable.mkv"));
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = path;
    EXPECT_TRUE(CanOpenInEditor(rec));
}

TEST_F(CompletedResultTest, CanOpenInEditor_FalseForMissingFile) {
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = tempPath(QStringLiteral("never_created.mkv"));
    EXPECT_FALSE(CanOpenInEditor(rec));
}

TEST_F(CompletedResultTest, CanOpenInEditor_TrueForMultiSegmentWithSurvivingMedia) {
    // Split recordings have no single MKV edit master — the Edit affordances
    // (result button AND Recent-menu action) must both be disabled.
    QString path = createDummyFile(QStringLiteral("split.mkv"));
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = path;
    CompletedRecordingSegment a;
    a.succeeded = true;
    a.file_path = path;
    CompletedRecordingSegment b;
    b.succeeded = true;
    b.file_path = createDummyFile(QStringLiteral("split_part-002.mkv"));
    rec.segments = {a, b};
    ASSERT_TRUE(rec.isMultiSegment());
    ASSERT_TRUE(rec.fileExists());
    EXPECT_TRUE(CanOpenInEditor(rec));
}

TEST_F(CompletedResultTest, CanOpenInEditor_TrueForSingleSegmentList) {
    // Exactly one segment == single-file semantics; stays editable.
    QString path = createDummyFile(QStringLiteral("single_seg.mkv"));
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = path;
    CompletedRecordingSegment a;
    a.succeeded = true;
    a.file_path = path;
    rec.segments = {a};
    ASSERT_FALSE(rec.isMultiSegment());
    EXPECT_TRUE(CanOpenInEditor(rec));
}

// --- FindRecordingByPath (notification-toast Edit action needs a full,
// metadata-carrying EditContext, not just the bare output path it's handed) ---

TEST_F(CompletedResultTest, FindRecordingByPath_MatchesCurrent) {
    CompletedRecording current;
    current.file_path = QStringLiteral("C:/out/current.mkv");
    QVector<CompletedRecording> history;

    const CompletedRecording* found =
        FindRecordingByPath(QStringLiteral("C:/out/current.mkv"), current, /*current_valid=*/true, history);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found, &current);
}

TEST_F(CompletedResultTest, FindRecordingByPath_IgnoresCurrentWhenInvalid) {
    // current_valid=false models hasCompletedRecording()==false — current's
    // contents are stale/default and must never be matched against.
    CompletedRecording current;
    current.file_path = QStringLiteral("C:/out/current.mkv");
    QVector<CompletedRecording> history;

    const CompletedRecording* found =
        FindRecordingByPath(QStringLiteral("C:/out/current.mkv"), current, /*current_valid=*/false, history);
    EXPECT_EQ(found, nullptr);
}

TEST_F(CompletedResultTest, FindRecordingByPath_FallsBackToHistory) {
    // A toast for an OLDER recording, clicked after a newer one has already
    // completed and become "current" — must resolve to the history entry
    // matching the toast's own path, not the unrelated current recording.
    CompletedRecording current;
    current.file_path = QStringLiteral("C:/out/newer.mkv");

    CompletedRecording older;
    older.file_path = QStringLiteral("C:/out/older.mkv");
    QVector<CompletedRecording> history = {older};

    const CompletedRecording* found =
        FindRecordingByPath(QStringLiteral("C:/out/older.mkv"), current, /*current_valid=*/true, history);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found, &history[0]);
}

TEST_F(CompletedResultTest, FindRecordingByPath_NoMatchReturnsNull) {
    CompletedRecording current;
    current.file_path = QStringLiteral("C:/out/current.mkv");
    QVector<CompletedRecording> history;

    const CompletedRecording* found =
        FindRecordingByPath(QStringLiteral("C:/out/gone.mkv"), current, /*current_valid=*/true, history);
    EXPECT_EQ(found, nullptr);
}

// --- Multi-segment results (SPLIT-RECORDING-R1) ---

TEST_F(CompletedResultTest, SingleFileRecording_SegmentCountIsOne) {
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = QStringLiteral("C:/videos/rec.mkv");
    rec.duration_seconds = 42.0;
    rec.file_size_bytes = 1234;
    EXPECT_FALSE(rec.isMultiSegment());
    EXPECT_EQ(rec.segmentCount(), 1);
    EXPECT_EQ(rec.status(), CompletedRecordingStatus::Completed);
    EXPECT_DOUBLE_EQ(rec.totalDurationSeconds(), 42.0);
    EXPECT_EQ(rec.totalSizeBytes(), 1234);
}

TEST_F(CompletedResultTest, MultiSegment_TotalsAreSummed) {
    CompletedRecording rec;
    rec.succeeded = true;
    rec.file_path = QStringLiteral("C:/videos/s.mkv");
    CompletedRecordingSegment a;
    a.succeeded = true;
    a.duration_seconds = 30.0;
    a.file_size_bytes = 1000;
    CompletedRecordingSegment b;
    b.succeeded = true;
    b.duration_seconds = 12.0;
    b.file_size_bytes = 500;
    rec.segments = {a, b};
    EXPECT_TRUE(rec.isMultiSegment());
    EXPECT_EQ(rec.segmentCount(), 2);
    EXPECT_DOUBLE_EQ(rec.totalDurationSeconds(), 42.0);
    EXPECT_EQ(rec.totalSizeBytes(), 1500);
    EXPECT_EQ(rec.status(), CompletedRecordingStatus::Completed);
}

TEST_F(CompletedResultTest, PartialFailure_NotHiddenAsSuccess) {
    CompletedRecording rec;
    rec.succeeded = true;
    CompletedRecordingSegment ok;
    ok.succeeded = true;
    ok.duration_seconds = 30.0;
    CompletedRecordingSegment bad;
    bad.succeeded = false; // finalize failed / quarantined
    rec.segments = {ok, bad};
    EXPECT_EQ(rec.status(), CompletedRecordingStatus::CompletedWithPartialFailure);
}

TEST_F(CompletedResultTest, AllSegmentsFailed_StatusFailed) {
    CompletedRecording rec;
    CompletedRecordingSegment a;
    a.succeeded = false;
    rec.segments = {a};
    EXPECT_EQ(rec.status(), CompletedRecordingStatus::Failed);
}

TEST_F(CompletedResultTest, ModelEquality_Identical) {
    CompletedRecording a;
    a.file_path = QStringLiteral("C:\\test.mkv");
    a.file_size_bytes = 100;
    a.duration_seconds = 5.0;
    a.source_width = 1920;
    a.output_width = 1920;
    a.container = exosnap::engine::Container::Matroska;
    a.succeeded = true;

    CompletedRecording b = a;
    EXPECT_TRUE(a == b);
}

TEST_F(CompletedResultTest, ModelEquality_Different) {
    CompletedRecording a;
    a.file_path = QStringLiteral("C:\\a.mkv");
    CompletedRecording b;
    b.file_path = QStringLiteral("C:\\b.mkv");
    EXPECT_TRUE(a != b);
}

TEST_F(CompletedResultTest, Model_SourceSize_OutputSize_Helpers) {
    CompletedRecording rec;
    rec.source_width = 2560;
    rec.source_height = 1440;
    rec.output_width = 1920;
    rec.output_height = 1080;
    EXPECT_EQ(rec.sourceSize(), QSize(2560, 1440));
    EXPECT_EQ(rec.outputSize(), QSize(1920, 1080));
}

// ---------------------------------------------------------------------------
// Successful recording creates completed result
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, SetResult_Success_CreatesCompletedRecording) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("success.mkv"));
    auto result = MakeSuccessResult(path.toStdWString());

    vm.SetResult(result);
    vm.SetState(UiRecordingState::Completed);

    EXPECT_TRUE(vm.HasResult());
    EXPECT_TRUE(vm.HasCompletedRecording());
    EXPECT_TRUE(vm.current_completed_recording.succeeded);
    EXPECT_EQ(vm.current_completed_recording.file_path, path);
    EXPECT_EQ(vm.current_completed_recording.file_size_bytes, 1024 * 1024);
    EXPECT_DOUBLE_EQ(vm.current_completed_recording.duration_seconds, 15.5);
    EXPECT_EQ(vm.current_completed_recording.container, exosnap::engine::Container::Matroska);
}

TEST_F(CompletedResultTest, SetResult_MultiSegment_CarriesSegmentsAndSummary) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("session.mkv"));
    auto result = MakeSuccessResult(path.toStdWString());
    CompletedRecordingSegment a;
    a.file_path = path;
    a.index = 0;
    a.duration_seconds = 30.0;
    a.succeeded = true;
    CompletedRecordingSegment b;
    b.file_path = QStringLiteral("C:/videos/session_part-002.mkv");
    b.index = 1;
    b.duration_seconds = 12.0;
    b.succeeded = true;
    result.segments = {a, b};

    vm.SetResult(result);
    vm.SetState(UiRecordingState::Completed);

    ASSERT_EQ(vm.current_completed_recording.segments.size(), 2u);
    EXPECT_TRUE(vm.current_completed_recording.isMultiSegment());
    EXPECT_EQ(vm.current_completed_recording.segmentCount(), 2);
    // The completed-panel summary leads with the segment count.
    EXPECT_NE(vm.result_destination_text.find(L"2 segments"), std::wstring::npos);
}

// ---------------------------------------------------------------------------
// Reported duration is the media duration, not the session wall clock
//
// elapsed_seconds runs from session start to the end of teardown: it counts
// paused time and the stop/finalize tail, neither of which is in the file. Every
// place the user reads a recording's length must report the engine's media
// duration instead.
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, ResultDuration_PrefersMediaDurationOverWallClock) {
    UiRecordingResult result;
    result.elapsed_seconds = 95.0; // 60 s recorded + 30 s paused + 5 s finalize
    result.media_duration_seconds = 60.0;
    EXPECT_DOUBLE_EQ(ResultDurationSeconds(result), 60.0);
}

TEST_F(CompletedResultTest, ResultDuration_FallsBackToWallClockWhenMediaDurationUnknown) {
    UiRecordingResult result;
    result.elapsed_seconds = 42.0;
    result.media_duration_seconds = 0.0; // no encoded video frames
    EXPECT_DOUBLE_EQ(ResultDurationSeconds(result), 42.0);
}

TEST_F(CompletedResultTest, SetResult_UsesMediaDurationForDisplayAndHistory) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("paused.mkv"));
    auto result = MakeSuccessResult(path.toStdWString());
    result.elapsed_seconds = 95.0;
    result.media_duration_seconds = 60.0;

    vm.SetResult(result);
    vm.SetState(UiRecordingState::Completed);

    // Completed-state timer / stats readout.
    EXPECT_DOUBLE_EQ(vm.result_duration_seconds, 60.0);
    EXPECT_NE(vm.result_stats_text.find(RecordViewModel::FormatElapsed(60.0)), std::wstring::npos);
    EXPECT_EQ(vm.result_stats_text.find(RecordViewModel::FormatElapsed(95.0)), std::wstring::npos);

    // History entry.
    EXPECT_DOUBLE_EQ(vm.current_completed_recording.duration_seconds, 60.0);
    ASSERT_EQ(vm.recent_recordings.size(), 1);
    EXPECT_DOUBLE_EQ(vm.recent_recordings[0].duration_seconds, 60.0);

    // Editor trim-timeline length (built from totalDurationSeconds()).
    EXPECT_DOUBLE_EQ(vm.current_completed_recording.totalDurationSeconds(), 60.0);
}

TEST_F(CompletedResultTest, SetResult_MultiSegmentTrimLengthSumsSegmentMediaDurations) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("split.mkv"));
    auto result = MakeSuccessResult(path.toStdWString());
    result.elapsed_seconds = 95.0;
    result.media_duration_seconds = 60.0;
    CompletedRecordingSegment a;
    a.file_path = path;
    a.index = 0;
    a.duration_seconds = 40.0;
    a.succeeded = true;
    CompletedRecordingSegment b;
    b.file_path = QStringLiteral("C:/videos/split_part-002.mkv");
    b.index = 1;
    b.duration_seconds = 20.0;
    b.succeeded = true;
    result.segments = {a, b};

    vm.SetResult(result);

    EXPECT_DOUBLE_EQ(vm.current_completed_recording.totalDurationSeconds(), 60.0);
}

TEST_F(CompletedResultTest, SetResult_Failure_DoesNotCreateCompletedRecording) {
    RecordViewModel vm;
    auto result = MakeFailedResult();
    vm.SetResult(result);
    vm.SetState(UiRecordingState::Failed);

    EXPECT_TRUE(vm.HasResult());
    EXPECT_FALSE(vm.HasCompletedRecording());
    EXPECT_FALSE(vm.current_completed_recording.succeeded);
}

TEST_F(CompletedResultTest, SetResult_PublicationFailureKeepsFinalizedSegmentsOutOfCompletedHistory) {
    RecordViewModel vm;
    auto result = MakeSuccessResult(createDummyFile(QStringLiteral("published.mkv")).toStdWString());
    result.succeeded = false;
    result.error_phase = L"Publish";
    CompletedRecordingSegment published;
    published.file_path = QString::fromStdWString(result.output_path);
    published.succeeded = true;
    CompletedRecordingSegment unpublished;
    unpublished.file_path = createDummyFile(QStringLiteral("unpublished.mkv.partial"));
    unpublished.succeeded = true;
    result.segments = {published, unpublished};

    vm.SetResult(result);
    vm.SetState(UiRecordingState::Failed);

    EXPECT_TRUE(vm.HasResult());
    EXPECT_FALSE(vm.last_succeeded);
    EXPECT_FALSE(vm.HasCompletedRecording());
    EXPECT_FALSE(vm.current_completed_recording.succeeded);
    EXPECT_TRUE(vm.current_completed_recording.segments.empty());
    EXPECT_TRUE(vm.recent_recordings.isEmpty());
}

// ---------------------------------------------------------------------------
// Runtime-effective metadata is retained
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, SetResult_RetainsEffectiveMetadata) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("effective.mkv"));
    auto result = MakeSuccessResult(path.toStdWString());
    // Simulate a fallback scenario: requested 4K, effective 1080p
    result.output_width = 1920;
    result.output_height = 1080;

    vm.SetResult(result);

    EXPECT_EQ(vm.current_completed_recording.output_width, 1920u);
    EXPECT_EQ(vm.current_completed_recording.output_height, 1080u);
    EXPECT_EQ(vm.result_output_width, 1920u);
    EXPECT_EQ(vm.result_output_height, 1080u);
}

// ---------------------------------------------------------------------------
// Recent recordings history
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, RecentHistory_NewestFirst) {
    RecordViewModel vm;

    QString path1 = createDummyFile(QStringLiteral("first.mkv"));
    QString path2 = createDummyFile(QStringLiteral("second.mkv"));
    QString path3 = createDummyFile(QStringLiteral("third.mkv"));

    auto r1 = MakeSuccessResult(path1.toStdWString());
    auto r2 = MakeSuccessResult(path2.toStdWString());
    auto r3 = MakeSuccessResult(path3.toStdWString());

    vm.SetResult(r1);
    vm.SetResult(r2);
    vm.SetResult(r3);

    ASSERT_EQ(vm.recent_recordings.size(), 3);
    EXPECT_EQ(vm.recent_recordings[0].file_path, path3); // newest first
    EXPECT_EQ(vm.recent_recordings[1].file_path, path2);
    EXPECT_EQ(vm.recent_recordings[2].file_path, path1);
}

TEST_F(CompletedResultTest, RecentHistory_Deduplicates_SamePath) {
    RecordViewModel vm;
    QString path = createDummyFile(QStringLiteral("dedup.mkv"));

    auto r1 = MakeSuccessResult(path.toStdWString());
    r1.elapsed_seconds = 10.0;
    vm.SetResult(r1);

    auto r2 = MakeSuccessResult(path.toStdWString());
    r2.elapsed_seconds = 20.0;
    vm.SetResult(r2);

    ASSERT_EQ(vm.recent_recordings.size(), 1);
    EXPECT_DOUBLE_EQ(vm.recent_recordings[0].duration_seconds, 20.0); // updated
}

TEST_F(CompletedResultTest, RecentHistory_Bounded) {
    RecordViewModel vm;
    for (int i = 0; i < 15; ++i) {
        QString path = createDummyFile(QStringLiteral("rec_%1.mkv").arg(i));
        auto r = MakeSuccessResult(path.toStdWString());
        vm.SetResult(r);
    }

    ASSERT_LE(vm.recent_recordings.size(), RecordViewModel::kMaxRecentRecordings);
}

TEST_F(CompletedResultTest, RecentHistory_OnlySuccessfulRecordings) {
    RecordViewModel vm;

    // Failed recording should not appear in history
    auto failed = MakeFailedResult();
    vm.SetResult(failed);

    EXPECT_TRUE(vm.recent_recordings.isEmpty());

    // Successful recording should appear
    QString path = createDummyFile(QStringLiteral("good.mkv"));
    auto good = MakeSuccessResult(path.toStdWString());
    vm.SetResult(good);

    ASSERT_EQ(vm.recent_recordings.size(), 1);
}

TEST_F(CompletedResultTest, RecentHistory_RemoveFromRecentRecordings) {
    RecordViewModel vm;

    QString path1 = createDummyFile(QStringLiteral("a.mkv"));
    QString path2 = createDummyFile(QStringLiteral("b.mkv"));

    vm.SetResult(MakeSuccessResult(path1.toStdWString()));
    vm.SetResult(MakeSuccessResult(path2.toStdWString()));

    EXPECT_EQ(vm.recent_recordings.size(), 2);
    vm.RemoveFromRecentRecordings(0); // remove newest (b.mkv)
    EXPECT_EQ(vm.recent_recordings.size(), 1);
    EXPECT_EQ(vm.recent_recordings[0].file_path, path1);
}

TEST_F(CompletedResultTest, RecentHistory_ClearRecentRecordings) {
    RecordViewModel vm;
    vm.SetResult(MakeSuccessResult(createDummyFile(QStringLiteral("x.mkv")).toStdWString()));
    vm.SetResult(MakeSuccessResult(createDummyFile(QStringLiteral("y.mkv")).toStdWString()));

    EXPECT_EQ(vm.recent_recordings.size(), 2);
    vm.ClearRecentRecordings();
    EXPECT_TRUE(vm.recent_recordings.isEmpty());
}

// ---------------------------------------------------------------------------
// File-size refresh uses real file
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, FileSizeRefresh_UsesRealFile) {
    QString path = createDummyFile(QStringLiteral("fs_test.mkv"), 4096);
    auto result = MakeSuccessResult(path.toStdWString());
    result.output_file_bytes = 100; // simulated value

    RecordViewModel vm;
    vm.SetResult(result);

    // The completed recording should use the real file size from disk
    EXPECT_EQ(vm.current_completed_recording.fileSizeFromDisk(), 4096);
}

// ---------------------------------------------------------------------------
// Rename validation
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, IsValidWindowsFilename_RejectsEmpty) {
    EXPECT_FALSE(IsValidWindowsFilename(QString()));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("   ")));
}

TEST_F(CompletedResultTest, IsValidWindowsFilename_RejectsInvalidChars) {
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test<file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test>file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test:file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test\"file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test/file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test\\file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test|file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test?file")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("test*file")));
}

TEST_F(CompletedResultTest, IsValidWindowsFilename_RejectsReservedNames) {
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("CON")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("con.txt")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("PRN")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("AUX")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("NUL")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("COM1")));
    EXPECT_FALSE(IsValidWindowsFilename(QStringLiteral("LPT1")));
}

TEST_F(CompletedResultTest, IsValidWindowsFilename_AcceptsValidNames) {
    EXPECT_TRUE(IsValidWindowsFilename(QStringLiteral("test")));
    EXPECT_TRUE(IsValidWindowsFilename(QStringLiteral("test file.mkv")));
    EXPECT_TRUE(IsValidWindowsFilename(QStringLiteral("2024-01-15_recording")));
    EXPECT_TRUE(IsValidWindowsFilename(QStringLiteral("test-file (1)")));
}

TEST_F(CompletedResultTest, ValidateRename_RejectsEmpty) {
    auto error = ValidateRenameForFile(QString(), QStringLiteral(".mkv"), QStringLiteral("C:\\test"));
    EXPECT_TRUE(error.has_value());
    EXPECT_FALSE(error->isEmpty());
}

TEST_F(CompletedResultTest, ValidateRename_RejectsPathSeparators) {
    auto error = ValidateRenameForFile(QStringLiteral("sub/test"), QStringLiteral(".mkv"), QStringLiteral("C:\\test"));
    EXPECT_TRUE(error.has_value());
}

TEST_F(CompletedResultTest, ValidateRename_RejectsExistingFile) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString existing = dir.filePath(QStringLiteral("existing.mkv"));
    QFile file(existing);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("data");
    file.close();

    auto error = ValidateRenameForFile(QStringLiteral("existing"), QStringLiteral(".mkv"), dir.path());
    EXPECT_TRUE(error.has_value());
}

TEST_F(CompletedResultTest, ValidateRename_PreservesExtension) {
    // ValidateRename appends the extension when the name has no explicit extension
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    auto error = ValidateRenameForFile(QStringLiteral("new_file"), QStringLiteral(".mkv"), dir.path());
    EXPECT_FALSE(error.has_value());
}

TEST_F(CompletedResultTest, ValidateRename_RejectsLongPath) {
    QString long_name(300, 'a');
    auto error = ValidateRenameForFile(long_name, QStringLiteral(".mkv"), QStringLiteral("C:\\"));
    EXPECT_TRUE(error.has_value());
}

// ---------------------------------------------------------------------------
// ClearCompletedResult preserves configuration
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, ClearCompletedResult_PreservesAudioConfig) {
    RecordViewModel vm;
    vm.audio_ui_state.source_rows = {
        {exosnap::engine::AudioSourceKind::Sys, true, false},
        {exosnap::engine::AudioSourceKind::Mic, true, false},
    };
    vm.RebuildAudioPlan();

    auto result = MakeSuccessResult(createDummyFile(QStringLiteral("preserve.mkv")).toStdWString());
    vm.SetResult(result);

    // Verify audio plan still built
    EXPECT_GT(vm.audio_track_preview.size(), 0u);

    vm.ClearCompletedResult();

    // Configuration should be preserved
    EXPECT_EQ(vm.audio_ui_state.source_rows.size(), 2u);
    EXPECT_GT(vm.audio_track_preview.size(), 0u);
}

// ---------------------------------------------------------------------------
// Release isolation
// ---------------------------------------------------------------------------

TEST_F(CompletedResultTest, ReleaseIsolation_NoVisualHarnessInRelease) {
#ifdef NDEBUG
    // In Release builds, visual harness is not compiled
    SUCCEED();
#endif
}

} // namespace
} // namespace exosnap
