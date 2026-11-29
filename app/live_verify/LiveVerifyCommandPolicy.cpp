#include "LiveVerifyCommandPolicy.h"
#include "models/RecordingCapabilities.h"
#include <update/distribution_context.h>

#include <QJsonArray>

#include <algorithm>
#include <initializer_list>

namespace exosnap::live_verify {
namespace {

// Allowed() and Refuse() are the shared refusal shape (control/command_policy.h):
// `requires` and `actual` always carry the SAME key, so a runner diffs them
// instead of reading prose.
using exosnap::control::Allowed;
using exosnap::control::Refuse;

QString Text(const char* literal) {
    return QString::fromLatin1(literal);
}

QJsonValue BlockingSurfaceValue(const QString& surface) {
    return surface.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(surface);
}

// The one guard that is shared, because it is one product rule: while a
// recovery / crash-consent / recording-error surface is up, the user has a
// question in front of them that has not been answered, and a page swapped or a
// popup opened behind it is a change they never asked for.
//
// Deliberately NOT applied to the transport (pause/resume/stop): a running
// recording that cannot be stopped is the worse state, and that asymmetry is the
// product's, stated in BlockingSurfaceArbiter.
PreconditionVerdict RefuseUnderBlockingSurface(const AutomationState& state) {
    if (!state.blocked())
        return Allowed();
    return Refuse(
        error_code::kBlocked,
        QStringLiteral("A %1 surface is open; answer it before driving the shell").arg(state.blocking_surface),
        QStringLiteral("blockingSurface"), QJsonValue(QJsonValue::Null), BlockingSurfaceValue(state.blocking_surface));
}

PreconditionVerdict RequireEditSession(const AutomationState& state, const char* command) {
    if (state.edit_session_open)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("%1 requires an open edit session").arg(Text(command)),
                  QStringLiteral("editSession"), QStringLiteral("open"), QStringLiteral("closed"));
}

// --- Per-command preconditions ---------------------------------------------

PreconditionVerdict NoPrecondition(const AutomationState&) {
    return Allowed();
}

PreconditionVerdict CanNavigate(const AutomationState& state) {
    return RefuseUnderBlockingSurface(state);
}

PreconditionVerdict CanScroll(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (IsScrollableSurface(state.page))
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("The %1 page has no scrollable surface to address").arg(state.page),
                  QStringLiteral("page"), QStringLiteral("settings|diagnostics|logs"), state.page);
}

// The command whose false success this whole cut exists to remove.
//
// Order matters and is the taxonomy in one function. A blocking surface and a
// diagnostics blocker are `blocked` -- the state would be right and a product
// rule refuses anyway. Everything else is `invalid_state` -- the state is simply
// the wrong one. A runner needs the difference because the first is a product
// behaviour to record and the second is a test that drove the app wrong.
PreconditionVerdict CanStartRecording(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.recording_state == QLatin1String("Blocked")) {
        return Refuse(error_code::kBlocked,
                      QStringLiteral("Recording is blocked by a diagnostics blocker; clear it first"),
                      QStringLiteral("recordingState"), QStringLiteral("!Blocked"), state.recording_state);
    }
    if (state.can_start)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.start is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("canStart"), true, false);
}

PreconditionVerdict CanPause(const AutomationState& state) {
    if (state.can_pause)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.pause is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("canPause"), true, false);
}

// The live overlay fields are the only part of the webcam configuration a
// recording can change under itself, which is why this is a command of its own
// and not a relaxation of settings.set. Outside a running recording there is no
// session to apply it to, and answering `applied` from a stored setting would
// report something no frame was composited with.
PreconditionVerdict CanSetWebcamOverlay(const AutomationState& state) {
    if (state.recording_state == QLatin1String("Recording") || state.recording_state == QLatin1String("Paused"))
        return Allowed();
    return Refuse(
        error_code::kInvalidState,
        QStringLiteral("webcam.overlay.set applies to a running recording; the state is %1").arg(state.recording_state),
        QStringLiteral("recordingState"), true, false);
}

PreconditionVerdict CanResume(const AutomationState& state) {
    if (state.can_resume)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.resume is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("canResume"), true, false);
}

PreconditionVerdict CanStop(const AutomationState& state) {
    if (state.can_stop)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.stop is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("canStop"), true, false);
}

PreconditionVerdict CanSplit(const AutomationState& state) {
    if (state.can_split)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.split is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("splitEnabled"), true, false);
}

PreconditionVerdict CanConfirmClip(const AutomationState& state) {
    if (!product::kRecordingClipsAvailable)
        return Refuse(error_code::kUnavailable, Text(product::kRecordingClipsUnavailableReason),
                      QStringLiteral("recordingClipsAvailable"), true, product::kRecordingClipsAvailable);
    return CanNavigate(state);
}

PreconditionVerdict CanRequestClip(const AutomationState& state) {
    if (const auto blocked = CanConfirmClip(state); !blocked.allowed())
        return blocked;
    if (state.can_request_clip)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Recording clips are not available"),
                  QStringLiteral("canRequestClip"), true, false);
}

PreconditionVerdict CanCaptureFrame(const AutomationState& state) {
    if (state.can_capture_frame)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.captureFrame is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("captureFrameEnabled"), true, false);
}

PreconditionVerdict CanSelectTarget(const AutomationState& state) {
    if (state.can_select_source)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("The capture source cannot be changed in the %1 state").arg(state.recording_state),
                  QStringLiteral("canSelectSource"), true, false);
}

PreconditionVerdict CanOpenSourcePicker(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.page != QLatin1String(page_name::kRecord)) {
        return Refuse(error_code::kInvalidState, QStringLiteral("The source picker belongs to the Record page"),
                      QStringLiteral("page"), Text(page_name::kRecord), state.page);
    }
    return CanSelectTarget(state);
}

PreconditionVerdict CanOpenEdit(const AutomationState& state) {
    if (state.can_open_edit)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("There is no completed recording this process can open in the editor"),
                  QStringLiteral("canOpenEdit"), true, false);
}

PreconditionVerdict CanUseReview(const AutomationState& state) {
    if (const auto blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.page != QLatin1String(page_name::kRecord))
        return Refuse(error_code::kInvalidState, QStringLiteral("Recording Review belongs to the Record page"),
                      QStringLiteral("page"), Text(page_name::kRecord), state.page);
    if (state.review_active)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No recording is open in Review"),
                  QStringLiteral("reviewActive"), true, false);
}

PreconditionVerdict CanPlayReview(const AutomationState& state) {
    if (const auto review = CanUseReview(state); !review.allowed())
        return review;
    if (state.review_can_play)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Review playback is not available"),
                  QStringLiteral("reviewCanPlay"), true, false);
}

PreconditionVerdict CanEditReview(const AutomationState& state) {
    if (const auto review = CanUseReview(state); !review.allowed())
        return review;
    if (state.review_can_edit)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("The completed recording is not available"),
                  QStringLiteral("reviewCanEdit"), true, false);
}

PreconditionVerdict CanSeekReview(const AutomationState& state) {
    if (const auto review = CanUseReview(state); !review.allowed())
        return review;
    if (state.review_can_seek)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Review seeking is not available"),
                  QStringLiteral("reviewCanSeek"), true, false);
}

PreconditionVerdict CanPlayPause(const AutomationState& state) {
    return RequireEditSession(state, "edit.playPause");
}
PreconditionVerdict CanSeek(const AutomationState& state) {
    return RequireEditSession(state, "edit.seek");
}
PreconditionVerdict CanSetTrimIn(const AutomationState& state) {
    return RequireEditSession(state, "edit.setTrimIn");
}
PreconditionVerdict CanSetTrimOut(const AutomationState& state) {
    return RequireEditSession(state, "edit.setTrimOut");
}
PreconditionVerdict CanTimelineHome(const AutomationState& state) {
    return RequireEditSession(state, "edit.timelineHome");
}
PreconditionVerdict CanTimelineEnd(const AutomationState& state) {
    return RequireEditSession(state, "edit.timelineEnd");
}

// --- Edit workspace ------------------------------------------------------------
//
// The timeline commands read the same facts the Edit surface's buttons read:
// an open workspace, a selection of the right kind, a history step to take. A
// blocking surface covers the whole window, so nothing behind it is editable.

PreconditionVerdict CanChangeWorkspace(const AutomationState& state) {
    return RefuseUnderBlockingSurface(state);
}

PreconditionVerdict CanEditTimeline(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    return RequireEditSession(state, "This timeline command");
}

PreconditionVerdict CanStartEditPlayback(const AutomationState& state) {
    if (const PreconditionVerdict open = CanEditTimeline(state); !open.allowed())
        return open;
    if (state.edit_monitoring_confirmation_required)
        return Refuse(error_code::kBlocked, QStringLiteral("Confirm the monitoring selection before playback"),
                      QStringLiteral("monitoringConfirmationRequired"), false, true);
    if (state.edit_playback == QLatin1String("none"))
        return Refuse(error_code::kInvalidState, QStringLiteral("The edit player has no source ready for playback"),
                      QStringLiteral("editPlayback"), QStringLiteral("paused|playing"), state.edit_playback);
    return Allowed();
}

PreconditionVerdict CanAppendMedia(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.edit_media_count > 0)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("The Media panel holds no imported media"),
                  QStringLiteral("mediaCount"), QStringLiteral(">0"), state.edit_media_count);
}

PreconditionVerdict CanDeleteSelection(const AutomationState& state) {
    if (const PreconditionVerdict open = CanEditTimeline(state); !open.allowed())
        return open;
    if (state.edit_selected_clip != 0 || state.edit_selected_spacer != 0 || state.edit_gap_selected)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Nothing on the timeline is selected"),
                  QStringLiteral("selection"), QStringLiteral("clip|spacer|gap"), QStringLiteral("none"));
}

PreconditionVerdict CanCloseGap(const AutomationState& state) {
    if (const PreconditionVerdict open = CanEditTimeline(state); !open.allowed())
        return open;
    if (state.edit_gap_selected)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No gap is selected"), QStringLiteral("gapSelected"), true,
                  false);
}

PreconditionVerdict CanEditTransition(const AutomationState& state) {
    if (const PreconditionVerdict open = CanEditTimeline(state); !open.allowed())
        return open;
    if (state.edit_selected_transition != 0)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No transition is selected"),
                  QStringLiteral("selectedTransition"), QStringLiteral(">0"), 0);
}

PreconditionVerdict CanUndo(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.edit_can_undo)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("There is no edit to undo"), QStringLiteral("canUndo"),
                  true, false);
}

PreconditionVerdict CanRedo(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.edit_can_redo)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("There is no undone edit to redo"),
                  QStringLiteral("canRedo"), true, false);
}

PreconditionVerdict CanConfirmMonitoring(const AutomationState& state) {
    if (const PreconditionVerdict open = CanEditTimeline(state); !open.allowed())
        return open;
    if (state.edit_monitoring_track_count > 0)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("The current source offers no audio tracks to monitor"),
                  QStringLiteral("monitoringTracks"), QStringLiteral(">0"), state.edit_monitoring_track_count);
}

// The panels belong to the Edit page, which is loaded on its first visit and
// lays them out against its own width. Asking for them from another page would
// change a surface nobody can see.
PreconditionVerdict CanArrangeEditPanels(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (state.page == QLatin1String(page_name::kEdit))
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("The Edit panels belong to the Edit page"),
                  QStringLiteral("page"), Text(page_name::kEdit), state.page);
}

PreconditionVerdict CanCloseEdit(const AutomationState& state) {
    if (const PreconditionVerdict open = RequireEditSession(state, "edit.close"); !open.allowed())
        return open;
    if (!state.edit_export_running)
        return Allowed();
    // Not `blocked`: a running export IS the wrong state for a close, and the
    // panel state, the trim range and the remux thread all belong to the clip
    // the export is reading.
    return Refuse(error_code::kInvalidState, QStringLiteral("An export is running; the edit session cannot be closed"),
                  QStringLiteral("exportRunning"), false, true);
}

// --- Update ------------------------------------------------------------------
//
// Both commands read the state the update CARD publishes, not a second derived
// view of the update engine. The card already resolves every rule that decides
// whether its button does anything -- the recording guard, distribution ownership,
// the loop guard, an updater already running -- and re-deriving those here would
// be the drift this file exists to prevent.

PreconditionVerdict RefuseWithUpdateBlocker(const AutomationState& state, const char* command) {
    // `blocked` rather than `invalid_state`: the update area is in a perfectly
    // ordinary state and a product rule refuses anyway. A runner reads this as
    // "the product said no", which is a result to record.
    return Refuse(error_code::kBlocked,
                  QStringLiteral("%1 is refused while %2").arg(Text(command), state.update_blocker),
                  QStringLiteral("updateBlocker"), QJsonValue(QJsonValue::Null), QJsonValue(state.update_blocker));
}

PreconditionVerdict CanUpdateCheck(const AutomationState& state) {
    if (!state.update_blocker.isEmpty())
        return RefuseWithUpdateBlocker(state, "update.check");
    if (state.update_checking) {
        // Single-flight is the engine's own rule (QCR-202); asking again while a
        // check owns the state would be accepted and then discarded.
        return Refuse(error_code::kInvalidState, QStringLiteral("An update check is already running"),
                      QStringLiteral("updateChecking"), false, true);
    }
    return Allowed();
}

PreconditionVerdict CanUpdateApply(const AutomationState& state) {
    if (!exosnap::update::ResolveUpdatePolicy(state.update_distribution).CanSelfUpdate())
        return Refuse(error_code::kBlocked, QStringLiteral("This installation is managed externally"),
                      QStringLiteral("canSelfUpdate"), true, false);
    if (!state.update_blocker.isEmpty())
        return RefuseWithUpdateBlocker(state, "update.apply");
    // The two card states whose primary action launches the updater. Every other
    // state's action is "check again", and accepting update.apply there would
    // report an update starting when a check started -- the false success this
    // whole protocol version exists to remove.
    const bool offerable =
        state.update_state == QLatin1String("available") || state.update_state == QLatin1String("verify-reinstall");
    if (!offerable) {
        return Refuse(
            error_code::kInvalidState,
            QStringLiteral("update.apply needs an offered update; the card is \"%1\"").arg(state.update_state),
            QStringLiteral("updateState"), QStringLiteral("available|verify-reinstall"), state.update_state);
    }
    if (!state.update_action_enabled) {
        return Refuse(error_code::kBlocked, QStringLiteral("The update action is not currently enabled"),
                      QStringLiteral("updateActionEnabled"), true, false);
    }
    return Allowed();
}

// --- Settings, profiles, notifications, diagnostics -------------------------

// A settings write during a recording would change the configuration the
// session is running under, which the product does not do either: the Settings
// controls are locked while the transport is live. `blocked` rather than
// `invalid_state` -- the state is a perfectly ordinary one and a product rule
// refuses anyway.
PreconditionVerdict CanWriteSettings(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    const bool live =
        state.recording_state == QLatin1String("Recording") || state.recording_state == QLatin1String("Paused") ||
        state.recording_state == QLatin1String("Preparing") || state.recording_state == QLatin1String("Countdown") ||
        state.recording_state == QLatin1String("Stopping") || state.recording_state == QLatin1String("Saving");
    if (!live)
        return Allowed();
    return Refuse(error_code::kBlocked, QStringLiteral("Settings cannot be changed while a recording is in flight"),
                  QStringLiteral("recordingState"), QStringLiteral("Ready|Blocked|Completed|Failed"),
                  state.recording_state);
}

PreconditionVerdict CanDeleteProfile(const AutomationState& state) {
    if (const PreconditionVerdict writable = CanWriteSettings(state); !writable.allowed())
        return writable;
    if (!state.profile_built_in)
        return Allowed();
    // The shipped profiles are read-only by product rule, not by accident.
    return Refuse(error_code::kBlocked, QStringLiteral("A built-in profile cannot be deleted or renamed"),
                  QStringLiteral("profileBuiltIn"), false, true);
}

PreconditionVerdict CanRunDiagnostics(const AutomationState& state) {
    if (!state.diagnostics_checking)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("A diagnostics check is already running"),
                  QStringLiteral("diagnosticsChecking"), false, true);
}

PreconditionVerdict CanActOnNotification(const AutomationState& state) {
    if (state.notification_count > 0)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("The notification hub is empty"),
                  QStringLiteral("notificationCount"), QStringLiteral(">0"), state.notification_count);
}

PreconditionVerdict CanAddMarker(const AutomationState& state) {
    if (state.can_add_marker)
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("record.addMarker is not available in the %1 state").arg(state.recording_state),
                  QStringLiteral("canAddMarker"), true, false);
}

PreconditionVerdict CanCancelCountdown(const AutomationState& state) {
    if (state.countdown_active)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No countdown is running"),
                  QStringLiteral("countdownActive"), true, false);
}

// --- Export ------------------------------------------------------------------

PreconditionVerdict CanStartExport(const AutomationState& state) {
    if (const PreconditionVerdict open = RequireEditSession(state, "export.start"); !open.allowed())
        return open;
    if (state.can_export)
        return Allowed();
    // The panel's own gate, read rather than re-derived: it already knows about
    // a running export, a missing clip and an unresolvable destination.
    return Refuse(error_code::kInvalidState, QStringLiteral("The export panel cannot start an export right now"),
                  QStringLiteral("canExport"), true, false);
}

PreconditionVerdict CanCancelExport(const AutomationState& state) {
    if (state.edit_export_running)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No export is running"), QStringLiteral("exportRunning"),
                  true, false);
}

// The options lock while a run owns them, exactly as the Details controls do.
PreconditionVerdict CanSetExportOptions(const AutomationState& state) {
    if (const PreconditionVerdict blocked = RefuseUnderBlockingSurface(state); !blocked.allowed())
        return blocked;
    if (!state.edit_export_running)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Export options cannot change while an export runs"),
                  QStringLiteral("exportRunning"), false, true);
}

// The review dialog's two buttons. Both need the dialog, which is the planned
// outcome waiting for an answer.
PreconditionVerdict CanAnswerExportReview(const AutomationState& state) {
    if (state.edit_export_state == QLatin1String("review"))
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("No export outcome is waiting for review"),
                  QStringLiteral("exportState"), QStringLiteral("review"), state.edit_export_state);
}

PreconditionVerdict CanResetExport(const AutomationState& state) {
    if (state.edit_export_state == QLatin1String("completed") || state.edit_export_state == QLatin1String("failed"))
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("Only a finished or failed export can be reset"),
                  QStringLiteral("exportState"), QStringLiteral("completed|failed"), state.edit_export_state);
}

// --- Blocking surfaces --------------------------------------------------------
//
// The inverse of every other precondition in this file: these commands are the
// ONLY ones that require a blocking surface, because they are that surface's own
// buttons. Answering the question in front of the user is never "driving the
// shell behind it".

PreconditionVerdict RequireSurface(const AutomationState& state, const char* surface, const char* command) {
    if (state.blocking_surface == QLatin1String(surface))
        return Allowed();
    return Refuse(error_code::kInvalidState,
                  QStringLiteral("%1 belongs to the %2 surface, which is not open").arg(Text(command), Text(surface)),
                  QStringLiteral("blockingSurface"), Text(surface), BlockingSurfaceValue(state.blocking_surface));
}

PreconditionVerdict CanActOnRecovery(const AutomationState& state) {
    if (const PreconditionVerdict up = RequireSurface(state, blocking_surface_name::kRecovery, "recovery action");
        !up.allowed()) {
        return up;
    }
    if (state.recovery_candidate_count > 0)
        return Allowed();
    return Refuse(error_code::kInvalidState, QStringLiteral("There is no recoverable session to act on"),
                  QStringLiteral("recoveryCandidates"), QStringLiteral(">0"), state.recovery_candidate_count);
}

PreconditionVerdict CanDismissRecovery(const AutomationState& state) {
    return RequireSurface(state, blocking_surface_name::kRecovery, "recovery.dismiss");
}

PreconditionVerdict CanActOnCrashReport(const AutomationState& state) {
    return RequireSurface(state, blocking_surface_name::kCrashReport, "crashReport action");
}

PreconditionVerdict CanDismissRecordingError(const AutomationState& state) {
    return RequireSurface(state, blocking_surface_name::kRecordingError, "recordingError.dismiss");
}

PreconditionVerdict CanSendRecordingErrorReport(const AutomationState& state) {
    if (const PreconditionVerdict up =
            RequireSurface(state, blocking_surface_name::kRecordingError, "recordingError.sendReport");
        !up.allowed()) {
        return up;
    }
    if (state.recording_error_can_send_report)
        return Allowed();
    // Consent, or the absence of a report to send. Either way the button is not
    // there, and the command must not be either.
    return Refuse(error_code::kBlocked, QStringLiteral("This failure has no report that may be sent"),
                  QStringLiteral("canSendReport"), true, false);
}

const QStringList& PageValues() {
    static const QStringList values = {Text(page_name::kRecord),   Text(page_name::kEdit),
                                       Text(page_name::kSettings), Text(page_name::kDiagnostics),
                                       Text(page_name::kLogs),     Text(page_name::kAbout)};
    return values;
}

// The severity ladder events.recent filters on, published so ipc.describe names
// the accepted values instead of leaving a client to discover them by rejection.
const QStringList& SeverityValues() {
    static const QStringList values = {QStringLiteral("trace"),   QStringLiteral("debug"), QStringLiteral("info"),
                                       QStringLiteral("warning"), QStringLiteral("error"), QStringLiteral("critical")};
    return values;
}

const QStringList& ScrollSurfaceValues() {
    static const QStringList values = {Text(page_name::kSettings), Text(page_name::kDiagnostics),
                                       Text(page_name::kLogs)};
    return values;
}

CommandParameter Param(const char* name, const char* type, bool required, QStringList values = {}) {
    return CommandParameter{Text(name), Text(type), required, std::move(values)};
}

QStringList Values(std::initializer_list<const char*> names) {
    QStringList values;
    for (const char* name : names)
        values.append(Text(name));
    return values;
}

// Every timeline mutation accepts the model revision the caller last read. A
// mismatch is refused before the edit runs, so a runner never applies an edit
// to a timeline it has not seen.
CommandParameter ExpectedRevision() {
    return Param("expectedRevision", "int", false);
}

} // namespace

bool IsScrollableSurface(const QString& page) {
    return ScrollSurfaceValues().contains(page);
}

const QVector<CommandDescriptor>& AllCommands() {
    static const QVector<CommandDescriptor> commands = {
        // --- Session and discovery ------------------------------------------
        {QStringLiteral("system.hello"),
         1,
         false,
         true,
         Settle::NotApplicable,
         {Param("runId", "string", true)},
         &NoPrecondition},
        {QStringLiteral("system.capabilities"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("ipc.describe"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},

        // --- Read-only snapshots --------------------------------------------
        {QStringLiteral("system.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("app.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("ui.getState"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("window.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("preview.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("record.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("record.result"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("review.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("review.playPause"), 2, true, false, Settle::Asynchronous, {}, &CanPlayReview},
        {QStringLiteral("review.seek"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("positionMs", "int", true)},
         &CanSeekReview},
        {QStringLiteral("review.edit"), 2, true, true, Settle::Asynchronous, {}, &CanEditReview},
        {QStringLiteral("overlay.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        // Idempotent in effect but not in its answer: the applied sequence advances
        // on every accepted call, which is what lets a caller tell a second
        // identical request from a dropped one.
        {QStringLiteral("webcam.overlay.set"),
         1,
         true,
         false,
         Settle::Synchronous,
         {{QStringLiteral("x"), QStringLiteral("any"), false, {}},
          {QStringLiteral("y"), QStringLiteral("any"), false, {}},
          {QStringLiteral("width"), QStringLiteral("any"), false, {}},
          {QStringLiteral("height"), QStringLiteral("any"), false, {}},
          {QStringLiteral("opacity"), QStringLiteral("any"), false, {}},
          {QStringLiteral("mirror"), QStringLiteral("bool"), false, {}}},
         &CanSetWebcamOverlay},
        {QStringLiteral("editor.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("diagnostics.snapshot"), 1, false, true, Settle::NotApplicable, {}, &NoPrecondition},

        // --- Observability (protocol 2) ---------------------------------------
        // All read-only, all unconditional. A precondition on an observation
        // would be a state in which the product refuses to say what it is doing,
        // and the whole point of these is that they answer in every state --
        // including the ones a check is trying to explain.
        {QStringLiteral("app.identity"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("pipeline.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("settings.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("diagnostics.results"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("environment.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("windows.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("events.recent"),
         2,
         false,
         true,
         Settle::NotApplicable,
         {Param("max", "int", false), Param("subsystem", "string", false), Param("eventCode", "string", false),
          Param("severity", "enum", false, SeverityValues()), Param("launchSessionId", "string", false),
          Param("recordingSessionId", "string", false), Param("updateTransactionId", "string", false)},
         &NoPrecondition},
        {QStringLiteral("session.latest"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("session.get"),
         2,
         false,
         true,
         Settle::NotApplicable,
         {Param("recordingSessionId", "string", true)},
         &NoPrecondition},

        // --- Lifetime -----------------------------------------------------------
        // The tray Quit, not a process kill: the close guards answer it exactly
        // as they answer a user, and an allowed quit ends through the normal
        // shutdown that records a clean exit. Asynchronous, because the process
        // is still running when the answer is sent.
        {QStringLiteral("app.quit"), 2, true, true, Settle::Asynchronous, {}, &NoPrecondition},

        // --- Window ----------------------------------------------------------
        {QStringLiteral("window.moveToScreen"),
         1,
         true,
         true,
         Settle::Asynchronous,
         {Param("screen", "string", true)},
         &NoPrecondition},

        // --- Record -----------------------------------------------------------
        {QStringLiteral("record.selectTarget"),
         1,
         true,
         true,
         Settle::Synchronous,
         {Param("kind", "enum", true, {QStringLiteral("monitor"), QStringLiteral("window")}),
          Param("titleFilter", "string", false), Param("hwnd", "int", false)},
         &CanSelectTarget},
        // Region geometry without the selector gesture. `x`/`y`/`width`/`height`
        // are physical pixels relative to the monitor origin, the same contract
        // the product stores; the capture-contract scenario asserts output
        // dimensions against them. `display` is an optional \\.\DISPLAYn.
        {QStringLiteral("record.selectRegion"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("display", "string", false), Param("x", "int", true), Param("y", "int", true),
          Param("width", "int", true), Param("height", "int", true)},
         &CanSelectTarget},
        // Opens the real selector overlay without committing anything, so the
        // pointer-interaction scenario owns only the drag/commit gesture and
        // reads the resulting product state back semantically.
        {QStringLiteral("record.openRegionSelector"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("display", "string", false)},
         &CanSelectTarget},
        {QStringLiteral("record.start"), 1, true, false, Settle::Asynchronous, {}, &CanStartRecording},
        {QStringLiteral("record.pause"), 1, true, false, Settle::Asynchronous, {}, &CanPause},
        {QStringLiteral("record.resume"), 1, true, false, Settle::Asynchronous, {}, &CanResume},
        {QStringLiteral("record.stop"), 1, true, false, Settle::Asynchronous, {}, &CanStop},
        {QStringLiteral("record.split"), 1, true, false, Settle::Asynchronous, {}, &CanSplit},
        {QStringLiteral("record.captureFrame"), 1, true, false, Settle::Asynchronous, {}, &CanCaptureFrame},
        {QStringLiteral("record.addMarker"), 2, true, false, Settle::Asynchronous, {}, &CanAddMarker},
        {QStringLiteral("record.cancelCountdown"), 2, true, true, Settle::Synchronous, {}, &CanCancelCountdown},

        // --- Navigation and scrolling ----------------------------------------
        {QStringLiteral("ui.navigate"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("page", "enum", true, PageValues())},
         &CanNavigate},
        {QStringLiteral("ui.reveal"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("surface", "enum", true, ScrollSurfaceValues()), Param("target", "string", true)},
         &CanScroll},
        {QStringLiteral("ui.scrollHome"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("surface", "enum", true, ScrollSurfaceValues())},
         &CanScroll},
        {QStringLiteral("ui.scrollEnd"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("surface", "enum", true, ScrollSurfaceValues())},
         &CanScroll},

        // --- Edit --------------------------------------------------------------
        // Adds the completed recording to the workspace. Its streams are probed
        // off the GUI thread first, so the clips arrive after the answer.
        {QStringLiteral("edit.open"), 2, true, true, Settle::Asynchronous, {}, &CanOpenEdit},
        // The one deliberately non-idempotent command in the set: it toggles, so
        // sending it twice is two different requests, and ipc.describe says so.
        {QStringLiteral("edit.playPause"), 2, true, false, Settle::Synchronous, {}, &CanPlayPause},
        {QStringLiteral("edit.seek"), 2, true, true, Settle::Synchronous, {Param("positionMs", "int", true)}, &CanSeek},
        {QStringLiteral("edit.setTrimIn"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("positionMs", "int", true)},
         &CanSetTrimIn},
        {QStringLiteral("edit.setTrimOut"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("positionMs", "int", true)},
         &CanSetTrimOut},
        {QStringLiteral("edit.timelineHome"), 2, true, true, Settle::Synchronous, {}, &CanTimelineHome},
        {QStringLiteral("edit.timelineEnd"), 2, true, true, Settle::Synchronous, {}, &CanTimelineEnd},
        {QStringLiteral("edit.close"), 2, true, true, Settle::Synchronous, {}, &CanCloseEdit},

        // --- Edit workspace ------------------------------------------------------
        // Imports probe their sources off the GUI thread; the media list and the
        // import-pending flag in ui.getState are the completion.
        {QStringLiteral("edit.importMedia"),
         2,
         true,
         false,
         Settle::Asynchronous,
         {Param("path", "string", true), Param("append", "bool", false), Param("atMs", "int", false)},
         &CanChangeWorkspace},
        {QStringLiteral("edit.appendRecording"),
         2,
         true,
         false,
         Settle::Asynchronous,
         {Param("path", "string", true), Param("atMs", "int", false)},
         &CanChangeWorkspace},
        {QStringLiteral("edit.appendMedia"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("mediaId", "int", true), Param("atMs", "int", false), ExpectedRevision()},
         &CanAppendMedia},
        {QStringLiteral("edit.selectClip"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("clipId", "int", true)},
         &CanEditTimeline},
        {QStringLiteral("edit.selectTransition"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("clipId", "int", true)},
         &CanEditTimeline},
        {QStringLiteral("edit.selectGap"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("trackId", "int", true), Param("atMs", "int", true)},
         &CanEditTimeline},
        {QStringLiteral("edit.moveClip"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("clipId", "int", true), Param("atMs", "int", true), Param("snap", "bool", false), ExpectedRevision()},
         &CanEditTimeline},
        {QStringLiteral("edit.trimClip"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("clipId", "int", true), Param("inMs", "int", true), Param("outMs", "int", true), ExpectedRevision()},
         &CanEditTimeline},
        // Split, delete and the history steps act on what is there now, so a
        // second identical request is a second edit.
        {QStringLiteral("edit.split"), 2, true, false, Settle::Synchronous, {ExpectedRevision()}, &CanEditTimeline},
        {QStringLiteral("edit.delete"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("ripple", "bool", false), ExpectedRevision()},
         &CanDeleteSelection},
        {QStringLiteral("edit.closeGap"), 2, true, false, Settle::Synchronous, {ExpectedRevision()}, &CanCloseGap},
        {QStringLiteral("edit.deleteTrack"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("trackId", "int", true), Param("confirmed", "bool", false), ExpectedRevision()},
         &CanEditTimeline},
        {QStringLiteral("edit.undo"), 2, true, false, Settle::Synchronous, {ExpectedRevision()}, &CanUndo},
        {QStringLiteral("edit.redo"), 2, true, false, Settle::Synchronous, {ExpectedRevision()}, &CanRedo},
        {QStringLiteral("edit.applyCrossfade"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("clipId", "int", false), Param("durationMs", "int", false), ExpectedRevision()},
         &CanEditTimeline},
        {QStringLiteral("edit.removeTransition"),
         2,
         true,
         false,
         Settle::Synchronous,
         {ExpectedRevision()},
         &CanEditTransition},
        {QStringLiteral("edit.setJunctionWindow"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("startMs", "int", true), Param("endMs", "int", true), ExpectedRevision()},
         &CanEditTransition},
        {QStringLiteral("edit.setJunctionCurve"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("curve", "enum", true, Values({"linear", "smooth", "bias"})), Param("bias", "any", false),
          ExpectedRevision()},
         &CanEditTransition},
        {QStringLiteral("edit.setJunctionAudioLaw"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("law", "enum", true, Values({"equalGain", "equalPower"})), ExpectedRevision()},
         &CanEditTransition},
        {QStringLiteral("edit.setJunctionCut"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("atMs", "int", true), ExpectedRevision()},
         &CanEditTransition},
        {QStringLiteral("edit.setClipFade"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("clipId", "int", true), Param("edge", "enum", true, Values({"in", "out"})),
          Param("durationMs", "int", true), ExpectedRevision()},
         &CanEditTimeline},
        {QStringLiteral("edit.setFixedTimelineEnd"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("fixed", "bool", true), Param("endMs", "int", false), ExpectedRevision()},
         &CanEditTimeline},
        {QStringLiteral("edit.setOption"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("option", "enum", true, Values({"snapping", "ripple", "autoCrossfade", "linkedSelection"})),
          Param("enabled", "bool", true)},
         &CanChangeWorkspace},
        {QStringLiteral("edit.setSelectionBoundary"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("boundary", "enum", true, Values({"in", "out"}))},
         &CanEditTimeline},

        // --- Edit playback and monitoring ------------------------------------------
        // Play and pause name the state they want, unlike edit.playPause; the
        // player confirms from its worker thread, so both settle on editPlayback.
        {QStringLiteral("edit.play"), 2, true, true, Settle::Asynchronous, {}, &CanStartEditPlayback},
        {QStringLiteral("edit.pause"), 2, true, true, Settle::Asynchronous, {}, &CanEditTimeline},
        {QStringLiteral("edit.frameStep"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("direction", "enum", true, Values({"previous", "next"}))},
         &CanEditTimeline},
        {QStringLiteral("edit.setVolume"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("volume", "any", true)},
         &CanChangeWorkspace},
        {QStringLiteral("edit.confirmMonitoring"),
         2,
         true,
         true,
         Settle::Asynchronous,
         {Param("trackIds", "any", true), Param("overlapConfirmed", "bool", false)},
         &CanConfirmMonitoring},

        // --- Edit panels -----------------------------------------------------------
        {QStringLiteral("edit.setPanel"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("panel", "enum", true, Values({"media", "details"})), Param("open", "bool", true),
          Param("pinned", "bool", false)},
         &CanArrangeEditPanels},
        {QStringLiteral("edit.setSourceTab"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("tab", "enum", true, Values({"history", "media", "transitions"}))},
         &CanArrangeEditPanels},

        // --- Popups ------------------------------------------------------------
        {QStringLiteral("sourcePicker.open"), 2, true, true, Settle::Synchronous, {}, &CanOpenSourcePicker},
        {QStringLiteral("sourcePicker.close"), 2, true, true, Settle::Synchronous, {}, &NoPrecondition},
        {QStringLiteral("notificationHub.open"), 2, true, true, Settle::Synchronous, {}, &NoPrecondition},
        {QStringLiteral("notificationHub.close"), 2, true, true, Settle::Synchronous, {}, &NoPrecondition},
        {QStringLiteral("notification.clearAll"), 2, true, true, Settle::Synchronous, {}, &NoPrecondition},
        {QStringLiteral("notifications.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("notification.dismiss"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("sequence", "int", true)},
         &CanActOnNotification},
        {QStringLiteral("notification.invokeAction"),
         2,
         true,
         // Not idempotent: an action navigates, opens a folder or relaunches.
         // Sending it twice is two requests, and ipc.describe says so.
         false,
         Settle::Asynchronous,
         {Param("sequence", "int", true),
          Param("action", "enum", false, {QStringLiteral("primary"), QStringLiteral("secondary")})},
         &CanActOnNotification},

        // Raises a notification the product did not decide to raise. It is marked
        // synthetic in every surface that reports it (see NotificationEvent), so a
        // check can prove the toast RENDERS without ever proving that the product
        // would have raised it. Not idempotent: two calls are two notifications.
        {QStringLiteral("notification.raise"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("type", "string", true), Param("title", "string", true), Param("body", "string", false),
          Param("action", "string", false), Param("actionPayload", "string", false)},
         &NoPrecondition},

        {QStringLiteral("clip.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("clip.request"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("durationSeconds", "string", true)},
         &CanRequestClip},
        {QStringLiteral("clip.confirm"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("jobId", "string", true), Param("generation", "string", true)},
         &CanConfirmClip},
        {QStringLiteral("clip.open"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("assetId", "string", true)},
         &CanNavigate},

        // --- Settings and profiles ---------------------------------------------
        // describe/get are unconditional observations; every write is refused
        // while a recording is in flight, exactly as the Settings controls are.
        {QStringLiteral("settings.describe"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("settings.get"),
         2,
         false,
         true,
         Settle::NotApplicable,
         {Param("key", "string", false)},
         &NoPrecondition},
        {QStringLiteral("settings.set"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("key", "string", true), Param("value", "any", true)},
         &CanWriteSettings},
        {QStringLiteral("gamepad.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("gamepad.selectDevice"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("sourceId", "string", true), Param("itemId", "string", true), Param("editRevision", "string", true),
          Param("choice", "any", true)},
         &CanWriteSettings},
        {QStringLiteral("gamepad.selectLayout"),
         2,
         true,
         false,
         Settle::Synchronous,
         {Param("sourceId", "string", true), Param("itemId", "string", true), Param("editRevision", "string", true),
          Param("choice", "string", true)},
         &CanWriteSettings},
        {QStringLiteral("audio.routing.snapshot"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("audio.routing.addTrack"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("expectedRevision", "int", true)},
         &CanWriteSettings},
        {QStringLiteral("audio.routing.assignSource"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("sourceId", "string", true), Param("trackId", "string", true), Param("mode", "int", true),
          Param("expectedRevision", "int", true)},
         &CanWriteSettings},
        {QStringLiteral("audio.routing.setTrackRecordEnabled"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("trackId", "string", true), Param("enabled", "bool", true), Param("expectedRevision", "int", true)},
         &CanWriteSettings},
        {QStringLiteral("settings.reset"), 2, true, true, Settle::Synchronous, {}, &CanWriteSettings},

        {QStringLiteral("profiles.list"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("profiles.select"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("id", "string", true)},
         &CanWriteSettings},
        {QStringLiteral("profiles.create"),
         2,
         true,
         // Two creates with the same name are two profiles, not one.
         false,
         Settle::Synchronous,
         {Param("name", "string", true)},
         &CanWriteSettings},
        {QStringLiteral("profiles.rename"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("name", "string", true)},
         &CanDeleteProfile},
        {QStringLiteral("profiles.delete"), 2, true, true, Settle::Synchronous, {}, &CanDeleteProfile},

        // --- Export --------------------------------------------------------------
        // export.start plans the export and stops at the review the Export
        // button opens; export.confirm is that dialog's Export button.
        {QStringLiteral("export.start"), 2, true, true, Settle::Asynchronous, {}, &CanStartExport},
        {QStringLiteral("export.cancel"), 2, true, true, Settle::Asynchronous, {}, &CanCancelExport},
        {QStringLiteral("export.setOptions"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("profile", "enum", false, Values({"match"})),
          Param("mode", "enum", false, Values({"finishedStereo", "originalStreams"})),
          Param("span", "enum", false, Values({"entire", "occupied", "result", "time", "selected"})),
          Param("container", "enum", false, Values({"mkv", "mp4"}))},
         &CanSetExportOptions},
        {QStringLiteral("export.confirm"), 2, true, true, Settle::Asynchronous, {}, &CanAnswerExportReview},
        {QStringLiteral("export.discard"), 2, true, true, Settle::Synchronous, {}, &CanAnswerExportReview},
        {QStringLiteral("export.reset"), 2, true, true, Settle::Synchronous, {}, &CanResetExport},

        // --- Diagnostics and logs ------------------------------------------------
        {QStringLiteral("diagnostics.run"), 2, true, true, Settle::Asynchronous, {}, &CanRunDiagnostics},
        // The in-depth switch is session state, not a setting, so there is no
        // settings.set key for it and this is the only way to reach it. It shares
        // CanWriteSettings because the switch itself is disabled for exactly the
        // states that predicate refuses.
        {QStringLiteral("diagnostics.setInDepth"),
         2,
         true,
         true,
         Settle::Synchronous,
         {Param("enabled", "bool", true)},
         &CanWriteSettings},
        {QStringLiteral("logs.open"), 2, true, true, Settle::Synchronous, {}, &NoPrecondition},

        // --- Blocking surfaces ---------------------------------------------------
        // The one group whose precondition REQUIRES a blocking surface: these are
        // that surface's own buttons, and answering the question in front of the
        // user is not the same thing as driving the shell behind it.
        {QStringLiteral("recovery.continue"),
         2,
         true,
         true,
         Settle::Asynchronous,
         {Param("index", "int", false)},
         &CanActOnRecovery},
        {QStringLiteral("recovery.discard"),
         2,
         true,
         true,
         Settle::Asynchronous,
         {Param("index", "int", false)},
         &CanActOnRecovery},
        {QStringLiteral("recovery.dismiss"), 2, true, true, Settle::Synchronous, {}, &CanDismissRecovery},
        {QStringLiteral("crashReport.send"), 2, true, true, Settle::Synchronous, {}, &CanActOnCrashReport},
        {QStringLiteral("crashReport.decline"), 2, true, true, Settle::Synchronous, {}, &CanActOnCrashReport},
        {QStringLiteral("recordingError.dismiss"), 2, true, true, Settle::Synchronous, {}, &CanDismissRecordingError},
        {QStringLiteral("recordingError.sendReport"),
         2,
         true,
         true,
         Settle::Synchronous,
         {},
         &CanSendRecordingErrorReport},

        // --- Update ------------------------------------------------------------
        // The only product area with its own state machine that the channel did
        // not reach. Both actions are ASYNCHRONOUS: a check answers through the
        // card's next state, and an apply's real completion is a different
        // process entirely.
        {QStringLiteral("update.getState"), 2, false, true, Settle::NotApplicable, {}, &NoPrecondition},
        {QStringLiteral("update.check"), 2, true, true, Settle::Asynchronous, {}, &CanUpdateCheck},
        {QStringLiteral("update.apply"), 2, true, true, Settle::Asynchronous, {}, &CanUpdateApply},
    };
    return commands;
}

// The four functions below are the shared mechanics applied to THIS table. They
// are one-liners on purpose: the moment one of them grows a rule of its own,
// this channel and the updater's stop agreeing about what a command table means.

const CommandDescriptor* FindCommand(const QString& name) {
    return exosnap::control::FindCommandIn(AllCommands(), name);
}

QStringList CommandNamesForProtocol(int protocol) {
    return exosnap::control::CommandNamesForProtocolIn(AllCommands(), protocol);
}

PreconditionVerdict Evaluate(const CommandDescriptor& command, const AutomationState& state) {
    return exosnap::control::EvaluateIn(command, state);
}

QStringList AvailableActions(const AutomationState& state) {
    return exosnap::control::AvailableActionsIn(AllCommands(), state);
}

QJsonObject DescribeCommands(int protocol) {
    return exosnap::control::DescribeCommandsIn(AllCommands(), protocol);
}

QJsonObject StateToJson(const AutomationState& state, std::uint64_t state_revision) {
    QJsonObject json;
    json.insert(QStringLiteral("stateRevision"), static_cast<double>(state_revision));
    json.insert(QStringLiteral("page"), state.page);
    json.insert(QStringLiteral("diagnosticsSection"), state.diagnostics_section);
    json.insert(QStringLiteral("recordingState"), state.recording_state);
    json.insert(QStringLiteral("reviewActive"), state.review_active);
    json.insert(QStringLiteral("reviewCanPlay"), state.review_can_play);
    json.insert(QStringLiteral("reviewCanSeek"), state.review_can_seek);
    json.insert(QStringLiteral("reviewCanEdit"), state.review_can_edit);
    json.insert(QStringLiteral("editSession"),
                state.edit_session_open ? QStringLiteral("open") : QStringLiteral("closed"));
    json.insert(QStringLiteral("editVisible"), state.edit_visible);
    json.insert(QStringLiteral("editPlayback"), state.edit_playback);
    json.insert(QStringLiteral("exportRunning"), state.edit_export_running);
    json.insert(QStringLiteral("exportState"), state.edit_export_state);
    json.insert(QStringLiteral("canExport"), state.can_export);
    json.insert(QStringLiteral("countdownActive"), state.countdown_active);
    json.insert(QStringLiteral("canAddMarker"), state.can_add_marker);
    json.insert(QStringLiteral("canRequestClip"), state.can_request_clip);
    json.insert(QStringLiteral("diagnosticsChecking"), state.diagnostics_checking);
    json.insert(QStringLiteral("blockingSurface"), BlockingSurfaceValue(state.blocking_surface));
    json.insert(QStringLiteral("sourcePicker"),
                state.source_picker_open ? QStringLiteral("open") : QStringLiteral("closed"));
    json.insert(QStringLiteral("notificationHub"),
                state.notification_hub_open ? QStringLiteral("open") : QStringLiteral("closed"));

    QJsonObject editor;
    editor.insert(QStringLiteral("workspaceRevision"), static_cast<double>(state.edit_workspace_revision));
    editor.insert(QStringLiteral("mediaCount"), state.edit_media_count);
    editor.insert(QStringLiteral("clipCount"), state.edit_clip_count);
    editor.insert(QStringLiteral("trackCount"), state.edit_track_count);
    editor.insert(QStringLiteral("selectedClip"), static_cast<double>(state.edit_selected_clip));
    editor.insert(QStringLiteral("selectedTransition"), static_cast<double>(state.edit_selected_transition));
    editor.insert(QStringLiteral("selectedSpacer"), static_cast<double>(state.edit_selected_spacer));
    editor.insert(QStringLiteral("gapSelected"), state.edit_gap_selected);
    editor.insert(QStringLiteral("canUndo"), state.edit_can_undo);
    editor.insert(QStringLiteral("canRedo"), state.edit_can_redo);
    editor.insert(QStringLiteral("importPending"), state.edit_import_pending);
    editor.insert(QStringLiteral("workspaceError"), state.edit_workspace_error.isEmpty()
                                                        ? QJsonValue(QJsonValue::Null)
                                                        : QJsonValue(state.edit_workspace_error));
    QJsonObject options;
    options.insert(QStringLiteral("snapping"), state.edit_snapping);
    options.insert(QStringLiteral("ripple"), state.edit_ripple);
    options.insert(QStringLiteral("autoCrossfade"), state.edit_auto_crossfade);
    options.insert(QStringLiteral("linkedSelection"), state.edit_linked_selection);
    editor.insert(QStringLiteral("options"), options);
    QJsonObject monitoring;
    monitoring.insert(QStringLiteral("trackCount"), state.edit_monitoring_track_count);
    monitoring.insert(QStringLiteral("confirmationRequired"), state.edit_monitoring_confirmation_required);
    editor.insert(QStringLiteral("monitoring"), monitoring);
    QJsonObject panels;
    QJsonObject media_panel;
    media_panel.insert(QStringLiteral("state"), state.edit_media_panel);
    media_panel.insert(QStringLiteral("canPin"), state.edit_media_panel_can_pin);
    QJsonObject details_panel;
    details_panel.insert(QStringLiteral("state"), state.edit_details_panel);
    details_panel.insert(QStringLiteral("canPin"), state.edit_details_panel_can_pin);
    panels.insert(QStringLiteral("media"), media_panel);
    panels.insert(QStringLiteral("details"), details_panel);
    panels.insert(QStringLiteral("sourceTab"), state.edit_source_tab);
    editor.insert(QStringLiteral("panels"), panels);
    json.insert(QStringLiteral("editor"), editor);

    QJsonObject source;
    source.insert(QStringLiteral("name"), state.selected_source_name);
    source.insert(QStringLiteral("kind"), state.selected_source_kind);
    json.insert(QStringLiteral("selectedSource"), source);

    QJsonObject notifications;
    notifications.insert(QStringLiteral("count"), state.notification_count);
    notifications.insert(QStringLiteral("unread"), state.notification_unread);
    json.insert(QStringLiteral("notifications"), notifications);

    QJsonObject profile;
    profile.insert(QStringLiteral("id"), state.profile_id);
    profile.insert(QStringLiteral("name"), state.profile_name);
    profile.insert(QStringLiteral("builtIn"), state.profile_built_in);
    profile.insert(QStringLiteral("dirty"), state.profile_dirty);
    json.insert(QStringLiteral("profile"), profile);

    // What the surface that is up can actually do. Reported unconditionally --
    // zeroes when no surface is open are the honest answer, and a client that
    // branches on `blockingSurface` never reads them then.
    QJsonObject surfaces;
    surfaces.insert(QStringLiteral("recoveryCandidates"), state.recovery_candidate_count);
    surfaces.insert(QStringLiteral("recordingErrorCanSendReport"), state.recording_error_can_send_report);
    surfaces.insert(QStringLiteral("crashFolderAvailable"), state.crash_report_folder_available);
    json.insert(QStringLiteral("blockingSurfaceDetail"), surfaces);

    QJsonObject update;
    update.insert(QStringLiteral("state"), state.update_state);
    update.insert(QStringLiteral("channel"), state.update_channel);
    update.insert(QStringLiteral("currentVersion"), state.update_current_version);
    update.insert(QStringLiteral("availableVersion"), state.update_available_version.isEmpty()
                                                          ? QJsonValue(QJsonValue::Null)
                                                          : QJsonValue(state.update_available_version));
    update.insert(QStringLiteral("checking"), state.update_checking);
    const auto update_policy = exosnap::update::ResolveUpdatePolicy(state.update_distribution);
    update.insert(QStringLiteral("distributionOwner"),
                  QString::fromUtf8(exosnap::update::DistributionOwnerToken(state.update_distribution.owner).data()));
    update.insert(QStringLiteral("updateRoute"),
                  QString::fromUtf8(exosnap::update::UpdateRouteToken(update_policy.route).data()));
    update.insert(QStringLiteral("canSelfUpdate"), update_policy.CanSelfUpdate());
    update.insert(QStringLiteral("updateAvailable"), state.update_available);
    update.insert(QStringLiteral("actionEnabled"), state.update_action_enabled);
    update.insert(QStringLiteral("blocker"),
                  state.update_blocker.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(state.update_blocker));
    json.insert(QStringLiteral("update"), update);

    QJsonArray actions;
    for (const QString& action : AvailableActions(state))
        actions.append(action);
    json.insert(QStringLiteral("availableActions"), actions);
    return json;
}

} // namespace exosnap::live_verify
