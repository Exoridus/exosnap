#pragma once

// QuickLiveVerifySource.h -- binds the Live Verify control channel to the real
// running application.
//
// Every intent below routes through the Q_INVOKABLE request methods the QML
// surfaces call -- RecordViewModelAdapter's transport requests, the shell's one
// navigation edge, EditSessionAdapter's clamping seek/trim, the notification
// adapter's hub. That is the point: an acceptance check that reached
// RecordingCoordinator directly would prove the engine works while saying
// nothing about the product, and would keep passing after the button stopped
// being wired to it. The control channel observes and drives product semantics;
// it never owns any.
//
// It owns no preconditions either. State() answers what the product state IS,
// LiveVerifyCommandPolicy decides from that what may run, and the same answer
// feeds availableActions -- so the channel cannot report an action as available
// and then refuse it.
//
// The one exception, and it is a narrow one, is window.moveToScreen: placing a
// window on a screen is not an intent the product exposes to users at all. It
// exists because the cross-monitor Preview defect needs a boundary crossing, and
// synthesising a mouse drag is ruled out (CLAUDE.md). The human drag stays a
// manual gate precisely because this is not the same thing.
//
// A QObject because the revision counter has to observe: it recomputes the
// automation state whenever one of the signals behind it fires and advances only
// when the state actually differs. Not "increment on every notify" -- the record
// adapter's aggregated `changed` fires on every elapsed-time tick, and a
// revision that moved with the clock would be a number a runner could never wait
// on.

#include "live_verify/LiveVerifyAutomationState.h"
#include "live_verify/LiveVerifySource.h"

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>

#include <cstdint>

class QQuickWindow;

namespace exosnap::quick {

class QuickApplication;

class QuickLiveVerifySource final : public QObject, public live_verify::LiveVerifySource {
    Q_OBJECT

  public:
    QuickLiveVerifySource(QuickApplication& application, QQuickWindow* root_window, QObject* parent = nullptr);

    [[nodiscard]] QJsonObject Identity() const override;
    [[nodiscard]] live_verify::AutomationState State() const override;
    [[nodiscard]] std::uint64_t StateRevision() const override;
    [[nodiscard]] QJsonObject SystemSnapshot() const override;
    [[nodiscard]] QJsonObject AppSnapshot() const override;
    [[nodiscard]] QJsonObject WindowSnapshot() const override;
    [[nodiscard]] QJsonObject PreviewSnapshot() const override;
    [[nodiscard]] QJsonObject RecordSnapshot() const override;
    [[nodiscard]] QJsonObject RecordResult() const override;
    [[nodiscard]] QJsonObject OverlaySnapshot() const override;
    [[nodiscard]] QJsonObject EditorSnapshot() const override;
    [[nodiscard]] QJsonObject ReviewSnapshot() const override;
    [[nodiscard]] QJsonObject DiagnosticsSnapshot() const override;

    [[nodiscard]] QJsonObject PipelineSnapshot() const override;
    [[nodiscard]] QJsonObject SettingsSnapshot() const override;
    [[nodiscard]] QJsonObject DiagnosticsResults() const override;
    [[nodiscard]] QJsonObject EnvironmentSnapshot() const override;
    [[nodiscard]] QJsonObject WindowsSnapshot() const override;
    [[nodiscard]] QJsonObject RecentEvents(const QJsonObject& params, QString* error) const override;
    [[nodiscard]] QJsonObject SessionReport(const QString& recording_session_id) const override;

    bool MoveWindowToScreen(const QString& screen_name, QString* error) override;
    bool SelectRecordTarget(const QString& kind, const QString& title_filter, quintptr hwnd, QString* error) override;
    bool SelectRecordRegion(const QString& display_device, int x, int y, int width, int height,
                            QString* error) override;
    bool OpenRegionSelector(const QString& display_device, QString* error) override;
    bool RecordStart(QString* error) override;
    bool RecordPause(QString* error) override;
    bool RecordResume(QString* error) override;
    bool RecordStop(QString* error) override;
    bool RecordSplit(QString* error) override;
    bool RecordCaptureFrame(QString* error) override;
    bool RecordAddMarker(QString* error) override;
    bool RecordCancelCountdown(QString* error) override;

    [[nodiscard]] QJsonObject SettingsDescribe() const override;
    [[nodiscard]] QJsonObject SettingsGet(const QString& key, QString* error) const override;
    bool SettingsSet(const QString& key, const QJsonValue& value, QString* error) override;
    [[nodiscard]] QJsonObject GamepadSnapshot() const override;
    bool SelectGamepadDevice(const QString& source_id, const QString& item_id, const QString& edit_revision,
                             const QString& choice, QString* error) override;
    bool SelectGamepadLayout(const QString& source_id, const QString& item_id, const QString& edit_revision,
                             const QString& choice, QString* error) override;
    [[nodiscard]] QJsonObject AudioRoutingSnapshot() const override;
    bool AddAudioTrack(quint64 expected_revision, QString* error) override;
    bool AssignAudioSource(const QString& source_id, const QString& track_id, int mode, quint64 expected_revision,
                           QString* error) override;
    bool SetAudioTrackRecordEnabled(const QString& track_id, bool enabled, quint64 expected_revision,
                                    QString* error) override;
    [[nodiscard]] QJsonObject ClipSnapshot() const override;
    bool ClipRequest(const QString& duration_seconds, QString* error) override;
    bool ClipConfirm(const QString& job_id, const QString& generation, QString* error) override;
    bool ClipOpen(const QString& asset_id, QString* error) override;
    bool WebcamOverlaySet(const QJsonObject& fields, QJsonObject* applied, QString* error) override;
    bool SettingsReset(QString* error) override;

    [[nodiscard]] QJsonObject ProfilesSnapshot() const override;
    bool ProfileSelect(const QString& id, QString* error) override;
    bool ProfileCreate(const QString& name, QString* error) override;
    bool ProfileRename(const QString& name, QString* error) override;
    bool ProfileDelete(QString* error) override;

    [[nodiscard]] QJsonObject NotificationsSnapshot() const override;
    bool NotificationRaise(const QString& type_name, const QString& title, const QString& body,
                           const QString& action_name, const QString& action_payload, qint64* out_sequence,
                           QString* error) override;
    bool NotificationDismiss(qint64 sequence, QString* error) override;
    bool NotificationInvokeAction(qint64 sequence, const QString& which, QString* error) override;

    bool DiagnosticsRun(QString* error) override;
    bool DiagnosticsSetInDepth(bool enabled, QString* error) override;
    bool LogsOpen(QString* error) override;
    bool AppQuit(QString* error) override;

    bool RecoveryContinue(int index, QString* error) override;
    bool RecoveryDiscard(int index, QString* error) override;
    bool RecoveryDismiss(QString* error) override;
    bool CrashReportSend(QString* error) override;
    bool CrashReportDecline(QString* error) override;
    bool RecordingErrorDismiss(QString* error) override;
    bool RecordingErrorSendReport(QString* error) override;

    bool ExportStart(QString* error) override;
    bool ExportCancel(QString* error) override;
    bool ExportSetOptions(const QJsonObject& options, QString* error) override;
    bool ExportConfirm(QString* error) override;
    bool ExportDiscard(QString* error) override;
    bool ExportReset(QString* error) override;

    [[nodiscard]] EditOutcome LastEditOutcome() const override;
    EditIntent EditImportMedia(const QString& path, bool append, qint64 at_ms, QString* error) override;
    EditIntent EditAppendRecording(const QString& path, qint64 at_ms, QString* error) override;
    EditIntent EditAppendMedia(quint64 media_id, qint64 at_ms, QString* error) override;
    EditIntent EditSelectClip(quint64 clip_id, QString* error) override;
    EditIntent EditSelectTransition(quint64 outgoing_clip_id, QString* error) override;
    EditIntent EditSelectGap(quint64 track_id, qint64 at_ms, QString* error) override;
    EditIntent EditMoveClip(quint64 clip_id, qint64 at_ms, bool snap, QString* error) override;
    EditIntent EditTrimClip(quint64 clip_id, qint64 in_ms, qint64 out_ms, QString* error) override;
    EditIntent EditSplit(QString* error) override;
    EditIntent EditDelete(bool ripple, QString* error) override;
    EditIntent EditCloseGap(QString* error) override;
    EditIntent EditDeleteTrack(quint64 track_id, bool confirmed, QString* error) override;
    EditIntent EditUndo(QString* error) override;
    EditIntent EditRedo(QString* error) override;
    EditIntent EditApplyCrossfade(quint64 clip_id, qint64 duration_ms, QString* error) override;
    EditIntent EditRemoveTransition(QString* error) override;
    EditIntent EditSetJunctionWindow(qint64 start_ms, qint64 end_ms, QString* error) override;
    EditIntent EditSetJunctionCurve(const QString& curve, double bias, QString* error) override;
    EditIntent EditSetJunctionAudioLaw(const QString& law, QString* error) override;
    EditIntent EditSetJunctionCut(qint64 at_ms, QString* error) override;
    EditIntent EditSetClipFade(quint64 clip_id, bool incoming, qint64 duration_ms, QString* error) override;
    EditIntent EditSetFixedTimelineEnd(bool fixed, qint64 end_ms, QString* error) override;
    EditIntent EditSetOption(const QString& option, bool enabled, QString* error) override;
    EditIntent EditSetSelectionBoundary(bool out, QString* error) override;
    EditIntent EditSetPlaying(bool playing, QString* error) override;
    EditIntent EditFrameStep(int direction, QString* error) override;
    EditIntent EditSetVolume(double volume, QString* error) override;
    EditIntent EditConfirmMonitoring(const QStringList& track_ids, bool overlap_confirmed, QString* error) override;
    EditIntent EditSetPanel(const QString& panel, bool open, bool pinned, QString* error) override;
    EditIntent EditSetSourceTab(const QString& tab, QString* error) override;

    bool Navigate(const QString& page, QString* error) override;
    [[nodiscard]] RevealOutcome Reveal(const QString& surface, const QString& target, QString* error) override;
    bool ScrollHome(const QString& surface, QString* error) override;
    bool ScrollEnd(const QString& surface, QString* error) override;
    bool SetSourcePickerOpen(bool open, QString* error) override;
    bool SetNotificationHubOpen(bool open, QString* error) override;
    bool ClearNotifications(QString* error) override;

    bool EditOpen(QString* error) override;
    bool ReviewPlayPause(QString* error) override;
    bool ReviewSeek(qint64 position_ms, QString* error) override;
    bool ReviewEdit(QString* error) override;
    bool EditPlayPause(QString* error) override;
    bool EditSeek(qint64 position_ms, QString* error) override;
    bool EditSetTrimIn(qint64 position_ms, QString* error) override;
    bool EditSetTrimOut(qint64 position_ms, QString* error) override;
    bool EditTimelineHome(QString* error) override;
    bool EditTimelineEnd(QString* error) override;
    bool EditClose(QString* error) override;

    bool UpdateCheck(QString* error) override;
    bool UpdateApply(QString* error) override;
    [[nodiscard]] QJsonObject UpdaterLaunchSnapshot() const override;

  signals:
    // The observable state changed, and the revision has already been advanced.
    // main.cpp turns this into the ui.stateChanged event -- the protocol-2
    // settle signal for everything that has no domain event of its own, the
    // blocking surfaces above all.
    void observableStateChanged();

  private:
    // Recomputes State() and advances the revision only if it differs. Connected
    // to every signal that can move one of the fields; extra connections are
    // therefore harmless, and a missing one is the only real failure mode.
    void refreshObservableState();
    // The page-scoped QML object a reveal/scroll command addresses, or null when
    // that page is not loaded. Constant object names only -- a client-supplied
    // string never reaches findChild().
    [[nodiscard]] QObject* pageObjectFor(const QString& surface) const;
    // Blocks, bounded, until the shell reports `page_index`'s content loaded.
    [[nodiscard]] bool waitForDestinationReady(int page_index, const QString& page, QString* error);
    // The hub row holding `sequence`, or -1. The hub's model is index-addressed
    // and the wire is sequence-addressed on purpose: the list reorders on
    // dismissal, so an index a client read a moment ago can name a different
    // entry by the time it acts on it.
    [[nodiscard]] int notificationRowForSequence(qint64 sequence) const;

    QuickApplication& application_;
    QPointer<QQuickWindow> root_window_;
    live_verify::AutomationState observed_;
    std::uint64_t revision_ = 0;
    // Hashed once per staged path: the staged updater is rebuilt on every apply,
    // but within one launch the bytes do not change, and re-hashing a ~2 MB image
    // on every getState would make a poll expensive for no new information.
    mutable QString staged_updater_path_;
    mutable QString staged_updater_sha256_;
    // The executable hash is the artifact binding, and hashing a ~40 MB image on
    // every hello would put a visible cost into a channel that must not perturb
    // what it measures. Computed once, on first use.
    mutable QString executable_sha256_;
};

} // namespace exosnap::quick
