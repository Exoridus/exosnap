#include "models/CompletedRecording.h"
#include "services/RecordingSegmentPublication.h"
#include "settings/RecoveryManifestStore.h"

#include <gtest/gtest.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringLiteral>
#include <QTemporaryDir>
#include <QtTypes>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace exosnap {

class RecoveryManifestStoreTestPeer {
  public:
    static void BeforeCommit(RecoveryManifestStore& store, std::function<void(const QString&)> hook) {
        store.before_commit_ = std::move(hook);
    }
};

namespace {

class RecordingSegmentPublicationTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        if (!QCoreApplication::instance()) {
            static int argc = 1;
            static char name[] = "recording_segment_publication_tests";
            static char* argv[] = {name, nullptr};
            static QCoreApplication application(argc, argv);
        }
    }

    void SetUp() override {
        ASSERT_TRUE(directory_.isValid());
        for (uint32_t index = 0; index < 3; ++index) {
            CompletedRecordingSegment segment;
            segment.index = index;
            segment.succeeded = true;
            segment.file_path = directory_.filePath(QStringLiteral("segment-%1.mkv.partial").arg(index));
            segment.edit_master_path = segment.file_path;
            QFile source(segment.file_path);
            ASSERT_TRUE(source.open(QIODevice::WriteOnly));
            ASSERT_EQ(source.write(Payload(index)), Payload(index).size());
            source.close();
            sources_.push_back(segment.file_path);
            segments_.push_back(std::move(segment));
        }
        RecoveryManifestEntry entry;
        entry.id = first_manifest_id_;
        entry.artefact_path = sources_.front();
        entry.intended_container = QStringLiteral("mkv");
        entry.final_output_path = FinalPath(0);
        entry.started_at = QStringLiteral("2026-01-01T00:00:00Z");
        ASSERT_TRUE(store_.Add(entry));
        recovery_entries_.insert_or_assign(entry.artefact_path, entry);
    }

    static QByteArray Payload(uint32_t index) {
        return QByteArray("recorded-media-") + QByteArray::number(index);
    }

    QString FinalPath(uint32_t index) const {
        return directory_.filePath(QStringLiteral("segment-%1.mkv").arg(index));
    }

    bool Move(const std::filesystem::path& source, const std::filesystem::path& destination) {
        return QFile::rename(QString::fromStdWString(source.wstring()), QString::fromStdWString(destination.wstring()));
    }

    void Remember(const RecordingSegmentRecoveryResult& tracked) {
        if (tracked.completed)
            recovery_entries_.insert_or_assign(tracked.completed->artefact_path, *tracked.completed);
        if (tracked.next)
            recovery_entries_.insert_or_assign(tracked.next->artefact_path, *tracked.next);
    }

    void ExpectFile(const QString& path, const QByteArray& contents) const {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly)) << path.toStdString();
        EXPECT_EQ(file.readAll(), contents);
    }

    void ExpectRecoverableTail(uint32_t first) const {
        // Reopen the store to inspect committed entries rather than an in-memory cache.
        const RecoveryManifestStore reopened(store_.StorePath());
        const auto entries = reopened.Entries();
        ASSERT_EQ(entries.size(), static_cast<qsizetype>(segments_.size() - first));
        for (uint32_t index = first; index < segments_.size(); ++index) {
            const auto entry = std::find_if(entries.begin(), entries.end(),
                                            [&](const auto& value) { return value.artefact_path == sources_[index]; });
            ASSERT_NE(entry, entries.end());
            EXPECT_TRUE(entry->finalized);
            EXPECT_EQ(entry->intended_container, QStringLiteral("mkv"));
            EXPECT_EQ(segments_[index].file_path, sources_[index]);
            EXPECT_EQ(segments_[index].edit_master_path, sources_[index]);
            ExpectFile(entry->artefact_path, Payload(index));
        }
    }

    QTemporaryDir directory_;
    RecoveryManifestStore store_{directory_.filePath(QStringLiteral("recovery.json"))};
    QString first_manifest_id_ = QStringLiteral("original-recording-entry");
    std::map<QString, RecoveryManifestEntry> recovery_entries_;
    std::vector<CompletedRecordingSegment> segments_;
    std::vector<QString> sources_;
};

TEST_F(RecordingSegmentPublicationTest, RegistersEverySourceBeforePublishingAndRetiresOnlyCompletedEntries) {
    size_t moves = 0;
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) { return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()}; },
        [&](const auto& source, const auto& destination) {
            ExpectRecoverableTail(static_cast<uint32_t>(moves));
            ++moves;
            return Move(source, destination);
        });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::None);
    EXPECT_EQ(result.published_count, 3u);
    EXPECT_EQ(moves, 3u);
    EXPECT_TRUE(RecoveryManifestStore(store_.StorePath()).Entries().empty());
    for (uint32_t index = 0; index < segments_.size(); ++index) {
        EXPECT_FALSE(QFileInfo::exists(sources_[index]));
        EXPECT_EQ(segments_[index].file_path, FinalPath(index));
        EXPECT_EQ(segments_[index].edit_master_path, FinalPath(index));
        ExpectFile(FinalPath(index), Payload(index));
    }
}

TEST_F(RecordingSegmentPublicationTest, ResolverFailurePreservesPublishedPrefixAndRegistersUnpublishedTail) {
    size_t resolutions = 0;
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) -> std::optional<std::filesystem::path> {
            ++resolutions;
            if (index == 1)
                return std::nullopt;
            return FinalPath(index).toStdWString();
        },
        [&](const auto& source, const auto& destination) { return Move(source, destination); });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::DestinationUnavailable);
    EXPECT_EQ(result.published_count, 1u);
    EXPECT_EQ(result.failed_source_path, sources_[1]);
    EXPECT_EQ(resolutions, 2u);
    ExpectFile(FinalPath(0), Payload(0));
    EXPECT_FALSE(QFileInfo::exists(sources_[0]));
    ExpectRecoverableTail(1);
}

TEST_F(RecordingSegmentPublicationTest, PublicationRetiresOwnedRolloverEntriesWithoutChangingTheirIds) {
    std::vector<QString> ids{first_manifest_id_, QStringLiteral("rollover-1"), QStringLiteral("rollover-2")};
    for (uint32_t index = 1; index < segments_.size(); ++index) {
        RecoveryManifestEntry entry;
        entry.id = ids[index];
        entry.artefact_path = sources_[index];
        entry.intended_container = QStringLiteral("mkv");
        entry.started_at = QStringLiteral("2026-01-01T00:00:00Z");
        ASSERT_TRUE(store_.Add(entry));
        recovery_entries_.insert_or_assign(entry.artefact_path, entry);
    }
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) {
            const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
            EXPECT_EQ(entries.size(), static_cast<qsizetype>(segments_.size() - index));
            for (uint32_t remaining = index; remaining < segments_.size(); ++remaining) {
                const auto entry = std::find_if(entries.begin(), entries.end(),
                                                [&](const auto& value) { return value.id == ids[remaining]; });
                EXPECT_NE(entry, entries.end());
                if (entry != entries.end()) {
                    EXPECT_EQ(entry->artefact_path, sources_[remaining]);
                    EXPECT_EQ(entry->started_at, QStringLiteral("2026-01-01T00:00:00Z"));
                }
            }
            return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()};
        },
        [&](const auto& source, const auto& destination) { return Move(source, destination); });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::None);
    EXPECT_EQ(result.published_count, 3u);
    EXPECT_TRUE(RecoveryManifestStore(store_.StorePath()).Entries().empty());
    for (uint32_t index = 0; index < segments_.size(); ++index)
        ExpectFile(FinalPath(index), Payload(index));
}

TEST_F(RecordingSegmentPublicationTest, PublicationPreservesEntriesForOtherSources) {
    const auto unrelated_path = directory_.filePath(QStringLiteral("another-recording.mkv.partial"));
    QFile unrelated(unrelated_path);
    ASSERT_TRUE(unrelated.open(QIODevice::WriteOnly));
    ASSERT_EQ(unrelated.write("unrelated-media"), 15);
    unrelated.close();
    RecoveryManifestEntry entry;
    entry.id = QStringLiteral("another-recording");
    entry.artefact_path = unrelated_path;
    entry.intended_container = QStringLiteral("mkv");
    ASSERT_TRUE(store_.Add(entry));
    recovery_entries_.insert_or_assign(entry.artefact_path, entry);

    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) { return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()}; },
        [&](const auto& source, const auto& destination) { return Move(source, destination); });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::None);
    const auto remaining = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(remaining.size(), 1);
    EXPECT_EQ(remaining.front().id, entry.id);
    EXPECT_EQ(remaining.front().artefact_path, unrelated_path);
    ExpectFile(unrelated_path, "unrelated-media");
}

TEST_F(RecordingSegmentPublicationTest, RolloverTracksEachActualSourceAndKeepsFailedFinalizationRecoverable) {
    const auto first = TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(),
                                                     &store_, recovery_entries_.at(sources_[0]));
    ASSERT_TRUE(first.completed.has_value());
    ASSERT_TRUE(first.next.has_value());
    EXPECT_NE(first.next->id, first_manifest_id_);
    const auto second =
        TrackRecordingSegmentRecovery(sources_[1], sources_[2], true, FinalPath(0).toStdWString(), &store_, first.next);
    ASSERT_TRUE(second.completed.has_value());
    ASSERT_TRUE(second.next.has_value());
    EXPECT_NE(second.next->id, first.next->id);
    const auto last =
        TrackRecordingSegmentRecovery(sources_[2], {}, false, FinalPath(0).toStdWString(), &store_, second.next);
    EXPECT_TRUE(last.completed.has_value());
    EXPECT_FALSE(last.next.has_value());

    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 3);
    const std::vector<QString> ids{first_manifest_id_, first.next->id, second.next->id};
    for (uint32_t index = 0; index < sources_.size(); ++index) {
        const auto entry =
            std::find_if(entries.begin(), entries.end(), [&](const auto& value) { return value.id == ids[index]; });
        ASSERT_NE(entry, entries.end());
        EXPECT_EQ(entry->artefact_path, sources_[index]);
        EXPECT_EQ(entry->finalized, index < 2);
        EXPECT_EQ(entry->intended_container, QStringLiteral("mkv"));
        ExpectFile(entry->artefact_path, Payload(index));
    }
}

TEST_F(RecordingSegmentPublicationTest, FailedRolloverCommitDoesNotClaimTheNextSourceIsProtected) {
    RecoveryManifestStoreTestPeer::BeforeCommit(store_, [&](const QString& id) {
        if (id == first_manifest_id_)
            return;
        const auto digest = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex();
        const auto path = QDir(store_.StorePath() + QStringLiteral(".entries"))
                              .filePath(QString::fromLatin1(digest) + QStringLiteral(".json"));
        ASSERT_TRUE(QDir().mkpath(path));
    });
    const auto result = TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(),
                                                      &store_, recovery_entries_.at(sources_[0]));
    EXPECT_TRUE(result.completed.has_value());
    EXPECT_FALSE(result.next.has_value());
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().id, first_manifest_id_);
    EXPECT_EQ(entries.front().artefact_path, sources_[0]);
    EXPECT_TRUE(entries.front().finalized);
    for (uint32_t index = 0; index < sources_.size(); ++index)
        ExpectFile(sources_[index], Payload(index));
}

TEST_F(RecordingSegmentPublicationTest, FailedPublicationPreservesTheExistingRolloverTailIds) {
    const auto first = TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(),
                                                     &store_, recovery_entries_.at(sources_[0]));
    ASSERT_TRUE(first.next.has_value());
    const auto second =
        TrackRecordingSegmentRecovery(sources_[1], sources_[2], true, FinalPath(0).toStdWString(), &store_, first.next);
    ASSERT_TRUE(second.next.has_value());
    Remember(first);
    Remember(second);
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) -> std::optional<std::filesystem::path> {
            if (index == 1)
                return std::nullopt;
            return FinalPath(index).toStdWString();
        },
        [&](const auto& source, const auto& destination) { return Move(source, destination); });
    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::DestinationUnavailable);
    EXPECT_EQ(result.published_count, 1u);
    ExpectFile(FinalPath(0), Payload(0));
    ExpectRecoverableTail(1);
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    EXPECT_TRUE(
        std::any_of(entries.begin(), entries.end(), [&](const auto& entry) { return entry.id == first.next->id; }));
    EXPECT_TRUE(
        std::any_of(entries.begin(), entries.end(), [&](const auto& entry) { return entry.id == second.next->id; }));
}

TEST_F(RecordingSegmentPublicationTest, LaterRolloverCanProtectACompletedSourceWithoutAnEarlierEntry) {
    const auto result =
        TrackRecordingSegmentRecovery(sources_[1], sources_[2], true, FinalPath(0).toStdWString(), &store_, {});
    EXPECT_TRUE(result.completed.has_value());
    ASSERT_TRUE(result.next.has_value());
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 3);
    for (uint32_t index = 0; index < sources_.size(); ++index) {
        const auto entry = std::find_if(entries.begin(), entries.end(),
                                        [&](const auto& value) { return value.artefact_path == sources_[index]; });
        ASSERT_NE(entry, entries.end());
        EXPECT_EQ(entry->finalized, index == 1);
        if (index == 2) {
            EXPECT_EQ(entry->id, result.next->id);
        }
    }
}

TEST_F(RecordingSegmentPublicationTest, MissingCommittedEntryIsReportedUnprotectedWhileNextEntrySucceeds) {
    ASSERT_TRUE(store_.Remove(first_manifest_id_));
    EXPECT_TRUE(store_.UpdateFinalized(first_manifest_id_, true));
    const auto result = TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(),
                                                      &store_, recovery_entries_.at(sources_[0]));
    EXPECT_FALSE(result.completed.has_value());
    ASSERT_TRUE(result.next.has_value());
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().id, result.next->id);
    EXPECT_EQ(entries.front().artefact_path, sources_[1]);
    ExpectFile(sources_[0], Payload(0));
}

TEST_F(RecordingSegmentPublicationTest, TombstonedCommittedEntryIsReportedUnprotectedWhileNextEntrySucceeds) {
    ASSERT_TRUE(store_.Remove(first_manifest_id_));
    const QJsonObject entry{{QStringLiteral("id"), first_manifest_id_},
                            {QStringLiteral("artefact_path"), sources_[0]},
                            {QStringLiteral("intended_container"), QStringLiteral("mkv")}};
    const auto bytes = QJsonDocument(QJsonObject{{QStringLiteral("schema_version"), 1},
                                                 {QStringLiteral("entries"), QJsonArray{entry}}})
                           .toJson();
    QFile legacy(store_.StorePath());
    ASSERT_TRUE(legacy.open(QIODevice::WriteOnly));
    ASSERT_EQ(legacy.write(bytes), bytes.size());
    legacy.close();
    ASSERT_TRUE(store_.Remove(first_manifest_id_));
    EXPECT_TRUE(store_.UpdateFinalized(first_manifest_id_, true));
    const auto result = TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(),
                                                      &store_, recovery_entries_.at(sources_[0]));
    EXPECT_FALSE(result.completed.has_value());
    ASSERT_TRUE(result.next.has_value());
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().id, result.next->id);
    EXPECT_EQ(entries.front().artefact_path, sources_[1]);
    ExpectFile(sources_[0], Payload(0));
}

TEST_F(RecordingSegmentPublicationTest, PublicationDoesNotWaitForAnUnrelatedEntryCommit) {
    using namespace std::chrono_literals;
    std::promise<void> entered;
    auto reached_commit = entered.get_future();
    std::promise<void> release;
    const auto released = release.get_future().share();
    const QString unrelated_id = QStringLiteral("retired-recording");
    RecoveryManifestEntry unrelated;
    unrelated.id = unrelated_id;
    unrelated.artefact_path = directory_.filePath(QStringLiteral("retired.mkv.partial"));
    unrelated.intended_container = QStringLiteral("mkv");
    ASSERT_TRUE(store_.Add(unrelated));
    RecoveryManifestStoreTestPeer::BeforeCommit(store_, [&](const QString& id) {
        if (id == unrelated_id) {
            entered.set_value();
            released.wait();
        }
    });
    std::jthread stalled([&] { EXPECT_TRUE(store_.Add(unrelated)); });
    const bool waiting = reached_commit.wait_for(5s) == std::future_status::ready;
    auto publication = std::async(std::launch::async, [&] {
        return PublishRecordingSegments(
            segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
            [&](uint32_t index) { return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()}; },
            [&](const auto& source, const auto& destination) { return Move(source, destination); });
    });
    const bool independent = publication.wait_for(2s) == std::future_status::ready;
    release.set_value();
    stalled.join();
    const auto result = publication.get();
    EXPECT_TRUE(waiting);
    EXPECT_TRUE(independent);
    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::None);
    for (uint32_t index = 0; index < segments_.size(); ++index)
        ExpectFile(FinalPath(index), Payload(index));
}

TEST_F(RecordingSegmentPublicationTest, RolloverDoesNotWaitForAnUnrelatedEntryCommit) {
    using namespace std::chrono_literals;
    std::promise<void> entered;
    auto reached_commit = entered.get_future();
    std::promise<void> release;
    const auto released = release.get_future().share();
    const QString unrelated_id = QStringLiteral("retired-recording");
    RecoveryManifestEntry unrelated;
    unrelated.id = unrelated_id;
    unrelated.artefact_path = directory_.filePath(QStringLiteral("retired.mkv.partial"));
    unrelated.intended_container = QStringLiteral("mkv");
    ASSERT_TRUE(store_.Add(unrelated));
    RecoveryManifestStoreTestPeer::BeforeCommit(store_, [&](const QString& id) {
        if (id == unrelated_id) {
            entered.set_value();
            released.wait();
        }
    });
    std::jthread stalled([&] { EXPECT_TRUE(store_.Add(unrelated)); });
    const bool waiting = reached_commit.wait_for(5s) == std::future_status::ready;
    auto tracking = std::async(std::launch::async, [&] {
        return TrackRecordingSegmentRecovery(sources_[0], sources_[1], true, FinalPath(0).toStdWString(), &store_,
                                             recovery_entries_.at(sources_[0]));
    });
    const bool independent = tracking.wait_for(2s) == std::future_status::ready;
    release.set_value();
    stalled.join();
    const auto result = tracking.get();
    EXPECT_TRUE(waiting);
    EXPECT_TRUE(independent);
    EXPECT_TRUE(result.completed.has_value());
    EXPECT_TRUE(result.next.has_value());
}

TEST_F(RecordingSegmentPublicationTest, MoveFailurePreservesExistingDestinationAndUnpublishedTail) {
    QFile occupied(FinalPath(1));
    ASSERT_TRUE(occupied.open(QIODevice::WriteOnly));
    ASSERT_EQ(occupied.write("unrelated-file"), 14);
    occupied.close();
    size_t moves = 0;
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) { return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()}; },
        [&](const auto& source, const auto& destination) {
            ++moves;
            return Move(source, destination);
        });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::Publication);
    EXPECT_EQ(result.published_count, 1u);
    EXPECT_EQ(result.failed_source_path, sources_[1]);
    EXPECT_EQ(moves, 2u);
    ExpectFile(FinalPath(0), Payload(0));
    ExpectFile(FinalPath(1), "unrelated-file");
    EXPECT_FALSE(QFileInfo::exists(FinalPath(2)));
    ExpectRecoverableTail(1);
}

TEST_F(RecordingSegmentPublicationTest, MissingRecoveryStoreDoesNotResolveOrPublishSources) {
    size_t operations = 0;
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), nullptr, recovery_entries_,
        [&](uint32_t index) {
            ++operations;
            return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()};
        },
        [&](const auto& source, const auto& destination) {
            ++operations;
            return Move(source, destination);
        });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::RecoveryTracking);
    EXPECT_EQ(result.published_count, 0u);
    EXPECT_EQ(result.failed_source_path, sources_.front());
    EXPECT_EQ(operations, 0u);
    EXPECT_EQ(RecoveryManifestStore(store_.StorePath()).Entries().size(), 1);
    for (uint32_t index = 0; index < sources_.size(); ++index)
        ExpectFile(sources_[index], Payload(index));
}

TEST_F(RecordingSegmentPublicationTest, FailedManifestCommitStopsBeforeAnyMoveAndPreservesExistingEntries) {
    RecoveryManifestStoreTestPeer::BeforeCommit(store_, [&](const QString& id) {
        if (id == first_manifest_id_)
            return;
        const auto digest = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex();
        const auto path = QDir(store_.StorePath() + QStringLiteral(".entries"))
                              .filePath(QString::fromLatin1(digest) + QStringLiteral(".json"));
        // A directory at the destination makes QSaveFile's atomic commit fail on both hosts.
        ASSERT_TRUE(QDir().mkpath(path));
    });
    size_t operations = 0;
    const auto result = PublishRecordingSegments(
        segments_, FinalPath(0).toStdWString(), &store_, recovery_entries_,
        [&](uint32_t index) {
            ++operations;
            return std::optional<std::filesystem::path>{FinalPath(index).toStdWString()};
        },
        [&](const auto& source, const auto& destination) {
            ++operations;
            return Move(source, destination);
        });

    EXPECT_EQ(result.failure, RecordingSegmentPublicationFailure::RecoveryTracking);
    EXPECT_EQ(result.published_count, 0u);
    EXPECT_EQ(result.failed_source_path, sources_[1]);
    EXPECT_EQ(operations, 0u);
    const auto entries = RecoveryManifestStore(store_.StorePath()).Entries();
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().id, first_manifest_id_);
    EXPECT_EQ(entries.front().artefact_path, sources_.front());
    for (uint32_t index = 0; index < sources_.size(); ++index) {
        ExpectFile(sources_[index], Payload(index));
        EXPECT_FALSE(QFileInfo::exists(FinalPath(index)));
    }
}

} // namespace
} // namespace exosnap
