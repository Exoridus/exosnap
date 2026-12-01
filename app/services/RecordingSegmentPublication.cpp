#include "RecordingSegmentPublication.h"

#include "diagnostics/AppLog.h"
#include "models/CompletedRecording.h"
#include "settings/RecoveryManifestStore.h"

#include <QDateTime>
#include <QString>
#include <QStringLiteral>
#include <QUuid>
#include <Qt>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace exosnap {
namespace {

RecoveryManifestEntry NewSegmentRecoveryEntry(const QString& source_path, const std::filesystem::path& output_path) {
    RecoveryManifestEntry entry;
    entry.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entry.artefact_path = source_path;
    entry.intended_container = QStringLiteral("mkv");
    entry.final_output_path = QString::fromStdWString(output_path.wstring());
    entry.final_output_is_preferred = true;
    entry.started_at = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    return entry;
}

} // namespace

RecordingSegmentRecoveryResult TrackRecordingSegmentRecovery(const QString& source_path, const QString& next_path,
                                                             bool finalized, const std::filesystem::path& output_path,
                                                             RecoveryManifestStore* recovery_store,
                                                             std::optional<RecoveryManifestEntry> current) {
    RecordingSegmentRecoveryResult result;
    if (!recovery_store)
        return result;
    if (!current || (current->artefact_path == source_path && !current->id.isEmpty())) {
        // A missing snapshot after an earlier failed Add can be established here.
        // A known snapshot still needs a successful commit; it is not proof of protection.
        auto entry = current ? *current : NewSegmentRecoveryEntry(source_path, output_path);
        entry.finalized = finalized;
        const bool committed =
            current ? recovery_store->UpdateFinalizedIfPresent(entry.id, finalized) : recovery_store->Add(entry);
        if (committed)
            result.completed = entry;
    }
    if (!next_path.isEmpty()) {
        const auto entry = NewSegmentRecoveryEntry(next_path, output_path);
        if (recovery_store->Add(entry))
            result.next = entry;
    }
    return result;
}

RecordingSegmentPublicationResult PublishRecordingSegments(
    std::span<CompletedRecordingSegment> segments, const std::filesystem::path& output_path,
    RecoveryManifestStore* recovery_store, const std::map<QString, RecoveryManifestEntry>& tracked_entries,
    const std::function<std::optional<std::filesystem::path>(uint32_t)>& resolve_destination,
    const std::function<bool(const std::filesystem::path&, const std::filesystem::path&)>& publish) {
    RecordingSegmentPublicationResult result;
    if (segments.empty())
        return result;
    if (!recovery_store)
        return {RecordingSegmentPublicationFailure::RecoveryTracking, 0, segments.front().file_path};

    std::vector<QString> manifest_ids;
    manifest_ids.reserve(segments.size());
    // Rollover already protects its sources individually. Preserve those ids,
    // including the active tail, while repairing missing tracking before any move.
    for (const auto& segment : segments) {
        const auto prior = tracked_entries.find(segment.file_path);
        RecoveryManifestEntry entry = prior != tracked_entries.end() &&
                                              prior->second.artefact_path == segment.file_path &&
                                              !prior->second.id.isEmpty()
                                          ? prior->second
                                          : NewSegmentRecoveryEntry(segment.file_path, output_path);
        entry.artefact_path = segment.file_path;
        entry.intended_container = QStringLiteral("mkv");
        // This is a recovery naming preference, never ownership of the destination.
        // Recovery selects an unused name even if an earlier segment already occupies it.
        if (entry.final_output_path.isEmpty())
            entry.final_output_path = QString::fromStdWString(output_path.wstring());
        entry.final_output_is_preferred = true;
        if (entry.started_at.isEmpty())
            entry.started_at = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        entry.finalized = segment.succeeded;
        if (!recovery_store->Add(entry))
            return {RecordingSegmentPublicationFailure::RecoveryTracking, 0, segment.file_path};
        manifest_ids.push_back(entry.id);
    }

    for (auto& segment : segments) {
        const auto destination = resolve_destination(segment.index);
        if (!destination) {
            result.failure = RecordingSegmentPublicationFailure::DestinationUnavailable;
            result.failed_source_path = segment.file_path;
            return result;
        }
        if (!publish(std::filesystem::path(segment.file_path.toStdWString()), *destination)) {
            result.failure = RecordingSegmentPublicationFailure::Publication;
            result.failed_source_path = segment.file_path;
            return result;
        }
        segment.file_path = QString::fromStdWString(destination->wstring());
        segment.edit_master_path = segment.file_path;
        if (!recovery_store->Remove(manifest_ids[result.published_count]))
            diagnostics::AppLog::warning(
                QStringLiteral("recovery.manifest"),
                QStringLiteral("Could not remove the recovery entry for published recording segment: %1")
                    .arg(segment.file_path));
        ++result.published_count;
    }
    return result;
}

} // namespace exosnap
