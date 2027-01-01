#include "AppSettingsStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>

#include "i18n/Language.h"
#include "settings/ConfigPaths.h"
#include "ui/theme/ExoSnapThemes.h"

#include <algorithm>
#include <string>
#include <utility>

namespace exosnap {
namespace {

// Bump to 21: the single `theme_id` is replaced by an independent
// `appearance_id` + `accent_id` pair, migrated on load.
constexpr int kSettingsVersionCurrent = 21;

// QVariant::toBool also treats arbitrary non-empty strings as true.
bool ExplicitOptIn(const QVariant& value) {
    const auto token = value.toString();
    return token == QLatin1String("1") || token.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0;
}

} // namespace

AppSettingsStore::AppSettingsStore() {
    const QString config_dir = settings::ResolveAppConfigDir();
    if (!config_dir.isEmpty()) {
        QDir().mkpath(config_dir);
        settings_path_ = QDir(config_dir).filePath(QStringLiteral("settings.ini"));
    } else {
        settings_path_ = QStringLiteral("settings.ini");
    }
}

AppSettingsStore::AppSettingsStore(QString settings_file_path) : settings_path_(std::move(settings_file_path)) {
}

PersistedAppSettings AppSettingsStore::Load() const {
    PersistedAppSettings persisted;

    if (settings_path_.isEmpty()) {
        return persisted;
    }

    // Captured before the read: QSettings::status() cannot tell "no file" from
    // "file read cleanly" — both are NoError — and the difference decides
    // whether writing the defaults back is legitimate or destructive.
    const bool file_existed = QFileInfo::exists(settings_path_);

    QSettings settings(settings_path_, QSettings::IniFormat);

    settings.beginGroup(QStringLiteral("hotkeys"));
    for (int i = 0; i < static_cast<int>(persisted.hotkey_bindings.size()); ++i) {
        const QString key = QStringLiteral("binding_%1").arg(i);
        if (settings.contains(key)) {
            persisted.hotkey_bindings[static_cast<std::size_t>(i)] = settings.value(key).toString().trimmed();
        }
    }
    settings.endGroup();

    settings.beginGroup(QStringLiteral("window"));
    persisted.window_geometry.x = settings.value(QStringLiteral("x"), -1).toInt();
    persisted.window_geometry.y = settings.value(QStringLiteral("y"), -1).toInt();
    persisted.window_geometry.width = settings.value(QStringLiteral("width"), -1).toInt();
    persisted.window_geometry.height = settings.value(QStringLiteral("height"), -1).toInt();
    persisted.window_geometry.maximized = settings.value(QStringLiteral("maximized"), false).toBool();
    // Minimize-to-tray opt-in (default OFF). Closing is not a preference at all:
    // the close button always closes.
    persisted.minimize_to_tray = settings.value(QStringLiteral("minimize_to_tray"), false).toBool();
    // Capture-exclusion opt-in (default OFF). Both keys must read as OFF when
    // absent -- each of them hides the window in its own way.
    persisted.hide_window_from_capture = settings.value(QStringLiteral("hide_window_from_capture"), false).toBool();
    settings.endGroup();

    settings.beginGroup(QStringLiteral("overlay"));
    persisted.preview_frame_rate =
        NormalizePreviewRate(settings.value(QStringLiteral("preview_frame_rate"), 60).toInt());
    persisted.show_recording_overlay = settings.value(QStringLiteral("show_recording_overlay"), true).toBool();
    // DIAGNOSTICS-OVERLAY-R1: diagnostics overlay toggle (default OFF).
    // Pre-1.0: no migration; missing key defaults to false.
    persisted.show_diagnostics_overlay = settings.value(QStringLiteral("show_diagnostics_overlay"), false).toBool();
    // NOTIFY-TOASTS-R1: notification toasts toggle (default ON).
    // Pre-1.0: no migration; missing key defaults to true.
    persisted.show_notifications = settings.value(QStringLiteral("show_notifications"), true).toBool();
    // Overlay content. Read as raw strings: validation belongs to
    // models/OverlayContentPolicy, which resolves an unknown token to the
    // shipped default rather than rejecting the file.
    persisted.recording_overlay_preset =
        settings.value(QStringLiteral("recording_overlay_preset"), QStringLiteral("minimal")).toString();
    persisted.recording_overlay_custom_elements =
        settings.value(QStringLiteral("recording_overlay_custom_elements"), QStringLiteral("elapsed")).toString();
    persisted.diagnostics_overlay_preset =
        settings.value(QStringLiteral("diagnostics_overlay_preset"), QStringLiteral("health")).toString();
    persisted.diagnostics_overlay_custom_elements =
        settings.value(QStringLiteral("diagnostics_overlay_custom_elements"), QStringLiteral("drop,drift,muted"))
            .toString();
    settings.endGroup();

    settings.beginGroup(QStringLiteral("presence"));
    // QUICK-PILL-R1: interactive quick-control pill toggle (default OFF).
    // Pre-1.0: no migration; missing key defaults to false.
    persisted.show_quick_controls = settings.value(QStringLiteral("show_quick_controls"), false).toBool();
    settings.endGroup();

    settings.beginGroup(QStringLiteral("crash"));
    // CRASH-POLICY-R2: migrate the old Boolean without turning a historical
    // false/missing value into a permanent refusal.
    const QString persisted_policy = settings.value(QStringLiteral("report_policy")).toString();
    if (persisted_policy == QStringLiteral("always_send")) {
        persisted.crash_report_policy = CrashReportPolicy::AlwaysSend;
    } else if (persisted_policy == QStringLiteral("never_send")) {
        persisted.crash_report_policy = CrashReportPolicy::NeverSend;
    } else if (persisted_policy == QStringLiteral("ask_every_time")) {
        persisted.crash_report_policy = CrashReportPolicy::AskEveryTime;
    } else if (!settings.contains(QStringLiteral("report_policy")) &&
               ExplicitOptIn(settings.value(QStringLiteral("auto_send_crash_reports")))) {
        persisted.crash_report_policy = CrashReportPolicy::AlwaysSend;
    } else {
        persisted.crash_report_policy = CrashReportPolicy::AskEveryTime;
    }
    settings.endGroup();

    settings.beginGroup(QStringLiteral("update"));
    // UPDATE-WIRE-R1: update channel (default "Stable") + auto-check-on-start.
    // auto-check-on-start defaults to false (opt-in) so a first launch
    // never contacts api.github.com without explicit consent.
    // Pre-1.0: no migration; missing keys default to Stable / false.
    persisted.update_channel = settings.value(QStringLiteral("channel"), QStringLiteral("Stable")).toString();
    persisted.check_updates_on_start = ExplicitOptIn(settings.value(QStringLiteral("check_updates_on_start")));
    // Loop guard for the staged swap updater; empty when no swap is pending.
    persisted.applied_version = settings.value(QStringLiteral("applied_version"), QString()).toString();
    // WHATS-NEW: suppress the post-update overlay (default false = notices shown).
    persisted.whats_new_suppressed = settings.value(QStringLiteral("whats_new_suppressed"), false).toBool();
    settings.endGroup();

    settings.beginGroup(QStringLiteral("appearance"));
    persisted.ui_language =
        i18n::NormalizeLanguage(settings.value(QStringLiteral("ui_language"), QStringLiteral("system")).toString());
    // `appearance_id` + `accent_id` replace the single `theme_id`. A store
    // written by an older build carries only `theme_id`, so it is migrated to
    // the closest pair rather than dropped — otherwise every existing install
    // would silently snap back to Dark + Aqua on first launch after the update.
    //
    // The new keys win when present: once migrated, a later theme_id left in the
    // file (an older build run against the same store) must not overwrite a
    // choice the user has since made.
    const QString stored_appearance = settings.value(QStringLiteral("appearance_id"), QString()).toString();
    const QString stored_accent = settings.value(QStringLiteral("accent_id"), QString()).toString();
    if (stored_appearance.isEmpty() || stored_accent.isEmpty()) {
        const std::string legacy_theme_id =
            settings.value(QStringLiteral("theme_id"), QString()).toString().toStdString();
        persisted.appearance_id = stored_appearance.isEmpty()
                                      ? QString::fromUtf8(ui::theme::MigratedAppearanceId(legacy_theme_id))
                                      : stored_appearance;
        persisted.accent_id =
            stored_accent.isEmpty() ? QString::fromUtf8(ui::theme::MigratedAccentId(legacy_theme_id)) : stored_accent;
    } else {
        persisted.appearance_id = stored_appearance;
        persisted.accent_id = stored_accent;
    }
    settings.endGroup();

    settings.beginGroup(QStringLiteral("settings_tiers"));
    // SETTINGS-TIERS-R1: expert mode toggle (default OFF).
    persisted.expert_mode_enabled = settings.value(QStringLiteral("expert_mode_enabled"), false).toBool();
    // SETTINGS-TIERS-R1: per-card expander expanded state (default collapsed).
    persisted.audio_separate_expander_expanded =
        settings.value(QStringLiteral("audio_separate_expander_expanded"), false).toBool();
    settings.endGroup();

    settings.beginGroup(QStringLiteral("developer"));
    persisted.developer_log_level = settings.value(QStringLiteral("log_level"), QStringLiteral("Info")).toString();
    persisted.ask_admin_for_diagnostics =
        settings.value(QStringLiteral("ask_admin_for_diagnostics")).toString() == QStringLiteral("true");
    settings.endGroup();

    const int hidden_rule_count = settings.beginReadArray(QStringLiteral("hidden_windows"));
    // INI array sizes are untrusted. Visit only stored one-based groups, in numeric order.
    QVector<int> indices;
    for (const auto& group : settings.childGroups()) {
        const auto number = group.toInt();
        if (number > 0 && number <= hidden_rule_count && group == QString::number(number))
            indices.push_back(number - 1);
    }
    std::sort(indices.begin(), indices.end());
    for (const int index : std::as_const(indices)) {
        settings.setArrayIndex(index);
        HiddenCaptureRule rule;
        rule.id = settings.value(QStringLiteral("id")).toString();
        rule.text = settings.value(QStringLiteral("text")).toString();
        const QString kind = settings.value(QStringLiteral("kind")).toString();
        const QString match = settings.value(QStringLiteral("match"), QStringLiteral("contains")).toString();
        if (rule.id.isEmpty() || (kind == QStringLiteral("title") && rule.text.isEmpty()) ||
            (kind != QStringLiteral("title") && kind != QStringLiteral("application")) ||
            (match != QStringLiteral("contains") && match != QStringLiteral("equals")))
            continue;
        rule.kind =
            kind == QStringLiteral("application") ? HiddenCaptureRuleKind::Application : HiddenCaptureRuleKind::Title;
        rule.title_match =
            match == QStringLiteral("equals") ? HiddenCaptureTitleMatch::Equals : HiddenCaptureTitleMatch::Contains;
        rule.application_scope = settings.value(QStringLiteral("application_scope")).toString();
        rule.case_sensitive = settings.value(QStringLiteral("case_sensitive"), false).toBool();
        rule.enabled = settings.value(QStringLiteral("enabled"), true).toBool();
        persisted.hidden_window_rules.push_back(std::move(rule));
    }
    settings.endArray();
    // QSettings can return values from the readable prefix despite a format error.
    // No preferences or upload consent from a failed read may take effect.
    if (settings.status() != QSettings::NoError) {
        persisted = PersistedAppSettings{};
        persisted.load_outcome = SettingsLoadOutcome::ReadFailed;
    } else {
        persisted.load_outcome = file_existed ? SettingsLoadOutcome::Loaded : SettingsLoadOutcome::DefaultsNoFile;
    }

    return persisted;
}

bool AppSettingsStore::BackupUnreadableFile(QString* out_backup_path) {
    unreadable_file_preserved_ = false;
    const QFileInfo original(settings_path_);
    if (settings_path_.isEmpty() || !original.isFile() || original.isSymLink()) {
        return false;
    }
    const QString backup_path = settings_path_ + QStringLiteral(".corrupt");
    // QFile::rename refuses an existing target on Windows, and an older backup
    // is worth less than the file that just failed to load, so it is replaced.
    if (QFileInfo::exists(backup_path) && !QFile::remove(backup_path)) {
        return false;
    }
    if (!QFile::rename(settings_path_, backup_path)) {
        return false;
    }
    unreadable_file_preserved_ = true;
    if (out_backup_path != nullptr) {
        *out_backup_path = backup_path;
    }
    return true;
}

bool AppSettingsStore::Save(const PersistedAppSettings& settings_snapshot) const {
    if (settings_path_.isEmpty() || WriteDecision(settings_snapshot.load_outcome, SettingsWriteIntent::Incidental) !=
                                        SettingsWriteDecision::Write) {
        return false;
    }

    const QFileInfo info(settings_path_);
    QDir().mkpath(info.absolutePath());

    QSettings settings(settings_path_, QSettings::IniFormat);
    settings.setValue(QStringLiteral("settings_version"), kSettingsVersionCurrent);

    // Remove legacy groups from old builds so files are fully canonical after
    // one Save() call.  These keys are now owned by RecordingPresetStore.
    settings.remove(QStringLiteral("output"));
    settings.remove(QStringLiteral("video"));
    settings.remove(QStringLiteral("audio"));
    settings.remove(QStringLiteral("webcam"));
    settings.remove(QStringLiteral("profiles"));

    settings.beginGroup(QStringLiteral("hotkeys"));
    for (int i = 0; i < static_cast<int>(settings_snapshot.hotkey_bindings.size()); ++i) {
        settings.setValue(QStringLiteral("binding_%1").arg(i),
                          settings_snapshot.hotkey_bindings[static_cast<std::size_t>(i)]);
    }
    settings.endGroup();

    settings.beginGroup(QStringLiteral("window"));
    settings.setValue(QStringLiteral("x"), settings_snapshot.window_geometry.x);
    settings.setValue(QStringLiteral("y"), settings_snapshot.window_geometry.y);
    settings.setValue(QStringLiteral("width"), settings_snapshot.window_geometry.width);
    settings.setValue(QStringLiteral("height"), settings_snapshot.window_geometry.height);
    settings.setValue(QStringLiteral("maximized"), settings_snapshot.window_geometry.maximized);
    settings.setValue(QStringLiteral("minimize_to_tray"), settings_snapshot.minimize_to_tray);
    settings.setValue(QStringLiteral("hide_window_from_capture"), settings_snapshot.hide_window_from_capture);
    settings.endGroup();

    settings.beginGroup(QStringLiteral("overlay"));
    settings.setValue(QStringLiteral("preview_frame_rate"), NormalizePreviewRate(settings_snapshot.preview_frame_rate));
    settings.setValue(QStringLiteral("show_recording_overlay"), settings_snapshot.show_recording_overlay);
    // DIAGNOSTICS-OVERLAY-R1: diagnostics overlay toggle.
    settings.setValue(QStringLiteral("show_diagnostics_overlay"), settings_snapshot.show_diagnostics_overlay);
    // NOTIFY-TOASTS-R1: notification toasts toggle.
    settings.setValue(QStringLiteral("show_notifications"), settings_snapshot.show_notifications);
    settings.setValue(QStringLiteral("recording_overlay_preset"), settings_snapshot.recording_overlay_preset);
    settings.setValue(QStringLiteral("recording_overlay_custom_elements"),
                      settings_snapshot.recording_overlay_custom_elements);
    settings.setValue(QStringLiteral("diagnostics_overlay_preset"), settings_snapshot.diagnostics_overlay_preset);
    settings.setValue(QStringLiteral("diagnostics_overlay_custom_elements"),
                      settings_snapshot.diagnostics_overlay_custom_elements);
    settings.endGroup();

    settings.beginGroup(QStringLiteral("presence"));
    // QUICK-PILL-R1: interactive quick-control pill toggle.
    settings.setValue(QStringLiteral("show_quick_controls"), settings_snapshot.show_quick_controls);
    settings.endGroup();

    settings.beginGroup(QStringLiteral("crash"));
    QString crash_policy = QStringLiteral("ask_every_time");
    switch (settings_snapshot.crash_report_policy) {
    case CrashReportPolicy::AskEveryTime:
        break;
    case CrashReportPolicy::AlwaysSend:
        crash_policy = QStringLiteral("always_send");
        break;
    case CrashReportPolicy::NeverSend:
        crash_policy = QStringLiteral("never_send");
        break;
    }
    settings.setValue(QStringLiteral("report_policy"), crash_policy);
    settings.remove(QStringLiteral("auto_send_crash_reports"));
    settings.endGroup();

    settings.beginGroup(QStringLiteral("update"));
    // UPDATE-WIRE-R1: update channel + auto-check-on-start.
    settings.setValue(QStringLiteral("channel"), settings_snapshot.update_channel);
    settings.setValue(QStringLiteral("check_updates_on_start"), settings_snapshot.check_updates_on_start);
    settings.setValue(QStringLiteral("applied_version"), settings_snapshot.applied_version);
    // WHATS-NEW: suppress the post-update overlay.
    settings.setValue(QStringLiteral("whats_new_suppressed"), settings_snapshot.whats_new_suppressed);
    settings.endGroup();

    settings.beginGroup(QStringLiteral("appearance"));
    settings.setValue(QStringLiteral("appearance_id"), settings_snapshot.appearance_id);
    settings.setValue(QStringLiteral("ui_language"), i18n::NormalizeLanguage(settings_snapshot.ui_language));
    settings.setValue(QStringLiteral("accent_id"), settings_snapshot.accent_id);
    // Dropped rather than left behind: a stale `theme_id` would be picked up
    // again by the migration path above if the new keys were ever cleared, and
    // it would then override a choice made since.
    settings.remove(QStringLiteral("theme_id"));
    settings.endGroup();

    settings.beginGroup(QStringLiteral("settings_tiers"));
    // SETTINGS-TIERS-R1: expert mode toggle.
    settings.setValue(QStringLiteral("expert_mode_enabled"), settings_snapshot.expert_mode_enabled);
    // SETTINGS-TIERS-R1: per-card expander expanded state.
    settings.setValue(QStringLiteral("audio_separate_expander_expanded"),
                      settings_snapshot.audio_separate_expander_expanded);
    settings.endGroup();

    settings.beginGroup(QStringLiteral("developer"));
    // SETTINGS-HONESTY-R1: developer log-level filter.
    settings.setValue(QStringLiteral("log_level"), settings_snapshot.developer_log_level);
    settings.setValue(QStringLiteral("ask_admin_for_diagnostics"), settings_snapshot.ask_admin_for_diagnostics);
    settings.endGroup();

    settings.remove(QStringLiteral("hidden_windows"));
    settings.beginWriteArray(QStringLiteral("hidden_windows"),
                             static_cast<int>(settings_snapshot.hidden_window_rules.size()));
    for (qsizetype index = 0; index < settings_snapshot.hidden_window_rules.size(); ++index) {
        settings.setArrayIndex(static_cast<int>(index));
        const auto& rule = settings_snapshot.hidden_window_rules[index];
        settings.setValue(QStringLiteral("id"), rule.id);
        settings.setValue(QStringLiteral("kind"), rule.kind == HiddenCaptureRuleKind::Title
                                                      ? QStringLiteral("title")
                                                      : QStringLiteral("application"));
        settings.setValue(QStringLiteral("match"), rule.title_match == HiddenCaptureTitleMatch::Equals
                                                       ? QStringLiteral("equals")
                                                       : QStringLiteral("contains"));
        settings.setValue(QStringLiteral("text"), rule.text);
        settings.setValue(QStringLiteral("application_scope"), rule.application_scope);
        settings.setValue(QStringLiteral("case_sensitive"), rule.case_sensitive);
        settings.setValue(QStringLiteral("enabled"), rule.enabled);
    }
    settings.endArray();
    // sync() is where the buffered keys actually reach the file; the status it
    // leaves behind is the only report of a full disk, a locked file or a
    // read-only directory. Judging the write before this point (or not at all)
    // is how a lost change used to look like a successful save.
    settings.sync();
    return settings.status() == QSettings::NoError;
}

const QString& AppSettingsStore::SettingsFilePath() const {
    return settings_path_;
}

} // namespace exosnap
