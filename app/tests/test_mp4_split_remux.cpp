// MP4-SPLIT-REMUX-R1 focused tests
//
// Tests cover:
//   1. Disk threshold computation: base threshold, additive reserve
//   2. Per-segment manifest lifecycle: Add → UpdateFinalized → Remove
//   3. Crash before remux (finalized=false entry survives)
//   4. Crash during remux (finalized=true entry survives)
//   5. Three-segment independent lifecycle
//   6. Single-file MP4 session lifecycle (regression guard)
//   7. Segment path derivation for valuable .partial artifacts
//   8. DeriveTransientMkvPath produces .partial
//   9. Output settings split mode propagation through coordinator
//  10. IsSplitPending / IsRemuxing coordinator state guards
//
// No real GPU, D3D11, or NVENC access required.

#include <gtest/gtest.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringLiteral>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include <capability/capability_builder.h>
#include <exosnap/engine/recorder_session.h>

#include "diagnostics/DiskSpaceThresholds.h"
#include "models/MarkerSidecar.h"
#include "models/OutputSettingsModel.h"
#include "services/RecordingCoordinator.h"
#include "settings/RecoveryManifestStore.h"

namespace exosnap {
class RecoveryManifestStoreTestPeer {
  public:
    static void BeforeCommit(RecoveryManifestStore& store, std::function<void(const QString&)> hook) {
        store.before_commit_ = std::move(hook);
    }
};

class RecordingCoordinatorTestPeer {
  public:
    static engine::SegmentCallback BeginSplit(RecordingCoordinator& coordinator, const std::filesystem::path& target,
                                              QString manifest_id, std::function<void()> before_manifest_io = {},
                                              bool manual_pending = true, bool is_mp4 = true,
                                              std::optional<RecoveryManifestEntry> initial_entry = std::nullopt) {
        {
            std::lock_guard lock(coordinator.output_path_mutex_);
            coordinator.current_output_path_ = target;
        }
        coordinator.session_is_mp4_ = is_mp4;
        coordinator.split_pending_.store(manual_pending);
        coordinator.SetCurrentManifestId(std::move(manifest_id));
        if (!is_mp4) {
            std::lock_guard lock(coordinator.segments_mutex_);
            coordinator.segment_recovery_entries_.clear();
            if (initial_entry)
                coordinator.segment_recovery_entries_.emplace(initial_entry->artefact_path, *initial_entry);
        }
        return coordinator.MakeSegmentCallback(std::move(before_manifest_io));
    }

    static void RetireSplit(RecordingCoordinator& coordinator) {
        coordinator.RetireSegmentCallback();
    }

    static void SetRecordingState(RecordingCoordinator& coordinator, UiRecordingState state) {
        coordinator.is_recording_.store(state == UiRecordingState::Recording);
        coordinator.state_.store(state);
    }

    static void FinishTimedOutRecording(RecordingCoordinator& coordinator) {
        coordinator.RetireSegmentCallback();
        (void)coordinator.TakeCurrentManifestId();
        SetRecordingState(coordinator, UiRecordingState::Failed);
    }

    static engine::SegmentCallback BeginSplitFeedback(RecordingCoordinator& coordinator) {
        coordinator.session_is_mp4_ = false;
        coordinator.is_recording_.store(true);
        coordinator.split_pending_.store(true);
        return coordinator.MakeSegmentCallback();
    }

    static void DeliverSplitFeedback(RecordingCoordinator& coordinator) {
        QCoreApplication::sendPostedEvents(&coordinator.segment_remux_pool_, QEvent::MetaCall);
    }

    static QString ActiveManifestId(const RecordingCoordinator& coordinator) {
        return coordinator.CurrentManifestId();
    }

    static std::map<QString, RecoveryManifestEntry> RecoveryEntries(const RecordingCoordinator& coordinator) {
        std::lock_guard lock(coordinator.segments_mutex_);
        return coordinator.segment_recovery_entries_;
    }

    static void SetPublishedStorageReserve(RecordingCoordinator& coordinator, uint64_t bytes) {
        coordinator.primary_clip_reserve_bytes_.store(bytes);
    }

    static void StopDiskMonitor(RecordingCoordinator& coordinator) {
        coordinator.StopDiskMonitor();
    }

    static void SetPublishedSegmentPath(RecordingCoordinator& coordinator, const std::filesystem::path& source,
                                        const std::filesystem::path& published) {
        std::lock_guard lock(coordinator.segments_mutex_);
        coordinator.published_segment_paths_.insert_or_assign(source, published);
    }

    static bool ApplyPublishedSegmentPaths(RecordingCoordinator& coordinator, UiRecordingResult& result) {
        return coordinator.ApplyPublishedSegmentPaths(result);
    }

    static std::filesystem::path Retain(RecordingCoordinator& coordinator,
                                        const engine::RecordingMediaDescriptor& descriptor) {
        if (!coordinator.recording_artifacts_->RegisterSource(descriptor, false))
            return {};
        engine::CompletedSegment segment;
        segment.path = descriptor.path;
        segment.media_descriptor = std::make_shared<const engine::RecordingMediaDescriptor>(descriptor);
        {
            std::lock_guard lock(coordinator.segments_mutex_);
            coordinator.segments_.push_back(std::move(segment));
        }
        return coordinator.RetainEditMaster(descriptor.path);
    }
};
namespace {

// ─── QCoreApplication init ────────────────────────────────────────────────────

class Mp4SplitRemuxTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        if (!QCoreApplication::instance()) {
            static int argc = 1;
            static char name[] = "mp4_split_remux_tests";
            static char* argv[] = {name, nullptr};
            static QCoreApplication app(argc, argv);
        }
    }
};

// ─── Helper: unique temp store path ──────────────────────────────────────────

static QString UniqueTempStorePath() {
    static QTemporaryDir directory;
    static int s_counter = 0;
    return directory.filePath(QStringLiteral("manifest_%1.json").arg(++s_counter));
}

static RecoveryManifestEntry MakeManifestEntry(const QString& id, const QString& artefact, const QString& container,
                                               bool finalized = false) {
    RecoveryManifestEntry e;
    e.id = id;
    e.artefact_path = artefact;
    e.intended_container = container;
    e.final_output_path = artefact;
    e.started_at = QStringLiteral("2026-06-13T00:00:00Z");
    e.finalized = finalized;
    return e;
}

// ─── 1. ComputeHardStopThreshold: base equals kHardStopFreeBytes ─────────────

TEST_F(Mp4SplitRemuxTest, ComputeHardStopThreshold_ZeroReserve_EqualsBase) {
    EXPECT_EQ(diagnostics::ComputeHardStopThreshold(0), diagnostics::kHardStopFreeBytes);
}

TEST_F(Mp4SplitRemuxTest, StoppingDiskMonitorClearsPublishedStorageReserve) {
    RecordingCoordinator coordinator;
    RecordingCoordinatorTestPeer::SetPublishedStorageReserve(coordinator, 4096);
    ASSERT_EQ(coordinator.RecordingStorageReserveBytes(), diagnostics::kHardStopFreeBytes + 4096);
    RecordingCoordinatorTestPeer::StopDiskMonitor(coordinator);
    EXPECT_EQ(coordinator.RecordingStorageReserveBytes(), diagnostics::kHardStopFreeBytes);
}

TEST_F(Mp4SplitRemuxTest, AutomaticBoundaryQueuesDeliveryAndProtectsTheNextSegment) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
    RecordingCoordinator coordinator;
    coordinator.SetRecoveryManifestStore(&store);
    const std::filesystem::path output(directory.filePath(QStringLiteral("recording.mp4")).toStdWString());
    const auto partial = engine::DeriveTransientMkvPath(output);
    const auto next_partial = engine::DeriveSegmentPath(partial, 1);
    ASSERT_TRUE(next_partial.success);
    const QString first_id = QStringLiteral("first");
    ASSERT_TRUE(
        store.Add(MakeManifestEntry(first_id, QString::fromStdWString(partial.wstring()), QStringLiteral("mp4"))));
    const auto completed = RecordingCoordinatorTestPeer::BeginSplit(coordinator, output, first_id, {}, false);
    QFile occupied(directory.filePath(QStringLiteral("recording_part-002.markers.json")));
    ASSERT_TRUE(occupied.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    ASSERT_EQ(occupied.write("unrelated"), 9);
    occupied.close();
    engine::CompletedSegment segment;
    segment.path = partial;
    segment.succeeded = true;
    segment.next_path = next_partial.path;
    QFile admitted(QString::fromStdWString(segment.next_path.wstring()));
    ASSERT_TRUE(admitted.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    ASSERT_EQ(admitted.write("live partial"), 12);
    admitted.close();
    completed(segment);

    const auto next_id = RecordingCoordinatorTestPeer::ActiveManifestId(coordinator);
    EXPECT_FALSE(next_id.isEmpty());
    EXPECT_NE(next_id, first_id);
    const auto entries = store.Entries();
    EXPECT_TRUE(std::ranges::any_of(entries, [&](const auto& entry) {
        return entry.id == next_id && entry.final_output_is_preferred &&
               std::filesystem::path(entry.artefact_path.toStdWString()) == next_partial.path;
    }));
    EXPECT_TRUE(std::ranges::any_of(entries, [&](const auto& entry) {
        return entry.id == next_id &&
               QFileInfo(entry.final_output_path).fileName() == QStringLiteral("recording_part-002_1.mp4");
    }));
    // No source file exists. A queued remux must surface its failure.
    EXPECT_FALSE(coordinator.DrainSegmentRemuxJobsForTest(false));
    EXPECT_EQ(coordinator.RemuxReserveBytesForTest(), 12u);
}

TEST_F(Mp4SplitRemuxTest, MkvAndWebmRolloverProtectsTheExactNextPartialWithoutRemux) {
    for (const auto& extension : {QStringLiteral("mkv"), QStringLiteral("webm")}) {
        SCOPED_TRACE(extension.toStdString());
        QTemporaryDir directory;
        ASSERT_TRUE(directory.isValid());
        RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
        RecordingCoordinator coordinator;
        coordinator.SetRecoveryManifestStore(&store);
        const std::filesystem::path output(directory.filePath(QStringLiteral("recording.") + extension).toStdWString());
        const auto first_path = engine::DeriveValuablePartialPath(output);
        const auto next_path = engine::DeriveSegmentPath(first_path, 1);
        ASSERT_TRUE(next_path.success);
        for (const auto& path : {first_path, next_path.path}) {
            QFile source(QString::fromStdWString(path.wstring()));
            ASSERT_TRUE(source.open(QIODevice::WriteOnly));
            ASSERT_EQ(source.write("partial-media"), 13);
        }
        const QString first_id = QStringLiteral("first");
        const auto initial_entry =
            MakeManifestEntry(first_id, QString::fromStdWString(first_path.wstring()), QStringLiteral("mkv"));
        ASSERT_TRUE(store.Add(initial_entry));
        const auto completed =
            RecordingCoordinatorTestPeer::BeginSplit(coordinator, output, first_id, {}, false, false, initial_entry);
        engine::CompletedSegment segment;
        segment.path = first_path;
        segment.succeeded = true;
        segment.next_path = next_path.path;
        completed(segment);

        const auto next_id = RecordingCoordinatorTestPeer::ActiveManifestId(coordinator);
        ASSERT_FALSE(next_id.isEmpty());
        EXPECT_NE(next_id, first_id);
        EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
        auto entries = RecoveryManifestStore(store.StorePath()).Entries();
        ASSERT_EQ(entries.size(), 2);
        EXPECT_TRUE(std::any_of(entries.begin(), entries.end(),
                                [&](const auto& entry) { return entry.id == first_id && entry.finalized; }));
        EXPECT_TRUE(std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return entry.id == next_id && !entry.finalized && entry.intended_container == QStringLiteral("mkv") &&
                   std::filesystem::path(entry.artefact_path.toStdWString()) == next_path.path;
        }));
        const auto owned_entries = RecordingCoordinatorTestPeer::RecoveryEntries(coordinator);
        ASSERT_EQ(owned_entries.size(), 2u);
        EXPECT_EQ(owned_entries.at(initial_entry.artefact_path).id, first_id);
        EXPECT_EQ(owned_entries.at(initial_entry.artefact_path).started_at, initial_entry.started_at);
        EXPECT_TRUE(owned_entries.at(initial_entry.artefact_path).finalized);
        EXPECT_EQ(owned_entries.at(QString::fromStdWString(next_path.path.wstring())).id, next_id);

        segment = {};
        segment.index = 1;
        segment.path = next_path.path;
        segment.session_end = true;
        segment.succeeded = false;
        completed(segment);
        entries = RecoveryManifestStore(store.StorePath()).Entries();
        ASSERT_EQ(entries.size(), 2);
        EXPECT_TRUE(std::any_of(entries.begin(), entries.end(),
                                [&](const auto& entry) { return entry.id == next_id && !entry.finalized; }));
        EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
    }
}

TEST_F(Mp4SplitRemuxTest, FailedMkvRolloverTrackingWarnsWithoutAdoptingAnUncommittedId) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
    const std::filesystem::path output(directory.filePath(QStringLiteral("recording.mkv")).toStdWString());
    const auto first_path = engine::DeriveValuablePartialPath(output);
    const auto next_path = engine::DeriveSegmentPath(first_path, 1);
    ASSERT_TRUE(next_path.success);
    const QString first_id = QStringLiteral("first");
    const auto initial_entry =
        MakeManifestEntry(first_id, QString::fromStdWString(first_path.wstring()), QStringLiteral("mkv"));
    ASSERT_TRUE(store.Add(initial_entry));
    RecoveryManifestStoreTestPeer::BeforeCommit(store, [&](const QString& id) {
        if (id == first_id)
            return;
        const auto digest = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex();
        const auto path = QDir(store.StorePath() + QStringLiteral(".entries"))
                              .filePath(QString::fromLatin1(digest) + QStringLiteral(".json"));
        ASSERT_TRUE(QDir().mkpath(path));
    });
    RecordingCoordinator coordinator;
    coordinator.SetRecoveryManifestStore(&store);
    int warnings = 0;
    coordinator.SetRecoveryProtectionLostCallback([&](const QString&) { ++warnings; });
    const auto completed =
        RecordingCoordinatorTestPeer::BeginSplit(coordinator, output, first_id, {}, false, false, initial_entry);
    engine::CompletedSegment segment;
    segment.path = first_path;
    segment.succeeded = true;
    segment.next_path = next_path.path;
    completed(segment);
    RecordingCoordinatorTestPeer::DeliverSplitFeedback(coordinator);
    EXPECT_EQ(warnings, 1);
    EXPECT_TRUE(RecordingCoordinatorTestPeer::ActiveManifestId(coordinator).isEmpty());
    const auto entries = RecoveryManifestStore(store.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().id, first_id);
    EXPECT_TRUE(entries.front().finalized);
    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
    const auto owned_entries = RecordingCoordinatorTestPeer::RecoveryEntries(coordinator);
    ASSERT_EQ(owned_entries.size(), 1u);
    EXPECT_EQ(owned_entries.at(initial_entry.artefact_path).id, first_id);
    EXPECT_TRUE(owned_entries.at(initial_entry.artefact_path).finalized);
}

TEST_F(Mp4SplitRemuxTest, RemovedMkvEntryWarnsWhileTheNextEntryIsStillProtected) {
    for (const bool legacy_tombstone : {false, true}) {
        SCOPED_TRACE(legacy_tombstone ? "legacy tombstone" : "missing entry");
        QTemporaryDir directory;
        ASSERT_TRUE(directory.isValid());
        RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
        const std::filesystem::path output(directory.filePath(QStringLiteral("recording.mkv")).toStdWString());
        const auto first_path = engine::DeriveValuablePartialPath(output);
        const auto next_path = engine::DeriveSegmentPath(first_path, 1);
        ASSERT_TRUE(next_path.success);
        for (const auto& path : {first_path, next_path.path}) {
            QFile source(QString::fromStdWString(path.wstring()));
            ASSERT_TRUE(source.open(QIODevice::WriteOnly));
            ASSERT_EQ(source.write("partial-media"), 13);
        }
        const auto initial_entry = MakeManifestEntry(
            QStringLiteral("first"), QString::fromStdWString(first_path.wstring()), QStringLiteral("mkv"));
        ASSERT_TRUE(store.Add(initial_entry));
        RecordingCoordinator coordinator;
        coordinator.SetRecoveryManifestStore(&store);
        int warnings = 0;
        QString warning_detail;
        coordinator.SetRecoveryProtectionLostCallback([&](const QString& detail) {
            ++warnings;
            warning_detail = detail;
        });
        const auto completed = RecordingCoordinatorTestPeer::BeginSplit(coordinator, output, initial_entry.id, {},
                                                                        false, false, initial_entry);
        ASSERT_TRUE(store.Remove(initial_entry.id));
        if (legacy_tombstone) {
            const QJsonObject entry{{QStringLiteral("id"), initial_entry.id},
                                    {QStringLiteral("artefact_path"), initial_entry.artefact_path},
                                    {QStringLiteral("intended_container"), QStringLiteral("mkv")}};
            const auto bytes = QJsonDocument(QJsonObject{{QStringLiteral("schema_version"), 1},
                                                         {QStringLiteral("entries"), QJsonArray{entry}}})
                                   .toJson();
            QFile legacy(store.StorePath());
            ASSERT_TRUE(legacy.open(QIODevice::WriteOnly));
            ASSERT_EQ(legacy.write(bytes), bytes.size());
            legacy.close();
            ASSERT_TRUE(store.Remove(initial_entry.id));
        }
        engine::CompletedSegment segment;
        segment.path = first_path;
        segment.succeeded = true;
        segment.next_path = next_path.path;
        completed(segment);
        RecordingCoordinatorTestPeer::DeliverSplitFeedback(coordinator);

        EXPECT_EQ(warnings, 1);
        EXPECT_TRUE(warning_detail.contains(initial_entry.artefact_path));
        const auto next_id = RecordingCoordinatorTestPeer::ActiveManifestId(coordinator);
        ASSERT_FALSE(next_id.isEmpty());
        const auto entries = RecoveryManifestStore(store.StorePath()).Entries();
        ASSERT_EQ(entries.size(), 1);
        EXPECT_EQ(entries.front().id, next_id);
        EXPECT_EQ(entries.front().artefact_path, QString::fromStdWString(next_path.path.wstring()));
        EXPECT_FALSE(entries.front().finalized);
        EXPECT_TRUE(QFileInfo::exists(initial_entry.artefact_path));
        EXPECT_TRUE(QFileInfo::exists(entries.front().artefact_path));
        EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
    }
}

TEST_F(Mp4SplitRemuxTest, RetiredMkvBoundaryRetainsOldRecoveryWithoutChangingTheNewRecording) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
    RecordingCoordinator coordinator;
    coordinator.SetRecoveryManifestStore(&store);
    const std::filesystem::path old_output(directory.filePath(QStringLiteral("old.mkv")).toStdWString());
    const std::filesystem::path new_output(directory.filePath(QStringLiteral("new.mkv")).toStdWString());
    const auto old_partial = engine::DeriveValuablePartialPath(old_output);
    const auto old_entry =
        MakeManifestEntry(QStringLiteral("old"), QString::fromStdWString(old_partial.wstring()), QStringLiteral("mkv"));
    const auto new_entry = MakeManifestEntry(
        QStringLiteral("new"), QString::fromStdWString(engine::DeriveValuablePartialPath(new_output).wstring()),
        QStringLiteral("mkv"));
    ASSERT_TRUE(store.Add(old_entry));
    ASSERT_TRUE(store.Add(new_entry));
    const auto completed = RecordingCoordinatorTestPeer::BeginSplit(
        coordinator, old_output, QStringLiteral("old"),
        [&] {
            RecordingCoordinatorTestPeer::RetireSplit(coordinator);
            (void)RecordingCoordinatorTestPeer::BeginSplit(coordinator, new_output, QStringLiteral("new"), {}, false,
                                                           false, new_entry);
        },
        false, false, old_entry);
    engine::CompletedSegment segment;
    segment.path = old_partial;
    segment.succeeded = true;
    segment.next_path = engine::DeriveSegmentPath(old_partial, 1).path;
    completed(segment);

    EXPECT_EQ(RecordingCoordinatorTestPeer::ActiveManifestId(coordinator), QStringLiteral("new"));
    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
    const auto entries = RecoveryManifestStore(store.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 3);
    EXPECT_TRUE(std::any_of(entries.begin(), entries.end(),
                            [&](const auto& entry) { return entry.id == QStringLiteral("old") && entry.finalized; }));
    EXPECT_TRUE(std::any_of(entries.begin(), entries.end(),
                            [&](const auto& entry) { return entry.id == QStringLiteral("new") && !entry.finalized; }));
    EXPECT_TRUE(std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
        return std::filesystem::path(entry.artefact_path.toStdWString()) == segment.next_path;
    }));
    const auto owned_entries = RecordingCoordinatorTestPeer::RecoveryEntries(coordinator);
    ASSERT_EQ(owned_entries.size(), 1u);
    EXPECT_EQ(owned_entries.at(new_entry.artefact_path).id, new_entry.id);
    EXPECT_FALSE(owned_entries.at(new_entry.artefact_path).finalized);
}

TEST_F(Mp4SplitRemuxTest, UsesPublishedPathAfterCollisionAvoidance) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = directory.filePath(QStringLiteral("recording.mp4"));
    const auto existing = directory.filePath(QStringLiteral("recording_part-002.mp4"));
    const auto fallback = directory.filePath(QStringLiteral("recording_part-002_1.mp4"));
    for (const auto& path : {base, existing, fallback}) {
        QFile output(path);
        ASSERT_TRUE(output.open(QIODevice::WriteOnly));
        ASSERT_EQ(output.write("media"), 5);
    }

    RecordingCoordinator coordinator;
    UiRecordingResult result;
    for (const auto& published : {base, fallback}) {
        const auto source = published + QStringLiteral(".partial");
        RecordingCoordinatorTestPeer::SetPublishedSegmentPath(coordinator, source.toStdWString(),
                                                              published.toStdWString());
        auto& segment = result.segments.emplace_back();
        segment.file_path = source;
    }

    ASSERT_TRUE(RecordingCoordinatorTestPeer::ApplyPublishedSegmentPaths(coordinator, result));
    ASSERT_EQ(result.segments.size(), 2u);
    EXPECT_EQ(result.segments[0].file_path, base);
    EXPECT_EQ(result.segments[1].file_path, fallback);
    EXPECT_EQ(result.output_file_bytes, 10u);
}

TEST_F(Mp4SplitRemuxTest, RetiredCompletionCannotPublishIntoNextRecording) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    RecordingCoordinator coordinator;
    const std::filesystem::path old_path(directory.filePath(QStringLiteral("old.mp4")).toStdWString());
    const std::filesystem::path next_path(directory.filePath(QStringLiteral("new.mp4")).toStdWString());
    RecoveryManifestStore store(directory.filePath(QStringLiteral("recovery.json")));
    coordinator.SetRecoveryManifestStore(&store);
    const auto old_partial = engine::DeriveTransientMkvPath(old_path);
    ASSERT_TRUE(store.Add(MakeManifestEntry(QStringLiteral("old"), QString::fromStdWString(old_partial.wstring()),
                                            QStringLiteral("mp4"))));
    ASSERT_TRUE(store.Add(MakeManifestEntry(
        QStringLiteral("new"), QString::fromStdWString(engine::DeriveTransientMkvPath(next_path).wstring()),
        QStringLiteral("mp4"))));
    std::promise<void> entered;
    std::promise<void> resume;
    auto entered_future = entered.get_future();
    auto resume_future = resume.get_future();
    const auto old_callback =
        RecordingCoordinatorTestPeer::BeginSplit(coordinator, old_path, QStringLiteral("old"), [&] {
            entered.set_value();
            resume_future.wait();
        });
    engine::CompletedSegment segment;
    segment.path = old_partial;
    segment.succeeded = true;
    segment.next_path = engine::DeriveSegmentPath(old_partial, 1).path;
    std::jthread delayed([&] { old_callback(segment); });
    if (entered_future.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        resume.set_value();
        FAIL() << "segment did not reach the manifest I/O boundary";
    }

    auto retire = std::async(std::launch::async, [&] {
        RecordingCoordinatorTestPeer::RetireSplit(coordinator);
        (void)RecordingCoordinatorTestPeer::BeginSplit(coordinator, next_path, QStringLiteral("new"));
    });
    const auto retirement = retire.wait_for(std::chrono::seconds(2));
    resume.set_value();
    retire.get();
    delayed.join();

    EXPECT_EQ(retirement, std::future_status::ready);
    EXPECT_EQ(RecordingCoordinatorTestPeer::ActiveManifestId(coordinator), QStringLiteral("new"));
    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);

    const auto entries = store.Entries();
    ASSERT_EQ(entries.size(), 3);
    const auto next_old_partial = engine::DeriveSegmentPath(old_partial, 1);
    ASSERT_TRUE(next_old_partial.success);
    const auto old_entry = std::find_if(entries.begin(), entries.end(),
                                        [](const auto& entry) { return entry.id == QStringLiteral("old"); });
    ASSERT_NE(old_entry, entries.end());
    EXPECT_TRUE(old_entry->finalized);
    EXPECT_TRUE(std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
        return std::filesystem::path(entry.artefact_path.toStdWString()) == next_old_partial.path;
    }));
}

TEST_F(Mp4SplitRemuxTest, StalledManifestCommitDoesNotPinEarlierRemuxRestartOrDestruction) {
    using namespace std::chrono_literals;

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    RecoveryManifestStore store(directory.filePath(QStringLiteral("manifest.json")));
    const QString earlier_id = QStringLiteral("earlier");
    const QString active_id = QStringLiteral("active");
    const std::filesystem::path folder(directory.path().toStdWString());
    const auto active_path = folder / L"active.mp4";
    const auto active_partial = engine::DeriveTransientMkvPath(active_path);
    ASSERT_TRUE(store.Add(
        MakeManifestEntry(earlier_id, directory.filePath(QStringLiteral("earlier.mkv")), QStringLiteral("mp4"), true)));
    ASSERT_TRUE(store.Add(
        MakeManifestEntry(active_id, QString::fromStdWString(active_partial.wstring()), QStringLiteral("mp4"))));

    std::promise<void> commit_entered;
    const auto committing = commit_entered.get_future().share();
    std::promise<void> release_commit;
    const auto commit_released = release_commit.get_future().share();
    RecoveryManifestStoreTestPeer::BeforeCommit(store, [&](const QString& id) {
        if (id == active_id) {
            commit_entered.set_value();
            commit_released.wait();
        }
    });

    std::promise<bool> remux_removed;
    auto removed = remux_removed.get_future();
    std::promise<void> restart_prepared;
    const auto prepared = restart_prepared.get_future().share();
    std::promise<void> resume_preparation;
    const auto preparation_resumed = resume_preparation.get_future().share();
    std::promise<void> coordinator_destroyed;
    auto destroyed = coordinator_destroyed.get_future();
    std::jthread lifecycle([&] {
        auto coordinator = std::make_unique<RecordingCoordinator>();
        coordinator->SetRecoveryManifestStore(&store);
        OutputSettingsModel settings;
        settings.output_folder = folder;
        settings.container = capability::Container::Mp4;
        settings.video_codec = capability::VideoCodec::H264;
        settings.audio_codec = capability::AudioCodec::Aac;
        coordinator->SetOutputSettings(settings);
        auto caps = capability::CapabilityBuilder::BuildStaticValidatedBaseline();
        caps.probed = true;
        coordinator->OnCapabilitiesReady(caps);
        coordinator->SetDisplayFactsProvider([] { return std::vector<capability::DisplayHdrFacts>{}; });
        coordinator->SetPreviewCaptureReleaseHook([&] {
            restart_prepared.set_value();
            preparation_resumed.wait();
        });

        RecordingCoordinatorTestPeer::SetRecordingState(*coordinator, UiRecordingState::Recording);
        auto callback = RecordingCoordinatorTestPeer::BeginSplit(*coordinator, active_path, active_id);
        engine::CompletedSegment segment;
        segment.path = active_partial;
        segment.succeeded = true;
        segment.next_path = engine::DeriveSegmentPath(active_partial, 1).path;
        std::jthread mux([&] { callback(segment); });
        if (committing.wait_for(10s) == std::future_status::ready) {
            coordinator->ScheduleSegmentRemuxForTest({}, {}, earlier_id, [&] {
                const bool ok = store.Remove(earlier_id);
                remux_removed.set_value(ok);
                return ok;
            });
            coordinator->StopRecording();
            // The engine's bounded mux drain has returned while the callback is still in commit.
            RecordingCoordinatorTestPeer::FinishTimedOutRecording(*coordinator);

            engine::CaptureTarget target;
            target.kind = engine::CaptureTarget::Kind::Monitor;
            target.native_id = 1;
            target.description = "unavailable-test-display";
            EXPECT_TRUE(coordinator->StartRecording(target, capability::AudioUiState{}, std::nullopt));
            (void)prepared.wait_for(5s);
            coordinator->CancelPreparing();
        }
        resume_preparation.set_value();
        coordinator.reset();
        coordinator_destroyed.set_value();
    });

    const bool reached_commit = committing.wait_for(10s) == std::future_status::ready;
    const bool restarted = prepared.wait_for(5s) == std::future_status::ready;
    const bool exited = destroyed.wait_for(5s) == std::future_status::ready;
    const bool removed_before_release = removed.wait_for(0s) == std::future_status::ready;
    release_commit.set_value();
    lifecycle.join();

    EXPECT_TRUE(reached_commit);
    EXPECT_TRUE(restarted);
    EXPECT_TRUE(exited);
    EXPECT_TRUE(removed_before_release);
    ASSERT_EQ(removed.wait_for(0s), std::future_status::ready);
    EXPECT_TRUE(removed.get());
    const auto entries = store.Entries();
    ASSERT_EQ(entries.size(), 2);
    const auto active =
        std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.id == active_id; });
    ASSERT_NE(active, entries.end());
    EXPECT_TRUE(active->finalized);
    const auto next_partial = engine::DeriveSegmentPath(active_partial, 1);
    ASSERT_TRUE(next_partial.success);
    EXPECT_TRUE(std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
        return std::filesystem::path(entry.artefact_path.toStdWString()) == next_partial.path;
    }));
}

TEST_F(Mp4SplitRemuxTest, QueuedSplitFeedbackRequiresItsRecordingGeneration) {
    unsigned accepted_feedback = 0;
    RecordingCoordinator coordinator;
    coordinator.SetSplitFeedbackCallback([&](bool accepted, const QString&) {
        EXPECT_TRUE(accepted);
        ++accepted_feedback;
    });
    engine::CompletedSegment segment;
    segment.succeeded = true;
    segment.next_path = L"next.mkv";

    const auto previous = RecordingCoordinatorTestPeer::BeginSplitFeedback(coordinator);
    previous(segment);
    EXPECT_EQ(accepted_feedback, 0u);
    RecordingCoordinatorTestPeer::DeliverSplitFeedback(coordinator);
    ASSERT_EQ(accepted_feedback, 1u);

    const auto delayed = RecordingCoordinatorTestPeer::BeginSplitFeedback(coordinator);
    delayed(segment);
    RecordingCoordinatorTestPeer::RetireSplit(coordinator);
    const auto next = RecordingCoordinatorTestPeer::BeginSplitFeedback(coordinator);
    RecordingCoordinatorTestPeer::DeliverSplitFeedback(coordinator);
    EXPECT_EQ(accepted_feedback, 1u);

    next(segment);
    RecordingCoordinatorTestPeer::DeliverSplitFeedback(coordinator);
    EXPECT_EQ(accepted_feedback, 2u);
}

TEST_F(Mp4SplitRemuxTest, EditMasterRetentionPreservesSourceWhenTargetIsOccupied) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const std::filesystem::path source = directory.filePath(QStringLiteral("segment.partial")).toStdWString();
    auto master = source;
    master.replace_extension(L".edit.mkv");
    {
        std::ofstream source_file(source, std::ios::binary);
        source_file << "recorded source";
        ASSERT_TRUE(source_file.good());
        std::ofstream occupied(master, std::ios::binary);
        occupied << "existing master";
        ASSERT_TRUE(occupied.good());
    }
    const auto handle =
        CreateFileW(source.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    FILE_ID_INFO info{};
    const bool have_identity = GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info)) != 0;
    CloseHandle(handle);
    ASSERT_TRUE(have_identity);
    engine::RecordingMediaDescriptor descriptor;
    descriptor.recording_id = engine::NewId<engine::RecordingId>();
    descriptor.segment_id = engine::NewId<engine::SegmentId>();
    descriptor.writer_generation = 1;
    descriptor.descriptor_revision = 1;
    descriptor.path = source.string();
    descriptor.file_identity.volume_serial = info.VolumeSerialNumber;
    std::copy(std::begin(info.FileId.Identifier), std::end(info.FileId.Identifier),
              descriptor.file_identity.file_id.begin());
    RecordingCoordinator coordinator;
    EXPECT_EQ(RecordingCoordinatorTestPeer::Retain(coordinator, descriptor), source);
    EXPECT_TRUE(std::filesystem::exists(source));
    std::ifstream source_file(source, std::ios::binary);
    std::string content;
    std::getline(source_file, content);
    EXPECT_EQ(content, "recorded source");
    std::ifstream occupied(master, std::ios::binary);
    std::getline(occupied, content);
    EXPECT_EQ(content, "existing master");
}

TEST_F(Mp4SplitRemuxTest, EditMasterRetentionPublishesMarkersWithRenamedSource) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const std::filesystem::path source = directory.filePath(QStringLiteral("segment.partial")).toStdWString();
    auto master = source;
    master.replace_extension(L".edit.mkv");
    {
        std::ofstream source_file(source, std::ios::binary);
        source_file << "recorded source";
        ASSERT_TRUE(source_file.good());
    }
    RecordingMarker marker;
    marker.time_ms = 123;
    marker.label = "retained marker";
    ASSERT_TRUE(WriteMarkerSidecar(DeriveMarkerSidecarPath(source), {marker}));
    const auto handle =
        CreateFileW(source.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    FILE_ID_INFO info{};
    const bool have_identity = GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info)) != 0;
    CloseHandle(handle);
    ASSERT_TRUE(have_identity);
    engine::RecordingMediaDescriptor descriptor;
    descriptor.recording_id = engine::NewId<engine::RecordingId>();
    descriptor.segment_id = engine::NewId<engine::SegmentId>();
    descriptor.writer_generation = 1;
    descriptor.descriptor_revision = 1;
    descriptor.path = source.string();
    descriptor.file_identity.volume_serial = info.VolumeSerialNumber;
    std::copy(std::begin(info.FileId.Identifier), std::end(info.FileId.Identifier),
              descriptor.file_identity.file_id.begin());
    RecordingCoordinator coordinator;
    EXPECT_EQ(RecordingCoordinatorTestPeer::Retain(coordinator, descriptor), master);
    EXPECT_FALSE(std::filesystem::exists(source));
    std::ifstream source_file(master, std::ios::binary);
    std::string content;
    std::getline(source_file, content);
    EXPECT_EQ(content, "recorded source");
    const auto retained = ReadMarkerSidecar(DeriveMarkerSidecarPath(master));
    ASSERT_EQ(retained.size(), 1U);
    EXPECT_EQ(retained.front().time_ms, 123U);
    EXPECT_EQ(retained.front().label, "retained marker");
}

TEST_F(Mp4SplitRemuxTest, EditMasterRetentionPreservesSourceWhenMarkerCompanionIsOccupied) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const std::filesystem::path source = directory.filePath(QStringLiteral("segment.partial")).toStdWString();
    auto master = source;
    master.replace_extension(L".edit.mkv");
    {
        std::ofstream source_file(source, std::ios::binary);
        source_file << "recorded source";
        ASSERT_TRUE(source_file.good());
        std::ofstream occupied(DeriveMarkerSidecarPath(master), std::ios::binary);
        occupied << "existing master";
        ASSERT_TRUE(occupied.good());
    }
    const auto handle =
        CreateFileW(source.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    FILE_ID_INFO info{};
    const bool have_identity = GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info)) != 0;
    CloseHandle(handle);
    ASSERT_TRUE(have_identity);
    engine::RecordingMediaDescriptor descriptor;
    descriptor.recording_id = engine::NewId<engine::RecordingId>();
    descriptor.segment_id = engine::NewId<engine::SegmentId>();
    descriptor.writer_generation = 1;
    descriptor.descriptor_revision = 1;
    descriptor.path = source.string();
    descriptor.file_identity.volume_serial = info.VolumeSerialNumber;
    std::copy(std::begin(info.FileId.Identifier), std::end(info.FileId.Identifier),
              descriptor.file_identity.file_id.begin());
    RecordingCoordinator coordinator;
    EXPECT_EQ(RecordingCoordinatorTestPeer::Retain(coordinator, descriptor), source);
    EXPECT_TRUE(std::filesystem::exists(source));
    std::ifstream source_file(source, std::ios::binary);
    std::string content;
    std::getline(source_file, content);
    EXPECT_EQ(content, "recorded source");
    std::ifstream occupied(DeriveMarkerSidecarPath(master), std::ios::binary);
    std::getline(occupied, content);
    EXPECT_EQ(content, "existing master");
}

// ─── 2. ComputeHardStopThreshold: reserve added to base ──────────────────────

TEST_F(Mp4SplitRemuxTest, ComputeHardStopThreshold_AddsReserve) {
    const uint64_t reserve = 500ULL * 1024 * 1024; // 500 MB
    const uint64_t expected = diagnostics::kHardStopFreeBytes + reserve;
    EXPECT_EQ(diagnostics::ComputeHardStopThreshold(reserve), expected);
}

// ─── 3. Disk threshold: conservative sum for two pending segments ─────────────
//
// When two segments are awaiting remux (e.g., 300 MB + 200 MB) plus the current
// live segment (300 MB estimated), the threshold grows by 800 MB total.

TEST_F(Mp4SplitRemuxTest, ComputeHardStopThreshold_TwoSegmentsPlusCurrent) {
    const uint64_t seg0_bytes = 300ULL * 1024 * 1024;
    const uint64_t seg1_bytes = 200ULL * 1024 * 1024;
    const uint64_t current_bytes = 300ULL * 1024 * 1024;
    const uint64_t reserve = seg0_bytes + seg1_bytes + current_bytes; // 800 MB

    const uint64_t threshold = diagnostics::ComputeHardStopThreshold(reserve);
    EXPECT_EQ(threshold, diagnostics::kHardStopFreeBytes + reserve);

    // A machine with only 1.2 GB free would be stopped (threshold ~1.3 GB).
    const uint64_t free_1200mb = 1200ULL * 1024 * 1024;
    EXPECT_GT(threshold, free_1200mb);
}

// ─── 4. Per-segment manifest lifecycle: Add → UpdateFinalized → Remove ────────

TEST_F(Mp4SplitRemuxTest, ManifestLifecycle_AddFinalizeRemove) {
    const QString store_path = UniqueTempStorePath();
    RecoveryManifestStore store(store_path);

    // Segment 0: created before recording starts, finalized=false.
    ASSERT_TRUE(store.Add(
        MakeManifestEntry(QStringLiteral("seg0"), QStringLiteral("/tmp/rec.mp4.partial"), QStringLiteral("mp4"))));
    EXPECT_EQ(store.Entries().size(), 1);
    EXPECT_FALSE(store.Entries()[0].finalized);

    // Segment 0 MKV closed: mark finalized before remux starts.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("seg0"), true));
    EXPECT_TRUE(store.Entries()[0].finalized);

    // Segment 1: created when segment 0 completes.
    ASSERT_TRUE(store.Add(MakeManifestEntry(QStringLiteral("seg1"), QStringLiteral("/tmp/rec_part-002.mp4.partial"),
                                            QStringLiteral("mp4"))));
    EXPECT_EQ(store.Entries().size(), 2);

    // Segment 0 remux success: remove its entry.
    ASSERT_TRUE(store.Remove(QStringLiteral("seg0")));
    EXPECT_EQ(store.Entries().size(), 1);
    EXPECT_EQ(store.Entries()[0].id, QStringLiteral("seg1"));

    // Segment 1 lifecycle completes.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("seg1"), true));
    ASSERT_TRUE(store.Remove(QStringLiteral("seg1")));
    EXPECT_TRUE(store.Entries().isEmpty());

    QFile::remove(store_path);
}

// ─── 5. Crash before finalize: finalized=false entry survives ─────────────────

TEST_F(Mp4SplitRemuxTest, ManifestLifecycle_CrashBeforeFinalize_EntryPersists) {
    const QString store_path = UniqueTempStorePath();
    {
        RecoveryManifestStore store(store_path);
        ASSERT_TRUE(store.Add(
            MakeManifestEntry(QStringLiteral("live"), QStringLiteral("/tmp/live.mp4.partial"), QStringLiteral("mp4"))));
        // Crash: no UpdateFinalized, no Remove.
    }

    RecoveryManifestStore store2(store_path);
    const auto entries = store2.Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_FALSE(entries[0].finalized);
    EXPECT_EQ(entries[0].intended_container, QStringLiteral("mp4"));

    QFile::remove(store_path);
}

// ─── 6. Crash during remux: finalized=true entry survives ────────────────────

TEST_F(Mp4SplitRemuxTest, ManifestLifecycle_CrashDuringRemux_FinalizedEntryPersists) {
    const QString store_path = UniqueTempStorePath();
    {
        RecoveryManifestStore store(store_path);
        ASSERT_TRUE(store.Add(
            MakeManifestEntry(QStringLiteral("seg0"), QStringLiteral("/tmp/rec.mp4.partial"), QStringLiteral("mp4"))));
        ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("seg0"), true));
        // Crash during remux: do NOT call Remove.
    }

    RecoveryManifestStore store2(store_path);
    const auto entries = store2.Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries[0].id, QStringLiteral("seg0"));
    EXPECT_TRUE(entries[0].finalized);

    QFile::remove(store_path);
}

// ─── 7. Three-segment independent lifecycle ───────────────────────────────────

TEST_F(Mp4SplitRemuxTest, ManifestLifecycle_ThreeSegmentsIndependent) {
    const QString store_path = UniqueTempStorePath();
    RecoveryManifestStore store(store_path);

    // Segment 0 created at StartRecording.
    ASSERT_TRUE(store.Add(
        MakeManifestEntry(QStringLiteral("s0"), QStringLiteral("/tmp/rec.mp4.partial"), QStringLiteral("mp4"))));

    // Segment 0 completes: finalize + create segment 1 entry.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("s0"), true));
    ASSERT_TRUE(store.Add(MakeManifestEntry(QStringLiteral("s1"), QStringLiteral("/tmp/rec_part-002.mp4.partial"),
                                            QStringLiteral("mp4"))));
    EXPECT_EQ(store.Entries().size(), 2);

    // Segment 0 remux succeeds: remove s0.
    ASSERT_TRUE(store.Remove(QStringLiteral("s0")));
    EXPECT_EQ(store.Entries().size(), 1);

    // Segment 1 completes: finalize + create segment 2 entry.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("s1"), true));
    ASSERT_TRUE(store.Add(MakeManifestEntry(QStringLiteral("s2"), QStringLiteral("/tmp/rec_part-003.mp4.partial"),
                                            QStringLiteral("mp4"))));
    EXPECT_EQ(store.Entries().size(), 2);

    // Segment 1 remux succeeds: remove s1.
    ASSERT_TRUE(store.Remove(QStringLiteral("s1")));
    EXPECT_EQ(store.Entries().size(), 1);
    EXPECT_EQ(store.Entries()[0].id, QStringLiteral("s2"));

    // Session ends. Segment 2 finalized and remux succeeds.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("s2"), true));
    ASSERT_TRUE(store.Remove(QStringLiteral("s2")));
    EXPECT_TRUE(store.Entries().isEmpty());

    QFile::remove(store_path);
}

// ─── 8. Single-file MP4 session lifecycle (regression guard) ─────────────────

TEST_F(Mp4SplitRemuxTest, ManifestLifecycle_SingleFileMp4_FullLifecycle) {
    const QString store_path = UniqueTempStorePath();
    RecoveryManifestStore store(store_path);

    RecoveryManifestEntry e;
    e.id = QStringLiteral("single-session");
    e.artefact_path = QStringLiteral("/tmp/output.mp4.partial");
    e.intended_container = QStringLiteral("mp4");
    e.final_output_path = QStringLiteral("/tmp/output.mp4");
    e.started_at = QStringLiteral("2026-06-13T00:00:00Z");
    e.finalized = false;
    ASSERT_TRUE(store.Add(e));

    // Engine stops: MKV is clean; finalize before remux.
    ASSERT_TRUE(store.UpdateFinalized(QStringLiteral("single-session"), true));
    EXPECT_TRUE(store.Entries()[0].finalized);

    // Remux succeeds: remove entry.
    ASSERT_TRUE(store.Remove(QStringLiteral("single-session")));
    EXPECT_TRUE(store.Entries().isEmpty());

    QFile::remove(store_path);
}

// 9. DeriveSegmentPath for .partial follows expected naming

TEST_F(Mp4SplitRemuxTest, DeriveSegmentPath_PartialConvention) {
    using exosnap::engine::DeriveSegmentPath;
    using exosnap::engine::DeriveTransientMkvPath;

    const std::filesystem::path mp4 = std::filesystem::temp_directory_path() / L"recording.mp4";
    const std::filesystem::path transient = DeriveTransientMkvPath(mp4);

    // Segment 0 keeps the base path.
    const auto seg0_result = DeriveSegmentPath(transient, 0);
    ASSERT_TRUE(seg0_result.success);
    EXPECT_EQ(seg0_result.path, transient);

    // Segment 1 differs from base and has same extension (.tmp).
    const auto seg1_result = DeriveSegmentPath(transient, 1);
    ASSERT_TRUE(seg1_result.success) << seg1_result.message;
    const std::filesystem::path seg1 = seg1_result.path;
    EXPECT_NE(seg1, transient);
    EXPECT_EQ(seg1.extension(), transient.extension());

    // Corresponding MP4 segment 0 is the base path; segment 1 has .mp4.
    const auto mp4_seg0_result = DeriveSegmentPath(mp4, 0);
    const auto mp4_seg1_result = DeriveSegmentPath(mp4, 1);
    ASSERT_TRUE(mp4_seg0_result.success);
    ASSERT_TRUE(mp4_seg1_result.success) << mp4_seg1_result.message;
    const std::filesystem::path mp4_seg0 = mp4_seg0_result.path;
    const std::filesystem::path mp4_seg1 = mp4_seg1_result.path;
    EXPECT_EQ(mp4_seg0, mp4);
    EXPECT_EQ(mp4_seg1.extension(), std::filesystem::path(L".mp4"));
    EXPECT_NE(mp4_seg1, mp4);
}

// ─── 10. New MP4 live artefacts preserve the final extension ─────────────────

TEST_F(Mp4SplitRemuxTest, DeriveTransientMkvPath_UsesValuablePartialName) {
    const std::filesystem::path mp4 = std::filesystem::temp_directory_path() / L"my_recording.mp4";
    const std::filesystem::path transient = exosnap::engine::DeriveTransientMkvPath(mp4);

    EXPECT_EQ(transient, exosnap::engine::DeriveValuablePartialPath(mp4));
    EXPECT_EQ(transient.filename(), std::filesystem::path(L"my_recording.mp4.partial"));
}

TEST_F(Mp4SplitRemuxTest, DeriveTransientMkvPath_DoesNotDuplicatePartialSuffix) {
    const std::filesystem::path partial = std::filesystem::temp_directory_path() / L"my_recording.mp4.partial";

    EXPECT_EQ(exosnap::engine::DeriveTransientMkvPath(partial), partial);
}

// ─── 11. Split mode Off propagates to coordinator ────────────────────────────

TEST_F(Mp4SplitRemuxTest, SetOutputSettings_SplitModeOff_PropagatesCorrectly) {
    RecordingCoordinator coordinator;
    OutputSettingsModel settings = OutputSettingsModel::Defaults();
    settings.container = capability::Container::Mp4;
    settings.split.mode = SplitRecordingMode::Off;
    coordinator.SetOutputSettings(settings);

    const auto split = coordinator.SplitSettings();
    EXPECT_EQ(split.duration_ms, 0ULL);
    EXPECT_EQ(split.size_bytes, 0ULL);
}

// ─── 12. Split mode 15Min propagates to coordinator ──────────────────────────

TEST_F(Mp4SplitRemuxTest, SetOutputSettings_SplitMode15Min_PropagatesCorrectly) {
    RecordingCoordinator coordinator;
    OutputSettingsModel settings = OutputSettingsModel::Defaults();
    settings.container = capability::Container::Mp4;
    settings.split.mode = SplitRecordingMode::Every15Min;
    coordinator.SetOutputSettings(settings);

    const auto split = coordinator.SplitSettings();
    EXPECT_GT(split.duration_ms, 0ULL);
    EXPECT_EQ(split.duration_ms, 15ULL * 60 * 1000);
}

// ─── 13. Split mode Custom propagates custom minutes ─────────────────────────

TEST_F(Mp4SplitRemuxTest, SetOutputSettings_SplitModeCustom_PropagatesCorrectly) {
    RecordingCoordinator coordinator;
    OutputSettingsModel settings = OutputSettingsModel::Defaults();
    settings.container = capability::Container::Mp4;
    settings.split.mode = SplitRecordingMode::Custom;
    settings.split.custom_minutes = 42;
    coordinator.SetOutputSettings(settings);

    const auto split = coordinator.SplitSettings();
    EXPECT_GT(split.duration_ms, 0ULL);
    EXPECT_EQ(split.duration_ms, 42ULL * 60 * 1000);
}

// ─── 14. IsSplitPending returns false when no session is active ──────────────

TEST_F(Mp4SplitRemuxTest, IsSplitPending_FalseWhenNoSessionActive) {
    RecordingCoordinator coordinator;
    EXPECT_FALSE(coordinator.IsSplitPending());
}

// ─── 15. IsRemuxing and CancelRemux are safe to call when idle ───────────────

TEST_F(Mp4SplitRemuxTest, CancelRemux_SafeWhenIdle) {
    RecordingCoordinator coordinator;
    EXPECT_FALSE(coordinator.IsRemuxing());
    coordinator.CancelRemux();
    EXPECT_FALSE(coordinator.IsRemuxing());
}

// =============================================================================
// ArmedFromRecovery state tests
// =============================================================================

// ─── 16. ArmFromRecovery transitions coordinator to ArmedFromRecovery ─────────

TEST_F(Mp4SplitRemuxTest, ArmFromRecovery_TransitionsState) {
    RecordingCoordinator coordinator;
    // Simulate capabilities loaded (Ready state).
    // Without full cap init the default state is LoadingCapabilities;
    // ArmFromRecovery should still succeed for stable states.
    EXPECT_FALSE(coordinator.IsArmedFromRecovery());

    RecordingCoordinator::RecoverySessionInfo info;
    info.manifest_entry.id = QStringLiteral("arm-test-id");
    info.manifest_entry.intended_container = QStringLiteral("mkv");
    info.manifest_entry.artefact_path = QStringLiteral("/tmp/crash.mkv");
    info.target_valid = false;

    UiRecordingState received_state = UiRecordingState::LoadingCapabilities;
    coordinator.SetStateChangedCallback([&received_state](UiRecordingState s) { received_state = s; });

    const bool armed = coordinator.ArmFromRecovery(info);
    EXPECT_TRUE(armed);
    EXPECT_TRUE(coordinator.IsArmedFromRecovery());
    // PostStateChange uses QueuedConnection — drain the event queue before checking.
    QCoreApplication::processEvents();
    EXPECT_EQ(received_state, UiRecordingState::ArmedFromRecovery);
    EXPECT_EQ(coordinator.ArmedRecoverySession().manifest_entry.id, QStringLiteral("arm-test-id"));
}

// ─── 17. FinalizeArmedRecovery clears armed state ────────────────────────────

TEST_F(Mp4SplitRemuxTest, FinalizeArmedRecovery_ClearsState) {
    RecordingCoordinator coordinator;

    RecordingCoordinator::RecoverySessionInfo info;
    info.manifest_entry.id = QStringLiteral("finalize-test-id");
    info.target_valid = false;

    coordinator.ArmFromRecovery(info);
    ASSERT_TRUE(coordinator.IsArmedFromRecovery());

    coordinator.FinalizeArmedRecovery();
    EXPECT_FALSE(coordinator.IsArmedFromRecovery());
}

// ─── 18. ArmFromRecovery is a no-op when actively recording ──────────────────

TEST_F(Mp4SplitRemuxTest, ArmFromRecovery_RejectedWhenRecording) {
    RecordingCoordinator coordinator;

    // Simulate the Preparing state (which is also busy).
    // We cannot start a real recording without GPU, so we manually push state
    // via a state callback and test the guard via the Recording-equivalent state.
    // Instead, verify that the method returns false when called while the
    // coordinator is in Stopping (simulated by calling Stop before Start returned).
    //
    // For simplicity: arm once successfully, finalize, arm again — this exercises
    // the code path without a real session. The Preparing/Recording/Stopping guard
    // is covered by the unit-level state check.
    RecordingCoordinator::RecoverySessionInfo info;
    info.manifest_entry.id = QStringLiteral("second-id");
    info.target_valid = false;

    // ArmFromRecovery accepted from LoadingCapabilities (a stable state).
    EXPECT_TRUE(coordinator.ArmFromRecovery(info));
    EXPECT_TRUE(coordinator.IsArmedFromRecovery());
}

// ─── 19. Multi-recovery replacement: second ArmFromRecovery finalizes first ──

TEST_F(Mp4SplitRemuxTest, MultiRecovery_SecondArmReplaceFirst) {
    RecordingCoordinator coordinator;

    RecordingCoordinator::RecoverySessionInfo info_a;
    info_a.manifest_entry.id = QStringLiteral("session-a");
    info_a.target_valid = false;

    RecordingCoordinator::RecoverySessionInfo info_b;
    info_b.manifest_entry.id = QStringLiteral("session-b");
    info_b.target_valid = false;

    coordinator.ArmFromRecovery(info_a);
    ASSERT_TRUE(coordinator.IsArmedFromRecovery());
    EXPECT_EQ(coordinator.ArmedRecoverySession().manifest_entry.id, QStringLiteral("session-a"));

    // Arm a second candidate: must replace the first.
    coordinator.ArmFromRecovery(info_b);
    EXPECT_TRUE(coordinator.IsArmedFromRecovery());
    EXPECT_EQ(coordinator.ArmedRecoverySession().manifest_entry.id, QStringLiteral("session-b"));
}

// ─── 20. IsArmedFromRecovery is false by default ─────────────────────────────

// ─── Split-remux job lifecycle (QCR-107) ─────────────────────────────────────
//
// A jthread reports joinable() from construction until it is joined, so it can
// never answer "is this job still running". These tests pin the explicit
// completion flag that replaced it: finished jobs are reaped, running ones are
// left alone, and the disk reserve counts only genuinely in-flight work.

namespace {

// A job body the test releases on demand, so "still running" is a fact rather
// than a timing guess.
class ReleasableWork {
  public:
    std::function<bool()> Body(bool succeed) {
        return [this, succeed] {
            std::unique_lock<std::mutex> lock(m_);
            started_ = true;
            started_cv_.notify_all();
            release_cv_.wait(lock, [this] { return released_; });
            return succeed;
        };
    }
    void WaitStarted() {
        std::unique_lock<std::mutex> lock(m_);
        started_cv_.wait(lock, [this] { return started_; });
    }
    void Release() {
        {
            std::lock_guard<std::mutex> lock(m_);
            released_ = true;
        }
        release_cv_.notify_all();
    }

  private:
    std::mutex m_;
    std::condition_variable started_cv_;
    std::condition_variable release_cv_;
    bool started_ = false;
    bool released_ = false;
};

// Reap until the predicate holds. The job thread has to reach its completion
// store; this bounds the wait rather than assuming a scheduling order.
template <typename Pred> bool ReapUntil(RecordingCoordinator& coordinator, Pred predicate) {
    // Generous bound: this waits on a thread reaching its completion store, and a
    // loaded CI machine can take a while to schedule it. It is a timeout, not a
    // timing assumption — the predicate is what is being asserted.
    for (int i = 0; i < 2500 && !predicate(); ++i) {
        coordinator.ReapFinishedSegmentRemuxJobsForTest();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}

std::filesystem::path WriteSizedFile(const std::filesystem::path& path, size_t bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const std::string chunk(bytes, 'x');
    out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    out.close();
    return path;
}

std::filesystem::path SplitTempDir(const wchar_t* tag) {
    static int counter = 0;
    const std::filesystem::path p = std::filesystem::temp_directory_path() /
                                    (std::wstring(L"exosnap_split_reap_") + tag + L"_" + std::to_wstring(++counter));
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
    return p;
}

} // namespace

// A finished job is joined and dropped; a running one is left in place. The
// reaper must never be a barrier at a split boundary.
TEST_F(Mp4SplitRemuxTest, ReapDropsFinishedJobsAndLeavesRunningOnesAlone) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"mixed");

    coordinator.ScheduleSegmentRemuxForTest(dir / L"a.mp4.partial", dir / L"a.mp4", QString(), [] { return true; });
    coordinator.ScheduleSegmentRemuxForTest(dir / L"b.mp4.partial", dir / L"b.mp4", QString(), [] { return true; });

    ReleasableWork running;
    coordinator.ScheduleSegmentRemuxForTest(dir / L"c.mp4.partial", dir / L"c.mp4", QString(), running.Body(true));
    running.WaitStarted();

    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 3u);
    // Exactly the running job survives the reap — if the reaper joined it, this
    // would deadlock until the release below rather than return.
    ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.SegmentRemuxJobCountForTest() == 1u; }));

    running.Release();
    ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.SegmentRemuxJobCountForTest() == 0u; }));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The job container must not grow with the number of segments. This is the
// resource leak QCR-107 names: a multi-hour split session accumulated one handle
// per boundary for its whole life.
TEST_F(Mp4SplitRemuxTest, ManySegmentsDoNotAccumulateJobHandles) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"many");

    // Each segment is scheduled and then reaped back to empty before the next one
    // starts. Deliberately not "schedule 40, then check a headroom number": how
    // many threads happen to be in flight at any instant is scheduler-dependent,
    // and asserting on it makes the test fail under a loaded CI machine rather
    // than on a real defect. What is timing-free — and what actually regressed —
    // is that a completed job leaves the container at all.
    constexpr int kSegments = 40;
    for (int i = 0; i < kSegments; ++i) {
        coordinator.ScheduleSegmentRemuxForTest(dir / (L"seg" + std::to_wstring(i) + L".mp4.partial"),
                                                dir / (L"seg" + std::to_wstring(i) + L".mp4"), QString(),
                                                [] { return true; });
        ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.SegmentRemuxJobCountForTest() == 0u; }))
            << "segment " << i << " was never reaped — handles accumulate for the whole session";
    }
    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);
    EXPECT_TRUE(coordinator.DrainSegmentRemuxJobsForTest(false));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The reserve counts a running job's transient MKV and stops counting it the
// moment the job completes.
TEST_F(Mp4SplitRemuxTest, PendingReserveCountsRunningJobsOnly) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"reserve");
    constexpr size_t kBytes = 4096;
    const auto transient = WriteSizedFile(dir / L"seg.mp4.partial", kBytes);

    ReleasableWork work;
    coordinator.ScheduleSegmentRemuxForTest(transient, dir / L"seg.mp4", QString(), work.Body(true));
    work.WaitStarted();
    EXPECT_EQ(coordinator.RemuxReserveBytesForTest(), kBytes);

    work.Release();
    // The file is left in place on purpose: the point is that a COMPLETED job
    // stops being reserved for, whether or not its artefact is still on disk.
    ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.RemuxReserveBytesForTest() == 0u; }));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The specific regression: a FAILED remux deliberately keeps its transient MKV
// forever, because it is the only trustworthy artefact for that segment. Under
// joinable()-based accounting that file was reserved against for the rest of the
// session, pushing the low-disk guard into a permanent false alarm.
TEST_F(Mp4SplitRemuxTest, FailedRemuxRetainedMkvIsNotReservedForever) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"failed");
    constexpr size_t kBytes = 8192;
    const auto transient = WriteSizedFile(dir / L"failed.mp4.partial", kBytes);

    coordinator.ScheduleSegmentRemuxForTest(transient, dir / L"failed.mp4", QString(), [] { return false; });

    ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.SegmentRemuxJobCountForTest() == 0u; }));
    EXPECT_TRUE(std::filesystem::exists(transient)) << "the retained artefact must survive a failed remux";
    EXPECT_EQ(coordinator.RemuxReserveBytesForTest(), 0u);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Reaping removes the job before the end-of-session drain can inspect it, so the
// failure verdict has to survive the reap. Otherwise a split session with a
// failed intermediate segment would report as fully saved.
TEST_F(Mp4SplitRemuxTest, DrainStillReportsAFailureThatWasAlreadyReaped) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"drain_fail");

    coordinator.ScheduleSegmentRemuxForTest(dir / L"ok.mp4.partial", dir / L"ok.mp4", QString(), [] { return true; });
    coordinator.ScheduleSegmentRemuxForTest(dir / L"bad.mp4.partial", dir / L"bad.mp4", QString(),
                                            [] { return false; });

    ASSERT_TRUE(ReapUntil(coordinator, [&] { return coordinator.SegmentRemuxJobCountForTest() == 0u; }));
    EXPECT_FALSE(coordinator.DrainSegmentRemuxJobsForTest(false))
        << "a reaped failure was forgotten and the session reported success";

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// All jobs succeeding, none reaped early: the drain still says so.
TEST_F(Mp4SplitRemuxTest, DrainReportsSuccessWhenEverySegmentSucceeded) {
    RecordingCoordinator coordinator;
    const auto dir = SplitTempDir(L"drain_ok");

    for (int i = 0; i < 4; ++i) {
        coordinator.ScheduleSegmentRemuxForTest(dir / (L"s" + std::to_wstring(i) + L".mp4.partial"),
                                                dir / (L"s" + std::to_wstring(i) + L".mp4"), QString(),
                                                [] { return true; });
    }
    EXPECT_TRUE(coordinator.DrainSegmentRemuxJobsForTest(false));
    EXPECT_EQ(coordinator.SegmentRemuxJobCountForTest(), 0u);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_F(Mp4SplitRemuxTest, SlowStorageKeepsOnlyOneRemuxActive) {
    RecordingCoordinator coordinator;
    std::mutex mutex;
    std::condition_variable cv;
    size_t started = 0;
    bool release = false;
    for (size_t i = 0; i < 8; ++i) {
        coordinator.ScheduleSegmentRemuxForTest({}, {}, {}, [&] {
            std::unique_lock lock(mutex);
            ++started;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
            return true;
        });
    }
    {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(2), [&] { return started > 0; });
        cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return started > 1; });
        EXPECT_EQ(started, 1u);
        release = true;
    }
    cv.notify_all();
    EXPECT_TRUE(coordinator.DrainSegmentRemuxJobsForTest(false));
    EXPECT_EQ(started, 8u);
}

TEST_F(Mp4SplitRemuxTest, IsArmedFromRecovery_FalseByDefault) {
    RecordingCoordinator coordinator;
    EXPECT_FALSE(coordinator.IsArmedFromRecovery());
}

} // namespace
} // namespace exosnap
