#include "RecordingSegmentPublication.h"

#include "diagnostics/AppLog.h"
#include "models/CompletedRecording.h"
#include "settings/RecoveryManifestStore.h"

#include <QDateTime>
#include <QString>
#include <QUuid>
#include <Qt>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace exosnap {

RecordingSegmentPublicationResult PublishRecordingSegments(
    std::span<CompletedRecordingSegment> segments, const std::filesystem::path& output_path,
    RecoveryManifestStore* recovery_store, const QString& first_manifest_id,
    const std::function<std::optional<std::filesystem::path>(uint32_t)>& resolve_destination,
    const std::function<bool(const std::filesystem::path&, const std::filesystem::path&)>& publish) {
    RecordingSegmentPublicationResult result;
    if (segments.empty())
        return result;
    if (!recovery_store)
        return {RecordingSegmentPublicationFailure::RecoveryTracking, 0, segments.front().file_path};

    const auto existing = recovery_store->Entries();
    std::vector<QString> manifest_ids;
    manifest_ids.reserve(segments.size());
    // The original session entry only names segment zero. Protect every source
    // before renaming that file, so recovery never relies on an orphaned entry.
    for (const auto& segment : segments) {
        RecoveryManifestEntry entry;
        if (segment.index == 0 && !first_manifest_id.isEmpty()) {
            const auto prior = std::find_if(existing.begin(), existing.end(),
                                            [&](const auto& value) { return value.id == first_manifest_id; });
            if (prior != existing.end())
                entry = *prior;
            entry.id = first_manifest_id;
        } else {
            entry.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        }
        entry.artefact_path = segment.file_path;
        entry.intended_container = QStringLiteral("mkv");
        // This is a recovery naming preference, never ownership of the destination.
        // Recovery selects an unused name even if an earlier segment already occupies it.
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
