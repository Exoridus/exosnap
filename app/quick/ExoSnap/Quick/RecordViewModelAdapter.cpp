#include "RecordViewModelAdapter.h"
#include <QByteArray>
#include <QCoreApplication>

#include "models/CaptureTargetPresentation.h"
#include "viewmodels/RecordViewModel.h"
#include <exosnap/engine/audio_media_manifest.h>

#include <QFileInfo>
#include <QMetaObject>
#include <QMetaProperty>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <utility>

namespace exosnap::quick {
namespace {

// An em dash, not a zero: a metric that has not been measured yet must not read
// as a measurement of nothing.
const QString kUnavailable = QStringLiteral("—");

QString wide(const std::wstring& value) {
    return QString::fromStdWString(value);
}

QString clockText(const QString& value) {
    const QStringList parts = value.split(QLatin1Char(':'));
    if (parts.size() == 2)
        return QStringLiteral("00:%1:%2").arg(parts.at(0).rightJustified(2, QLatin1Char('0')), parts.at(1));
    if (parts.size() == 3)
        return value;
    return QStringLiteral("00:00:00");
}

// Whether the transport presents itself as ready for the next recording. A
// successful Completed result stays a distinct engine state (its recording
// identity feeds History, the Saved notification and the shell's Saved dwell),
// but the Record transport has nothing left to ask of the user about it. A
// failed run is not idle: its failure stays on screen until it is dismissed.
bool IsIdleTransport(const RecordViewModel& source) {
    return source.state == UiRecordingState::Ready ||
           (source.state == UiRecordingState::Completed && source.last_succeeded);
}

bool hasRow(const capability::AudioUiState& state, exosnap::engine::AudioSourceKind kind) {
    return std::any_of(state.source_rows.begin(), state.source_rows.end(), [kind](const auto& row) {
        return row.kind == kind || (kind == exosnap::engine::AudioSourceKind::Sys &&
                                    row.kind == exosnap::engine::AudioSourceKind::SystemOutput);
    });
}

} // namespace

RecordViewModelAdapter::RecordViewModelAdapter(const RecordViewModel* source, QObject* parent)
    : QObject(parent), source_(source), region_preset_options_(QVariantList{
                                            QVariantMap{
                                                {QStringLiteral("key"), QStringLiteral("custom")},
                                                {QStringLiteral("label"), tr("Draw custom")},
                                                {QStringLiteral("aspect"), 0.0},
                                                {QStringLiteral("draw"), true},
                                            },
                                            QVariantMap{
                                                {QStringLiteral("key"), QStringLiteral("16:9")},
                                                {QStringLiteral("label"), QStringLiteral("16:9")},
                                                {QStringLiteral("aspect"), 16.0 / 9.0},
                                                {QStringLiteral("draw"), false},
                                            },
                                            QVariantMap{
                                                {QStringLiteral("key"), QStringLiteral("9:16")},
                                                {QStringLiteral("label"), QStringLiteral("9:16")},
                                                {QStringLiteral("aspect"), 9.0 / 16.0},
                                                {QStringLiteral("draw"), false},
                                            },
                                            QVariantMap{
                                                {QStringLiteral("key"), QStringLiteral("1:1")},
                                                {QStringLiteral("label"), QStringLiteral("1:1")},
                                                {QStringLiteral("aspect"), 1.0},
                                                {QStringLiteral("draw"), false},
                                            },
                                            QVariantMap{
                                                {QStringLiteral("key"), QStringLiteral("4:5")},
                                                {QStringLiteral("label"), QStringLiteral("4:5")},
                                                {QStringLiteral("aspect"), 4.0 / 5.0},
                                                {QStringLiteral("draw"), false},
                                            },
                                        }) {
    // Which properties `changed()` speaks for, asked of moc rather than written
    // down. There are 49 of them today and the list is exactly the set a
    // Q_PROPERTY declaration puts in it, so a property added with
    // `NOTIFY changed` is covered the moment it is declared — a hand-maintained
    // list would go stale silently, and going stale here means a QML binding that
    // never updates.
    const QMetaObject* meta = &RecordViewModelAdapter::staticMetaObject;
    const int changed_signal = meta->indexOfSignal("changed()");
    for (int index = meta->propertyOffset(); index < meta->propertyCount(); ++index) {
        const QMetaProperty property = meta->property(index);
        if (property.hasNotifySignal() && property.notifySignalIndex() == changed_signal)
            changed_property_indices_.push_back(index);
    }
    synchronize();
}

QVariantList RecordViewModelAdapter::changedPropertySnapshot() const {
    QVariantList values;
    values.reserve(static_cast<qsizetype>(changed_property_indices_.size()));
    const QMetaObject* meta = &RecordViewModelAdapter::staticMetaObject;
    for (const int index : changed_property_indices_)
        values.push_back(meta->property(index).read(this));
    return values;
}

void RecordViewModelAdapter::publishChanged() {
    QVariantList snapshot = changedPropertySnapshot();
    if (snapshot == changed_property_values_)
        return;
    changed_property_values_ = std::move(snapshot);
    emit changed();
}

bool RecordViewModelAdapter::active() const noexcept {
    return active_;
}

void RecordViewModelAdapter::setActive(bool active) {
    if (active_ == active)
        return;
    active_ = active;
    emit activeChanged();
}

int RecordViewModelAdapter::state() const noexcept {
    return source_ != nullptr ? static_cast<int>(source_->state) : 0;
}

const QString& RecordViewModelAdapter::stateText() const noexcept {
    return state_text_;
}

// The tone names what the state MEANS, not what colour to draw — ExoStatusPill
// resolves it. Only three of them are semantic: `recording`, `error` and
// `success`. Everything else is a normal state and must not borrow caution
// amber: pausing a recording, counting down to one and writing one out are all
// things the product does on request, and a user who has been taught that amber
// means "something needs attention" learns nothing from seeing it four times a
// session. `warning` is left for a real warning to claim.
QString RecordViewModelAdapter::stateTone() const {
    if (source_ == nullptr)
        return QStringLiteral("neutral");
    switch (source_->state) {
    case UiRecordingState::Recording:
        return QStringLiteral("recording");
    // A paused session is still a session — visible at a glance, on the same
    // accent the Resume action beside it carries.
    case UiRecordingState::Paused:
        return QStringLiteral("paused");
    // Momentary transitions. They say what is happening and then stop; a quiet
    // neutral is the whole requirement.
    case UiRecordingState::Countdown:
    case UiRecordingState::Preparing:
    case UiRecordingState::RegionSelecting:
    case UiRecordingState::Stopping:
    case UiRecordingState::Saving:
        return QStringLiteral("busy");
    case UiRecordingState::Blocked:
    case UiRecordingState::Failed:
        return QStringLiteral("error");
    // A successful recording is announced by the Saved notification and the
    // shell's brief Saved dwell. The readout itself goes straight back to idle,
    // because the transport beside it already offers the next recording.
    case UiRecordingState::Completed:
        return source_->last_succeeded ? QStringLiteral("neutral") : QStringLiteral("error");
    default:
        return QStringLiteral("neutral");
    }
}

QString RecordViewModelAdapter::capabilityText() const {
    return source_ != nullptr ? wide(source_->capability_status_text) : QString{};
}

QString RecordViewModelAdapter::elapsedText() const {
    return clockText(elapsed_text_);
}

const QString& RecordViewModelAdapter::outputSizeText() const noexcept {
    return output_size_text_;
}

QString RecordViewModelAdapter::bitrateText() const {
    if (source_ == nullptr || !source_->live_stats_available || source_->elapsed_seconds <= 0.0)
        return QStringLiteral("—");
    const double megabits = static_cast<double>(source_->video_bytes + source_->audio_bytes) * 8.0 / 1'000'000.0;
    return QStringLiteral("%1 Mb/s").arg(megabits / source_->elapsed_seconds, 0, 'f', 1);
}

const QString& RecordViewModelAdapter::capturedFpsText() const noexcept {
    return captured_fps_text_;
}

QString RecordViewModelAdapter::droppedFramesText() const {
    return source_ != nullptr && source_->live_stats_available ? QString::number(source_->dropped_frames)
                                                               : QStringLiteral("—");
}

QString RecordViewModelAdapter::driftText() const {
    if (source_ == nullptr || !source_->live_stats_available || !source_->av_drift_available)
        return QStringLiteral("—");
    // Suppress a negative sign when rounding the residual to zero.
    const double drift = std::abs(source_->av_drift_ms) < 0.05 ? 0.0 : source_->av_drift_ms;
    return QStringLiteral("%1%2 ms").arg(drift > 0 ? QStringLiteral("+") : QString()).arg(drift, 0, 'f', 1);
}

bool RecordViewModelAdapter::liveStatsAvailable() const noexcept {
    return live_stats_available_;
}

bool RecordViewModelAdapter::canStart() const noexcept {
    return source_ != nullptr && source_->CanStart() && !region_selection_needed_;
}

bool RecordViewModelAdapter::completedRecordingAvailable() const {
    return source_ && source_->last_succeeded && CanOpenInEditor(source_->current_completed_recording);
}

bool RecordViewModelAdapter::canStop() const noexcept {
    return source_ != nullptr && source_->CanStop();
}

bool RecordViewModelAdapter::canPause() const noexcept {
    return source_ != nullptr && source_->CanPause();
}

bool RecordViewModelAdapter::canResume() const noexcept {
    if (source_ == nullptr)
        return false;
    // Resuming an armed recovery session starts a recording rather than
    // unpausing one, so an undrawn region withholds it exactly as it withholds
    // a first start. A real pause has a session behind it and is unaffected.
    if (source_->state == UiRecordingState::ArmedFromRecovery)
        return source_->CanResume() && !region_selection_needed_;
    return source_->CanResume();
}

bool RecordViewModelAdapter::canSelectSource() const noexcept {
    if (source_ == nullptr)
        return false;
    // QCR-V03: exhaustive on purpose, with no `default:`. The permissive answer is
    // the one that lets the user change what is being recorded, so a state added
    // later and forgotten here would fail OPEN — silently, at runtime. Without the
    // default label MSVC raises C4062 for the unhandled enumerator, and /W4 /WX
    // turns that into a build failure at the moment the state is introduced.
    switch (source_->state) {
    // The capture is committed for the session, or an overlay owns the picking.
    case UiRecordingState::Countdown:
    case UiRecordingState::Preparing:
    case UiRecordingState::RegionSelecting:
    case UiRecordingState::Recording:
    case UiRecordingState::Paused:
    case UiRecordingState::Stopping:
    case UiRecordingState::Saving:
        return false;
    // Nothing is in flight: the only question left is whether there is anything
    // to pick. Blocked and Failed are deliberately here — changing the source is
    // frequently the fix. So is ArmedFromRecovery: the recovery manifest does not
    // record the capture target, so the armed session is waiting for one to be
    // picked before its next slice can start.
    case UiRecordingState::LoadingCapabilities:
    case UiRecordingState::Ready:
    case UiRecordingState::ArmedFromRecovery:
    case UiRecordingState::Blocked:
    case UiRecordingState::Completed:
    case UiRecordingState::Failed:
        return !source_->targets.empty();
    }
    return false;
}

bool RecordViewModelAdapter::recording() const noexcept {
    return source_ != nullptr && source_->state == UiRecordingState::Recording;
}

bool RecordViewModelAdapter::paused() const noexcept {
    return source_ != nullptr &&
           (source_->state == UiRecordingState::Paused || source_->state == UiRecordingState::ArmedFromRecovery);
}

bool RecordViewModelAdapter::countdownActive() const noexcept {
    return source_ != nullptr && source_->state == UiRecordingState::Countdown;
}

bool RecordViewModelAdapter::preparing() const noexcept {
    return source_ != nullptr && source_->state == UiRecordingState::Preparing;
}

bool RecordViewModelAdapter::finalizing() const noexcept {
    return source_ != nullptr &&
           (source_->state == UiRecordingState::Stopping || source_->state == UiRecordingState::Saving);
}

qreal RecordViewModelAdapter::savingProgress() const noexcept {
    return saving_progress_;
}

void RecordViewModelAdapter::setSavingProgress(float fraction) {
    // The coordinator posts -1 to mark the remux STARTING, before any packet has
    // been counted. Treating that as 0 % would put a bar at zero and leave it
    // there for however long the first packet takes; treating it as "unknown"
    // keeps the label honest until there is something to report.
    const qreal next = fraction < 0.0f ? -1.0 : static_cast<qreal>(std::clamp(fraction, 0.0f, 1.0f));
    if (qFuzzyCompare(next, saving_progress_))
        return;
    saving_progress_ = next;
    emit savingProgressChanged();
}

bool RecordViewModelAdapter::blocked() const noexcept {
    return source_ != nullptr && source_->state == UiRecordingState::Blocked;
}

bool RecordViewModelAdapter::failed() const noexcept {
    return source_ != nullptr && source_->state == UiRecordingState::Failed;
}

const QVariantList& RecordViewModelAdapter::targetOptions() const noexcept {
    return target_options_;
}

const QVariantList& RecordViewModelAdapter::displayTargetOptions() const noexcept {
    return display_target_options_;
}

const QVariantList& RecordViewModelAdapter::windowTargetOptions() const noexcept {
    return window_target_options_;
}

QVariantMap RecordViewModelAdapter::targetStillOptions() const {
    QVariantMap options;
    for (auto it = target_stills_.cbegin(); it != target_stills_.cend(); ++it) {
        options.insert(it.key(), QVariantMap{{QStringLiteral("source"), it.value()},
                                             {QStringLiteral("state"), stale_target_stills_.contains(it.key())
                                                                           ? QStringLiteral("stale")
                                                                           : QStringLiteral("ready")}});
    }
    return options;
}

int RecordViewModelAdapter::targetCount() const noexcept {
    return target_options_.size();
}

const QString& RecordViewModelAdapter::selectedTargetIdentity() const noexcept {
    return selected_target_identity_;
}

bool RecordViewModelAdapter::selectedTargetAvailable() const noexcept {
    return selected_target_available_;
}

bool RecordViewModelAdapter::harnessBrandStage() const noexcept {
    return harness_brand_stage_;
}

void RecordViewModelAdapter::applyBrandStageForHarness() {
    if (harness_brand_stage_)
        return;
    harness_brand_stage_ = true;
    emit harnessBrandStageChanged();
}

QVariantList RecordViewModelAdapter::filteredTargetOptions(const QString& kind, const QString& query) const {
    QVariantList result;
    const QString normalized_kind = kind.trimmed().toLower();
    const QString normalized_query = query.trimmed();
    for (const QVariant& value : target_options_) {
        const QVariantMap row = value.toMap();
        if (!normalized_kind.isEmpty() && row.value(QStringLiteral("kind")).toString() != normalized_kind)
            continue;
        if (row.value(QStringLiteral("kind")).toString() == QStringLiteral("window") &&
            !row.value(QStringLiteral("identity")).toString().isEmpty() &&
            !targetVisible(row.value(QStringLiteral("identity")).toString()))
            continue;
        if (!normalized_query.isEmpty()) {
            const auto matches = [&normalized_query, &row](const char* key) {
                return row.value(QLatin1String(key)).toString().contains(normalized_query, Qt::CaseInsensitive);
            };
            if (!matches("label") && !matches("title") && !matches("appName") && !matches("windowTitle"))
                continue;
        }
        result.push_back(row);
    }
    return result;
}

QVariantList RecordViewModelAdapter::filteredWindowTargetOptions() const {
    return filteredTargetOptions(QStringLiteral("window"), window_search_query_);
}
int RecordViewModelAdapter::pickerSearchMatchCount() const {
    return windowSearchMatchCount(window_search_query_);
}
void RecordViewModelAdapter::setWindowSearchQuery(QString query) {
    if (window_search_query_ == query)
        return;
    window_search_query_ = std::move(query);
    emit targetOptionsChanged();
}
int RecordViewModelAdapter::hiddenWindowCount() const {
    return hidden_targets_.view({}, show_hidden_windows_).hidden_count;
}
bool RecordViewModelAdapter::showHiddenWindows() const noexcept {
    return show_hidden_windows_;
}
QVariantList RecordViewModelAdapter::hiddenWindowRules() const {
    QVariantList result;
    for (const auto& rule : hidden_targets_.rules())
        result.push_back(QVariantMap{
            {QStringLiteral("id"), rule.id},
            {QStringLiteral("kind"),
             rule.kind == HiddenCaptureRuleKind::Title ? QStringLiteral("title") : QStringLiteral("application")},
            {QStringLiteral("text"), rule.text},
            {QStringLiteral("match"), rule.title_match == HiddenCaptureTitleMatch::Equals ? QStringLiteral("equals")
                                                                                          : QStringLiteral("contains")},
            {QStringLiteral("caseSensitive"), rule.case_sensitive},
            {QStringLiteral("applicationScope"), rule.application_scope},
            {QStringLiteral("enabled"), rule.enabled},
            {QStringLiteral("affectedCount"), hidden_targets_.affectedCount(rule.id)}});
    return result;
}
void RecordViewModelAdapter::publishHiddenTargets(bool persist) {
    emit targetOptionsChanged();
    const auto visible = visible_target_identities_;
    setVisibleTargetIdentities(visible);
    if (persist)
        emit hiddenWindowRulesChanged();
}
void RecordViewModelAdapter::setShowHiddenWindows(bool shown) {
    if (show_hidden_windows_ == shown)
        return;
    show_hidden_windows_ = shown;
    publishHiddenTargets(false);
}
void RecordViewModelAdapter::hideWindowInstance(const QString& identity) {
    if (hidden_targets_.hideSession(identity))
        publishHiddenTargets(false);
}
void RecordViewModelAdapter::addTitleRule(const QString& identity, const QString& text, const QString& match,
                                          bool case_sensitive, bool all_applications) {
    const auto window = hidden_targets_.resolve(identity);
    if (!window || (match != QStringLiteral("equals") && match != QStringLiteral("contains")) ||
        (!all_applications && window->application_identity.isEmpty()))
        return;
    if (!hidden_targets_
             .addTitleRule(text,
                           match == QStringLiteral("equals") ? HiddenCaptureTitleMatch::Equals
                                                             : HiddenCaptureTitleMatch::Contains,
                           case_sensitive, all_applications ? QString{} : window->application_identity)
             .isEmpty())
        publishHiddenTargets(true);
}
void RecordViewModelAdapter::addApplicationRule(const QString& identity, bool confirmed) {
    const auto window = hidden_targets_.resolve(identity);
    if (window && !hidden_targets_.addApplicationRule(window->application_identity, confirmed).isEmpty())
        publishHiddenTargets(true);
}
void RecordViewModelAdapter::removeHiddenRule(const QString& id) {
    if (hidden_targets_.removeRule(id))
        publishHiddenTargets(true);
}
void RecordViewModelAdapter::setHiddenRuleEnabled(const QString& id, bool enabled) {
    if (hidden_targets_.setRuleEnabled(id, enabled))
        publishHiddenTargets(true);
}
int RecordViewModelAdapter::windowSearchMatchCount(const QString& query) const {
    return hidden_targets_.view(query, show_hidden_windows_).search_match_count;
}
void RecordViewModelAdapter::setHiddenWindowRules(QVector<HiddenCaptureRule> rules) {
    hidden_targets_.setRules(std::move(rules));
    publishHiddenTargets(false);
}
void RecordViewModelAdapter::setWindowIdentities(QHash<quintptr, QString> identities,
                                                 QHash<quintptr, QString> applications) {
    if (window_identities_ == identities && window_applications_ == applications)
        return;
    window_identities_ = std::move(identities);
    window_applications_ = std::move(applications);
    target_options_revision_.reset();
}
void RecordViewModelAdapter::setTargetConfirmation(std::function<bool(const QString&, int)> confirm) {
    target_confirmation_ = std::move(confirm);
}
QString RecordViewModelAdapter::targetIdentity(const engine::CaptureTarget& target) const {
    return target.kind == engine::CaptureTarget::Kind::Window ? window_identities_.value(target.native_id)
                                                              : TargetIdentity(target);
}
bool RecordViewModelAdapter::targetVisible(const QString& identity) const {
    if (!target_identities_.contains(identity))
        return false;
    if (!identity.startsWith(QStringLiteral("window:")))
        return true;
    const auto window = hidden_targets_.resolve(identity);
    return window && (show_hidden_windows_ || !hidden_targets_.isHidden(*window));
}
bool RecordViewModelAdapter::confirmTarget(const QString& identity, int capture_mode) {
    if (!canSelectSource() || identity.isEmpty() || capture_mode < 0 || capture_mode > 2 || !target_confirmation_)
        return false;
    return target_confirmation_(identity, capture_mode);
}
int RecordViewModelAdapter::selectedTargetIndex() const noexcept {
    return source_ != nullptr ? source_->selected_target_index : -1;
}

int RecordViewModelAdapter::captureMode() const noexcept {
    return source_ != nullptr ? static_cast<int>(source_->capture_mode) : 0;
}

RecordViewModelAdapter::SourceKind RecordViewModelAdapter::sourceKind() const noexcept {
    if (!source_)
        return DisplaySource;
    if (source_->capture_mode == CaptureMode::Region)
        return RegionSource;
    const auto index = source_->selected_target_index;
    return index >= 0 && index < static_cast<int>(source_->targets.size()) &&
                   source_->targets[static_cast<std::size_t>(index)].kind == engine::CaptureTarget::Kind::Window
               ? WindowSource
               : DisplaySource;
}

const QString& RecordViewModelAdapter::sourceName() const noexcept {
    return source_name_;
}

const QString& RecordViewModelAdapter::sourceKindText() const noexcept {
    return source_kind_text_;
}

const QString& RecordViewModelAdapter::sourceDetailText() const noexcept {
    return source_detail_text_;
}

const QString& RecordViewModelAdapter::formatText() const noexcept {
    return format_text_;
}

QString RecordViewModelAdapter::sourceButtonText() const {
    if (!source_)
        return tr("Select source");
    if (source_->capture_mode == CaptureMode::Region) {
        if (region_selection_needed_ || source_->state == UiRecordingState::RegionSelecting)
            return tr("Selecting region…");
        if (source_->has_region && source_->region.IsValid())
            return tr("Region: %1×%2").arg(source_->region.width).arg(source_->region.height);
        return tr("Select source");
    }
    if (source_->selected_target_index < 0 ||
        source_->selected_target_index >= static_cast<int>(source_->targets.size()))
        return tr("Select source");
    const bool window = source_->capture_mode == CaptureMode::Window;
    const auto presentation = ResolveCaptureTargetPresentation(
        source_->targets[static_cast<size_t>(source_->selected_target_index)],
        window ? CaptureTargetPresentationKind::Window : CaptureTargetPresentationKind::Display);
    return window ? tr("App: %1").arg(QString::fromStdString(presentation.label))
                  : tr("Screen: %1").arg(QString::fromStdString(presentation.title).section(QLatin1Char(':'), 0, 0));
}

void RecordViewModelAdapter::setAudioSourceHealth(uint32_t degraded_kinds) {
    if (degraded_audio_kinds_ == degraded_kinds)
        return;
    degraded_audio_kinds_ = degraded_kinds;
    emit changed();
}

QVariantList RecordViewModelAdapter::confidenceIndicators() const {
    using engine::AudioSourceKind;
    using engine::AudioSourceKindBit;
    const auto degraded = [this](AudioSourceKind kind) {
        return (recording() || paused()) && (degraded_audio_kinds_ & AudioSourceKindBit(kind)) != 0;
    };
    const auto audioState = [&degraded](bool enabled, bool available, AudioSourceKind kind) {
        if (!enabled)
            return 0;
        return !available || degraded(kind) ? 1 : 2;
    };
    const int app = audioState(appAudioEnabled(), true, AudioSourceKind::App);
    const int sys = audioState(systemAudioEnabled(), !degraded(AudioSourceKind::SystemOutput), AudioSourceKind::Sys);
    const int mic = audioState(microphoneEnabled(), microphoneAvailable(), AudioSourceKind::Mic);
    const auto label = [this](int state) {
        return state == 0   ? tr("Muted")
               : state == 1 ? tr("Recovering; recording continues with silence")
                            : tr("Active");
    };
    const auto item = [](const QString& key, const QString& description, bool included, bool warning, bool failed) {
        return QVariantMap{{"key", key},
                           {"description", description},
                           {"included", included},
                           {"tone", failed     ? "error"
                                    : warning  ? "warning"
                                    : included ? "success"
                                               : "neutral"}};
    };
    const bool speakerWarning =
        app == 1 || sys == 1 || (systemAudioEnabled() && degraded(AudioSourceKind::SystemOutput));
    return {item(QStringLiteral("speaker"), tr("Application audio: %1. System audio: %2").arg(label(app), label(sys)),
                 app != 0 || sys != 0, speakerWarning, false),
            item(QStringLiteral("microphone"), tr("Microphone: %1").arg(label(mic)), mic != 0, mic == 1, false),
            item(QStringLiteral("webcam"),
                 !webcamEnabled()     ? tr("Camera off")
                 : webcamError()      ? tr("Camera failed: %1").arg(webcamErrorText())
                 : !webcamAvailable() ? tr("Camera unavailable; reconnect the device")
                                      : tr("Camera active"),
                 webcamEnabled(), webcamEnabled() && !webcamAvailable(), webcamEnabled() && webcamError())};
}

QRectF RecordViewModelAdapter::normalizedSourceRect() const noexcept {
    return normalized_source_rect_;
}

bool RecordViewModelAdapter::regionSelectionNeeded() const noexcept {
    return region_selection_needed_;
}

const QVariantList& RecordViewModelAdapter::regionPresetOptions() const noexcept {
    return region_preset_options_;
}

const QVariantList& RecordViewModelAdapter::recentRecordingOptions() const noexcept {
    return recent_recording_options_;
}

QString RecordViewModelAdapter::recordingIdentity(const QString& path) {
    if (path.isEmpty())
        return {};
    const auto access = engine::AcquireMediaReadCapability(std::filesystem::path(path.toStdWString()));
    if (!access.succeeded())
        return {};
    const auto& identity = (*access.value())->Identity();
    const auto file_id = QByteArray(reinterpret_cast<const char*>(identity.file_identity.file_id.data()), 16).toHex();
    return QStringLiteral("%1:%2:%3:%4")
        .arg(identity.file_identity.volume_serial)
        .arg(QString::fromLatin1(file_id))
        .arg(identity.file_size)
        .arg(identity.last_write_time);
}

bool RecordViewModelAdapter::requestRecordingReveal(const QString& identity) {
    if (!pending_recording_identity_.isEmpty()) {
        pending_recording_identity_.clear();
        emit recordingRevealRequested();
    }
    if (identity.isEmpty())
        return false;
    rebuildRecentRecordings();
    const bool found = std::any_of(
        recent_recording_options_.begin(), recent_recording_options_.end(), [&identity](const QVariant& value) {
            const auto row = value.toMap();
            return row.value("identity").toString() == identity && row.value("available").toBool();
        });
    if (!found)
        return false;
    pending_recording_identity_ = identity;
    emit recordingRevealRequested();
    return true;
}

bool RecordViewModelAdapter::confirmRecordingReveal(const QString& identity) {
    if (identity.isEmpty() || pending_recording_identity_ != identity)
        return false;
    // The panel may have loaded after the file was removed or replaced.
    rebuildRecentRecordings();
    const bool selected = std::any_of(
        recent_recording_options_.begin(), recent_recording_options_.end(), [&identity](const QVariant& value) {
            const auto row = value.toMap();
            return row.value("identity").toString() == identity && row.value("available").toBool();
        });
    pending_recording_identity_.clear();
    emit recordingRevealRequested();
    emit recordingRevealFinished(identity, selected);
    return selected;
}

// Exhaustive with no `default:`: a state added later must answer here on
// purpose, and /W4 /WX turns an unhandled enumerator into a build failure. The
// permissive answer is the one that lets the region be edited while a capture
// owns it, so the lock must fail CLOSED.
bool RecordViewModelAdapter::regionEditingLocked() const noexcept {
    if (source_ == nullptr)
        return false;
    switch (source_->state) {
    case UiRecordingState::Countdown:
    case UiRecordingState::Recording:
    case UiRecordingState::Paused:
    case UiRecordingState::ArmedFromRecovery:
    case UiRecordingState::Stopping:
    case UiRecordingState::Saving:
        return true;
    case UiRecordingState::LoadingCapabilities:
    case UiRecordingState::Ready:
    case UiRecordingState::Preparing:
    case UiRecordingState::RegionSelecting:
    case UiRecordingState::Blocked:
    case UiRecordingState::Completed:
    case UiRecordingState::Failed:
        return false;
    }
    return false;
}

bool RecordViewModelAdapter::systemAudioEnabled() const noexcept {
    return source_ != nullptr && source_->audio_ui_state.IsSysEnabled();
}

bool RecordViewModelAdapter::appAudioEnabled() const noexcept {
    return source_ != nullptr && source_->audio_ui_state.IsAppEnabled();
}

bool RecordViewModelAdapter::microphoneEnabled() const noexcept {
    return source_ != nullptr && source_->audio_ui_state.IsMicEnabled();
}

bool RecordViewModelAdapter::webcamEnabled() const noexcept {
    return webcam_enabled_;
}

bool RecordViewModelAdapter::appAudioVisible() const noexcept {
    return source_ != nullptr && source_->audio_ui_state.target_kind == capability::CaptureTargetKind::Window &&
           hasRow(source_->audio_ui_state, exosnap::engine::AudioSourceKind::App);
}

const QStringList& RecordViewModelAdapter::liveToggleableSources() const noexcept {
    return live_toggleable_sources_;
}

void RecordViewModelAdapter::setLiveToggleableSources(QStringList keys) {
    if (live_toggleable_sources_ == keys) {
        return;
    }
    live_toggleable_sources_ = std::move(keys);
    emit changed();
}

bool RecordViewModelAdapter::microphoneAvailable() const noexcept {
    return microphone_available_;
}

bool RecordViewModelAdapter::webcamAvailable() const noexcept {
    return webcam_available_;
}

bool RecordViewModelAdapter::webcamError() const noexcept {
    return webcam_enabled_ && !webcam_error_text_.isEmpty();
}

const QString& RecordViewModelAdapter::webcamErrorText() const noexcept {
    return webcam_error_text_;
}

QRectF RecordViewModelAdapter::webcamOverlayRect() const noexcept {
    return webcam_overlay_rect_;
}

bool RecordViewModelAdapter::webcamOverlayEditable() const noexcept {
    return webcam_editing_allowed_ && source_ != nullptr && IsWebcamOverlayEditable(source_->state);
}

bool RecordViewModelAdapter::webcamMirror() const noexcept {
    return webcam_mirror_;
}

double RecordViewModelAdapter::webcamOpacity() const noexcept {
    return webcam_opacity_;
}

double RecordViewModelAdapter::systemMeter() const noexcept {
    return system_meter_;
}

double RecordViewModelAdapter::appMeter() const noexcept {
    return app_meter_;
}

double RecordViewModelAdapter::microphoneMeter() const noexcept {
    return microphone_meter_;
}

int RecordViewModelAdapter::countdownSeconds() const noexcept {
    return countdown_seconds_;
}

int RecordViewModelAdapter::countdownRemaining() const noexcept {
    return countdown_remaining_;
}

double RecordViewModelAdapter::countdownProgress() const noexcept {
    return countdown_progress_;
}

bool RecordViewModelAdapter::captureFrameEnabled() const noexcept {
    return recording() || paused() || (source_ != nullptr && IsIdleTransport(*source_) && preview_frame_ready_);
}

bool RecordViewModelAdapter::splitEnabled() const noexcept {
    return split_enabled_ && (recording() || paused());
}

QString RecordViewModelAdapter::resultText() const {
    if (source_ == nullptr || !source_->HasResult())
        return {};
    if (source_->last_succeeded)
        return source_->result_destination_text.empty() ? wide(source_->result_status_text)
                                                        : wide(source_->result_destination_text);
    return source_->result_user_message.empty() ? wide(source_->result_error_detail)
                                                : wide(source_->result_user_message);
}

void RecordViewModelAdapter::setSource(const RecordViewModel* source) {
    source_ = source;
    // Revisions are per view model, so one source's stamp says nothing about the
    // next one's — a new source always rebuilds.
    target_options_revision_.reset();
    synchronize();
}

void RecordViewModelAdapter::setFormatText(QString text) {
    if (format_text_ == text)
        return;
    format_text_ = std::move(text);
    emit changed();
}

void RecordViewModelAdapter::setDeviceState(bool microphone_available, bool webcam_available, bool webcam_enabled,
                                            QString webcam_error) {
    if (microphone_available_ == microphone_available && webcam_available_ == webcam_available &&
        webcam_enabled_ == webcam_enabled && webcam_error_text_ == webcam_error) {
        return;
    }
    microphone_available_ = microphone_available;
    webcam_available_ = webcam_available;
    webcam_enabled_ = webcam_enabled;
    webcam_error_text_ = std::move(webcam_error);
    emit changed();
}

void RecordViewModelAdapter::setWebcamPresentation(QRectF overlay_rect, bool mirror, double opacity,
                                                   bool output_visible, bool editing_allowed) {
    overlay_rect = overlay_rect.normalized().intersected(QRectF(0.0, 0.0, 1.0, 1.0));
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (webcam_overlay_rect_ == overlay_rect && webcam_mirror_ == mirror && qFuzzyCompare(webcam_opacity_, opacity) &&
        webcam_output_visible_ == output_visible && webcam_editing_allowed_ == editing_allowed)
        return;
    webcam_overlay_rect_ = overlay_rect;
    webcam_mirror_ = mirror;
    webcam_opacity_ = opacity;
    webcam_output_visible_ = output_visible;
    webcam_editing_allowed_ = editing_allowed;
    emit changed();
}

void RecordViewModelAdapter::setCountdownState(int configured_seconds, int remaining_seconds, double progress) {
    progress = std::clamp(progress, 0.0, 1.0);
    // The progress comparison is what keeps this signalling at the coordinator's
    // tick rate rather than once a second. Comparing only the whole-second
    // fields would swallow nine of every ten updates, which is exactly the
    // rounding this property exists to avoid.
    if (countdown_seconds_ == configured_seconds && countdown_remaining_ == remaining_seconds &&
        qFuzzyCompare(countdown_progress_, progress)) {
        return;
    }
    countdown_seconds_ = configured_seconds;
    countdown_remaining_ = remaining_seconds;
    countdown_progress_ = progress;
    emit changed();
}

void RecordViewModelAdapter::setRegionState(QRectF normalized_rect, bool selection_needed) {
    normalized_rect = normalized_rect.normalized().intersected(QRectF(0.0, 0.0, 1.0, 1.0));
    if (normalized_rect.isEmpty())
        normalized_rect = QRectF(0.0, 0.0, 1.0, 1.0);
    if (normalized_source_rect_ == normalized_rect && region_selection_needed_ == selection_needed)
        return;
    normalized_source_rect_ = normalized_rect;
    region_selection_needed_ = selection_needed;
    rebuildPresentation();
    emit changed();
}

void RecordViewModelAdapter::setPreviewFrameReady(bool ready) {
    if (preview_frame_ready_ == ready)
        return;
    preview_frame_ready_ = ready;
    emit changed();
}

void RecordViewModelAdapter::setPendingEditMasterAvailable(bool available) {
    if (pending_edit_master_available_ == available)
        return;
    pending_edit_master_available_ = available;
    publishChanged();
}

void RecordViewModelAdapter::requestEditMaster() {
    if (pending_edit_master_available_)
        emit editMasterRequested();
}

void RecordViewModelAdapter::setSplitEnabled(bool enabled) {
    if (split_enabled_ == enabled)
        return;
    split_enabled_ = enabled;
    emit changed();
}

void RecordViewModelAdapter::setMeters(double system, double app, double microphone) {
    system = std::clamp(system, 0.0, 1.0);
    app = std::clamp(app, 0.0, 1.0);
    microphone = std::clamp(microphone, 0.0, 1.0);
    if (qFuzzyCompare(system_meter_, system) && qFuzzyCompare(app_meter_, app) &&
        qFuzzyCompare(microphone_meter_, microphone)) {
        return;
    }
    system_meter_ = system;
    app_meter_ = app;
    microphone_meter_ = microphone;
    emit metersChanged();
}

void RecordViewModelAdapter::synchronize() {
    const QString previous_state_text = state_text_;
    const bool idle_transport = source_ != nullptr && IsIdleTransport(*source_);
    const QString state_text = source_ == nullptr ? QString{}
                               : idle_transport   ? QCoreApplication::translate("RecordingState", "Ready")
                                                  : wide(source_->state_text);
    // The finished recording's duration belongs to its History entry. Left on the
    // idle clock it reads as a session that is still running.
    const QString elapsed_text = source_ != nullptr && !idle_transport ? wide(source_->elapsed_text) : QString{};
    const QString output_size_text = source_ != nullptr ? wide(source_->output_size_text) : QString{};
    const bool live_stats_available = source_ != nullptr && source_->live_stats_available;
    const bool elapsed_changed = elapsed_text_ != elapsed_text;
    const bool output_changed = output_size_text_ != output_size_text;
    const bool stats_changed = live_stats_available_ != live_stats_available;

    state_text_ = state_text;
    elapsed_text_ = elapsed_text;
    output_size_text_ = output_size_text;
    live_stats_available_ = live_stats_available;
    updateCapturedFps();
    rebuildPresentation();
    rebuildRecentRecordings();

    if (!selected_target_available_ && state_text_ == QStringLiteral("Ready"))
        state_text_ = QCoreApplication::translate("RecordViewModelAdapter", "No source");

    if (previous_state_text != state_text_)
        emit stateTextChanged();
    if (elapsed_changed)
        emit elapsedTextChanged();
    if (output_changed)
        emit outputSizeTextChanged();
    if (stats_changed)
        emit liveStatsAvailableChanged();

    // `changed()` used to fire here unconditionally, which is the one place in
    // this class that did not deduplicate — every other setter above compares
    // first. It reaches 49 bound properties (source name, target options, meter
    // context, webcam presentation, countdown, split state, notice text, the
    // whole transport enablement set), and this function runs on the engine's
    // stats callback at ~8 Hz while recording, at 10 Hz through a countdown, and
    // again on every preview frameReady. Almost none of those syncs moves
    // anything a `changed()` property reports.
    publishChanged();
}

void RecordViewModelAdapter::updateCapturedFps() {
    // Minimum delta window. The stats callback runs at roughly 264 ms, so this
    // is about two callbacks: short enough that a stall is visible within a
    // second, long enough that the figure does not flicker on callback jitter.
    constexpr double kWindowSeconds = 0.5;

    if (source_ == nullptr || !live_stats_available_) {
        // Between sessions there is nothing to measure. Clearing the anchor here
        // is what stops the next recording from computing its first reading
        // against the previous one's frame counter.
        fps_sample_seconds_ = -1.0;
        fps_sample_frames_ = 0;
        captured_fps_text_ = kUnavailable;
        return;
    }

    const double now_seconds = source_->elapsed_seconds;
    const quint64 now_frames = source_->frames_captured;

    if (fps_sample_seconds_ < 0.0 || now_seconds < fps_sample_seconds_ || now_frames < fps_sample_frames_) {
        // First sample of the session, or the counters went backwards (a split
        // starts a new file and a new count). Anchor and report nothing yet —
        // one point is not a rate.
        fps_sample_seconds_ = now_seconds;
        fps_sample_frames_ = now_frames;
        captured_fps_text_ = kUnavailable;
        return;
    }

    const double delta_seconds = now_seconds - fps_sample_seconds_;
    if (delta_seconds < kWindowSeconds)
        return; // Keep the previous reading until the window has filled.

    const double fps = static_cast<double>(now_frames - fps_sample_frames_) / delta_seconds;
    fps_sample_seconds_ = now_seconds;
    fps_sample_frames_ = now_frames;
    captured_fps_text_ = QString::number(fps, 'f', 0);
}

void RecordViewModelAdapter::rebuildPresentation() {
    source_name_ = QCoreApplication::translate("RecordViewModelAdapter", "No source selected");
    source_kind_text_ = QCoreApplication::translate("RecordViewModelAdapter", "SOURCE");
    source_detail_text_ = QCoreApplication::translate("RecordViewModelAdapter", "Choose a screen, window, or region.");
    if (source_ == nullptr) {
        target_options_revision_.reset();
        target_options_selected_index_.reset();
        selected_target_identity_.clear();
        selected_target_available_ = false;
        target_identities_.clear();
        if (!target_stills_.isEmpty()) {
            target_stills_.clear();
            stale_target_stills_.clear();
            emit targetStillOptionsChanged();
        }
        if (!target_options_.isEmpty()) {
            target_options_.clear();
            display_target_options_.clear();
            window_target_options_.clear();
            emit targetOptionsChanged();
        }
        return;
    }

    // Building the structured rows allocates several strings per target, so it
    // follows the target revision and selection rather than the 8-10 Hz general
    // synchronization cadence.
    const int selected_index = source_->selected_target_index;
    if (selected_index >= 0 && selected_index < static_cast<int>(source_->targets.size()))
        selected_target_identity_ = targetIdentity(source_->targets[static_cast<std::size_t>(selected_index)]);
    selected_target_available_ =
        !selected_target_identity_.isEmpty() && selected_index >= 0 &&
        selected_index < static_cast<int>(source_->targets.size()) &&
        targetIdentity(source_->targets[static_cast<std::size_t>(selected_index)]) == selected_target_identity_;

    if (!target_options_revision_.has_value() || *target_options_revision_ != source_->targets_revision ||
        !target_options_selected_index_.has_value() || *target_options_selected_index_ != selected_index) {
        target_options_revision_ = source_->targets_revision;
        target_options_selected_index_ = selected_index;
        QVariantList target_options;
        QVariantList display_target_options;
        QVariantList window_target_options;
        target_identities_.clear();
        target_identities_.reserve(static_cast<qsizetype>(source_->targets.size()));
        for (qsizetype index = 0; index < static_cast<qsizetype>(source_->targets.size()); ++index) {
            const auto& target = source_->targets[static_cast<std::size_t>(index)];
            const bool window = target.kind == exosnap::engine::CaptureTarget::Kind::Window;
            const QString identity = targetIdentity(target);
            if (!identity.isEmpty())
                target_identities_.insert(identity);
            const CaptureTargetPresentation presentation = ResolveCaptureTargetPresentation(
                target, window ? CaptureTargetPresentationKind::Window : CaptureTargetPresentationKind::Display);
            // The distinguishing display suffix survives elision because the
            // shared resolver, not the QML document, owns this label too.
            const QString region_label =
                window ? QString{}
                       : QString::fromStdString(
                             ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Region).label);
            const QVariantMap option{
                {QStringLiteral("applicationIdentity"), window_applications_.value(target.native_id)},
                {QStringLiteral("available"), !identity.isEmpty()},
                {QStringLiteral("unavailableReason"),
                 identity.isEmpty()
                     ? tr("Window lifetime could not be verified. Refresh the list or choose another source.")
                     : QString{}},
                {QStringLiteral("targetIndex"), index},
                {QStringLiteral("identity"), identity},
                // What the operating system calls this target -- a monitor's
                // device name, a window's title. The identity above is a handle
                // and the label is for a person to read; neither can be matched
                // against what an automated caller was told to record.
                {QStringLiteral("device"), QString::fromStdString(target.description)},
                {QStringLiteral("label"), QString::fromStdString(presentation.label)},
                // The user-facing short name without the kind prefix: "Display 1"
                // for a monitor, the window title for a window. The picker card
                // leads with it so the grid does not repeat "Desktop - " on
                // every display.
                {QStringLiteral("title"), QString::fromStdString(presentation.title)},
                {QStringLiteral("appName"), QString::fromStdString(presentation.app_name)},
                {QStringLiteral("windowTitle"), QString::fromStdString(presentation.title)},
                {QStringLiteral("kind"), window ? QStringLiteral("window") : QStringLiteral("display")},
                {QStringLiteral("regionLabel"), region_label},
                {QStringLiteral("selected"), index == selected_index},
            };
            target_options.push_back(option);
            (window ? window_target_options : display_target_options).push_back(option);
        }
        QVector<HiddenCaptureWindow> windows;
        for (const auto& value : window_target_options) {
            const auto row = value.toMap();
            windows.push_back(
                {row.value(QStringLiteral("identity")).toString(), row.value(QStringLiteral("label")).toString(),
                 row.value(QStringLiteral("title")).toString(), row.value(QStringLiteral("appName")).toString(),
                 row.value(QStringLiteral("applicationIdentity")).toString()});
        }
        hidden_targets_.setWindows(std::move(windows));
        const auto removed = target_stills_.removeIf(
            [this](QHash<QString, QString>::iterator it) { return !target_identities_.contains(it.key()); });
        if (removed)
            stale_target_stills_.intersect(target_identities_);
        // The deep compare stays: a rescan that finds the identical set of
        // windows must not republish, because targetOptionsChanged is what makes
        // the source picker rebuild its list.
        if (target_options_ != target_options) {
            target_options_ = std::move(target_options);
            display_target_options_ = std::move(display_target_options);
            window_target_options_ = std::move(window_target_options);
            emit targetOptionsChanged();
        }
        if (removed)
            emit targetStillOptionsChanged();
    }

    if (source_->capture_mode == CaptureMode::Region) {
        source_kind_text_ = QCoreApplication::translate("RecordViewModelAdapter", "REGION");
        source_name_ = region_selection_needed_
                           ? QCoreApplication::translate("RecordViewModelAdapter", "Select a region")
                           : QCoreApplication::translate("RecordViewModelAdapter", "Screen region");
        if (source_->has_region && source_->region.IsValid()) {
            source_detail_text_ = QCoreApplication::translate("RecordViewModelAdapter", "%1 × %2 at %3, %4")
                                      .arg(source_->region.width)
                                      .arg(source_->region.height)
                                      .arg(source_->region.x)
                                      .arg(source_->region.y);
        } else {
            source_detail_text_ = QCoreApplication::translate("RecordViewModelAdapter",
                                                              "Drag over the preview to choose the recorded area.");
        }
        return;
    }

    const int index = source_->selected_target_index;
    if (index < 0 || index >= static_cast<int>(source_->targets.size()))
        return;
    const auto& target = source_->targets[static_cast<std::size_t>(index)];
    source_name_ = QString::fromStdString(RecordViewModel::TargetLabelFromCaptureTarget(target));
    source_kind_text_ = target.kind == exosnap::engine::CaptureTarget::Kind::Window
                            ? QCoreApplication::translate("RecordViewModelAdapter", "WINDOW")
                            : QStringLiteral("SCREEN");
    source_detail_text_ = QString::fromUtf8(target.description);
}

// Cheap enough to run on the general synchronization cadence only because it
// leaves early on the unchanged case: the deep compare below is over a handful
// of rows, and the list changes once per finished recording.
void RecordViewModelAdapter::rebuildRecentRecordings() {
    QVariantList rows;
    if (source_ != nullptr) {
        for (const CompletedRecording& recording : source_->recent_recordings) {
            if (recording.file_path.isEmpty())
                continue;
            rows.push_back(QVariantMap{
                {QStringLiteral("path"), recording.file_path},
                {QStringLiteral("identity"), recordingIdentity(recording.file_path)},
                {QStringLiteral("label"), recording.fileName()},
                {QStringLiteral("available"), CanOpenInEditor(recording)},
                {QStringLiteral("durationMs"), static_cast<qint64>(recording.totalDurationSeconds() * 1000)},
                {QStringLiteral("metadata"),
                 QStringLiteral("%1 x %2 / %3 fps")
                     .arg(recording.output_width)
                     .arg(recording.output_height)
                     .arg(recording.frame_rate_den
                              ? static_cast<double>(recording.frame_rate_num) / recording.frame_rate_den
                              : 0)},
                {QStringLiteral("completedAt"), recording.completed_at.isValid()
                                                    ? recording.completed_at.toString(QStringLiteral("HH:mm"))
                                                    : QString{}},
            });
        }
    }
    if (recent_recording_options_ == rows)
        return;
    recent_recording_options_ = std::move(rows);
    emit recentRecordingsChanged();
}

QString RecordViewModelAdapter::TargetIdentity(const exosnap::engine::CaptureTarget& target) {
    const QString kind = target.kind == exosnap::engine::CaptureTarget::Kind::Window ? QStringLiteral("window")
                                                                                     : QStringLiteral("display");
    return kind + QLatin1Char(':') + QString::number(static_cast<qulonglong>(target.native_id));
}

// Still arrivals update card content without resetting the GridView model.
// Resetting the QVariantList would recreate every delegate and flash the picker.
void RecordViewModelAdapter::setTargetStill(QString identity, QString source) {
    if (!target_identities_.contains(identity) || source.isEmpty())
        return;
    const bool was_stale = stale_target_stills_.remove(identity);
    if (!was_stale && target_stills_.value(identity) == source)
        return;
    target_stills_.insert(std::move(identity), std::move(source));
    emit targetStillOptionsChanged();
}

void RecordViewModelAdapter::setTargetStillUnavailable(const QString& identity) {
    // A target that never delivered a still has nothing to go stale: it stays a
    // placeholder, and the card's geometry never changes either way.
    if (identity.isEmpty() || !target_stills_.contains(identity))
        return;
    if (stale_target_stills_.contains(identity))
        return;
    stale_target_stills_.insert(identity);
    emit targetStillOptionsChanged();
}

void RecordViewModelAdapter::setVisibleTargetIdentities(const QStringList& identities) {
    QStringList filtered;
    for (const auto& identity : identities)
        if (targetVisible(identity) && !filtered.contains(identity))
            filtered.push_back(identity);
    if (visible_target_identities_ == filtered)
        return;
    visible_target_identities_ = std::move(filtered);
    emit visibleTargetIdentitiesChanged(visible_target_identities_);
}

void RecordViewModelAdapter::requestStart() {
    emit startRequested();
}
void RecordViewModelAdapter::requestStop() {
    emit stopRequested();
}
void RecordViewModelAdapter::requestPause() {
    emit pauseRequested();
}
void RecordViewModelAdapter::requestResume() {
    emit resumeRequested();
}
void RecordViewModelAdapter::requestCaptureFrame() {
    emit captureFrameRequested();
}
void RecordViewModelAdapter::requestAddMarker() {
    emit addMarkerRequested();
}
void RecordViewModelAdapter::requestSplit() {
    emit splitRequested();
}
void RecordViewModelAdapter::requestSelectTarget(int target_index, int capture_mode) {
    emit selectTargetRequested(target_index, capture_mode);
}
void RecordViewModelAdapter::requestSelectRegion(QRectF normalized_rect) {
    emit selectRegionRequested(normalized_rect);
}
void RecordViewModelAdapter::requestRegionPreset(const QString& key) {
    emit regionPresetRequested(key);
}
void RecordViewModelAdapter::requestToggleSource(const QString& key) {
    emit toggleSourceRequested(key);
}
void RecordViewModelAdapter::requestWebcamOverlayRect(QRectF normalized_rect) {
    if (webcamOverlayEditable())
        emit webcamOverlayRectRequested(normalized_rect);
}
void RecordViewModelAdapter::requestWebcamOutputVisible(bool visible) {
    if (webcamOverlayEditable())
        emit webcamOutputVisibleRequested(visible);
}
void RecordViewModelAdapter::requestCountdownSeconds(int seconds) {
    emit countdownSecondsRequested(seconds);
}
void RecordViewModelAdapter::requestDismissResult() {
    emit dismissResultRequested();
}
void RecordViewModelAdapter::requestOpenRecent(const QString& file_path) {
    if (file_path.isEmpty())
        return;
    emit openRecentRequested(file_path);
}
void RecordViewModelAdapter::requestRevealRecent(const QString& file_path) {
    if (file_path.isEmpty())
        return;
    emit revealRecentRequested(file_path);
}
} // namespace exosnap::quick
