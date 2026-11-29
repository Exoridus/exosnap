#pragma once

// LiveVerifySource.h -- everything the Live Verify control channel is allowed to
// see or do, expressed as one narrow interface.
//
// This is the security boundary, not a convenience abstraction. There is no
// "invoke method by name", no property path, no object lookup: a command that is
// not a member function here cannot be reached over the pipe, and adding one is
// a code change with a review, not a runtime capability. The methods are
// deliberately coarse (whole snapshots, whole intents) so the wire format cannot
// be used to poke at internals one field at a time.
//
// The implementation binds to the SAME application intents the QML surface uses
// (RecordViewModelAdapter::requestStart() and friends). It must never reach past
// them into the recorder or the view model -- an acceptance check that drove a
// private path would prove something users never execute.
//
// Preconditions are NOT here. They live in LiveVerifyCommandPolicy, evaluated
// against State() before any of these run, so the same predicates answer "may
// this run" and "what is available right now". An intent that still returns
// false after its precondition passed means the product refused between the two,
// and the dispatcher re-reads the policy to say why rather than inventing a
// second explanation.
//
// Every call runs on the Qt GUI thread; implementations do not need to be
// thread-safe.

#include "LiveVerifyAutomationState.h"

#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>

#include <cstdint>

namespace exosnap::live_verify {

class LiveVerifySource {
  public:
    virtual ~LiveVerifySource() = default;

    // --- Identity -----------------------------------------------------------
    // Answered by system.hello. Must carry enough for the runner to refuse a
    // process it did not mean to talk to: product version, full commit SHA,
    // build id, configuration, executable path + SHA-256, PID, install mode and
    // channel.
    [[nodiscard]] virtual QJsonObject Identity() const = 0;

    // --- Product state (protocol 2) -----------------------------------------
    // The observable state, in product vocabulary. Feeds ui.getState, the
    // precondition policy and availableActions -- one read, three consumers, so
    // a client can never be told an action is available by one of them and
    // refused by another.
    [[nodiscard]] virtual AutomationState State() const = 0;
    // Monotonic. Advances exactly when State() would compare unequal, which is
    // what lets a runner wait on "something observable changed" instead of on a
    // clock.
    [[nodiscard]] virtual std::uint64_t StateRevision() const = 0;

    // --- Read-only snapshots ------------------------------------------------
    [[nodiscard]] virtual QJsonObject SystemSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject AppSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject WindowSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject PreviewSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject RecordSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject RecordResult() const = 0;
    [[nodiscard]] virtual QJsonObject OverlaySnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject EditorSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject ReviewSnapshot() const = 0;
    [[nodiscard]] virtual QJsonObject DiagnosticsSnapshot() const = 0;

    // --- Observability surfaces (Wave C) -------------------------------------
    // Each of these answers from the ONE owner of the fact it reports -- the
    // engine's diagnostics snapshot, the recommendation engine's checklist, the
    // settings models plus the capability resolver, the logging ring, the session
    // reports on disk. None of them measures anything: a surface that took its
    // own measurement would be a second truth about a machine that already has
    // one, and the two would disagree the first time either changed.
    //
    // Separate queries rather than one everything.snapshot. They have different
    // costs, different availability stories and different consumers; a client
    // that wants the pipeline should not be made to pay for a display probe.

    // The live recording pipeline, from exosnap::engine::RecordingDiagnosticsSnapshot.
    [[nodiscard]] virtual QJsonObject PipelineSnapshot() const = 0;
    // requested / effective / running recording configuration, plus app settings.
    [[nodiscard]] virtual QJsonObject SettingsSnapshot() const = 0;
    // The structured diagnostics checklist, tiers and fix actions preserved.
    [[nodiscard]] virtual QJsonObject DiagnosticsResults() const = 0;
    // What ExoSnap OBSERVES about the machine. Read-only in every sense: nothing
    // reachable from here can change a Windows-global state.
    [[nodiscard]] virtual QJsonObject EnvironmentSnapshot() const = 0;
    // Every native top-level window with its semantic ROLE. The role plus this
    // process's identity is the automation identity; the title is reported for
    // humans and must never be matched on.
    [[nodiscard]] virtual QJsonObject WindowsSnapshot() const = 0;
    // A bounded, filtered read of the structured event ring. Never a log-file
    // API: no path, no offset, no follow. `error` is set for a malformed filter.
    [[nodiscard]] virtual QJsonObject RecentEvents(const QJsonObject& params, QString* error) const = 0;
    // The canonical on-disk session report -- the latest one when the id is
    // empty. The same document the support bundle ships, not a second report.
    [[nodiscard]] virtual QJsonObject SessionReport(const QString& recording_session_id) const = 0;

    // --- Settings and profiles (protocol 2) ---------------------------------
    // Stable PRODUCT keys, never QML property names, and every write goes
    // through the SettingsAdapter setter the QML control writes to -- so
    // validation, container/codec reconciliation, persistence and the
    // propagation into the recording side all happen exactly as for a user edit.
    [[nodiscard]] virtual QJsonObject SettingsDescribe() const = 0;
    // One key, or all of them when `key` is empty.
    [[nodiscard]] virtual QJsonObject SettingsGet(const QString& key, QString* error) const = 0;
    // Reconciliation is the product's answer, not a rejection: a write that the
    // product changes its mind about is still a success, and the caller reads
    // the result back to see what it became.
    virtual bool SettingsSet(const QString& key, const QJsonValue& value, QString* error) = 0;
    // Observes the same revision and identities used by the profile inspector.
    [[nodiscard]] virtual QJsonObject GamepadSnapshot() const = 0;
    virtual bool SelectGamepadDevice(const QString& source_id, const QString& item_id, const QString& edit_revision,
                                     const QString& choice, QString* error) = 0;
    virtual bool SelectGamepadLayout(const QString& source_id, const QString& item_id, const QString& edit_revision,
                                     const QString& choice, QString* error) = 0;
    [[nodiscard]] virtual QJsonObject AudioRoutingSnapshot() const = 0;
    virtual bool AddAudioTrack(quint64 expected_revision, QString* error) = 0;
    virtual bool AssignAudioSource(const QString& source_id, const QString& track_id, int mode,
                                   quint64 expected_revision, QString* error) = 0;
    virtual bool SetAudioTrackRecordEnabled(const QString& track_id, bool enabled, quint64 expected_revision,
                                            QString* error) = 0;

    // Clip commands use the current job generation and registered completed asset.
    [[nodiscard]] virtual QJsonObject ClipSnapshot() const = 0;
    virtual bool ClipRequest(const QString& duration_seconds, QString* error) = 0;
    virtual bool ClipConfirm(const QString& job_id, const QString& generation, QString* error) = 0;
    virtual bool ClipOpen(const QString& asset_id, QString* error) = 0;

    // Applies live overlay fields to the running recording and reports what was
    // put into effect. `fields` carries only the keys the caller wants changed;
    // everything else keeps its current value.
    //
    // `applied` is filled from the session after the store, never from the
    // request: the engine clamps the rectangle, and a caller comparing a
    // recording against what it asked for would read a clamp as a defect. It
    // also carries the sequence the update was given and the counter reading
    // taken just after it, which is a lower bound on when the state was in
    // effect -- not the timestamp of any frame.
    virtual bool WebcamOverlaySet(const QJsonObject& fields, QJsonObject* applied, QString* error) = 0;
    // The Settings card's own "Reset changes": back to the selected profile.
    virtual bool SettingsReset(QString* error) = 0;

    [[nodiscard]] virtual QJsonObject ProfilesSnapshot() const = 0;
    virtual bool ProfileSelect(const QString& id, QString* error) = 0;
    virtual bool ProfileCreate(const QString& name, QString* error) = 0;
    virtual bool ProfileRename(const QString& name, QString* error) = 0;
    virtual bool ProfileDelete(QString* error) = 0;

    // --- Notifications (protocol 2) ------------------------------------------
    // Entries by their manager-assigned SEQUENCE, which is the hub's own stable
    // identity. Never by row index: the list is reordered by dismissal, and an
    // index would address a different entry between reading and acting.
    [[nodiscard]] virtual QJsonObject NotificationsSnapshot() const = 0;
    virtual bool NotificationDismiss(qint64 sequence, QString* error) = 0;
    // `which` is "primary" | "secondary" -- the two buttons the entry offers.
    virtual bool NotificationInvokeAction(qint64 sequence, const QString& which, QString* error) = 0;
    // Raises a notification the product did not decide to raise. It travels the
    // ordinary pipeline -- same manager, same hub, same toast surface -- and is
    // marked synthetic everywhere it appears, because it is evidence about
    // RENDERING and never about behaviour. `type_name` is a NotificationType
    // spelling; on success `out_sequence` receives the manager-assigned identity.
    virtual bool NotificationRaise(const QString& type_name, const QString& title, const QString& body,
                                   const QString& action_name, const QString& action_payload, qint64* out_sequence,
                                   QString* error) = 0;

    // --- Diagnostics and logs (protocol 2) -----------------------------------
    virtual bool DiagnosticsRun(QString* error) = 0;
    // The session-scoped in-depth diagnostics switch. Turning it on in
    // a standard process raises the same restart offer the switch raises; it does
    // not elevate anything by itself.
    virtual bool DiagnosticsSetInDepth(bool enabled, QString* error) = 0;
    virtual bool LogsOpen(QString* error) = 0;

    // --- Lifetime (protocol 2) -------------------------------------------------
    // The tray Quit's guard chain. Returns false with the guard's answer when a
    // recording, export, remux or finalize keeps the application open; true
    // means the normal shutdown has been scheduled and the process will exit.
    virtual bool AppQuit(QString* error) = 0;

    // --- Blocking surfaces (protocol 2) --------------------------------------
    // Only the actions the surface really offers. There is no failure injection
    // here and never will be: raising a recovery or crash surface is something
    // the product does in response to a real event, not a command.
    virtual bool RecoveryContinue(int index, QString* error) = 0;
    virtual bool RecoveryDiscard(int index, QString* error) = 0;
    virtual bool RecoveryDismiss(QString* error) = 0;
    virtual bool CrashReportSend(QString* error) = 0;
    virtual bool CrashReportDecline(QString* error) = 0;
    virtual bool RecordingErrorDismiss(QString* error) = 0;
    virtual bool RecordingErrorSendReport(QString* error) = 0;

    // --- Intents ------------------------------------------------------------
    // All return false with a filled `error` rather than throwing; a refused
    // intent is a normal, reportable acceptance outcome.

    // Places the main window on the named screen. The name is QScreen::name(),
    // which on Windows is the monitor's friendly name (e.g. "27GL850") and NOT
    // the "\\\\.\\DISPLAYn" device name -- callers should read it out of
    // SystemSnapshot() rather than construct it. Deliberately the ONLY window
    // mutation exposed: the
    // cross-monitor Preview check needs a boundary crossing, and no acceptance
    // requirement needs arbitrary HWND style changes.
    virtual bool MoveWindowToScreen(const QString& screen_name, QString* error) = 0;

    // Selects a capture target the way a source-picker click does.
    // A nonzero `hwnd` selects an exact live window instead of using `title_filter`.
    virtual bool SelectRecordTarget(const QString& kind, const QString& title_filter, quintptr hwnd,
                                    QString* error) = 0;

    // Applies an exact physical-pixel region on a monitor through the same
    // mode switch and selectRegion() path a source-picker region choice takes.
    // The rect is relative to the monitor's own origin. `display_device` is a
    // \\.\DISPLAYn name; empty keeps the currently selected monitor. This
    // expresses the capture contract, not the selector gesture, so a scenario
    // can prove region geometry without synthesised pointer input.
    virtual bool SelectRecordRegion(const QString& display_device, int x, int y, int width, int height,
                                    QString* error) = 0;

    // Enters Region mode and opens the real selector overlay, exactly as
    // choosing the Region tab and "Use source" does, without committing a
    // region. The overlay's gesture, commit and cancel remain pointer work.
    virtual bool OpenRegionSelector(const QString& display_device, QString* error) = 0;

    virtual bool RecordStart(QString* error) = 0;
    virtual bool RecordPause(QString* error) = 0;
    virtual bool RecordResume(QString* error) = 0;
    virtual bool RecordStop(QString* error) = 0;
    virtual bool RecordSplit(QString* error) = 0;
    virtual bool RecordCaptureFrame(QString* error) = 0;
    // The marker hotkey's own action, and the transport press that cancels a
    // running countdown -- both product behaviours, neither of them reachable
    // before. cancelCountdown presses the same transport a user presses; the
    // command exists so the INTENT is expressible and can carry a precondition.
    virtual bool RecordAddMarker(QString* error) = 0;
    virtual bool RecordCancelCountdown(QString* error) = 0;

    // --- Shell intents (protocol 2) -----------------------------------------

    // Navigates through the shell's single navigation edge -- the same one the
    // five tabs, Ctrl+1..5 and every notification action write to. `page` is a
    // product page name, never an index.
    virtual bool Navigate(const QString& page, QString* error) = 0;

    enum class RevealOutcome {
        Revealed,
        // The name is not one of the surface's automation targets. A client
        // error, and answered as one -- a silent no-op here is the exact defect
        // --settings-visual-bottom had: every capture claimed to show the end of
        // the page while showing its top.
        UnknownTarget,
        // The target is a real one and it did not end up in the viewport, or the
        // surface could not be reached at all. NOT the same statement as
        // UnknownTarget, and it must not borrow that code: "you asked for
        // something that does not exist" and "what you asked for did not happen"
        // send a runner to two different places.
        Failed,
    };
    [[nodiscard]] virtual RevealOutcome Reveal(const QString& surface, const QString& target, QString* error) = 0;
    virtual bool ScrollHome(const QString& surface, QString* error) = 0;
    virtual bool ScrollEnd(const QString& surface, QString* error) = 0;

    // --- Update intents -----------------------------------------------------
    // Both bind to the SAME product paths the Settings update card drives. An
    // automation-only shortcut into the update engine would prove something no
    // user executes -- and for the update path that is the whole point, since
    // what is being accepted is the real handoff, not a test harness's.

    // The card's "Check for updates": the manual check, with its recording
    // guard and its loop-guard reset. Asynchronous -- the result arrives as an
    // update state change.
    virtual bool UpdateCheck(QString* error) = 0;
    // The card's primary action when an update is offered: stage the updater and
    // launch it. Asynchronous, and the meaningful completion is the CHILD
    // process, not this call.
    virtual bool UpdateApply(QString* error) = 0;
    // What the last apply actually started, for a client that has to reach the
    // child: pid, the staged executable and its SHA-256, the pinned target
    // version, and the endpoint the child was given. Empty before the first
    // launch. Read-only.
    [[nodiscard]] virtual QJsonObject UpdaterLaunchSnapshot() const = 0;

    virtual bool SetSourcePickerOpen(bool open, QString* error) = 0;
    virtual bool SetNotificationHubOpen(bool open, QString* error) = 0;
    virtual bool ClearNotifications(QString* error) = 0;

    // --- Edit intents (protocol 2) ------------------------------------------
    // Clamping, trim ordering, keyframe snapping and the close teardown all stay
    // where they are: these call the same Q_INVOKABLE seams the Edit surface's
    // own controls and keys call.
    virtual bool EditOpen(QString* error) = 0;
    virtual bool ReviewPlayPause(QString* error) = 0;
    virtual bool ReviewSeek(qint64 position_ms, QString* error) = 0;
    virtual bool ReviewEdit(QString* error) = 0;
    virtual bool EditPlayPause(QString* error) = 0;
    virtual bool EditSeek(qint64 position_ms, QString* error) = 0;
    virtual bool EditSetTrimIn(qint64 position_ms, QString* error) = 0;
    virtual bool EditSetTrimOut(qint64 position_ms, QString* error) = 0;
    virtual bool EditTimelineHome(QString* error) = 0;
    virtual bool EditTimelineEnd(QString* error) = 0;
    virtual bool EditClose(QString* error) = 0;
    // The export panel's own start and cancel. Product semantics only: there is
    // no "write this file" here, and the destination stays whatever the panel
    // resolved from the settings and the clip.
    virtual bool ExportStart(QString* error) = 0;
    virtual bool ExportCancel(QString* error) = 0;

    // --- Edit workspace (protocol 2) ----------------------------------------
    // Each of these calls the Q_INVOKABLE the timeline, the Media panel, Details
    // or a shortcut calls, with the interaction options (snapping, ripple, auto
    // crossfade, linked selection) the user has set. Overlap rules, snapping,
    // linked groups and history stay in the workspace model.
    //
    // A refusal by the timeline model is NOT a failed intent: the intent was
    // delivered, and the model's answer is observed through LastEditOutcome().
    enum class EditIntent {
        Delivered,
        // An id or value that names nothing the workspace holds. A client
        // error, answered as one.
        InvalidTarget,
        // The surface could not be reached, or the product refused before the
        // model was asked.
        Failed,
    };

    // What the last timeline edit attempt did. `sequence` advances once per
    // attempt that reached the model, accepted or refused; `accepted` is that
    // attempt's answer and `error` the text the timeline header shows.
    struct EditOutcome {
        quint64 sequence = 0;
        bool accepted = true;
        QString error;
    };
    [[nodiscard]] virtual EditOutcome LastEditOutcome() const = 0;

    // The Media panel's import, from one local file. Asynchronous: the probe
    // runs off the GUI thread and the result lands in the media list.
    virtual EditIntent EditImportMedia(const QString& path, bool append, qint64 at_ms, QString* error) = 0;
    // A History row: a completed recording this process knows by its path.
    virtual EditIntent EditAppendRecording(const QString& path, qint64 at_ms, QString* error) = 0;
    // `at_ms` < 0 appends at the timeline end.
    virtual EditIntent EditAppendMedia(quint64 media_id, qint64 at_ms, QString* error) = 0;
    virtual EditIntent EditSelectClip(quint64 clip_id, QString* error) = 0;
    // Transitions are named by their outgoing clip, as the surface names them.
    virtual EditIntent EditSelectTransition(quint64 outgoing_clip_id, QString* error) = 0;
    virtual EditIntent EditSelectGap(quint64 track_id, qint64 at_ms, QString* error) = 0;
    virtual EditIntent EditMoveClip(quint64 clip_id, qint64 at_ms, bool snap, QString* error) = 0;
    virtual EditIntent EditTrimClip(quint64 clip_id, qint64 in_ms, qint64 out_ms, QString* error) = 0;
    virtual EditIntent EditSplit(QString* error) = 0;
    virtual EditIntent EditDelete(bool ripple, QString* error) = 0;
    // The gap-closure preview and its Apply, as one intent.
    virtual EditIntent EditCloseGap(QString* error) = 0;
    // `confirmed` is the answer to the track-delete confirmation dialog.
    virtual EditIntent EditDeleteTrack(quint64 track_id, bool confirmed, QString* error) = 0;
    virtual EditIntent EditUndo(QString* error) = 0;
    virtual EditIntent EditRedo(QString* error) = 0;
    // `clip_id` 0 means the selected clip; `duration_ms` is the Transitions
    // panel's default when not positive.
    virtual EditIntent EditApplyCrossfade(quint64 clip_id, qint64 duration_ms, QString* error) = 0;
    virtual EditIntent EditRemoveTransition(QString* error) = 0;
    virtual EditIntent EditSetJunctionWindow(qint64 start_ms, qint64 end_ms, QString* error) = 0;
    // `curve` is "linear" | "smooth" | "bias"; bias in [-1, 1].
    virtual EditIntent EditSetJunctionCurve(const QString& curve, double bias, QString* error) = 0;
    // `law` is "equalGain" | "equalPower".
    virtual EditIntent EditSetJunctionAudioLaw(const QString& law, QString* error) = 0;
    virtual EditIntent EditSetJunctionCut(qint64 at_ms, QString* error) = 0;
    virtual EditIntent EditSetClipFade(quint64 clip_id, bool incoming, qint64 duration_ms, QString* error) = 0;
    virtual EditIntent EditSetFixedTimelineEnd(bool fixed, qint64 end_ms, QString* error) = 0;
    // `option` is "snapping" | "ripple" | "autoCrossfade" | "linkedSelection".
    virtual EditIntent EditSetOption(const QString& option, bool enabled, QString* error) = 0;
    virtual EditIntent EditSetSelectionBoundary(bool out, QString* error) = 0;

    virtual EditIntent EditSetPlaying(bool playing, QString* error) = 0;
    virtual EditIntent EditFrameStep(int direction, QString* error) = 0;
    virtual EditIntent EditSetVolume(double volume, QString* error) = 0;
    // Details' "Confirm selection". The ids are the monitoring track ids the
    // editor snapshot reports.
    virtual EditIntent EditConfirmMonitoring(const QStringList& track_ids, bool overlap_confirmed, QString* error) = 0;

    // `panel` is "media" | "details"; `tab` is "history" | "media" |
    // "transitions". Pinning is refused by the page when the viewer is too
    // narrow; the reported layout is the answer.
    virtual EditIntent EditSetPanel(const QString& panel, bool open, bool pinned, QString* error) = 0;
    virtual EditIntent EditSetSourceTab(const QString& tab, QString* error) = 0;

    // Only the keys present change. Values are the Details export controls'
    // own keys.
    virtual bool ExportSetOptions(const QJsonObject& options, QString* error) = 0;
    // The review dialog's Export and Cancel.
    virtual bool ExportConfirm(QString* error) = 0;
    virtual bool ExportDiscard(QString* error) = 0;
    // Back to the options after a finished or failed run.
    virtual bool ExportReset(QString* error) = 0;
};

} // namespace exosnap::live_verify
