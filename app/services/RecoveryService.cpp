#include "RecoveryService.h"

#include "services/AtomicFileOps.h"
#include "services/MediaMetadataPublication.h"

#include <exosnap/engine/mp4_remuxer.h>

#include <QDir>
#include <QFileInfo>

#include <string>
#include <utility>

#include "diagnostics/AppLog.h"

namespace exosnap {
namespace {

// Build a no-op or wrapping RemuxProgressCallback from the caller's bool-returning lambda.
exosnap::engine::RemuxProgressCallback WrapProgress(std::function<bool(float)> cb) {
    if (!cb)
        return exosnap::engine::RemuxNoopCallback();
    return [cb = std::move(cb)](float f) -> bool { return cb(f); };
}

// Derive a stem name for the output file from the manifest entry.
// Prefer the final_output_path stem (the recording's intended filename without extension);
// fall back to the artefact stem with the live-artifact suffix stripped.
std::wstring DeriveStemFromEntry(const RecoveryManifestEntry& entry) {
    if (!entry.final_output_path.isEmpty()) {
        std::filesystem::path p(entry.final_output_path.toStdWString());
        if (p.extension() == L".tmp" || p.extension() == L".partial")
            p.replace_extension(L"");
        return p.stem().wstring();
    }
    std::filesystem::path artefact(entry.artefact_path.toStdWString());
    if (artefact.extension() == L".tmp" || artefact.extension() == L".partial")
        artefact.replace_extension(L"");
    return artefact.stem().wstring();
}

// Once the media action has succeeded a retry could act on a different file.
// A later scan can retire a remaining entry when the source is missing.
void RetireEntry(RecoveryManifestStore& store, const QString& id) {
    if (!store.Remove(id))
        diagnostics::AppLog::warning(QStringLiteral("recovery"), QStringLiteral("Could not retire recovery entry."));
}

bool ConfirmedMissing(const std::filesystem::path& path, const std::filesystem::file_status& status) {
    std::error_code error;
    return status.type() == std::filesystem::file_type::not_found &&
           std::filesystem::is_directory(path.parent_path(), error);
}

} // namespace

RecoveryService::RecoveryService(RecoveryManifestStore& store) : store_(store) {
}

void RecoveryService::SetFallbackOutputFolder(const QString& folder) {
    fallback_output_folder_ = folder;
}

// Resolve the destination folder from the manifest entry with fallback logic:
//   1. Use the stored folder (parent of final_output_path) if it exists.
//   2. Fall back to fallback_output_folder_ if set and the directory exists.
//   3. Last resort: artefact parent directory.
std::filesystem::path RecoveryService::ResolveDestinationFolder(const RecoveryManifestEntry& entry) const {
    std::error_code error;
    // (1) Prefer the folder recorded in the manifest.
    if (!entry.final_output_path.isEmpty()) {
        const std::filesystem::path stored_dir =
            std::filesystem::path(entry.final_output_path.toStdWString()).parent_path();
        if (!stored_dir.empty() && std::filesystem::is_directory(stored_dir, error))
            return stored_dir;
    }

    // (2) Configured fallback (current output directory from settings).
    if (!fallback_output_folder_.isEmpty()) {
        const std::filesystem::path fallback(fallback_output_folder_.toStdWString());
        if (!fallback.empty() && std::filesystem::is_directory(fallback, error))
            return fallback;
    }

    // (3) Artefact parent as last resort.
    return std::filesystem::path(entry.artefact_path.toStdWString()).parent_path();
}

QVector<RecoveryCandidate> RecoveryService::Scan() {
    if (const auto error = RecoverInterruptedMediaPublications(); !error.empty())
        diagnostics::AppLog::warning(QStringLiteral("recovery.publication"), QString::fromStdString(error));
    const auto entries = store_.Load();
    QVector<RecoveryCandidate> candidates;
    candidates.reserve(entries.size());
    for (const auto& entry : entries) {
        const auto path = QFileInfo(entry.artefact_path).filesystemAbsoluteFilePath();
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        // Missing volumes, inaccessible folders and failed size queries do
        // not establish that the valuable source is gone.
        if (ConfirmedMissing(path, status)) {
            RetireEntry(store_, entry.id);
            continue;
        }
        if (error || !std::filesystem::is_regular_file(status))
            continue;
        const auto bytes = std::filesystem::file_size(path, error);
        if (error)
            continue;
        if (!bytes) {
            RetireEntry(store_, entry.id);
            continue;
        }
        candidates.append(RecoveryCandidate{entry, static_cast<qint64>(bytes)});
    }
    return candidates;
}

RecoveryActionResult RecoveryService::Finish(const RecoveryManifestEntry& entry,
                                             std::function<bool(float)> progress_cb) {
    const std::filesystem::path artefact(entry.artefact_path.toStdWString());
    std::error_code source_error;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(artefact, source_error)))
        return {false, "Recovery source is unavailable or not a regular file."};
    const auto identity = RecoverySourceIdentity(artefact);
    const auto retire_source = [&](const std::filesystem::path& remux_target = {}) {
        std::error_code error;
        if ((!remux_target.empty() && (std::filesystem::equivalent(artefact, remux_target, error) || error)) ||
            !RetireRecoverySource(artefact, identity))
            diagnostics::AppLog::warning(QStringLiteral("recovery"),
                                         QStringLiteral("Could not retire recovery source."));
    };
    const std::filesystem::path dest_folder = ResolveDestinationFolder(entry);
    const std::wstring stem = DeriveStemFromEntry(entry);

    const bool is_mp4 = (entry.intended_container.toLower() == QStringLiteral("mp4"));

    // Only the exact recorded destination can own a stale remux output.
    // A name chosen from free space can be taken before publication.
    const auto resolve_remux_target = [&](const std::filesystem::path& preferred) {
        // Never publish over the recovery source. If manifest cleanup fails,
        // a later scan would offer the finished recording itself for deletion.
        std::error_code error;
        const auto status = std::filesystem::symlink_status(preferred, error);
        const bool distinct = status.type() == std::filesystem::file_type::not_found ||
                              (std::filesystem::is_regular_file(status) &&
                               !std::filesystem::equivalent(preferred, artefact, error) && !error);
        const bool owned = distinct && !PathsEqual(preferred, artefact) && !entry.final_output_is_preferred &&
                           !entry.final_output_path.isEmpty() &&
                           PathsEqual(preferred, std::filesystem::path(entry.final_output_path.toStdWString()));
        return std::pair{owned ? preferred : ResolveUniqueOutputPath(preferred), owned};
    };

    if (!is_mp4) {
        // MKV-intended path.
        const std::filesystem::path preferred = dest_folder / (stem + L".mkv");

        if (entry.finalized) {
            if (identity.isEmpty())
                return {false, "Cannot identify completed recovery media."};
            const auto target = ResolveUniqueOutputPath(preferred);
            if (target.empty())
                return {false, "Cannot select an unused recovery destination."};
            const auto staging = MakeSiblingTempPath(target);
            if (const auto error = StageCompletedMediaForPublication(artefact, staging))
                return {false, "Cannot stage completed recovery media (Win32 error " + std::to_string(error) + ")"};
            std::string metadata_error;
            const bool staged = StageMarkerSidecarForPublication(
                staging, target, ReadMarkerSidecar(DeriveMarkerSidecarPath(artefact)), metadata_error, std::nullopt,
                [&] { return !progress_cb || progress_cb(0.99f); });
            // Metadata callbacks can replace the link. Neither publish nor clean up a different file.
            if (RecoverySourceIdentity(staging) != identity)
                return {false, "Completed recovery staging file changed."};
            if (!staged) {
                (void)DescribeFailedStagingRemoval(staging);
                return {false, metadata_error};
            }
            if (const auto error = PublishMediaAndIdentitySidecar(staging, target, false)) {
                if (RecoverySourceIdentity(staging) == identity)
                    (void)DescribeFailedStagingRemoval(staging);
                return {false, "Cannot publish completed recovery media (Win32 error " + std::to_string(error) + ")"};
            }
            if (RecoverySourceIdentity(target) != identity)
                return {false, "Published recovery media does not match the source."};
            retire_source();
            RetireEntry(store_, entry.id);
            diagnostics::AppLog::info(QStringLiteral("recovery"),
                                      QStringLiteral("Finish(mkv/rename) id=%1 → %2")
                                          .arg(entry.id, QString::fromStdWString(target.wstring())));
            return {true, {}};
        }

        // Not finalized — repair-remux via libavformat matroska muxer. Write to a
        // sibling temp and only atomically publish it at the target on success, so a
        // crash during the repair leaves the target path untouched rather than a
        // half-written MKV.
        const auto [repair_target, replace] = resolve_remux_target(preferred);
        if (repair_target.empty())
            return {false, "Cannot select an unused recovery destination."};
        const std::filesystem::path temp = MakeSiblingTempPath(repair_target);
        const auto result = exosnap::engine::RemuxToMkv(artefact, temp, WrapProgress(progress_cb));
        MetadataCompanionPublicationGuard companion_guard(result.created_metadata_companions);
        if (!result.success) {
            // The repair did not complete cleanly — the artefact (the original,
            // possibly-unfinalized MKV) is the only trustworthy recording and
            // must be kept. Remove the abandoned temp so it is never mistaken for a
            // real result; the user-visible target path was never touched.
            if (const std::string left = DescribeFailedStagingRemoval(temp); !left.empty())
                diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(left));
            return {false, result.message};
        }

        std::string metadata_error;
        if (!StageMarkerSidecarForPublication(temp, repair_target, ReadMarkerSidecar(DeriveMarkerSidecarPath(artefact)),
                                              metadata_error, std::nullopt,
                                              [&] { return !progress_cb || progress_cb(0.99f); })) {
            (void)DescribeFailedStagingRemoval(temp);
            return {false, metadata_error};
        }
        if (const unsigned long move_err = PublishMediaAndIdentitySidecar(temp, repair_target, replace);
            move_err != 0) {
            if (const std::string left = DescribeFailedStagingRemoval(temp); !left.empty())
                diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(left));
            const std::string msg = "Atomic move to final output failed (Win32 error " + std::to_string(move_err) + ")";
            diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(msg));
            return {false, msg};
        }

        companion_guard.Commit();
        retire_source(repair_target);
        RetireEntry(store_, entry.id);
        diagnostics::AppLog::info(QStringLiteral("recovery"),
                                  QStringLiteral("Finish(mkv/remux) id=%1 → %2")
                                      .arg(entry.id, QString::fromStdWString(repair_target.wstring())));
        return {true, {}};
    }

    // MP4-intended path (finalized or not — we always remux MKV → MP4).
    //
    // Remux to a sibling temp on the target's own volume, then atomically rename it
    // onto the target. A kill/powerloss mid-remux leaves only the ".tmp" staging file - the
    // user-visible target path never holds a half-written MP4.
    const std::filesystem::path preferred = dest_folder / (stem + L".mp4");
    const auto [target, replace] = resolve_remux_target(preferred);
    if (target.empty())
        return {false, "Cannot select an unused recovery destination."};
    const std::filesystem::path temp = MakeSiblingTempPath(target);

    const auto result = exosnap::engine::RemuxToProgressiveMp4(artefact, temp, WrapProgress(progress_cb));
    MetadataCompanionPublicationGuard companion_guard(result.created_metadata_companions);
    if (!result.success) {
        // The remux did not complete cleanly — the artefact (playable MKV) is the
        // only trustworthy recording and must be kept. Remove the abandoned temp; the
        // target path was never touched (any pre-existing stale file stays as it was).
        if (const std::string left = DescribeFailedStagingRemoval(temp); !left.empty())
            diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(left));
        return {false, result.message};
    }

    std::string metadata_error;
    if (!StageMarkerSidecarForPublication(temp, target, ReadMarkerSidecar(DeriveMarkerSidecarPath(artefact)),
                                          metadata_error, std::nullopt,
                                          [&] { return !progress_cb || progress_cb(0.99f); })) {
        (void)DescribeFailedStagingRemoval(temp);
        return {false, metadata_error};
    }
    if (const unsigned long move_err = PublishMediaAndIdentitySidecar(temp, target, replace); move_err != 0) {
        if (const std::string left = DescribeFailedStagingRemoval(temp); !left.empty())
            diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(left));
        const std::string msg = "Atomic move to final output failed (Win32 error " + std::to_string(move_err) + ")";
        diagnostics::AppLog::warning(QStringLiteral("recovery"), QString::fromStdString(msg));
        return {false, msg};
    }

    companion_guard.Commit();
    retire_source(target);
    RetireEntry(store_, entry.id);
    diagnostics::AppLog::info(
        QStringLiteral("recovery"),
        QStringLiteral("Finish(mp4) id=%1 → %2").arg(entry.id, QString::fromStdWString(target.wstring())));
    return {true, {}};
}

// Legacy alias: Keep as MKV.
RecoveryActionResult RecoveryService::KeepAsMkv(const RecoveryManifestEntry& entry,
                                                std::function<bool(float)> progress_cb) {
    // Treat as Finish for an MKV-intended entry regardless of intended_container in the
    // stored manifest — this alias preserves existing test behaviour.
    RecoveryManifestEntry mkv_entry = entry;
    mkv_entry.intended_container = QStringLiteral("mkv");
    return Finish(mkv_entry, std::move(progress_cb));
}

// Legacy alias: Export as MP4.
RecoveryActionResult RecoveryService::ExportAsMp4(const RecoveryManifestEntry& entry,
                                                  std::function<bool(float)> progress_cb) {
    RecoveryManifestEntry mp4_entry = entry;
    mp4_entry.intended_container = QStringLiteral("mp4");
    return Finish(mp4_entry, std::move(progress_cb));
}

RecoveryActionResult RecoveryService::Discard(const RecoveryManifestEntry& entry) {
    const std::filesystem::path artefact(entry.artefact_path.toStdWString());

    std::error_code error;
    const auto status = std::filesystem::symlink_status(artefact, error);
    if (!ConfirmedMissing(artefact, status)) {
        if (error || !std::filesystem::is_regular_file(status))
            return {false, "Recovery source is unavailable or not a regular file."};
        std::filesystem::remove(artefact, error);
        if (error)
            return {false, "Delete failed: " + error.message()};
    }
    RetireEntry(store_, entry.id);
    diagnostics::AppLog::info(QStringLiteral("recovery"),
                              QStringLiteral("Discard id=%1 path=%2").arg(entry.id, entry.artefact_path));
    return {true, {}};
}

// static
std::filesystem::path RecoveryService::ResolveUniqueOutputPath(const std::filesystem::path& preferred) {
    std::error_code error;
    if (!MediaPublicationPathOccupied(preferred, error) && !error)
        return preferred;

    const auto parent = preferred.parent_path();
    const auto stem = preferred.stem().wstring();
    const auto ext = preferred.extension().wstring();
    for (int n = 2; !error && n < 1000; ++n) {
        const auto candidate = parent / (stem + L" (" + std::to_wstring(n) + L")" + ext);
        if (!MediaPublicationPathOccupied(candidate, error) && !error)
            return candidate;
    }
    return {};
}

} // namespace exosnap
