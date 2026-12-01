#include <gtest/gtest.h>

#include <algorithm>

#include "models/AudioRoutingMigration.h"
#include "models/CaptureTargetPresentation.h"
#include "viewmodels/RecordViewModel.h"

namespace exosnap {
namespace {

TEST(RecordViewModelAudioTest, WindowSelectionPreservesSilentLegacyIntentForSubsequentSettingsEdits) {
    RecordViewModel vm;
    vm.audio_ui_state.source_rows.clear();
    const engine::AudioIntent intent =
        CreateLegacyAudioIntent(vm.audio_ui_state, engine::NewId<engine::PresetNamespaceId>());
    const auto original = intent;
    vm.audio_ui_state.selected_window_pid = 123;
    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window, &intent);
    EXPECT_TRUE(vm.audio_ui_state.source_rows.empty());
    EXPECT_EQ(vm.audio_ui_state.selected_window_pid, 123u);
    EXPECT_EQ(vm.audio_ui_state.target_kind, capability::CaptureTargetKind::Window);
    const auto synchronized =
        SynchronizeLegacyAudioRows(std::get<engine::LegacyRows25Intent>(intent), vm.audio_ui_state);
    ASSERT_TRUE(synchronized.succeeded());
    EXPECT_EQ(*synchronized.value(), std::get<engine::LegacyRows25Intent>(original));
    EXPECT_EQ(intent, original);
    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display, &intent);
    EXPECT_FALSE(vm.audio_ui_state.selected_window_pid.has_value());
    EXPECT_TRUE(vm.audio_ui_state.source_rows.empty());
}

TEST(RecordViewModelAudioTest, WindowSelectionPreservesNativeGraphRowsAndRoutePolicy) {
    RecordViewModel vm;
    auto graph = MakeDefaultAudioIntent();
    for (auto& source : graph.sources)
        source.participation = false;
    graph.routes.front().muted = true;
    graph.routes.front().gain_db = -6;
    const engine::AudioIntent intent = graph;
    ProjectNativeAudioIntent(graph, vm.audio_ui_state);
    const auto expected_rows = vm.audio_ui_state.source_rows;
    for (const auto kind : {capability::CaptureTargetKind::Window, capability::CaptureTargetKind::Display,
                            capability::CaptureTargetKind::Window}) {
        vm.ApplyTargetKindPreservingAudio(kind, &intent);
        EXPECT_EQ(vm.audio_ui_state.source_rows, expected_rows);
        EXPECT_EQ(vm.audio_ui_state.target_kind, kind);
        EXPECT_EQ(std::get<engine::TrackGraph1Intent>(intent), graph);
    }
}

// Helper: find a source row by kind.
const exosnap::engine::AudioSourceRow* FindRow(const capability::AudioUiState& s, exosnap::engine::AudioSourceKind k) {
    for (const auto& r : s.source_rows)
        if (r.kind == k)
            return &r;
    return nullptr;
}

// --- Preparing-state predicates and text (M-9) ---

TEST(RecordViewModelPreparingTest, Preparing_ExcludesStartAndStop_AllowsCancel) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Preparing);
    EXPECT_FALSE(vm.CanStart());
    EXPECT_FALSE(vm.CanStop());
    EXPECT_TRUE(vm.CanCancelPreparing());
}

TEST(RecordViewModelPreparingTest, CanCancelPreparing_OnlyInPreparing) {
    RecordViewModel vm;
    const UiRecordingState non_preparing[] = {
        UiRecordingState::Ready,  UiRecordingState::Countdown, UiRecordingState::Recording,
        UiRecordingState::Paused, UiRecordingState::Stopping,  UiRecordingState::Completed,
        UiRecordingState::Failed, UiRecordingState::Blocked,   UiRecordingState::Saving,
    };
    for (UiRecordingState s : non_preparing) {
        vm.SetState(s);
        EXPECT_FALSE(vm.CanCancelPreparing());
    }
    vm.SetState(UiRecordingState::Preparing);
    EXPECT_TRUE(vm.CanCancelPreparing());
}

TEST(RecordViewModelPreparingTest, Preparing_StateTextIsPreparing) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Preparing);
    EXPECT_EQ(vm.state_text, std::wstring(L"Preparing..."));
}

TEST(RecordViewModelAudioTest, RecordViewModel_DefaultAudioStateForWindowTarget) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    EXPECT_EQ(vm.audio_ui_state.target_kind, capability::CaptureTargetKind::Window);
    // Policy: Application audio ON; Other system audio and Microphone OFF by default.
    EXPECT_TRUE(vm.audio_ui_state.IsAppEnabled());
    EXPECT_FALSE(vm.audio_ui_state.IsSysEnabled());
    EXPECT_FALSE(vm.audio_ui_state.IsMicEnabled());

    ASSERT_EQ(vm.audio_track_preview.size(), 1u);
    EXPECT_EQ(vm.audio_track_preview[0].source_key, "app");
}

TEST(RecordViewModelAudioTest, RecordViewModel_DefaultMicGainLinear_IsUnity) {
    RecordViewModel vm;
    EXPECT_FLOAT_EQ(vm.audio_ui_state.mic_gain_linear, 1.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DefaultAudioStateForDisplayTarget) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    EXPECT_EQ(vm.audio_ui_state.target_kind, capability::CaptureTargetKind::Display);
    // Policy: Computer audio ON; Microphone OFF by default.
    EXPECT_FALSE(vm.audio_ui_state.IsAppEnabled());
    EXPECT_TRUE(vm.audio_ui_state.IsSysEnabled());
    EXPECT_FALSE(vm.audio_ui_state.IsMicEnabled());

    ASSERT_EQ(vm.audio_track_preview.size(), 1u);
    EXPECT_EQ(vm.audio_track_preview[0].source_key, "system_output");
}

TEST(RecordViewModelAudioTest, RecordViewModel_ApplyTargetKind_DisplayResetsToDisplayDefaults) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    for (auto& r : vm.audio_ui_state.source_rows)
        r.merge_with_above = false;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    // Sys/Mic snap back to the Display defaults. The App row's configuration is a
    // persisted setting and survives (see AppRowConfigSurvives... below); what matters
    // here is that it never reaches the plan for a Display target.
    EXPECT_TRUE(vm.audio_ui_state.IsSysEnabled());
    EXPECT_FALSE(vm.audio_ui_state.IsMicEnabled()); // Mic OFF by default policy

    ASSERT_EQ(vm.audio_track_preview.size(), 1u);
    EXPECT_EQ(vm.audio_track_preview[0].source_key, "system_output");
}

// The App row's enabled/merge configuration is a persisted setting like any other:
// switching to Display/Region must not silently discard it. The engine strips the row
// at recording time (NormalizeSourceRowsForTarget), so keeping it is safe.
TEST(RecordViewModelAudioTest, RecordViewModel_ApplyTargetKind_DisplayKeepsAppRowConfig) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::App) {
            r.enabled = true;
            r.merge_with_above = true;
        }
    }

    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    const auto& rows = vm.audio_ui_state.source_rows;
    const auto it = std::find_if(rows.begin(), rows.end(), [](const exosnap::engine::AudioSourceRow& r) {
        return r.kind == exosnap::engine::AudioSourceKind::App;
    });
    ASSERT_NE(it, rows.end()) << "the App row must survive a switch to a Display target";
    EXPECT_TRUE(it->enabled);
    EXPECT_TRUE(it->merge_with_above);
    EXPECT_EQ(rows.front().kind, exosnap::engine::AudioSourceKind::App)
        << "the carried App row keeps its canonical front position";

    // ...but it must not reach the audio plan for a Display target.
    for (const auto& preview : vm.audio_track_preview)
        EXPECT_NE(preview.source_key, "app");
}

TEST(RecordViewModelAudioTest, RecordViewModel_TrackPreviewUpdatesOnOutputToggles) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable all sources for this toggle test.
    for (auto& r : vm.audio_ui_state.source_rows)
        r.enabled = true;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 3u);

    // Disable Sys.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Sys)
            r.enabled = false;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 2u);

    // Disable App too.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::App)
            r.enabled = false;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 1u);
    EXPECT_EQ(vm.audio_track_preview[0].source_key, "mic");

    // Disable Mic too.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = false;
    vm.RebuildAudioPlan();
    EXPECT_TRUE(vm.audio_track_preview.empty());
}

TEST(RecordViewModelAudioTest, RecordViewModel_TrackPreviewUpdatesOnMicToggle) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable App + Sys for this test.
    for (auto& r : vm.audio_ui_state.source_rows)
        r.enabled = true;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 3u);

    // Disable Mic.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = false;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 2u);

    // Enable Mic again.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    vm.RebuildAudioPlan();
    ASSERT_EQ(vm.audio_track_preview.size(), 3u);
}

TEST(RecordViewModelAudioTest, RecordViewModel_RebuildAudioPlan_PropagatesMicDeviceId) {
    RecordViewModel vm;

    vm.audio_ui_state.selected_mic_device_id = "device-123";
    vm.RebuildAudioPlan();

    ASSERT_TRUE(vm.audio_plan.mic_device_id.has_value());
    EXPECT_EQ(vm.audio_plan.mic_device_id.value(), "device-123");
}

TEST(RecordViewModelAudioTest, RecordViewModel_RebuildAudioPlan_PreservesMicGainLinear) {
    RecordViewModel vm;

    vm.audio_ui_state.mic_gain_linear = 4.0f;
    vm.RebuildAudioPlan();

    EXPECT_FLOAT_EQ(vm.audio_ui_state.mic_gain_linear, 4.0f);
    EXPECT_FLOAT_EQ(vm.audio_plan.mic_gain_linear, 4.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_RebuildAudioPlan_SetsActiveFlagsForWindowTracks) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Policy: only Application audio is active by default.
    EXPECT_TRUE(vm.audio_active_app);
    EXPECT_FALSE(vm.audio_active_sys);
    EXPECT_FALSE(vm.audio_active_mic);
}

TEST(RecordViewModelAudioTest, RecordViewModel_RebuildAudioPlan_WindowDefaultActivatesOnlyAppMeter) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    EXPECT_TRUE(vm.audio_active_app);
    EXPECT_FALSE(vm.audio_active_sys);
    EXPECT_FALSE(vm.audio_active_mic);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_MapsPerTrackRmsToSources) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    exosnap::engine::SessionStats stats;
    stats.per_track_rms[0] = 0.25f;

    vm.UpdateStats(stats);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.25f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.0f);
}

// Regression: UpdateStats() used to set dropped_frames straight from
// SessionStats::dropped_or_skipped_video_frames, a counter that mixes real
// encoder-backpressure drops together with deliberate CFR pacing/coalescing
// (e.g. downsampling a 144 Hz source to a 60 fps CFR target -- not a drop).
// dropped_frames is now only ever set from the diagnostics snapshot's
// capture.frames_dropped_problem() (see RecordPage's diagnostics callback),
// so a plain stats update must leave it untouched.
TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_DoesNotSetDroppedFramesFromRawStat) {
    RecordViewModel vm;

    exosnap::engine::SessionStats stats;
    stats.dropped_or_skipped_video_frames = 5000; // e.g. 144 Hz -> 60 fps CFR pacing
    vm.UpdateStats(stats);

    EXPECT_EQ(vm.dropped_frames, 0u) << "dropped_frames must not be sourced from the raw combined stats counter";
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_MapsMicRms) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable Mic so it becomes track 1 (App=track 0, Mic=track 1).
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    vm.RebuildAudioPlan();

    exosnap::engine::SessionStats stats;
    stats.per_track_rms[1] = 0.75f;

    vm.UpdateStats(stats);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.75f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_MergedWindowRmsGoesToBothMeters) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable all sources then merge Mic and Sys into the App track.
    for (auto& r : vm.audio_ui_state.source_rows)
        r.enabled = true;
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::Mic || r.kind == exosnap::engine::AudioSourceKind::Sys) {
            r.merge_with_above = true;
        }
    }
    vm.RebuildAudioPlan();

    exosnap::engine::SessionStats stats;
    stats.per_track_rms[0] = 0.4f;

    vm.UpdateStats(stats);

    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.4f);
    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.4f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.4f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_IgnoresInvalidTrackNumbers) {
    RecordViewModel vm;

    vm.audio_track_preview = {
        capability::AudioTrackPreview{0, "app", "invalid"},
        capability::AudioTrackPreview{99, "sys", "invalid"},
    };

    exosnap::engine::SessionStats stats;
    stats.per_track_rms[0] = 0.9f;
    stats.per_track_rms[1] = 0.8f;
    stats.per_track_rms[2] = 0.7f;

    vm.UpdateStats(stats);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_TrackPreviewDisplayTarget_SystemOutput) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    // Policy: Mic OFF by default → only Computer audio (SystemOutput) track.
    ASSERT_EQ(vm.audio_track_preview.size(), 1u);
    EXPECT_EQ(vm.audio_track_preview[0].source_key, "system_output");
    EXPECT_EQ(vm.audio_track_preview[0].display_label, "System Audio");
}

TEST(RecordViewModelAudioTest, RecordViewModel_ApplyTargetKindPreservingAudio_KeepsSourceRows) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Disable Sys and enable Mic.
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::Sys)
            r.enabled = false;
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    }
    vm.audio_ui_state.mic_channel_mode = exosnap::engine::MicChannelMode::MonoMix;
    const auto saved_rows = vm.audio_ui_state.source_rows;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);

    EXPECT_EQ(vm.audio_ui_state.target_kind, capability::CaptureTargetKind::Display);
    ASSERT_EQ(vm.audio_ui_state.source_rows.size(), saved_rows.size());
    for (std::size_t i = 0; i < saved_rows.size(); ++i) {
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].kind, saved_rows[i].kind);
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].enabled, saved_rows[i].enabled);
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].merge_with_above, saved_rows[i].merge_with_above);
    }
    EXPECT_EQ(vm.audio_ui_state.mic_channel_mode, exosnap::engine::MicChannelMode::MonoMix);
}

TEST(RecordViewModelAudioTest, RecordViewModel_ApplyTargetKindPreservingAudio_WindowModeKeepsAppAvailability) {
    RecordViewModel vm;

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Set all rows to separate (no merging).
    for (auto& r : vm.audio_ui_state.source_rows)
        r.merge_with_above = false;
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::App || r.kind == exosnap::engine::AudioSourceKind::Sys)
            r.enabled = true;
    }

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    const bool has_app_track =
        std::any_of(vm.audio_track_preview.begin(), vm.audio_track_preview.end(),
                    [](const capability::AudioTrackPreview& preview) { return preview.source_key == "app"; });
    EXPECT_TRUE(has_app_track);
}

// ---------------------------------------------------------------------------
// UpdateMeterRms — high-cadence recording meter path
// ---------------------------------------------------------------------------

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateMeterRms_MapsAppTrack) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    std::array<float, exosnap::engine::kMaxAudioTracks> rms{0.6f, 0.0f, 0.0f};
    vm.UpdateMeterRms(rms);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.6f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateMeterRms_MapsMicTrack) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable Mic so it becomes track 1 (App=track 0, Mic=track 1, Sys still off).
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    vm.RebuildAudioPlan();

    std::array<float, exosnap::engine::kMaxAudioTracks> rms{0.0f, 0.9f, 0.0f};
    vm.UpdateMeterRms(rms);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.0f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.9f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateMeterRms_DoesNotAffectOtherFields) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    vm.elapsed_seconds = 42.0;
    vm.frames_captured = 123;

    std::array<float, exosnap::engine::kMaxAudioTracks> rms{0.5f, 0.0f, 0.0f};
    vm.UpdateMeterRms(rms);

    // Elapsed and frame count must be untouched
    EXPECT_DOUBLE_EQ(vm.elapsed_seconds, 42.0);
    EXPECT_EQ(vm.frames_captured, 123u);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateMeterRms_DisabledSourceStaysZero) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable Mic to get 2 tracks; Sys stays off.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    vm.RebuildAudioPlan();

    // Track 0=app, track 1=mic; sys is not a preview track.
    std::array<float, exosnap::engine::kMaxAudioTracks> rms{0.5f, 0.4f, 0.3f};
    vm.UpdateMeterRms(rms);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.5f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.4f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f); // not in preview → stays zero
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateMeterRms_MergedTrackFillsAllActive) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable all sources, then merge Mic and Sys into the App track.
    for (auto& r : vm.audio_ui_state.source_rows)
        r.enabled = true;
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::Mic || r.kind == exosnap::engine::AudioSourceKind::Sys)
            r.merge_with_above = true;
    }
    vm.RebuildAudioPlan();

    std::array<float, exosnap::engine::kMaxAudioTracks> rms{0.4f, 0.0f, 0.0f};
    vm.UpdateMeterRms(rms);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.4f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.4f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.4f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_UpdateStats_StillMapsRmsCorrectly) {
    // Verify that UpdateStats delegates to UpdateMeterRms correctly.
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Enable Mic to get 2 tracks (App=0, Mic=1).
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = true;
    vm.RebuildAudioPlan();

    exosnap::engine::SessionStats stats;
    stats.per_track_rms[0] = 0.3f;
    stats.per_track_rms[1] = 0.7f;

    vm.UpdateStats(stats);

    EXPECT_FLOAT_EQ(vm.audio_rms_app, 0.3f);
    EXPECT_FLOAT_EQ(vm.audio_rms_mic, 0.7f);
    EXPECT_FLOAT_EQ(vm.audio_rms_sys, 0.0f);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayLabelFromTarget_NormalizesWin32DisplayName) {
    EXPECT_EQ(RecordViewModel::DisplayLabelFromTarget(R"(\\.\DISPLAY1)"), "Display 1");
    EXPECT_EQ(RecordViewModel::DisplayLabelFromTarget("DISPLAY2"), "Display 2");
    EXPECT_EQ(RecordViewModel::DisplayLabelFromTarget("Custom Monitor"), "Custom Monitor");
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowLabelFromTarget_AppNameFirst_Brave) {
    EXPECT_EQ(RecordViewModel::WindowLabelFromTarget("ExoSnap UI-Brand-Integration \xE2\x80\x94 Brave"),
              "Brave - ExoSnap UI-Brand-Integration");
}

TEST(CaptureTargetPresentationTest, BraveCombinesStableAppNameWithDocumentTitle) {
    const exosnap::engine::CaptureTarget target{exosnap::engine::CaptureTarget::Kind::Window, 17,
                                                "Claude Design - Brave"};

    const CaptureTargetPresentation presentation =
        ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Window);

    EXPECT_EQ(presentation.label, "Brave - Claude Design");
}

TEST(CaptureTargetPresentationTest, WindowsEnDashSeparatesAppFromTitle) {
    const exosnap::engine::CaptureTarget target{exosnap::engine::CaptureTarget::Kind::Window, 21,
                                                "Downloads \xE2\x80\x93 Explorer"};
    const CaptureTargetPresentation presentation =
        ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Window);

    EXPECT_EQ(presentation.app_name, "Explorer");
    EXPECT_EQ(presentation.title, "Downloads");
    EXPECT_EQ(presentation.label, "Explorer - Downloads");
}

TEST(CaptureTargetPresentationTest, RawApplicationTitlesRemainUsefulLabels) {
    const exosnap::engine::CaptureTarget task_manager{exosnap::engine::CaptureTarget::Kind::Window, 18, "Task Manager"};
    const exosnap::engine::CaptureTarget steam{exosnap::engine::CaptureTarget::Kind::Window, 19, "Steam"};

    EXPECT_EQ(ResolveCaptureTargetPresentation(task_manager, CaptureTargetPresentationKind::Window).label,
              "Task Manager");
    EXPECT_EQ(ResolveCaptureTargetPresentation(steam, CaptureTargetPresentationKind::Window).label, "Steam");
}

TEST(CaptureTargetPresentationTest, EqualApplicationAndTitleAreNotRepeated) {
    const exosnap::engine::CaptureTarget target{exosnap::engine::CaptureTarget::Kind::Window, 20, "Steam - Steam"};

    EXPECT_EQ(ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Window).label, "Steam");
}

TEST(CaptureTargetPresentationTest, DisplayAndRegionUseTheSameSequentialDisplayNumber) {
    const exosnap::engine::CaptureTarget target{exosnap::engine::CaptureTarget::Kind::Monitor, 21, R"(\\.\DISPLAY6)"};
    const std::unordered_map<std::wstring, int> displays{{L"\\\\.\\DISPLAY6", 1}};

    const CaptureTargetPresentation display =
        ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Display, displays);
    const CaptureTargetPresentation region =
        ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Region, displays);

    EXPECT_EQ(display.label, "Desktop - Display 1");
    EXPECT_EQ(region.label, "Region on Display 1");
}

TEST(CaptureTargetPresentationTest, FilenameTargetNameMatchesTheResolvedLabel) {
    const exosnap::engine::CaptureTarget target{exosnap::engine::CaptureTarget::Kind::Window, 22,
                                                "Claude Design - Brave"};

    const CaptureTargetPresentation presentation =
        ResolveCaptureTargetPresentation(target, CaptureTargetPresentationKind::Window);

    EXPECT_EQ(presentation.filename.target_name, L"Brave - Claude Design");
    EXPECT_EQ(presentation.label, QString::fromStdWString(presentation.filename.target_name).toStdString());
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowLabelFromTarget_AppNameFirst_Explorer) {
    EXPECT_EQ(RecordViewModel::WindowLabelFromTarget("Debug und 2 weitere Registerkarten \xE2\x80\x94 Explorer"),
              "Explorer - Debug und 2 weitere Registerkarten");
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowLabelFromTarget_MissingAppNameFallsBackToExistingLabel) {
    EXPECT_EQ(RecordViewModel::WindowLabelFromTarget("Standalone Utility Window"), "Standalone Utility Window");
}

TEST(RecordViewModelAudioTest, RecordViewModel_SortWindowTargetIndices_SortsByAppThenTitleCaseInsensitive) {
    std::vector<exosnap::engine::CaptureTarget> targets;
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 100, "zeta panel \xE2\x80\x94 brave"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 101,
                       "Debug und 2 weitere Registerkarten \xE2\x80\x94 Explorer"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 102, "Alpha document \xE2\x80\x94 Brave"});

    const std::vector<int> sorted = RecordViewModel::SortWindowTargetIndices(targets, {0, 1, 2});
    EXPECT_EQ(sorted, (std::vector<int>{2, 0, 1}));
}

TEST(RecordViewModelAudioTest, RecordViewModel_SortWindowTargetIndices_PreservesOriginalTargetIndices) {
    std::vector<exosnap::engine::CaptureTarget> targets;
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Monitor, 1, R"(\\.\DISPLAY1)"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 2, "Main \xE2\x80\x94 Zebra"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 3, "Alpha \xE2\x80\x94 AlphaApp"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 4, "Gamma \xE2\x80\x94 AlphaApp"});
    targets.push_back({exosnap::engine::CaptureTarget::Kind::Window, 5, "Window with no app"});

    const std::vector<int> sorted = RecordViewModel::SortWindowTargetIndices(targets, {4, 1, 3, 2});
    EXPECT_EQ(sorted, (std::vector<int>{2, 3, 4, 1}));
}

TEST(RecordViewModelAudioTest, RecordViewModel_FilenameContextFromCaptureTarget_MonitorTarget) {
    const exosnap::engine::CaptureTarget monitor_target{exosnap::engine::CaptureTarget::Kind::Monitor, 10,
                                                        R"(\\.\DISPLAY1)"};

    const FilenameTargetContext context = RecordViewModel::FilenameContextFromCaptureTarget(monitor_target);
    EXPECT_EQ(context.app_name, L"Desktop");
    EXPECT_EQ(context.window_title, L"Display 1");
    EXPECT_EQ(context.process_name, L"desktop");
    EXPECT_EQ(context.target_name, L"Desktop - Display 1");
}

TEST(RecordViewModelAudioTest, RecordViewModel_FilenameContextFromCaptureTarget_WindowTarget) {
    const exosnap::engine::CaptureTarget window_target{exosnap::engine::CaptureTarget::Kind::Window, 11,
                                                       "Claude Design - Brave"};

    const FilenameTargetContext context = RecordViewModel::FilenameContextFromCaptureTarget(window_target);
    EXPECT_EQ(context.app_name, L"Brave");
    EXPECT_EQ(context.window_title, L"Claude Design");
    EXPECT_EQ(context.process_name, L"brave");
    EXPECT_EQ(context.target_name, L"Brave - Claude Design");
}

TEST(RecordViewModelAudioTest, RecordViewModel_TargetLabelFromCaptureTarget_UsesSelectedTargetLabel) {
    const exosnap::engine::CaptureTarget monitor_target{exosnap::engine::CaptureTarget::Kind::Monitor, 12,
                                                        R"(\\.\DISPLAY2)"};
    const exosnap::engine::CaptureTarget window_target{exosnap::engine::CaptureTarget::Kind::Window, 13,
                                                       "Claude Design - Brave"};

    EXPECT_EQ(RecordViewModel::TargetLabelFromCaptureTarget(monitor_target), "Desktop - Display 2");
    EXPECT_EQ(RecordViewModel::TargetLabelFromCaptureTarget(window_target), "Brave - Claude Design");
}

// Privacy: LogSafeTargetLabel is the label used at AppLog callsites
// (RecordingCoordinator::StartRecording, RecordPage's target-selection/start
// logs). A window's title must never reach the log, even scrubbed by name --
// the whole title text is replaced with a stable placeholder. A monitor's
// description is a technical display identifier, never personal, so it is
// unaffected and matches the normal (UI-facing) label.
TEST(RecordViewModelAudioTest, RecordViewModel_LogSafeTargetLabel_WindowTitleReplacedWithPlaceholder) {
    const exosnap::engine::CaptureTarget window_target{exosnap::engine::CaptureTarget::Kind::Window, 13,
                                                       "Claude Design - Brave"};

    const std::string label = RecordViewModel::LogSafeTargetLabel(window_target);
    EXPECT_EQ(label, "[window]");
    EXPECT_EQ(label.find("Claude Design"), std::string::npos);
    EXPECT_EQ(label.find("Brave"), std::string::npos);
}

TEST(RecordViewModelAudioTest, RecordViewModel_LogSafeTargetLabel_MonitorDescriptionUnchanged) {
    const exosnap::engine::CaptureTarget monitor_target{exosnap::engine::CaptureTarget::Kind::Monitor, 12,
                                                        R"(\\.\DISPLAY2)"};

    EXPECT_EQ(RecordViewModel::LogSafeTargetLabel(monitor_target),
              RecordViewModel::TargetLabelFromCaptureTarget(monitor_target));
    EXPECT_EQ(RecordViewModel::LogSafeTargetLabel(monitor_target), "Desktop - Display 2");
}

// ---------------------------------------------------------------------------
// APP-AUDIO-ROW-FIX-R1 — ApplyTargetKindPreservingAudio: Display → Window
// ---------------------------------------------------------------------------

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayToWindow_AddsAppRow) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    ASSERT_EQ(FindRow(vm.audio_ui_state, exosnap::engine::AudioSourceKind::App), nullptr);

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    const auto* app_row = FindRow(vm.audio_ui_state, exosnap::engine::AudioSourceKind::App);
    ASSERT_NE(app_row, nullptr);
    EXPECT_TRUE(app_row->enabled);
    EXPECT_FALSE(app_row->merge_with_above);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayToWindow_PreservesExistingSysAndMicRows) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    // Disable SystemOutput; Mic is OFF by default policy.
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == exosnap::engine::AudioSourceKind::SystemOutput)
            r.enabled = false;
    }

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    EXPECT_FALSE(vm.audio_ui_state.IsSysEnabled());
    EXPECT_FALSE(vm.audio_ui_state.IsMicEnabled()); // preserved as OFF (default Display policy)
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayToWindow_PreservesExistingEnabledStates) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    // Disable Mic.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::Mic)
            r.enabled = false;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    EXPECT_FALSE(vm.audio_ui_state.IsMicEnabled());
    EXPECT_NE(FindRow(vm.audio_ui_state, exosnap::engine::AudioSourceKind::App), nullptr);
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowToWindow_NoDuplicateAppRow) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    const std::size_t row_count = vm.audio_ui_state.source_rows.size();

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    EXPECT_EQ(vm.audio_ui_state.source_rows.size(), row_count);
    int app_count = 0;
    for (const auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::App)
            ++app_count;
    EXPECT_EQ(app_count, 1);
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowToWindow_PreservesAppEnabledState) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == exosnap::engine::AudioSourceKind::App)
            r.enabled = false;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    const auto* app_row = FindRow(vm.audio_ui_state, exosnap::engine::AudioSourceKind::App);
    ASSERT_NE(app_row, nullptr);
    EXPECT_FALSE(app_row->enabled);
}

TEST(RecordViewModelAudioTest, RecordViewModel_RepeatedWindowSwitch_IsIdempotent) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);
    const auto rows_after_first = vm.audio_ui_state.source_rows;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    ASSERT_EQ(vm.audio_ui_state.source_rows.size(), rows_after_first.size());
    for (std::size_t i = 0; i < rows_after_first.size(); ++i) {
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].kind, rows_after_first[i].kind);
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].enabled, rows_after_first[i].enabled);
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].merge_with_above, rows_after_first[i].merge_with_above);
    }
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowToDisplay_PreservesAppRowInModel) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);

    EXPECT_EQ(vm.audio_ui_state.target_kind, capability::CaptureTargetKind::Display);
    EXPECT_NE(FindRow(vm.audio_ui_state, exosnap::engine::AudioSourceKind::App), nullptr);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayToWindow_AppBecomesActive) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    EXPECT_FALSE(vm.audio_active_app);

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    EXPECT_TRUE(vm.audio_active_app);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayTarget_AppIsInactive) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    EXPECT_FALSE(vm.audio_active_app);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayToWindow_AppRowIsFirst) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    ASSERT_FALSE(vm.audio_ui_state.source_rows.empty());
    EXPECT_EQ(vm.audio_ui_state.source_rows.front().kind, exosnap::engine::AudioSourceKind::App);
}

// ---------------------------------------------------------------------------
// AUDIO-SOURCE-POLICY-R1: new policy and preference-preservation tests
// ---------------------------------------------------------------------------

TEST(RecordViewModelAudioTest, RecordViewModel_RegionUsesDisplayPolicy) {
    // Region capture uses the same audio policy as Display.
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    const auto display_rows = vm.audio_ui_state.source_rows;

    RecordViewModel vm2;
    // Simulate region mode (uses Display kind internally).
    vm2.ApplyTargetKind(capability::CaptureTargetKind::Display);

    EXPECT_EQ(vm.audio_ui_state.source_rows.size(), vm2.audio_ui_state.source_rows.size());
    for (std::size_t i = 0; i < display_rows.size(); ++i) {
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].kind, vm2.audio_ui_state.source_rows[i].kind);
        EXPECT_EQ(vm.audio_ui_state.source_rows[i].enabled, vm2.audio_ui_state.source_rows[i].enabled);
    }
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowPreferencesSurviveWindowDisplayWindow) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    // Disable App, enable Sys.
    for (auto& r : vm.audio_ui_state.source_rows) {
        if (r.kind == K::App)
            r.enabled = false;
        if (r.kind == K::Sys)
            r.enabled = true;
    }

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);
    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    EXPECT_FALSE(vm.audio_ui_state.IsAppEnabled());
    EXPECT_TRUE(vm.audio_ui_state.IsSysEnabled());
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplaySysPreferenceSurvivesWindowSwitch) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    // Disable Computer audio.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == K::SystemOutput)
            r.enabled = false;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);
    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);

    EXPECT_FALSE(vm.audio_ui_state.IsSysEnabled()); // SystemOutput preference preserved
}

TEST(RecordViewModelAudioTest, RecordViewModel_MicPreferenceSurvivesAllTransitions) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);
    // Enable Mic from Display state.
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == K::Mic)
            r.enabled = true;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);
    EXPECT_TRUE(vm.audio_ui_state.IsMicEnabled());

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);
    EXPECT_TRUE(vm.audio_ui_state.IsMicEnabled());

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);
    EXPECT_TRUE(vm.audio_ui_state.IsMicEnabled());
}

TEST(RecordViewModelAudioTest, RecordViewModel_MergeStatePreservedAcrossTransitions) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);
    for (auto& r : vm.audio_ui_state.source_rows)
        if (r.kind == K::Mic)
            r.merge_with_above = true;

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Display);
    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    const auto* mic_row = FindRow(vm.audio_ui_state, K::Mic);
    ASSERT_NE(mic_row, nullptr);
    EXPECT_TRUE(mic_row->merge_with_above);
}

TEST(RecordViewModelAudioTest, RecordViewModel_WindowDefault_OnlyAppIsActive) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    EXPECT_TRUE(vm.audio_active_app);
    EXPECT_FALSE(vm.audio_active_sys);
    EXPECT_FALSE(vm.audio_active_mic);
}

TEST(RecordViewModelAudioTest, RecordViewModel_DisplayDefault_OnlySysIsActive) {
    RecordViewModel vm;
    vm.ApplyTargetKind(capability::CaptureTargetKind::Display);

    EXPECT_FALSE(vm.audio_active_app);
    EXPECT_TRUE(vm.audio_active_sys);
    EXPECT_FALSE(vm.audio_active_mic);
}

// ---------------------------------------------------------------------------

TEST(RecordViewModelStateGuardTest, UnsupportedAudioConfigurationBlocksEveryStartableState) {
    RecordViewModel vm;
    vm.targets.push_back({});
    vm.selected_target_index = 0;
    vm.audio_configuration_valid = false;
    for (const auto state : {UiRecordingState::Ready, UiRecordingState::Completed, UiRecordingState::Failed}) {
        vm.state = state;
        EXPECT_FALSE(vm.CanStart());
    }
    vm.audio_configuration_valid = true;
    EXPECT_TRUE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_Ready_WithTargets_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Ready);
    vm.targets = {exosnap::engine::CaptureTarget{}};
    vm.selected_target_index = 0;
    EXPECT_TRUE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_LoadingCapabilities_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::LoadingCapabilities);
    EXPECT_FALSE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_Recording_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Recording);
    EXPECT_FALSE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_TransientRecordingStatesReturnFalse) {
    for (const UiRecordingState state : {UiRecordingState::Countdown, UiRecordingState::Preparing,
                                         UiRecordingState::RegionSelecting, UiRecordingState::Stopping}) {
        RecordViewModel vm;
        vm.SetState(state);
        vm.targets = {exosnap::engine::CaptureTarget{}};
        vm.selected_target_index = 0;
        EXPECT_FALSE(vm.CanStart());
    }
}

TEST(RecordViewModelStateGuardTest, CanStart_Blocked_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Blocked);
    vm.targets = {exosnap::engine::CaptureTarget{}};
    vm.selected_target_index = 0;
    EXPECT_FALSE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_NoTargets_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Ready);
    vm.selected_target_index = 0;
    EXPECT_FALSE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_Completed_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Completed);
    vm.targets = {exosnap::engine::CaptureTarget{}};
    vm.selected_target_index = 0;
    EXPECT_TRUE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStart_Failed_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Failed);
    vm.targets = {exosnap::engine::CaptureTarget{}};
    vm.selected_target_index = 0;
    EXPECT_TRUE(vm.CanStart());
}

TEST(RecordViewModelStateGuardTest, CanStop_Recording_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Recording);
    EXPECT_TRUE(vm.CanStop());
}

TEST(RecordViewModelStateGuardTest, CanStop_Paused_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Paused);
    EXPECT_TRUE(vm.CanStop());
}

TEST(RecordViewModelStateGuardTest, CanStop_Ready_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Ready);
    EXPECT_FALSE(vm.CanStop());
}

TEST(RecordViewModelStateGuardTest, CanStop_Starting_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Preparing);
    EXPECT_FALSE(vm.CanStop());
}

TEST(RecordViewModelStateGuardTest, CanStop_Stopping_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Stopping);
    EXPECT_FALSE(vm.CanStop());
}

TEST(RecordViewModelStateGuardTest, CanPause_Recording_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Recording);
    EXPECT_TRUE(vm.CanPause());
}

TEST(RecordViewModelStateGuardTest, CanPause_Paused_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Paused);
    EXPECT_FALSE(vm.CanPause());
}

TEST(RecordViewModelStateGuardTest, CanPause_Starting_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Preparing);
    EXPECT_FALSE(vm.CanPause());
}

TEST(RecordViewModelStateGuardTest, CanResume_Paused_ReturnsTrue) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Paused);
    EXPECT_TRUE(vm.CanResume());
}

TEST(RecordViewModelStateGuardTest, CanResume_Recording_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Recording);
    EXPECT_FALSE(vm.CanResume());
}

TEST(RecordViewModelStateGuardTest, CanResume_Ready_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::Ready);
    EXPECT_FALSE(vm.CanResume());
}

// Continuing an interrupted recording arms the coordinator paused, and Resume is
// the press that starts the next slice. Without this the state is a dead end:
// Start is not offered because the transport reads the armed session as paused,
// and Resume has nothing to unpause.
TEST(RecordViewModelStateGuardTest, CanResume_ArmedFromRecovery_WithATarget_ReturnsTrue) {
    RecordViewModel vm;
    vm.targets.push_back({exosnap::engine::CaptureTarget::Kind::Monitor, 1, "Display 1: 1920x1080 at (0, 0)"});
    vm.selected_target_index = 0;
    vm.SetState(UiRecordingState::ArmedFromRecovery);
    EXPECT_TRUE(vm.CanResume());
}

// The manifest does not record the capture target, so the armed session carries
// none: the next slice needs one chosen the same way a first start does.
TEST(RecordViewModelStateGuardTest, CanResume_ArmedFromRecovery_WithoutATarget_ReturnsFalse) {
    RecordViewModel vm;
    vm.SetState(UiRecordingState::ArmedFromRecovery);
    EXPECT_FALSE(vm.CanResume());

    vm.targets.push_back({exosnap::engine::CaptureTarget::Kind::Monitor, 1, "Display 1: 1920x1080 at (0, 0)"});
    vm.selected_target_index = -1;
    EXPECT_FALSE(vm.CanResume());
}

// --- WYSIWYG preview revert policy (the app-level seam RecordPage wires to) ---
// RecordPage leaves pushed mode and restarts its own live preview on exactly these
// terminal states. The bug this pins: a FAILED recording must also revert, or the
// preview stays frozen on the engine's last shared frame behind the error state.
// The pre-fix wiring only reverted on Ready/Completed, so the Failed expectation
// below fails against it.

TEST(RecordViewModelPreviewRevertTest, RevertsOnEveryTerminalState) {
    EXPECT_TRUE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Ready));
    EXPECT_TRUE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Completed));
    EXPECT_TRUE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Failed));
}

TEST(RecordViewModelPreviewRevertTest, DoesNotRevertWhileActiveOrTransient) {
    // Reverting mid-recording (or during the handoff) would kill the pushed preview.
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Recording));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Paused));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Countdown));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Preparing));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Stopping));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::Saving));
    EXPECT_FALSE(ShouldRevertPreviewFromPushedMode(UiRecordingState::ArmedFromRecovery));
}

} // namespace

// ─── Automation target filter ────────────────────────────────────────────────
//
// The predicate record.selectTarget picks with. It used to apply to windows
// only; a caller asking for one display therefore got whichever display
// enumerated first, and the result said nothing about which.

exosnap::engine::CaptureTarget MakeTarget(exosnap::engine::CaptureTarget::Kind kind, const char* description,
                                          uintptr_t id) {
    exosnap::engine::CaptureTarget target;
    target.kind = kind;
    target.native_id = id;
    target.description = description;
    return target;
}

TEST(CaptureTargetFilter, AMonitorFilterSelectsTheRequestedDisplay) {
    const auto first = MakeTarget(exosnap::engine::CaptureTarget::Kind::Monitor, R"(\\.\DISPLAY1)", 1);
    const auto second = MakeTarget(exosnap::engine::CaptureTarget::Kind::Monitor, R"(\\.\DISPLAY2)", 2);

    EXPECT_FALSE(CaptureTargetMatchesFilter(first, exosnap::engine::CaptureTarget::Kind::Monitor, "DISPLAY2"));
    EXPECT_TRUE(CaptureTargetMatchesFilter(second, exosnap::engine::CaptureTarget::Kind::Monitor, "DISPLAY2"));
}

TEST(CaptureTargetFilter, AMonitorFilterThatMatchesNothingSelectsNothing) {
    const auto only = MakeTarget(exosnap::engine::CaptureTarget::Kind::Monitor, R"(\\.\DISPLAY1)", 1);

    EXPECT_FALSE(CaptureTargetMatchesFilter(only, exosnap::engine::CaptureTarget::Kind::Monitor, "DISPLAY7"));
}

TEST(CaptureTargetFilter, AnEmptyFilterStillTakesTheFirstOfItsKind) {
    // The behaviour every existing caller relies on: no filter means no
    // preference, and the caller takes whatever the enumeration offers first.
    const auto monitor = MakeTarget(exosnap::engine::CaptureTarget::Kind::Monitor, R"(\\.\DISPLAY1)", 1);

    EXPECT_TRUE(CaptureTargetMatchesFilter(monitor, exosnap::engine::CaptureTarget::Kind::Monitor, ""));
}

TEST(CaptureTargetFilter, WindowFilteringIsUnchangedBySharingThePredicate) {
    // Two windows, so this shows the shared condition still discriminates rather
    // than merely accepting the first one.
    const auto editor = MakeTarget(exosnap::engine::CaptureTarget::Kind::Window, "Notepad - untitled", 10);
    const auto reference = MakeTarget(exosnap::engine::CaptureTarget::Kind::Window, "ExoSnap overlay reference", 11);

    EXPECT_FALSE(CaptureTargetMatchesFilter(editor, exosnap::engine::CaptureTarget::Kind::Window, "overlay reference"));
    EXPECT_TRUE(
        CaptureTargetMatchesFilter(reference, exosnap::engine::CaptureTarget::Kind::Window, "overlay reference"));
    // Case-insensitive, as it always was.
    EXPECT_TRUE(
        CaptureTargetMatchesFilter(reference, exosnap::engine::CaptureTarget::Kind::Window, "OVERLAY REFERENCE"));
}

TEST(CaptureTargetFilter, ExactWindowHandleDisambiguatesIdenticalTitles) {
    constexpr auto kind = exosnap::engine::CaptureTarget::Kind::Window;
    const auto unrelated = MakeTarget(kind, "ExoSnap", 10);
    const auto recorder = MakeTarget(kind, "ExoSnap", 11);
    EXPECT_FALSE(CaptureTargetMatchesFilter(unrelated, kind, "", 11));
    EXPECT_TRUE(CaptureTargetMatchesFilter(recorder, kind, "", 11));
    EXPECT_FALSE(CaptureTargetMatchesFilter(recorder, kind, "", 12));
}

TEST(CaptureTargetFilter, TheKindIsCheckedBeforeTheText) {
    // A window whose title happens to contain a display name must not answer a
    // request for a monitor.
    const auto window = MakeTarget(exosnap::engine::CaptureTarget::Kind::Window, "notes about DISPLAY2", 12);

    EXPECT_FALSE(CaptureTargetMatchesFilter(window, exosnap::engine::CaptureTarget::Kind::Monitor, "DISPLAY2"));
}

// --- An explicit audio choice survives a target switch -----------------------
//
// The APP row is a persisted setting, not a property of the current target: it is
// always listed and configurable, and only whether it CONTRIBUTES follows the
// target. A switch that rebuilds the rows from the target's defaults throws that
// setting away, and the next recording carries a track the operator turned off.

TEST(RecordViewModelAudioRows, SwitchingToAWindowKeepsAnApplicationSourceTheOperatorTurnedOff) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.audio_ui_state.source_rows = {
        {K::App, false, false},
        {K::Sys, true, false},
    };

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    const auto* app = FindRow(vm.audio_ui_state, K::App);
    ASSERT_NE(app, nullptr) << "the APP row is always present";
    EXPECT_FALSE(app->enabled);
}

TEST(RecordViewModelAudioRows, SwitchingToAWindowKeepsASystemSourceTheOperatorTurnedOn) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.audio_ui_state.source_rows = {
        {K::App, false, false},
        {K::Sys, true, false},
    };

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    const auto* sys = FindRow(vm.audio_ui_state, K::Sys);
    ASSERT_NE(sys, nullptr);
    EXPECT_TRUE(sys->enabled);
}

TEST(RecordViewModelAudioRows, AProfileThatNeverConfiguredAudioStillGetsTheWindowDefaults) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.audio_ui_state.source_rows.clear();

    vm.ApplyTargetKind(capability::CaptureTargetKind::Window);

    const auto* app = FindRow(vm.audio_ui_state, K::App);
    ASSERT_NE(app, nullptr);
    EXPECT_TRUE(app->enabled) << "the APP row defaults enabled for a window target";
    const auto* sys = FindRow(vm.audio_ui_state, K::Sys);
    ASSERT_NE(sys, nullptr);
    EXPECT_FALSE(sys->enabled);
}

TEST(RecordViewModelAudioRows, PreservingSwitchDoesNotReviveAnApplicationSourceThatIsOff) {
    using K = exosnap::engine::AudioSourceKind;
    RecordViewModel vm;
    vm.audio_ui_state.source_rows = {
        {K::App, false, false},
        {K::Sys, true, false},
    };

    vm.ApplyTargetKindPreservingAudio(capability::CaptureTargetKind::Window);

    const auto* app = FindRow(vm.audio_ui_state, K::App);
    ASSERT_NE(app, nullptr);
    EXPECT_FALSE(app->enabled);
}

} // namespace exosnap
