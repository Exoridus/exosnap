#pragma once

#include <QString>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>

namespace exosnap {

struct CompletedRecordingSegment;
class RecoveryManifestStore;

enum class RecordingSegmentPublicationFailure { None, RecoveryTracking, DestinationUnavailable, Publication };

struct RecordingSegmentPublicationResult {
    RecordingSegmentPublicationFailure failure = RecordingSegmentPublicationFailure::None;
    size_t published_count = 0;
    QString failed_source_path;
};

// Every finalized source is registered before the first publication. Tracking
// failure stops before any publication and preserves the source files and existing entries.
// Once tracking succeeds, a destination or publication failure leaves the unpublished
// tail discoverable. Successful publication retires only its own entry; the sequence
// of media publications is not an atomic transaction.
[[nodiscard]] RecordingSegmentPublicationResult PublishRecordingSegments(
    std::span<CompletedRecordingSegment> segments, const std::filesystem::path& output_path,
    RecoveryManifestStore* recovery_store, const QString& first_manifest_id,
    const std::function<std::optional<std::filesystem::path>(uint32_t)>& resolve_destination,
    const std::function<bool(const std::filesystem::path&, const std::filesystem::path&)>& publish);

} // namespace exosnap
