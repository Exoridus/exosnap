#pragma once

#include "settings/RecoveryManifestStore.h"

#include <QString>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>

namespace exosnap {

struct CompletedRecordingSegment;

enum class RecordingSegmentPublicationFailure { None, RecoveryTracking, DestinationUnavailable, Publication };

struct RecordingSegmentPublicationResult {
    RecordingSegmentPublicationFailure failure = RecordingSegmentPublicationFailure::None;
    size_t published_count = 0;
    QString failed_source_path;
};

struct RecordingSegmentRecoveryResult {
    std::optional<RecoveryManifestEntry> completed;
    std::optional<RecoveryManifestEntry> next;
};

// For MKV/WebM callbacks, current is this recording's owned snapshot from an earlier commit.
// Each entry is updated directly, without scanning or waiting on other recordings' entries.
// A failed commit returns no record for that source and never discards source files.
[[nodiscard]] RecordingSegmentRecoveryResult
TrackRecordingSegmentRecovery(const QString& source_path, const QString& next_path, bool finalized,
                              const std::filesystem::path& output_path, RecoveryManifestStore* recovery_store,
                              std::optional<RecoveryManifestEntry> current);

// Owned snapshots preserve identity and metadata; they are not proof of durable protection.
// Every finalized source is committed again before the first publication. Tracking failure stops
// before any publication and preserves source files and existing entries. Once tracking succeeds,
// a destination or publication failure leaves the unpublished tail discoverable. Successful
// publication retires only its own entry; the media publications are not an atomic transaction.
[[nodiscard]] RecordingSegmentPublicationResult PublishRecordingSegments(
    std::span<CompletedRecordingSegment> segments, const std::filesystem::path& output_path,
    RecoveryManifestStore* recovery_store, const std::map<QString, RecoveryManifestEntry>& tracked_entries,
    const std::function<std::optional<std::filesystem::path>(uint32_t)>& resolve_destination,
    const std::function<bool(const std::filesystem::path&, const std::filesystem::path&)>& publish);

} // namespace exosnap
