#include "RecordingHistoryStore.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>

#include "diagnostics/AppLog.h"
#include "models/MarkerSidecar.h"
#include "settings/ConfigPaths.h"

#include <algorithm>
#include <limits>

namespace exosnap {
namespace {

// Milliseconds are written as signed JSON integers. Check the actual
// floating-point conversion, including rounding at the upper boundary.
bool CanSerializeDuration(double seconds) {
    return seconds >= 0 && seconds * 1000.0 < static_cast<double>((std::numeric_limits<qint64>::max)());
}

qint64 OptionalCount(const QJsonValue& value) {
    return value.isUndefined() ? 0 : value.toInteger(-1);
}

// ---- Serialization helpers ----

QString CodecToString(exosnap::engine::Container c) {
    switch (c) {
    case exosnap::engine::Container::WebM:
        return QStringLiteral("webm");
    case exosnap::engine::Container::Matroska:
        return QStringLiteral("mkv");
    case exosnap::engine::Container::Mp4:
        return QStringLiteral("mp4");
    }
    return QString();
}

std::optional<exosnap::engine::Container> StringToContainer(const QString& s) {
    const QString lower = s.trimmed().toLower();
    if (lower == QStringLiteral("webm"))
        return exosnap::engine::Container::WebM;
    if (lower == QStringLiteral("mkv") || lower == QStringLiteral("matroska"))
        return exosnap::engine::Container::Matroska;
    if (lower == QStringLiteral("mp4"))
        return exosnap::engine::Container::Mp4;
    return std::nullopt;
}

QString VideoCodecToString(exosnap::engine::VideoCodec c) {
    switch (c) {
    case exosnap::engine::VideoCodec::Av1:
        return QStringLiteral("av1");
    case exosnap::engine::VideoCodec::H264:
        return QStringLiteral("h264");
    case exosnap::engine::VideoCodec::Hevc:
        return QStringLiteral("hevc");
    }
    return QString();
}

std::optional<exosnap::engine::VideoCodec> StringToVideoCodec(const QString& s) {
    const QString lower = s.trimmed().toLower();
    if (lower == QStringLiteral("av1"))
        return exosnap::engine::VideoCodec::Av1;
    if (lower == QStringLiteral("h264"))
        return exosnap::engine::VideoCodec::H264;
    if (lower == QStringLiteral("hevc") || lower == QStringLiteral("h265"))
        return exosnap::engine::VideoCodec::Hevc;
    return std::nullopt;
}

QString AudioCodecToString(exosnap::engine::AudioCodec c) {
    switch (c) {
    case exosnap::engine::AudioCodec::Aac:
        return QStringLiteral("aac");
    case exosnap::engine::AudioCodec::Opus:
        return QStringLiteral("opus");
    case exosnap::engine::AudioCodec::Pcm:
        return QStringLiteral("pcm");
    case exosnap::engine::AudioCodec::Flac:
        return QStringLiteral("flac");
    }
    return QString();
}

std::optional<exosnap::engine::AudioCodec> StringToAudioCodec(const QString& s) {
    const QString lower = s.trimmed().toLower();
    if (lower == QStringLiteral("aac"))
        return exosnap::engine::AudioCodec::Aac;
    if (lower == QStringLiteral("opus"))
        return exosnap::engine::AudioCodec::Opus;
    if (lower == QStringLiteral("pcm"))
        return exosnap::engine::AudioCodec::Pcm;
    if (lower == QStringLiteral("flac"))
        return exosnap::engine::AudioCodec::Flac;
    return std::nullopt;
}

std::optional<RecordingMarkerType> StringToMarkerType(const QString& s) {
    const QString lower = s.trimmed().toLower();
    if (lower == QStringLiteral("general"))
        return RecordingMarkerType::General;
    if (lower == QStringLiteral("cut"))
        return RecordingMarkerType::Cut;
    if (lower == QStringLiteral("highlight"))
        return RecordingMarkerType::Highlight;
    return std::nullopt;
}

// ---- Serialize ----

QJsonObject SegmentToJson(const CompletedRecordingSegment& seg) {
    QJsonObject obj;
    obj[QStringLiteral("path")] = seg.file_path;
    obj[QStringLiteral("index")] = static_cast<qint64>(seg.index);
    obj[QStringLiteral("sessionStartMs")] = static_cast<qint64>(seg.session_start_ms);
    obj[QStringLiteral("durationMs")] = static_cast<qint64>(seg.duration_seconds * 1000.0);
    obj[QStringLiteral("fileSizeBytes")] = seg.file_size_bytes;
    obj[QStringLiteral("succeeded")] = seg.succeeded;
    obj[QStringLiteral("editMasterPath")] = seg.edit_master_path;
    obj[QStringLiteral("sessionStartNs")] = QString::number(seg.session_start_ns);
    obj[QStringLiteral("durationNs")] = QString::number(seg.duration_ns);
    return obj;
}

// Returns false when a segment object is structurally invalid (missing/empty
// path or negative numerics). A false here drops just this segment, never the
// whole recording.
bool ValidateSegment(const QJsonObject& obj, CompletedRecordingSegment& out) {
    if (!obj.contains(QStringLiteral("path")) || !obj[QStringLiteral("path")].isString())
        return false;
    out.file_path = obj[QStringLiteral("path")].toString().trimmed();
    if (out.file_path.isEmpty())
        return false;

    const auto index = OptionalCount(obj.value(QStringLiteral("index")));
    const auto start = OptionalCount(obj.value(QStringLiteral("sessionStartMs")));
    const auto duration = OptionalCount(obj.value(QStringLiteral("durationMs")));
    out.file_size_bytes = OptionalCount(obj.value(QStringLiteral("fileSizeBytes")));
    if (index < 0 || index > UINT32_MAX || start < 0 || duration < 0 || out.file_size_bytes < 0)
        return false;
    out.index = static_cast<uint32_t>(index);
    out.session_start_ms = static_cast<uint64_t>(start);
    out.duration_seconds = static_cast<double>(duration) / 1000.0;
    if (!CanSerializeDuration(out.duration_seconds))
        return false;
    out.succeeded = obj.value(QStringLiteral("succeeded")).toBool(true);
    out.edit_master_path = obj.value(QStringLiteral("editMasterPath")).toString();
    for (const auto& field : {QStringLiteral("sessionStartNs"), QStringLiteral("durationNs")}) {
        const auto value = obj.value(field);
        if (value.isUndefined())
            continue;
        bool valid = false;
        const auto ns = value.toString().toULongLong(&valid);
        if (!valid)
            return false;
        if (field == QStringLiteral("sessionStartNs"))
            out.session_start_ns = ns;
        else
            out.duration_ns = ns;
    }
    return true;
}

QJsonObject RecordingToJson(const CompletedRecording& rec) {
    QJsonObject obj;
    obj[QStringLiteral("path")] = rec.file_path;
    obj[QStringLiteral("displayName")] = rec.display_name;
    obj[QStringLiteral("fileSizeBytes")] = rec.file_size_bytes;
    obj[QStringLiteral("durationMs")] = static_cast<qint64>(rec.duration_seconds * 1000.0);
    obj[QStringLiteral("sourceWidth")] = static_cast<int>(rec.source_width);
    obj[QStringLiteral("sourceHeight")] = static_cast<int>(rec.source_height);
    obj[QStringLiteral("outputWidth")] = static_cast<int>(rec.output_width);
    obj[QStringLiteral("outputHeight")] = static_cast<int>(rec.output_height);
    obj[QStringLiteral("frameRateNum")] = static_cast<int>(rec.frame_rate_num);
    obj[QStringLiteral("frameRateDen")] = static_cast<int>(rec.frame_rate_den);
    obj[QStringLiteral("cfr")] = rec.cfr;
    obj[QStringLiteral("container")] = CodecToString(rec.container);
    obj[QStringLiteral("videoCodec")] = VideoCodecToString(rec.video_codec);
    obj[QStringLiteral("audioCodec")] = AudioCodecToString(rec.audio_codec);
    obj[QStringLiteral("isDisplayTarget")] = rec.is_display_target;
    obj[QStringLiteral("createdAt")] =
        rec.completed_at.isValid() ? rec.completed_at.toString(Qt::ISODateWithMs) : QString();
    if (!rec.segments.empty()) {
        QJsonArray segs;
        for (const auto& seg : rec.segments)
            segs.append(SegmentToJson(seg));
        obj[QStringLiteral("segments")] = segs;
    }
    // Markers (VR-006): without these the marker summary silently disappears
    // from restored history entries even though the sidecar file still exists.
    if (!rec.markers.empty()) {
        QJsonArray markers;
        for (const auto& m : rec.markers) {
            QJsonObject mo;
            mo[QStringLiteral("timeMs")] = static_cast<qint64>(m.time_ms);
            mo[QStringLiteral("type")] = QLatin1StringView(RecordingMarkerTypeToString(m.type));
            mo[QStringLiteral("label")] = QString::fromStdString(m.label);
            markers.append(mo);
        }
        obj[QStringLiteral("markers")] = markers;
    }
    if (!rec.marker_sidecar_path.isEmpty())
        obj[QStringLiteral("markerSidecarPath")] = rec.marker_sidecar_path;
    return obj;
}

// ---- Deserialize / Validate ----

bool ValidateCompletedRecording(const QJsonObject& obj, CompletedRecording& out) {
    // Path is required
    if (!obj.contains(QStringLiteral("path")) || !obj[QStringLiteral("path")].isString())
        return false;
    out.file_path = obj[QStringLiteral("path")].toString().trimmed();
    if (out.file_path.isEmpty())
        return false;

    // Display name (optional)
    if (obj.contains(QStringLiteral("displayName")))
        out.display_name = obj[QStringLiteral("displayName")].toString();

    out.file_size_bytes = OptionalCount(obj.value(QStringLiteral("fileSizeBytes")));
    const auto duration = OptionalCount(obj.value(QStringLiteral("durationMs")));
    out.duration_seconds = static_cast<double>(duration) / 1000.0;
    if (out.file_size_bytes < 0 || !CanSerializeDuration(out.duration_seconds))
        return false;

    // Resolution fields
    auto readUint = [&](const char* key, uint32_t& target) -> bool {
        if (!obj.contains(QLatin1StringView(key)))
            return true;
        const QJsonValue& val = obj[QLatin1StringView(key)];
        if (!val.isDouble())
            return false;
        double v = val.toDouble();
        if (v < 0.0 || v > static_cast<double>(UINT32_MAX))
            return false;
        target = static_cast<uint32_t>(v);
        return true;
    };

    if (!readUint("sourceWidth", out.source_width))
        return false;
    if (!readUint("sourceHeight", out.source_height))
        return false;
    if (!readUint("outputWidth", out.output_width))
        return false;
    if (!readUint("outputHeight", out.output_height))
        return false;
    if (!readUint("frameRateNum", out.frame_rate_num))
        return false;
    if (!readUint("frameRateDen", out.frame_rate_den))
        return false;

    // CFR
    if (obj.contains(QStringLiteral("cfr")))
        out.cfr = obj[QStringLiteral("cfr")].toBool();

    // Container enum
    if (obj.contains(QStringLiteral("container"))) {
        auto c = StringToContainer(obj[QStringLiteral("container")].toString());
        if (!c.has_value())
            return false;
        out.container = *c;
    }

    // Video codec enum
    if (obj.contains(QStringLiteral("videoCodec"))) {
        auto v = StringToVideoCodec(obj[QStringLiteral("videoCodec")].toString());
        if (!v.has_value())
            return false;
        out.video_codec = *v;
    }

    // Audio codec enum
    if (obj.contains(QStringLiteral("audioCodec"))) {
        auto a = StringToAudioCodec(obj[QStringLiteral("audioCodec")].toString());
        if (!a.has_value())
            return false;
        out.audio_codec = *a;
    }

    // Display target
    if (obj.contains(QStringLiteral("isDisplayTarget")))
        out.is_display_target = obj[QStringLiteral("isDisplayTarget")].toBool();

    // Timestamp
    if (obj.contains(QStringLiteral("createdAt"))) {
        QString ts = obj[QStringLiteral("createdAt")].toString().trimmed();
        if (!ts.isEmpty()) {
            QDateTime parsed = QDateTime::fromString(ts, Qt::ISODateWithMs);
            if (!parsed.isValid()) {
                parsed = QDateTime::fromString(ts, Qt::ISODate);
            }
            if (!parsed.isValid())
                return false;
            out.completed_at = parsed;
        }
    }

    // Segments (v2). A single invalid segment is skipped; the rest (and the
    // recording) survive. Missing/empty array => legacy single-file recording.
    if (obj.contains(QStringLiteral("segments")) && obj[QStringLiteral("segments")].isArray()) {
        const QJsonArray segs = obj[QStringLiteral("segments")].toArray();
        int skipped_segments = 0;
        for (const QJsonValue& sv : segs) {
            if (!sv.isObject()) {
                ++skipped_segments;
                continue;
            }
            CompletedRecordingSegment seg;
            if (ValidateSegment(sv.toObject(), seg))
                out.segments.push_back(std::move(seg));
            else
                ++skipped_segments;
        }
        if (skipped_segments > 0) {
            diagnostics::AppLog::warning(
                QStringLiteral("history.store"),
                QStringLiteral("Skipped %1 invalid segment(s) in a recording entry").arg(skipped_segments));
        }
    }

    // Markers (VR-006). An invalid marker is skipped; missing array means a
    // marker-less (or pre-VR-006) entry — never a load failure.
    if (obj.contains(QStringLiteral("markers")) && obj[QStringLiteral("markers")].isArray()) {
        const QJsonArray markers = obj[QStringLiteral("markers")].toArray();
        int skipped_markers = 0;
        for (const QJsonValue& mv : markers) {
            if (!mv.isObject()) {
                ++skipped_markers;
                continue;
            }
            const QJsonObject mo = mv.toObject();
            const auto time_ms = ParseMarkerTimeMs(mo.value(QStringLiteral("timeMs")));
            const auto type = StringToMarkerType(mo.value(QStringLiteral("type")).toString());
            if (!time_ms || !type) {
                ++skipped_markers;
                continue;
            }
            RecordingMarker marker;
            marker.time_ms = *time_ms;
            marker.type = *type;
            marker.label = mo.value(QStringLiteral("label")).toString().toStdString();
            out.markers.push_back(std::move(marker));
        }
        if (skipped_markers > 0) {
            diagnostics::AppLog::warning(
                QStringLiteral("history.store"),
                QStringLiteral("Skipped %1 invalid marker(s) in a recording entry").arg(skipped_markers));
        }
    }
    if (obj.contains(QStringLiteral("markerSidecarPath")))
        out.marker_sidecar_path = obj[QStringLiteral("markerSidecarPath")].toString();

    out.succeeded = true;
    return true;
}

} // namespace

// ---- RecordingHistoryStore ----

RecordingHistoryStore::RecordingHistoryStore() {
    const QString config_dir = settings::ResolveAppConfigDir();
    if (!config_dir.isEmpty()) {
        QDir().mkpath(config_dir);
        file_path_ = QDir(config_dir).filePath(QStringLiteral("recording-history.json"));
    } else {
        file_path_ = QStringLiteral("recording-history.json");
    }
}

RecordingHistoryStore::RecordingHistoryStore(QString file_path) : file_path_(std::move(file_path)) {
}

QVector<CompletedRecording> RecordingHistoryStore::Load() const {
    QVector<CompletedRecording> result;

    if (file_path_.isEmpty())
        return result;

    QFileInfo info(file_path_);
    if (!info.exists()) {
        diagnostics::AppLog::info(QStringLiteral("history.store"),
                                  QStringLiteral("No recording history file — starting with empty history"));
        return result;
    }

    QFile file(file_path_);
    if (!file.open(QIODevice::ReadOnly)) {
        diagnostics::AppLog::warning(
            QStringLiteral("history.store"),
            QStringLiteral("Could not open recording history file for reading: %1").arg(file_path_));
        return result;
    }

    const QByteArray data = file.readAll();
    if (file.error() != QFileDevice::NoError)
        return result;
    file.close();

    QJsonParseError parse_error;
    QJsonDocument doc = QJsonDocument::fromJson(data, &parse_error);
    if (parse_error.error != QJsonParseError::NoError) {
        diagnostics::AppLog::warning(
            QStringLiteral("history.store"),
            QStringLiteral("Malformed recording history JSON: %1").arg(parse_error.errorString()));
        return result;
    }

    if (!doc.isObject()) {
        diagnostics::AppLog::warning(QStringLiteral("history.store"),
                                     QStringLiteral("Recording history JSON root is not an object"));
        return result;
    }

    QJsonObject root = doc.object();

    // Check schema version
    int version = root.value(QStringLiteral("version")).toInt(0);
    if (version <= 0) {
        diagnostics::AppLog::warning(QStringLiteral("history.store"),
                                     QStringLiteral("Recording history file missing version field"));
        return result;
    }
    if (version > kSchemaVersion) {
        diagnostics::AppLog::warning(QStringLiteral("history.store"),
                                     QStringLiteral("Unsupported recording history schema version %1 (current: %2)")
                                         .arg(version)
                                         .arg(kSchemaVersion));
        return result;
    }

    if (!root.contains(QStringLiteral("recordings")) || !root[QStringLiteral("recordings")].isArray()) {
        diagnostics::AppLog::warning(QStringLiteral("history.store"),
                                     QStringLiteral("Recording history JSON missing recordings array"));
        return result;
    }

    QJsonArray recordings_array = root[QStringLiteral("recordings")].toArray();
    result.reserve(recordings_array.size());

    int skipped = 0;
    for (const QJsonValue& val : recordings_array) {
        if (!val.isObject()) {
            ++skipped;
            continue;
        }

        CompletedRecording rec;
        if (ValidateCompletedRecording(val.toObject(), rec)) {
            result.append(rec);
        } else {
            ++skipped;
        }
    }

    if (skipped > 0) {
        diagnostics::AppLog::warning(QStringLiteral("history.store"),
                                     QStringLiteral("Skipped %1 invalid recording history entries").arg(skipped));
    }

    diagnostics::AppLog::info(QStringLiteral("history.store"),
                              QStringLiteral("Loaded %1 recording history entries%2")
                                  .arg(result.size())
                                  .arg(skipped > 0 ? QStringLiteral(" (%1 skipped)").arg(skipped) : QString()));

    return result;
}

bool RecordingHistoryStore::Save(const QVector<CompletedRecording>& recordings) const {
    if (file_path_.isEmpty())
        return false;

    QDir().mkpath(QFileInfo(file_path_).absolutePath());

    QJsonArray recordings_array;
    for (const auto& rec : recordings) {
        if (!CanSerializeDuration(rec.duration_seconds) ||
            std::any_of(rec.segments.begin(), rec.segments.end(),
                        [](const auto& segment) { return !CanSerializeDuration(segment.duration_seconds); }))
            return false;
        recordings_array.append(RecordingToJson(rec));
    }

    QJsonObject root;
    root[QStringLiteral("version")] = kSchemaVersion;
    root[QStringLiteral("recordings")] = recordings_array;

    QJsonDocument doc(root);

    QSaveFile file(file_path_);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        diagnostics::AppLog::warning(
            QStringLiteral("history.store"),
            QStringLiteral("Could not open recording history file for atomic write: %1").arg(file_path_));
        return false;
    }

    const auto bytes = doc.toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        diagnostics::AppLog::warning(
            QStringLiteral("history.store"),
            QStringLiteral("Atomic save commit failed for recording history: %1").arg(file_path_));
        return false;
    }

    diagnostics::AppLog::info(QStringLiteral("history.store"),
                              QStringLiteral("Persisted %1 recording history entries").arg(recordings.size()));
    return true;
}

const QString& RecordingHistoryStore::StorePath() const {
    return file_path_;
}

} // namespace exosnap
