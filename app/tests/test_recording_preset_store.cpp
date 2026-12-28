#include <gtest/gtest.h>

#include <windows.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QTemporaryDir>
#include <QTextStream>
#include <sstream>

#include <capability/audio_ui_state.h>
#include <exosnap/engine/audio_track_model.h>
#include <exosnap/engine/recorder_session.h>

#include "models/AudioRoutingMigration.h"
#include "models/RecordingPreset.h"
#include "models/VisualSceneEdits.h"
#include "settings/RecordingPresetStore.h"

#include <toml++/toml.hpp>

namespace exosnap {
namespace {

WebcamSettings ProjectedWebcam(const RecordingPresetConfig& config) {
    const auto& scene = config.visual_scene;
    auto projected = ProjectSceneWebcam(scene, scene.sources.front().id, scene.items.front().id);
    EXPECT_TRUE(projected.succeeded());
    return projected.succeeded() ? std::move(*projected.value()) : WebcamSettings{};
}

GamepadOverlaySettings ProjectedGamepad(const RecordingPresetConfig& config) {
    const auto& scene = config.visual_scene;
    auto projected = ProjectSceneGamepad(scene, scene.sources[1].id, scene.items[1].id);
    EXPECT_TRUE(projected.succeeded());
    return projected.succeeded() ? std::move(*projected.value()) : GamepadOverlaySettings{};
}

// ===========================================================================
// Helpers
// ===========================================================================

// Returns a unique temp file path under QStandardPaths::TempLocation.
// Each call returns a different filename so tests never share state.
QString UniqueTempPath() {
    // Unique temp dir per test process (gtest_discover_tests = one process per
    // test); a shared fixed name races under ctest -j.
    static QTemporaryDir s_dir;
    static int s_counter = 0;
    return s_dir.filePath(QStringLiteral("exosnap_test_presets_%1.toml").arg(++s_counter));
}

// Write a TOML string to a file (UTF-8, no BOM).
bool WriteTomlString(const QString& path, const QString& toml_content) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    QTextStream ts(&f);
    ts.setEncoding(QStringConverter::Utf8);
    ts << toml_content;
    return true;
}

// Cleanup helper — deletes the temp file if it exists.
void CleanupFile(const QString& path) {
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        QFile::remove(path);
    }
}

// Build a Region preset.
RecordingPreset MakeRegionPreset() {
    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Region Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.capture.kind = PresetCaptureKind::Region;
    p.config.capture.has_region = true;
    p.config.capture.region_x_norm = 0.1f;
    p.config.capture.region_y_norm = 0.2f;
    p.config.capture.region_w_norm = 0.5f;
    p.config.capture.region_h_norm = 0.4f;
    p.config.capture.region_display_id.device_path = "monitor-0";
    p.config.output.resolution.mode = OutputResolutionMode::FHD1080;
    return p;
}

// Build a Window preset with PID.
RecordingPreset MakeWindowWithPidPreset() {
    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Window Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.capture.kind = PresetCaptureKind::Window;
    p.config.capture.window_key = "chrome.exe";
    p.config.audio.target_kind = capability::CaptureTargetKind::Window;
    p.config.audio.selected_window_pid = 12345u;
    return p;
}

// Build a Webcam preset with mirror + chroma.
RecordingPreset MakeWebcamPreset() {
    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Webcam Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.visual_scene.sources[0].enabled = true;
    p.config.visual_scene.sources[0].settings.insert_or_assign("device_id", "\\\\?\\usb#vid_046d");
    p.config.visual_scene.sources[0].settings.insert_or_assign("width", 1920);
    p.config.visual_scene.sources[0].settings.insert_or_assign("height", 1080);
    p.config.visual_scene.sources[0].settings.insert_or_assign("fps", 60);
    p.config.visual_scene.items[0].properties.placement.x = 0.1f;
    p.config.visual_scene.items[0].properties.placement.y = 0.2f;
    p.config.visual_scene.items[0].properties.placement.w = 0.3f;
    p.config.visual_scene.items[0].properties.placement.h = 0.3f;
    p.config.visual_scene.items[0].properties.user_placed = true;
    p.config.visual_scene.items[0].properties.aspect_ratio_locked = false;
    p.config.visual_scene.items[0].properties.placement.mirror = true;
    p.config.visual_scene.items[0].chroma_key.enabled = true;
    p.config.visual_scene.items[0].chroma_key.color_mode = WebcamChromaKeyColorMode::Custom;
    p.config.visual_scene.items[0].chroma_key.custom_r = 10;
    p.config.visual_scene.items[0].chroma_key.custom_g = 200;
    p.config.visual_scene.items[0].chroma_key.custom_b = 30;
    p.config.visual_scene.items[0].chroma_key.tolerance = 0.40f;
    p.config.visual_scene.items[0].chroma_key.softness = 0.10f;
    p.config.visual_scene.items[0].chroma_key.spill_reduction = 0.25f;
    p.config.visual_scene.items[0].properties.opacity = 0.35f;
    p.config.visual_scene.sources[0].settings.insert_or_assign(
        "controls", toml::table{{"brightness", toml::table{{"auto", false}, {"value", -12}}},
                                {"white_balance", toml::table{{"auto", true}, {"value", 4600}}}});
    return p;
}

// Compare two presets by id+name+NormalizedConfigEquals.
bool PresetsEqual(const RecordingPreset& a, const RecordingPreset& b) {
    return a.id == b.id && a.name == b.name && NormalizedConfigEquals(a.config, b.config);
}

// ===========================================================================
// Round-trip: 3 diverse presets
// ===========================================================================

TEST(RecordingPresetStore, RoundTrip_3Presets_AllFieldsPreserved) {
    const QString path = UniqueTempPath();

    RecordingPreset r1 = MakeRegionPreset();
    RecordingPreset r2 = MakeWindowWithPidPreset();
    RecordingPreset r3 = MakeWebcamPreset();

    const std::string sel_id = r2.id;

    {
        RecordingPresetStore store(path);
        store.Save({r1, r2, r3}, sel_id, MakeDefaultPreset().config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 3u);
        EXPECT_EQ(state.selected_id, sel_id);

        // Match by id (order is preserved by Save/Load).
        const auto find = [&](const std::string& id) -> const RecordingPreset* {
            for (const auto& p : state.user_presets)
                if (p.id == id)
                    return &p;
            return nullptr;
        };

        const RecordingPreset* loaded_r1 = find(r1.id);
        const RecordingPreset* loaded_r2 = find(r2.id);
        const RecordingPreset* loaded_r3 = find(r3.id);
        ASSERT_NE(loaded_r1, nullptr);
        ASSERT_NE(loaded_r2, nullptr);
        ASSERT_NE(loaded_r3, nullptr);

        EXPECT_TRUE(PresetsEqual(r1, *loaded_r1));
        EXPECT_TRUE(PresetsEqual(r2, *loaded_r2));
        EXPECT_TRUE(PresetsEqual(r3, *loaded_r3));

        // Webcam PiP opacity — persisted explicitly since NormalizedConfigEquals
        // is not the target of this proof; check the round-tripped value directly.
        EXPECT_FLOAT_EQ(loaded_r3->config.visual_scene.items[0].properties.opacity, 0.35f);
        // Negative values and the automatic flag survive, and only the set
        // controls come back.
        EXPECT_EQ(ProjectedWebcam(loaded_r3->config).controls, ProjectedWebcam(r3.config).controls);
        EXPECT_TRUE(ProjectedWebcam(loaded_r1->config).controls.empty());
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, GamepadOverlayRoundTripsInLiveConfig) {
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    RecordingPresetStore store(temporary.filePath(QStringLiteral("presets.toml")));
    auto config = MakeDefaultPreset().config;
    config.visual_scene.sources[1].enabled = true;
    config.visual_scene.sources[1].settings.insert_or_assign("device", std::string(64, 'a'));
    config.visual_scene.items[1].properties.opacity = 0.42F;
    config.visual_scene.items[1].properties.placement.x = 0.1F;
    config.visual_scene.items[1].properties.placement.y = 0.2F;
    config.visual_scene.items[1].properties.placement.w = 0.4F;
    config.visual_scene.items[1].properties.placement.h = 0.5F;
    for (int layout = -1; layout < static_cast<int>(kGamepadOverlayArtworkIds.size()); ++layout) {
        config.visual_scene.sources[1].settings.insert_or_assign(
            "layout", layout < 0 ? std::string_view("auto") : kGamepadOverlayArtworkIds[layout]);
        ASSERT_TRUE(store.Save({}, MakeDefaultPreset().id, config));
        const auto restored = store.Load();
        ASSERT_TRUE(restored.live);
        EXPECT_EQ(ProjectedGamepad(*restored.live), ProjectedGamepad(config));
        EXPECT_FALSE(ConfigDirtyDifference(config, *restored.live).size());
    }
}

TEST(RecordingPresetStore, RetiredGamepadSlotFallsBackWithoutShiftingLaterProfiles) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = 26\n"
                                                     "audio_contract = \"exosnap.audio.v1.3-final.1\"\n"
                                                     "[live.gamepad]\nlayout = 12\n"
                                                     "[[presets]]\nid = \"preset.deck\"\nname = \"Deck\"\n"
                                                     "[presets.gamepad]\nlayout = 13\n")));
    RecordingPresetStore store(path);
    const auto restored = store.Load();
    ASSERT_TRUE(restored.live);
    ASSERT_EQ(restored.user_presets.size(), 1u);
    EXPECT_EQ(ProjectedGamepad(*restored.live).layout, 2);
    EXPECT_EQ(ProjectedGamepad(restored.user_presets.front().config).layout, 12);
}

TEST(RecordingPresetStore, GamepadOverlayLayoutOrder) {
    const std::array<std::string_view, 19> ids{"dualsense",
                                               "xbox_series",
                                               "generic",
                                               "dualshock4",
                                               "xbox_one",
                                               "switch_pro",
                                               "joycon_grip",
                                               "joycon_pair",
                                               "joycon_left",
                                               "joycon_right",
                                               "joycon_left_horizontal",
                                               "joycon_right_horizontal",
                                               "steam_deck_full",
                                               "steam_deck_compact",
                                               "steam_controller_2026",
                                               "xbox_360",
                                               "gamecube",
                                               "dualsense_edge",
                                               "xbox_elite"};
    EXPECT_EQ(kGamepadOverlayArtworkIds, ids);
}

TEST(RecordingPresetStore, GamepadOverlayLegacyEffectsAreDisabledInLiveAndUserProfiles) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(
        WriteTomlString(path, QStringLiteral("schema_version = 26\n"
                                             "audio_contract = \"exosnap.audio.v1.3-final.1\"\n"
                                             "selected_id = \"preset.legacy\"\n"
                                             "[live.gamepad]\nlayout = 15\nglass = true\nglow = true\n"
                                             "[[presets]]\nid = \"preset.legacy\"\nname = \"Legacy controller style\"\n"
                                             "[presets.gamepad]\nlayout = 15\nglass = true\nglow = true\n")));
    RecordingPresetStore store(path);
    const auto restored = store.Load();
    ASSERT_TRUE(restored.live);
    ASSERT_EQ(restored.user_presets.size(), 1u);
    for (const auto* config : {&*restored.live, &restored.user_presets.front().config}) {
        const auto settings = ProjectedGamepad(*config);
        EXPECT_EQ(settings.layout, 14);
        EXPECT_FALSE(settings.glass);
        EXPECT_FALSE(settings.glow);
    }
    ASSERT_TRUE(store.Save(restored.user_presets, restored.selected_id, *restored.live));
    const auto saved = toml::parse_file(path.toStdString());
    EXPECT_FALSE(saved["live"]["gamepad"]["glass"]);
    EXPECT_FALSE(saved["live"]["gamepad"]["glow"]);
    const auto& named = *(*saved["presets"].as_array())[0].as_table();
    EXPECT_FALSE(named["gamepad"]["glass"]);
    EXPECT_FALSE(named["gamepad"]["glow"]);
    CleanupFile(path);
}

TEST(RecordingPresetStore, GamepadOverlaySanitizesInvalidPlacementAndDevice) {
    GamepadOverlaySettings settings;
    settings.device = "invalid";
    settings.layout = 900;
    settings.x = 3;
    settings.y = -1;
    settings.width = 0;
    settings.height = 2;
    settings.opacity = std::numeric_limits<float>::quiet_NaN();
    settings.glass = true;
    settings.glow = true;
    const auto safe = SanitizeGamepadOverlaySettings(settings);
    EXPECT_TRUE(safe.device.empty());
    EXPECT_EQ(safe.layout, 2);
    EXPECT_GE(safe.x, 0);
    EXPECT_LE(safe.x + safe.width, 1);
    EXPECT_GE(safe.y, 0);
    EXPECT_LE(safe.y + safe.height, 1);
    EXPECT_TRUE(std::isfinite(safe.opacity));
    EXPECT_FALSE(safe.glass);
    EXPECT_FALSE(safe.glow);
}

// ===========================================================================
// Stable display identity sub-table round-trips (schema 25)
// ===========================================================================

TEST(RecordingPresetStore, StableDisplayId_SubTable_RoundTrips) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Stable id";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.capture.kind = PresetCaptureKind::Display;
    p.config.capture.display_id.device_path = "\\\\?\\DISPLAY#GSM5B09#5&abcd&UID4352#{guid}";
    p.config.capture.display_id.edid_vendor = "GSM";
    p.config.capture.display_id.edid_product = 23305;
    p.config.capture.display_id.serial = "PANEL-SERIAL-1";
    p.config.capture.display_id.friendly_name = "LG HDR 4K";
    p.config.capture.display_id.gdi_name = "\\\\.\\DISPLAY6";
    p.config.capture.display_id.seq_hint = 2;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, MakeDefaultPreset().config);
    }
    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        const auto& id = state.user_presets[0].config.capture.display_id;
        EXPECT_EQ(id.device_path, p.config.capture.display_id.device_path);
        EXPECT_EQ(id.edid_vendor, "GSM");
        EXPECT_EQ(id.edid_product, 23305u);
        EXPECT_EQ(id.serial, "PANEL-SERIAL-1");
        EXPECT_EQ(id.friendly_name, "LG HDR 4K");
        EXPECT_EQ(id.gdi_name, "\\\\.\\DISPLAY6");
        EXPECT_EQ(id.seq_hint, 2);
    }

    CleanupFile(path);
}

// ===========================================================================
// Video bit depth persists (0.7.0 — S7, schema 17)
// ===========================================================================

TEST(RecordingPresetStore, VideoBitDepthPersists_HevcTenBit) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "HEVC 10-bit";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    // 10-bit is only valid for HEVC/AV1 — use MKV + HEVC so sanitize keeps it.
    p.config.output.container = capability::Container::Matroska;
    p.config.output.video_codec = capability::VideoCodec::Hevc;
    p.config.output.audio_codec = capability::AudioCodec::Opus;
    p.config.output.bit_depth = capability::BitDepth::Bit10;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.bit_depth, capability::BitDepth::Bit10);
        EXPECT_EQ(state.user_presets[0].config.output.video_codec, capability::VideoCodec::Hevc);
    }

    CleanupFile(path);
}

// Default preset (and any non-HEVC/AV1 codec) round-trips as 8-bit.
TEST(RecordingPresetStore, VideoBitDepthPersists_DefaultEightBit) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Default depth";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset(); // AV1, Bit8 by default

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.bit_depth, capability::BitDepth::Bit8);
    }

    CleanupFile(path);
}

// ===========================================================================
// Color range persists independently of the current default.
// ===========================================================================

// Default preset round-trips as Limited range (the current default).
TEST(RecordingPresetStore, ColorRangePersists_DefaultLimited) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Default range";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset(); // Limited by default

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Limited);
    }

    CleanupFile(path);
}

// An explicit Full selection (the opt-in) survives the TOML round-trip too.
TEST(RecordingPresetStore, ColorRangePersists_Full) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Full range";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.color_range = capability::ColorRange::Full;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Full);
    }

    CleanupFile(path);
}

// ===========================================================================
// NVENC encoder preset (P1..P7) persists (NVENC-PRESET-R1). Additive field —
// schema stays 20; a preset file missing the key loads the struct default (P4).
// ===========================================================================

TEST(RecordingPresetStore, NvencPresetPersists_DefaultP4) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Default preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset(); // P4 by default

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.nvenc_preset, exosnap::engine::NvencPreset::P4);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, NvencPresetPersists_P7) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "P7 preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.nvenc_preset = exosnap::engine::NvencPreset::P7;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.nvenc_preset, exosnap::engine::NvencPreset::P7);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, AdvancedNvencWishesPersistForLiveAndNamedPresets) {
    const QString path = UniqueTempPath();
    RecordingPreset preset = MakeDefaultPreset();
    preset.id = GeneratePresetId();
    preset.name = "Advanced NVENC";
    auto& tuning = preset.config.output.nvenc_tuning;
    tuning.bframes = 3;
    tuning.b_ref_mode = exosnap::engine::NvencBRefMode::Middle;
    tuning.lookahead = true;
    tuning.lookahead_depth = 28;
    tuning.spatial_aq = true;
    tuning.temporal_aq = true;
    tuning.multipass = exosnap::engine::NvencMultipass::FullResolution;
    RecordingPresetStore store(path);
    store.Save({preset}, preset.id, preset.config);
    const auto loaded = store.Load();
    ASSERT_EQ(loaded.user_presets.size(), 1u);
    EXPECT_EQ(loaded.user_presets[0].config.output.nvenc_tuning, tuning);
    ASSERT_TRUE(loaded.live.has_value());
    EXPECT_EQ(loaded.live->output.nvenc_tuning, tuning);
    EXPECT_FALSE(loaded.repaired);
    CleanupFile(path);
}

TEST(RecordingPresetStore, MalformedAdvancedNvencFieldsFallBackToConservativeValues) {
    const QString path = UniqueTempPath();
    auto preset = MakeDefaultPreset();
    preset.id = GeneratePresetId();
    RecordingPresetStore store(path);
    store.Save({preset}, preset.id, preset.config);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QString toml = QString::fromUtf8(file.readAll());
    file.close();
    toml.replace(QStringLiteral("bframes = 0"), QStringLiteral("bframes = -1"));
    toml.replace(QStringLiteral("b_ref_mode = \"off\""), QStringLiteral("b_ref_mode = \"invalid\""));
    toml.replace(QStringLiteral("lookahead_depth = 16"), QStringLiteral("lookahead_depth = 999"));
    toml.replace(QStringLiteral("multipass = \"single\""), QStringLiteral("multipass = \"invalid\""));
    ASSERT_NO_THROW(static_cast<void>(toml::parse(toml.toStdString())));
    ASSERT_TRUE(WriteTomlString(path, toml));
    const auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    EXPECT_EQ(loaded.live->output.nvenc_tuning, exosnap::engine::NvencTuning{});
    CleanupFile(path);
}

// ===========================================================================
// HDR handling mode persists (preset schema 20->21).
// ===========================================================================

TEST(RecordingPresetStore, HdrModePersists_DefaultTonemapSdr) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Default preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset(); // TonemapSdr by default

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.hdr_mode, exosnap::engine::HdrMode::TonemapSdr);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, HdrModePersists_Hdr10) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "HDR10 preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.hdr_mode = exosnap::engine::HdrMode::Hdr10;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.hdr_mode, exosnap::engine::HdrMode::Hdr10);
    }

    CleanupFile(path);
}

// ===========================================================================
// Schema v19 -> v20 colour-range migration (fix/color-range-signaling)
//
// Under schema <=19 "full" was the MATERIALIZED old code default, not an
// informed user choice (the colour-range combo had a hydration bug and always
// displayed "Full (PC)" regardless of the stored value), so Load() rewrites
// schema-19-and-older color_range=="full" to "limited" as a field-wise repair
// instead of resetting the store. A schema-20-and-newer file with explicit
// "full" is a deliberate post-flip opt-in and is respected.
// ===========================================================================

namespace {

// Minimal single-preset TOML with parametrized schema version and colour range.
QString MakeSinglePresetToml(int schema_version, const QString& color_range) {
    return QStringLiteral("schema_version = %1\n"
                          "selected_id = \"preset.migrate0011\"\n"
                          "\n"
                          "[[presets]]\n"
                          "id   = \"preset.migrate0011\"\n"
                          "name = \"User Preset\"\n"
                          "countdown_seconds = 0\n"
                          "[presets.capture]\n"
                          "kind = \"display\"\n"
                          "display_key = \"\"\n"
                          "window_key  = \"\"\n"
                          "has_region  = false\n"
                          "region_x = 0\n"
                          "region_y = 0\n"
                          "region_w = 0\n"
                          "region_h = 0\n"
                          "region_display_key = \"\"\n"
                          "[presets.output]\n"
                          "folder = \"\"\n"
                          "naming_pattern = \"\"\n"
                          "container = \"mkv\"\n"
                          "video_codec = \"av1\"\n"
                          "color_range = \"%2\"\n"
                          "audio_codec = \"opus\"\n"
                          "resolution_mode = \"native\"\n"
                          "custom_width = 0\n"
                          "custom_height = 0\n"
                          "fit_mode = \"contain\"\n"
                          "split_mode = \"off\"\n"
                          "split_custom_minutes = 30\n"
                          "[presets.video]\n"
                          "quality = \"balanced\"\n"
                          "rate_control = \"cq\"\n"
                          "bitrate_kbps = 20000\n"
                          "cfr = true\n"
                          "capture_cursor = true\n"
                          "frame_rate_num = 60\n"
                          "frame_rate_den = 1\n"
                          "[presets.audio]\n"
                          "target_kind = \"display\"\n"
                          "mic_channel_mode = \"auto\"\n"
                          "selected_mic_device_id = \"\"\n"
                          "mic_gain_linear = 1.0\n"
                          "has_window_pid = false\n"
                          "window_pid = 0\n"
                          "audio_bitrate_kbps = 160\n"
                          "opus_frame_duration = \"20ms\"\n"
                          "opus_complexity = 10\n"
                          "sources = []\n"
                          "[presets.webcam]\n"
                          "enabled = false\n"
                          "device_id = \"\"\n"
                          "width = 1280\n"
                          "height = 720\n"
                          "fps = 30\n"
                          "overlay_x = 0.0\n"
                          "overlay_y = 0.0\n"
                          "overlay_w = 0.25\n"
                          "overlay_h = 0.25\n"
                          "overlay_user_placed = false\n"
                          "aspect_ratio_locked = true\n"
                          "mirror = false\n"
                          "[presets.webcam.chroma_key]\n"
                          "enabled = false\n"
                          "color_mode = \"green\"\n"
                          "custom_r = 0\n"
                          "custom_g = 255\n"
                          "custom_b = 0\n"
                          "tolerance = 0.4\n"
                          "softness = 0.15\n"
                          "spill = 0.3\n")
        .arg(schema_version)
        .arg(color_range);
}

} // namespace

// NVENC-PRESET-R1 additive-load proof: MakeSinglePresetToml() writes a schema-current
// preset file that never had an "nvenc_preset" key (it predates this feature, same
// as it never had a "bit_depth" key). Loading it must NOT reset the store and must
// leave the field at its struct default (P4) — proving the additive-TOML contract
// ("missing key -> P4, no schema bump") holds against the real Load() code path.
TEST(RecordingPresetStore, NvencPresetMissingKey_DefaultsToP4) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.nvenc_preset, exosnap::engine::NvencPreset::P4);

    CleanupFile(path);
}

// A present-but-invalid value ("p9" — not a real NVENC preset) falls back to the
// struct default (P4) without resetting the store, same as every other unknown
// enum string in the loader.
TEST(RecordingPresetStore, NvencPresetInvalidValue_DefaultsToP4_NoReset) {
    const QString path = UniqueTempPath();
    QString toml = MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"));
    toml.replace(QStringLiteral("color_range = \"limited\"\n"),
                 QStringLiteral("color_range = \"limited\"\nnvenc_preset = \"p9\"\n"));
    ASSERT_TRUE(toml.contains(QStringLiteral("nvenc_preset = \"p9\"")));
    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.nvenc_preset, exosnap::engine::NvencPreset::P4);

    CleanupFile(path);
}

// A valid legacy NVENC preset value still loads unchanged; the key's meaning is
// unchanged and remains vendor-specific.
TEST(RecordingPresetStore, LegacyNvencPresetValueStillLoads) {
    const QString path = UniqueTempPath();
    QString toml = MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"));
    toml.replace(QStringLiteral("color_range = \"limited\"\n"),
                 QStringLiteral("color_range = \"limited\"\nnvenc_preset = \"p1\"\n"));
    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.nvenc_preset, exosnap::engine::NvencPreset::P1);

    CleanupFile(path);
}

// ===========================================================================
// Encoder-device preference. Additive [video] keys; the persisted identity is
// the PCI fingerprint and display name, never the boot-scoped adapter LUID.
// ===========================================================================

TEST(RecordingPresetStore, EncoderDeviceDefaultsToAuto) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Auto device preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    EXPECT_EQ(p.config.video.encoder_device.mode, exosnap::engine::EncoderDevicePreference::Mode::Auto);

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }
    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.video.encoder_device.mode,
                  exosnap::engine::EncoderDevicePreference::Mode::Auto);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, EncoderDeviceExplicitFingerprintRoundTrips) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Explicit device preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.video.encoder_device.mode = exosnap::engine::EncoderDevicePreference::Mode::Explicit;
    p.config.video.encoder_device.device = {0x10DEu, 0x2684u, 0x16A1u, "NVIDIA GeForce RTX 4090"};

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }
    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_EQ(state.user_presets.size(), 1u);
        const auto& device = state.user_presets[0].config.video.encoder_device;
        EXPECT_EQ(device.mode, exosnap::engine::EncoderDevicePreference::Mode::Explicit);
        EXPECT_EQ(device.device.vendor_id, 0x10DEu);
        EXPECT_EQ(device.device.device_id, 0x2684u);
        EXPECT_EQ(device.device.subsystem_id, 0x16A1u);
        EXPECT_EQ(device.device.name, "NVIDIA GeForce RTX 4090");
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, EncoderDeviceMissingKeysDefaultToAuto) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.video.encoder_device.mode,
              exosnap::engine::EncoderDevicePreference::Mode::Auto);

    CleanupFile(path);
}

// A schema-current file that never had an "hdr_mode" key leaves the field
// at its struct default (TonemapSdr) instead of resetting the store — same
// additive-TOML contract as NvencPresetMissingKey_DefaultsToP4 above.
TEST(RecordingPresetStore, HdrModeMissingKey_DefaultsToTonemapSdr) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.hdr_mode, exosnap::engine::HdrMode::TonemapSdr);

    CleanupFile(path);
}

// A present-but-invalid value ("hdr9000" — not a real HdrMode) falls back to
// the struct default (TonemapSdr) without resetting the store.
TEST(RecordingPresetStore, HdrModeInvalidValue_DefaultsToTonemapSdr_NoReset) {
    const QString path = UniqueTempPath();
    QString toml = MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"));
    toml.replace(QStringLiteral("color_range = \"limited\"\n"),
                 QStringLiteral("color_range = \"limited\"\nhdr_mode = \"hdr9000\"\n"));
    ASSERT_TRUE(toml.contains(QStringLiteral("hdr_mode = \"hdr9000\"")));
    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.hdr_mode, exosnap::engine::HdrMode::TonemapSdr);

    CleanupFile(path);
}

// Additive-load proof (mirrors HdrModeMissingKey_DefaultsToTonemapSdr above):
// MakeSinglePresetToml() writes a [presets.webcam] table that never had an
// "opacity" key (it predates this feature). Loading it must NOT reset the
// store and must leave the field at its struct default (1.0f, fully opaque).
TEST(RecordingPresetStore, WebcamOpacityMissingKey_DefaultsTo1) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_FLOAT_EQ(state.user_presets[0].config.visual_scene.items[0].properties.opacity, 1.0f);

    CleanupFile(path);
}

// A schema-22 file — one version behind current — is kept field-wise (not
// reset) per pre-1.0 policy. Every field still parses cleanly, so this is a
// routine version re-stamp, not a repair — the flag stays false.
TEST(RecordingPresetStore, SchemaV22_OneVersionBehindCurrent_KeepsData_NotRepaired) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion - 1, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.migrate0011");

    CleanupFile(path);
}

// A schema-19 file with the materialized old default ("full") keeps the user
// preset and migrates the colour range to Limited. Every field still parses
// cleanly and nothing is dropped, so this is not a repair.
TEST(RecordingPresetStore, MigrationV19_MaterializedFullBecomesLimited) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(19, QStringLiteral("full"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.migrate0011");
    EXPECT_EQ(state.user_presets[0].name, "User Preset");
    EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Limited)
        << "materialized old-default \"full\" must be rewritten to Limited";

    CleanupFile(path);
}

// A schema-19 file with "limited" stays Limited (nothing to migrate, nothing
// dropped — not a repair).
TEST(RecordingPresetStore, MigrationV19_LimitedStaysLimited) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(19, QStringLiteral("limited"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Limited);

    CleanupFile(path);
}

// A schema-current file with explicit "full" is a deliberate post-flip
// opt-in and must be respected — the migration only applies at or below
// kPresetSchemaColorRangeMigratedThrough.
TEST(RecordingPresetStore, MigrationV20_ExplicitFullRespected) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("full"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Full)
        << "explicit Full under the current schema is a deliberate opt-in and must survive";

    CleanupFile(path);
}

// Idempotence: migrated state saved back (as the current schema) and
// reloaded stays Limited — the migration is one-shot and a second load
// changes nothing.
TEST(RecordingPresetStore, MigrationV19_IdempotentAfterSaveReload) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(19, QStringLiteral("full"))));

    RecordingPresetStore store(path);
    const PersistedPresetState migrated = store.Load();
    ASSERT_EQ(migrated.user_presets.size(), 1u);
    ASSERT_EQ(migrated.user_presets[0].config.output.color_range, capability::ColorRange::Limited);

    // Persist the migrated state (writes the current schema version).
    store.Save(migrated.user_presets, migrated.selected_id, MakeDefaultPreset().config);

    const PersistedPresetState reloaded = store.Load();
    EXPECT_FALSE(reloaded.repaired);
    ASSERT_EQ(reloaded.user_presets.size(), 1u);
    EXPECT_EQ(reloaded.user_presets[0].id, "preset.migrate0011");
    EXPECT_EQ(reloaded.user_presets[0].config.output.color_range, capability::ColorRange::Limited);

    CleanupFile(path);
}

// Schema versions well below the current one still get the same field-wise
// treatment (kept, not reset, not flagged as repaired); a schema this old
// also falls at-or-below the color-range migration ceiling, so "full" is
// rewritten to Limited too.
TEST(RecordingPresetStore, Migration_Schema18_FieldwiseKept_AndColorRangeRewritten) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, MakeSinglePresetToml(18, QStringLiteral("full"))));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.migrate0011");
    EXPECT_EQ(state.user_presets[0].config.output.color_range, capability::ColorRange::Limited);

    CleanupFile(path);
}

// ===========================================================================
// Frame rate persists
// ===========================================================================

TEST(RecordingPresetStore, FrameRatePersists_50fps) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "50fps Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.video.frame_rate_num = 50;
    p.config.video.frame_rate_den = 1;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.video.frame_rate_num, 50u);
        EXPECT_EQ(state.user_presets[0].config.video.frame_rate_den, 1u);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, FrameRate120_PersistsThroughStore) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "120fps Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.video.frame_rate_num = 120;
    p.config.video.frame_rate_den = 1;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.video.frame_rate_num, 120u);
        EXPECT_EQ(state.user_presets[0].config.video.frame_rate_den, 1u);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, OutputResolutionPersists_1440p) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "1440p Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.resolution.mode = OutputResolutionMode::QHD1440;
    p.config.video.frame_rate_num = 30;
    p.config.video.frame_rate_den = 1;
    p.config.video.cfr = false;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.resolution.mode, OutputResolutionMode::QHD1440);
        EXPECT_EQ(state.user_presets[0].config.video.frame_rate_num, 30u);
        EXPECT_FALSE(state.user_presets[0].config.video.cfr);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, OutputResolutionPersists_Custom) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Custom Resolution Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.resolution.mode = OutputResolutionMode::Custom;
    p.config.output.resolution.custom_width = 2560;
    p.config.output.resolution.custom_height = 1440;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.resolution.mode, OutputResolutionMode::Custom);
        EXPECT_EQ(state.user_presets[0].config.output.resolution.custom_width, 2560u);
        EXPECT_EQ(state.user_presets[0].config.output.resolution.custom_height, 1440u);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, SplitSettingsPersist_Custom) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Split Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.split.mode = SplitRecordingMode::Custom;
    p.config.output.split.custom_minutes = 45;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.split.mode, SplitRecordingMode::Custom);
        EXPECT_EQ(state.user_presets[0].config.output.split.custom_minutes, 45u);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, SplitSettingsPersist_PresetDuration) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Split 30 Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.split.mode = SplitRecordingMode::Every30Min;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.split.mode, SplitRecordingMode::Every30Min);
    }

    CleanupFile(path);
}

// SPLIT-BY-SIZE-R1: size threshold survives save→load roundtrip.
TEST(RecordingPresetStore, SplitSizeSettingsPersist_Custom) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Size Split Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.split.size_mode = SplitSizeMode::Custom;
    p.config.output.split.custom_size_mb = 512;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.split.size_mode, SplitSizeMode::Custom);
        EXPECT_EQ(state.user_presets[0].config.output.split.custom_size_mb, 512u);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, SplitSizeSettingsPersist_Off) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Size Split Off Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.output.split.size_mode = SplitSizeMode::Off;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.output.split.size_mode, SplitSizeMode::Off);
    }

    CleanupFile(path);
}

// ===========================================================================
// Absent file → empty defaults, not a repair (first run)
// ===========================================================================

TEST(RecordingPresetStore, AbsentFile_ReturnsEmptyDefaults_NotRepaired) {
    // A path that does not exist.
    const QString path = UniqueTempPath(); // created unique, but never written.

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    EXPECT_TRUE(state.user_presets.empty());
    EXPECT_EQ(state.selected_id, std::string(kDefaultPresetId));
    EXPECT_FALSE(state.live.has_value());
}

// ===========================================================================
// Malformed item skipped — one valid + one with empty id
// ===========================================================================

TEST(RecordingPresetStore, MalformedItem_EmptyId_Skipped_ValidKept) {
    const QString path = UniqueTempPath();

    // Hand-write a TOML fixture: one valid preset + one with empty id.
    const QString toml = QStringLiteral("schema_version = %1\n"
                                        "selected_id = \"preset.aabbccddeeff0011\"\n"
                                        "\n"
                                        "[[presets]]\n"
                                        "id   = \"preset.aabbccddeeff0011\"\n"
                                        "name = \"Good Item\"\n"
                                        "countdown_seconds = 0\n"
                                        "[presets.capture]\n"
                                        "kind = \"display\"\n"
                                        "display_key = \"\"\n"
                                        "window_key  = \"\"\n"
                                        "has_region  = false\n"
                                        "region_x = 0\n"
                                        "region_y = 0\n"
                                        "region_w = 0\n"
                                        "region_h = 0\n"
                                        "region_display_key = \"\"\n"
                                        "[presets.output]\n"
                                        "folder = \"\"\n"
                                        "naming_pattern = \"\"\n"
                                        "container = \"mkv\"\n"
                                        "video_codec = \"av1\"\n"
                                        "audio_codec = \"opus\"\n"
                                        "resolution_mode = \"native\"\n"
                                        "custom_width = 0\n"
                                        "custom_height = 0\n"
                                        "fit_mode = \"contain\"\n"
                                        "split_mode = \"off\"\n"
                                        "split_custom_minutes = 30\n"
                                        "[presets.video]\n"
                                        "quality = \"balanced\"\n"
                                        "rate_control = \"cq\"\n"
                                        "bitrate_kbps = 20000\n"
                                        "cfr = true\n"
                                        "capture_cursor = true\n"
                                        "frame_rate_num = 60\n"
                                        "frame_rate_den = 1\n"
                                        "[presets.audio]\n"
                                        "target_kind = \"display\"\n"
                                        "mic_channel_mode = \"auto\"\n"
                                        "selected_mic_device_id = \"\"\n"
                                        "mic_gain_linear = 1.0\n"
                                        "has_window_pid = false\n"
                                        "window_pid = 0\n"
                                        "audio_bitrate_kbps = 160\n"
                                        "opus_frame_duration = \"20ms\"\n"
                                        "opus_complexity = 10\n"
                                        "sources = []\n"
                                        "[presets.webcam]\n"
                                        "enabled = false\n"
                                        "device_id = \"\"\n"
                                        "width = 1280\n"
                                        "height = 720\n"
                                        "fps = 30\n"
                                        "overlay_x = 0.0\n"
                                        "overlay_y = 0.0\n"
                                        "overlay_w = 0.25\n"
                                        "overlay_h = 0.25\n"
                                        "overlay_user_placed = false\n"
                                        "aspect_ratio_locked = true\n"
                                        "mirror = false\n"
                                        "[presets.webcam.chroma_key]\n"
                                        "enabled = false\n"
                                        "color_mode = \"green\"\n"
                                        "custom_r = 0\n"
                                        "custom_g = 255\n"
                                        "custom_b = 0\n"
                                        "tolerance = 0.4\n"
                                        "softness = 0.15\n"
                                        "spill = 0.3\n"
                                        "\n"
                                        "[[presets]]\n"
                                        "id   = \"\"\n"
                                        "name = \"Bad Item\"\n"
                                        "countdown_seconds = 0\n"
                                        "[presets.capture]\n"
                                        "kind = \"display\"\n"
                                        "display_key = \"\"\n"
                                        "window_key  = \"\"\n"
                                        "has_region  = false\n"
                                        "region_x = 0\n"
                                        "region_y = 0\n"
                                        "region_w = 0\n"
                                        "region_h = 0\n"
                                        "region_display_key = \"\"\n"
                                        "[presets.output]\n"
                                        "folder = \"\"\n"
                                        "naming_pattern = \"\"\n"
                                        "container = \"mkv\"\n"
                                        "video_codec = \"av1\"\n"
                                        "audio_codec = \"opus\"\n"
                                        "resolution_mode = \"native\"\n"
                                        "custom_width = 0\n"
                                        "custom_height = 0\n"
                                        "fit_mode = \"contain\"\n"
                                        "split_mode = \"off\"\n"
                                        "split_custom_minutes = 30\n"
                                        "[presets.video]\n"
                                        "quality = \"balanced\"\n"
                                        "rate_control = \"cq\"\n"
                                        "bitrate_kbps = 20000\n"
                                        "cfr = true\n"
                                        "capture_cursor = true\n"
                                        "frame_rate_num = 60\n"
                                        "frame_rate_den = 1\n"
                                        "[presets.audio]\n"
                                        "target_kind = \"display\"\n"
                                        "mic_channel_mode = \"auto\"\n"
                                        "selected_mic_device_id = \"\"\n"
                                        "mic_gain_linear = 1.0\n"
                                        "has_window_pid = false\n"
                                        "window_pid = 0\n"
                                        "audio_bitrate_kbps = 160\n"
                                        "opus_frame_duration = \"20ms\"\n"
                                        "opus_complexity = 10\n"
                                        "sources = []\n"
                                        "[presets.webcam]\n"
                                        "enabled = false\n"
                                        "device_id = \"\"\n"
                                        "width = 1280\n"
                                        "height = 720\n"
                                        "fps = 30\n"
                                        "overlay_x = 0.0\n"
                                        "overlay_y = 0.0\n"
                                        "overlay_w = 0.25\n"
                                        "overlay_h = 0.25\n"
                                        "overlay_user_placed = false\n"
                                        "aspect_ratio_locked = true\n"
                                        "mirror = false\n"
                                        "[presets.webcam.chroma_key]\n"
                                        "enabled = false\n"
                                        "color_mode = \"green\"\n"
                                        "custom_r = 0\n"
                                        "custom_g = 255\n"
                                        "custom_b = 0\n"
                                        "tolerance = 0.4\n"
                                        "softness = 0.15\n"
                                        "spill = 0.3\n")
                             .arg(kPresetSchemaVersion);

    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_TRUE(state.repaired); // the empty-id item was dropped
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.aabbccddeeff0011");
    EXPECT_EQ(state.user_presets[0].name, "Good Item");

    CleanupFile(path);
}

// ===========================================================================
// Duplicate ids repaired — two items with same id → exactly one survives
// ===========================================================================

TEST(RecordingPresetStore, DuplicateIds_Repaired_OneKeepedFirst) {
    const QString path = UniqueTempPath();

    // Hand-write a TOML fixture with two presets sharing the same id.
    // The minimal required sub-tables are provided; missing optional fields fall
    // back to defaults inside PresetFromToml.
    const QString preset_block = QStringLiteral("[[presets]]\n"
                                                "id   = \"preset.aabbccddeeff0011\"\n"
                                                "name = \"%1\"\n"
                                                "countdown_seconds = 0\n"
                                                "[presets.capture]\n"
                                                "kind = \"display\"\n"
                                                "display_key = \"\"\n"
                                                "window_key  = \"\"\n"
                                                "has_region  = false\n"
                                                "region_x = 0\n"
                                                "region_y = 0\n"
                                                "region_w = 0\n"
                                                "region_h = 0\n"
                                                "region_display_key = \"\"\n"
                                                "[presets.output]\n"
                                                "folder = \"\"\n"
                                                "naming_pattern = \"\"\n"
                                                "container = \"mkv\"\n"
                                                "video_codec = \"av1\"\n"
                                                "audio_codec = \"opus\"\n"
                                                "resolution_mode = \"native\"\n"
                                                "custom_width = 0\n"
                                                "custom_height = 0\n"
                                                "fit_mode = \"contain\"\n"
                                                "split_mode = \"off\"\n"
                                                "split_custom_minutes = 30\n"
                                                "[presets.video]\n"
                                                "quality = \"balanced\"\n"
                                                "rate_control = \"cq\"\n"
                                                "bitrate_kbps = 20000\n"
                                                "cfr = true\n"
                                                "capture_cursor = true\n"
                                                "frame_rate_num = 60\n"
                                                "frame_rate_den = 1\n"
                                                "[presets.audio]\n"
                                                "target_kind = \"display\"\n"
                                                "mic_channel_mode = \"auto\"\n"
                                                "selected_mic_device_id = \"\"\n"
                                                "mic_gain_linear = 1.0\n"
                                                "has_window_pid = false\n"
                                                "window_pid = 0\n"
                                                "audio_bitrate_kbps = 160\n"
                                                "opus_frame_duration = \"20ms\"\n"
                                                "opus_complexity = 10\n"
                                                "sources = []\n"
                                                "[presets.webcam]\n"
                                                "enabled = false\n"
                                                "device_id = \"\"\n"
                                                "width = 1280\n"
                                                "height = 720\n"
                                                "fps = 30\n"
                                                "overlay_x = 0.0\n"
                                                "overlay_y = 0.0\n"
                                                "overlay_w = 0.25\n"
                                                "overlay_h = 0.25\n"
                                                "overlay_user_placed = false\n"
                                                "aspect_ratio_locked = true\n"
                                                "mirror = false\n"
                                                "[presets.webcam.chroma_key]\n"
                                                "enabled = false\n"
                                                "color_mode = \"green\"\n"
                                                "custom_r = 0\n"
                                                "custom_g = 255\n"
                                                "custom_b = 0\n"
                                                "tolerance = 0.4\n"
                                                "softness = 0.15\n"
                                                "spill = 0.3\n"
                                                "\n");

    const QString toml = QStringLiteral("schema_version = %1\n"
                                        "selected_id = \"preset.aabbccddeeff0011\"\n"
                                        "\n")
                             .arg(kPresetSchemaVersion) +
                         preset_block.arg(QStringLiteral("First")) +
                         preset_block.arg(QStringLiteral("Second")); // Duplicate id.

    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_TRUE(state.repaired); // the duplicate later occurrence was dropped
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].name, "First");

    CleanupFile(path);
}

// ===========================================================================
// Invalid selectedId falls back to the built-in Default preset
// ===========================================================================

TEST(RecordingPresetStore, InvalidSelectedId_FallsBackToDefaultPreset) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Solo Preset";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();

    {
        RecordingPresetStore store(path);
        store.Save({p}, "preset.doesnotexist1234567", p.config); // selected invalid
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        EXPECT_EQ(state.selected_id, std::string(kDefaultPresetId)); // falls back to the built-in Default
    }

    CleanupFile(path);
}

// ===========================================================================
// Save then Save-fewer removes stale items
// ===========================================================================

TEST(RecordingPresetStore, SaveFewer_RemovesStaleItems) {
    const QString path = UniqueTempPath();

    RecordingPreset p1;
    p1.id = GeneratePresetId();
    p1.name = "P1";
    p1.config = MakeDefaultPreset().config;

    RecordingPreset p2;
    p2.id = GeneratePresetId();
    p2.name = "P2";
    p2.config = MakeDefaultPreset().config;

    RecordingPreset p3;
    p3.id = GeneratePresetId();
    p3.name = "P3";
    p3.config = MakeDefaultPreset().config;

    {
        RecordingPresetStore store(path);
        store.Save({p1, p2, p3}, p1.id, p1.config);
    }

    // Save only p1.
    {
        RecordingPresetStore store(path);
        store.Save({p1}, p1.id, p1.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].id, p1.id);
    }

    CleanupFile(path);
}

// ===========================================================================
// Empty-path store — Load returns defaults, no crash; Save no-op
//
// These two are the ONLY tests allowed to use an empty path — they exist
// purely for the no-crash contract. Every other test runs against a real
// temp file so it exercises the same parse path MainWindow's ctor hits.
// ===========================================================================

TEST(RecordingPresetStore, EmptyPath_Load_SeedsDefault_NoCrash) {
    const QString empty_path;
    RecordingPresetStore store(empty_path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    EXPECT_TRUE(state.user_presets.empty());
    EXPECT_EQ(state.selected_id, std::string(kDefaultPresetId));
    EXPECT_FALSE(state.live.has_value());
}

TEST(RecordingPresetStore, EmptyPath_Save_NoCrash) {
    const QString empty_path;
    RecordingPresetStore store(empty_path);
    // Should not crash or throw, and an intentional no-op path is a success.
    QString err;
    EXPECT_TRUE(store.Save({MakeDefaultPreset()}, std::string(kDefaultPresetId), MakeDefaultPreset().config, &err));
    EXPECT_TRUE(err.isEmpty());
}

// ===========================================================================
// Save() reports success/failure instead of swallowing write errors
// ===========================================================================

TEST(RecordingPresetStore, Save_Success_ReturnsTrueWithNoError) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    QString err;
    const RecordingPreset p = MakeDefaultPreset();
    EXPECT_TRUE(store.Save({p}, p.id, p.config, &err));
    EXPECT_TRUE(err.isEmpty());
    EXPECT_TRUE(QFileInfo::exists(path));
}

TEST(RecordingPresetStore, Save_WriteFailure_ReturnsFalseWithMessage) {
    // Force the atomic-rename commit to fail: create a directory AT the target
    // path so QSaveFile can write its temp file next to it but can never rename
    // that temp file onto an existing directory.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("presets.toml"));
    ASSERT_TRUE(QDir().mkpath(path));

    RecordingPresetStore store(path);
    QString err;
    const RecordingPreset p = MakeDefaultPreset();
    EXPECT_FALSE(store.Save({p}, p.id, p.config, &err));
    EXPECT_FALSE(err.isEmpty());
}

// ===========================================================================
// Schema version mismatch → field-wise kept, not a reset, not a repair
// ===========================================================================

TEST(RecordingPresetStore, WrongSchemaVersion_KeepsData_NotRepaired) {
    const QString path = UniqueTempPath();

    // Write a TOML file with schema_version one higher than current — must be
    // repaired field-wise (data kept), not reset.
    const QString toml = QStringLiteral("schema_version = %1\n"
                                        "selected_id = \"preset.userpreset0001\"\n"
                                        "\n"
                                        "[[presets]]\n"
                                        "id   = \"preset.userpreset0001\"\n"
                                        "name = \"Mine\"\n"
                                        "countdown_seconds = 0\n"
                                        "[presets.capture]\n"
                                        "kind = \"display\"\n"
                                        "display_key = \"\"\n"
                                        "window_key  = \"\"\n"
                                        "has_region  = false\n"
                                        "region_x = 0\n"
                                        "region_y = 0\n"
                                        "region_w = 0\n"
                                        "region_h = 0\n"
                                        "region_display_key = \"\"\n"
                                        "[presets.output]\n"
                                        "folder = \"\"\n"
                                        "naming_pattern = \"\"\n"
                                        "container = \"mkv\"\n"
                                        "video_codec = \"av1\"\n"
                                        "audio_codec = \"opus\"\n"
                                        "resolution_mode = \"native\"\n"
                                        "custom_width = 0\n"
                                        "custom_height = 0\n"
                                        "fit_mode = \"contain\"\n"
                                        "split_mode = \"off\"\n"
                                        "split_custom_minutes = 30\n"
                                        "[presets.video]\n"
                                        "quality = \"balanced\"\n"
                                        "rate_control = \"cq\"\n"
                                        "bitrate_kbps = 20000\n"
                                        "cfr = true\n"
                                        "capture_cursor = true\n"
                                        "frame_rate_num = 60\n"
                                        "frame_rate_den = 1\n"
                                        "[presets.audio]\n"
                                        "target_kind = \"display\"\n"
                                        "mic_channel_mode = \"auto\"\n"
                                        "selected_mic_device_id = \"\"\n"
                                        "mic_gain_linear = 1.0\n"
                                        "has_window_pid = false\n"
                                        "window_pid = 0\n"
                                        "audio_bitrate_kbps = 160\n"
                                        "opus_frame_duration = \"20ms\"\n"
                                        "opus_complexity = 10\n"
                                        "sources = []\n"
                                        "[presets.webcam]\n"
                                        "enabled = false\n"
                                        "device_id = \"\"\n"
                                        "width = 1280\n"
                                        "height = 720\n"
                                        "fps = 30\n"
                                        "overlay_x = 0.0\n"
                                        "overlay_y = 0.0\n"
                                        "overlay_w = 0.25\n"
                                        "overlay_h = 0.25\n"
                                        "overlay_user_placed = false\n"
                                        "aspect_ratio_locked = true\n"
                                        "mirror = false\n"
                                        "[presets.webcam.chroma_key]\n"
                                        "enabled = false\n"
                                        "color_mode = \"green\"\n"
                                        "custom_r = 0\n"
                                        "custom_g = 255\n"
                                        "custom_b = 0\n"
                                        "tolerance = 0.4\n"
                                        "softness = 0.15\n"
                                        "spill = 0.3\n")
                             .arg(kPresetSchemaVersion + 1); // Wrong version!

    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.userpreset0001");

    CleanupFile(path);
}

// ===========================================================================
// New: TOML on-disk human-readability round-trip
// ===========================================================================

TEST(RecordingPresetStore, TomlOnDisk_IsValidTomlWithExpectedKeys) {
    const QString path = UniqueTempPath();

    RecordingPreset p = MakeDefaultPreset();

    {
        RecordingPresetStore store(path);
        store.Save({}, std::string(kDefaultPresetId), p.config);
    }

    // Re-parse the file independently and verify expected keys exist.
    ASSERT_TRUE(QFileInfo::exists(path));
    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QByteArray raw = f.readAll();
    f.close();

    // Must be non-empty and contain expected TOML keys.
    EXPECT_FALSE(raw.isEmpty());
    const QString content = QString::fromUtf8(raw);
    EXPECT_TRUE(content.contains(QStringLiteral("schema_version")));
    EXPECT_TRUE(content.contains(QStringLiteral("[live]")));
    EXPECT_TRUE(content.contains(QStringLiteral("[live.audio]")));
    EXPECT_TRUE(content.contains(QStringLiteral("[[live.visual.sources]]")));
    EXPECT_FALSE(content.contains(QStringLiteral("default_id")));

    CleanupFile(path);
}

// ===========================================================================
// New: Malformed TOML → Load returns defaults, flags repaired; no crash
// ===========================================================================

TEST(RecordingPresetStore, MalformedToml_Load_ReturnsDefaults_FlagsRepaired_NoCrash) {
    const QString path = UniqueTempPath();

    // Syntactically broken TOML.
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = !!INVALID[[[TOML\x00garbage")));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_TRUE(state.repaired);
    ASSERT_TRUE(state.user_presets.empty());
    EXPECT_EQ(state.selected_id, std::string(kDefaultPresetId));

    CleanupFile(path);
}

// ===========================================================================
// New: Incompatible schema (old version) → field-wise kept, not a reset,
// not a repair (nothing parsed invalidly and nothing was dropped)
// ===========================================================================

TEST(RecordingPresetStore, OldSchemaVersion_Load_KeepsData_NotRepaired) {
    const QString path = UniqueTempPath();

    // kPresetSchemaVersion - 2: genuinely below the migration ceiling too, so
    // it is kept the same way SchemaV22_OneVersionBehindCurrent is, plus the
    // color-range rewrite (covered separately by Migration_Schema18_*). No
    // item is dropped, so the flag stays false.
    const QString toml = QStringLiteral("schema_version = %1\n"
                                        "selected_id = \"preset.default\"\n")
                             .arg(kPresetSchemaVersion - 2);

    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    EXPECT_TRUE(state.user_presets.empty());                     // no [[presets]] array in this minimal fixture
    EXPECT_EQ(state.selected_id, std::string(kDefaultPresetId)); // "preset.default" is a built-in

    CleanupFile(path);
}

// ===========================================================================
// Frame pacing — default Smooth + Newest round-trip (schema 19)
// ===========================================================================

TEST(RecordingPresetStore, OverlayOutputVisibilityDefaultsAndRoundtrips) {
    const QString path = UniqueTempPath();
    RecordingPreset preset = MakeDefaultPreset();
    EXPECT_TRUE(preset.config.visual_scene.items[0].properties.output_visible);
    EXPECT_TRUE(preset.config.visual_scene.items[1].properties.output_visible);
    preset.id = GeneratePresetId();
    preset.name = "Preview-only overlays";
    preset.config.audio_intent.reset();
    preset.config.visual_scene.sources[0].enabled = true;
    preset.config.visual_scene.items[0].properties.output_visible = false;
    preset.config.visual_scene.sources[1].enabled = true;
    preset.config.visual_scene.items[1].properties.output_visible = false;
    RecordingPresetStore store(path);
    store.Save({preset}, preset.id, preset.config);
    const auto loaded = store.Load();
    ASSERT_EQ(loaded.user_presets.size(), 1u);
    EXPECT_TRUE(loaded.user_presets[0].config.visual_scene.sources[0].enabled);
    EXPECT_FALSE(loaded.user_presets[0].config.visual_scene.items[0].properties.output_visible);
    EXPECT_TRUE(loaded.user_presets[0].config.visual_scene.sources[1].enabled);
    EXPECT_FALSE(loaded.user_presets[0].config.visual_scene.items[1].properties.output_visible);
    ASSERT_TRUE(loaded.live);
    EXPECT_FALSE(loaded.live->visual_scene.items[0].properties.output_visible);
    EXPECT_FALSE(loaded.live->visual_scene.items[1].properties.output_visible);
    QFile saved(path);
    ASSERT_TRUE(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    QString legacy = QString::fromUtf8(saved.readAll());
    saved.close();
    legacy.remove(QRegularExpression(QStringLiteral("(?m)^[ \\t]*output_visible[ \\t]*=[ \\t]*false[ \\t]*\\r?\\n")));
    ASSERT_FALSE(legacy.contains(QStringLiteral("output_visible")));
    ASSERT_TRUE(WriteTomlString(path, legacy));
    const auto old_profile = store.Load();
    ASSERT_EQ(old_profile.user_presets.size(), 1u);
    EXPECT_TRUE(old_profile.user_presets[0].config.visual_scene.items[0].properties.output_visible);
    EXPECT_TRUE(old_profile.user_presets[0].config.visual_scene.items[1].properties.output_visible);
    CleanupFile(path);
}

TEST(RecordingPresetStore, FramePacingRoundtrips) {
    using exosnap::engine::FramePacingMode;
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Pacing Test";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();

    // Default must be Smooth.
    EXPECT_EQ(p.config.video.frame_pacing, FramePacingMode::Smooth);

    // Set Newest and verify it survives a save → load roundtrip.
    p.config.video.frame_pacing = FramePacingMode::Newest;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        EXPECT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        EXPECT_EQ(state.user_presets[0].config.video.frame_pacing, FramePacingMode::Newest);
    }

    CleanupFile(path);
}

// ===========================================================================
// Chroma key — color mode + spill round-trip
// ===========================================================================

TEST(RecordingPresetStore, ChromaColorMode_RoundTrip_Custom) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Chroma Custom";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.visual_scene.items[0].chroma_key.enabled = true;
    p.config.visual_scene.items[0].chroma_key.color_mode = WebcamChromaKeyColorMode::Custom;
    p.config.visual_scene.items[0].chroma_key.custom_r = 128;
    p.config.visual_scene.items[0].chroma_key.custom_g = 64;
    p.config.visual_scene.items[0].chroma_key.custom_b = 200;
    p.config.visual_scene.items[0].chroma_key.tolerance = 0.35f;
    p.config.visual_scene.items[0].chroma_key.softness = 0.12f;
    p.config.visual_scene.items[0].chroma_key.spill_reduction = 0.45f;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        const auto& ck = state.user_presets[0].config.visual_scene.items[0].chroma_key;
        EXPECT_TRUE(ck.enabled);
        EXPECT_EQ(ck.color_mode, WebcamChromaKeyColorMode::Custom);
        EXPECT_EQ(ck.custom_r, 128u);
        EXPECT_EQ(ck.custom_g, 64u);
        EXPECT_EQ(ck.custom_b, 200u);
        EXPECT_NEAR(ck.tolerance, 0.35f, 1e-4f);
        EXPECT_NEAR(ck.softness, 0.12f, 1e-4f);
        EXPECT_NEAR(ck.spill_reduction, 0.45f, 1e-4f);
    }

    CleanupFile(path);
}

TEST(RecordingPresetStore, ChromaColorMode_RoundTrip_Magenta) {
    const QString path = UniqueTempPath();

    RecordingPreset p;
    p.id = GeneratePresetId();
    p.name = "Chroma Magenta";
    p.config = MakeDefaultPreset().config;
    p.config.audio_intent.reset();
    p.config.visual_scene.items[0].chroma_key.color_mode = WebcamChromaKeyColorMode::Magenta;
    p.config.visual_scene.items[0].chroma_key.spill_reduction = 0.20f;

    {
        RecordingPresetStore store(path);
        store.Save({p}, p.id, p.config);
    }

    {
        RecordingPresetStore store(path);
        const PersistedPresetState state = store.Load();
        ASSERT_FALSE(state.repaired);
        ASSERT_EQ(state.user_presets.size(), 1u);
        const auto& ck = state.user_presets[0].config.visual_scene.items[0].chroma_key;
        EXPECT_EQ(ck.color_mode, WebcamChromaKeyColorMode::Magenta);
        EXPECT_NEAR(ck.spill_reduction, 0.20f, 1e-4f);
    }

    CleanupFile(path);
}

// ===========================================================================
// [live] table (this task's new persisted unit)
// ===========================================================================

// Production call site: MainWindow::persistPresetState() (Save) and the
// MainWindow ctor preset-load block (Load).
TEST(RecordingPresetStore, LiveTable_RoundTrips) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);

    RecordingPresetConfig live = MakeDefaultPreset().config;
    live.audio_intent.reset();
    live.video.cq = 33;
    live.output.container = capability::Container::Mp4;
    live.output.video_codec = capability::VideoCodec::H264;
    live.output.audio_codec = capability::AudioCodec::Aac;
    live.output.bit_depth = capability::BitDepth::Bit8;

    store.Save({}, std::string(kDefaultPresetId), live);
    const PersistedPresetState state = store.Load();

    ASSERT_TRUE(state.live.has_value());
    EXPECT_TRUE(NormalizedConfigEquals(*state.live, SanitizePresetConfig(live)));
    EXPECT_EQ(state.selected_id, kDefaultPresetId);
    EXPECT_FALSE(state.repaired);
    CleanupFile(path);
}

// The persisted spelling of the AAC audio codec is "aac" and stays "aac" —
// renaming the enumerator must not change a single byte of the on-disk format.
TEST(RecordingPresetStore, AudioCodecAac_PersistsAsAac) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);

    RecordingPresetConfig live = MakeDefaultPreset().config;
    live.audio_intent.reset();
    live.output.container = capability::Container::Mp4;
    live.output.video_codec = capability::VideoCodec::H264;
    live.output.audio_codec = capability::AudioCodec::Aac;
    store.Save({}, std::string(kDefaultPresetId), live);

    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString text = QString::fromUtf8(f.readAll());
    // toml++ picks the quoting style, so match the value, not the quotes.
    EXPECT_TRUE(text.contains(QRegularExpression(QStringLiteral("audio_codec\\s*=\\s*['\"]aac['\"]"))));
    EXPECT_FALSE(text.contains(QStringLiteral("aac_mf")));

    const PersistedPresetState state = store.Load();
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->output.audio_codec, capability::AudioCodec::Aac);
    CleanupFile(path);
}

// Video codecs are persisted by codec identity ("av1"/"h264"/"hevc"), never by
// the encoder that produced them — dropping the Nvenc suffix from the
// enumerators must leave the on-disk format byte-identical.
TEST(RecordingPresetStore, VideoCodec_PersistsWithoutVendorSuffix) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);

    RecordingPresetConfig live = MakeDefaultPreset().config;
    live.audio_intent.reset();
    live.output.container = capability::Container::Matroska;
    live.output.video_codec = capability::VideoCodec::Hevc;
    store.Save({}, std::string(kDefaultPresetId), live);

    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString text = QString::fromUtf8(f.readAll());
    EXPECT_TRUE(text.contains(QRegularExpression(QStringLiteral("video_codec\\s*=\\s*['\"]hevc['\"]"))));
    EXPECT_FALSE(text.contains(QStringLiteral("_nvenc")));

    const PersistedPresetState state = store.Load();
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->output.video_codec, capability::VideoCodec::Hevc);
    CleanupFile(path);
}

// A stored value this build no longer knows (the retired Media-Foundation-era
// "aac_mf" spelling) must fall back to the struct default field-wise: no crash,
// no store reset, no migration — the pre-1.0 policy for incompatible stored data.
TEST(RecordingPresetStore, UnknownAudioCodecString_FallsBackToDefault) {
    const QString path = UniqueTempPath();
    QString toml = MakeSinglePresetToml(kPresetSchemaVersion, QStringLiteral("limited"));
    toml.replace(QStringLiteral("audio_codec = \"opus\""), QStringLiteral("audio_codec = \"aac_mf\""));
    ASSERT_TRUE(WriteTomlString(path, toml));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();

    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].config.output.audio_codec, OutputSettingsModel{}.audio_codec);
    CleanupFile(path);
}

TEST(RecordingPresetStore, Save_ExcludesBuiltIns_KeepsUserPresets) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);

    RecordingPreset user = MakeRegionPreset();
    std::vector<RecordingPreset> all = MakeBuiltInPresets();
    all.push_back(user);

    store.Save(all, user.id, MakeDefaultPreset().config);
    const PersistedPresetState state = store.Load();
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, user.id);
    EXPECT_EQ(state.selected_id, user.id);
    CleanupFile(path);
}

// default_id must be gone from the on-disk format.
TEST(RecordingPresetStore, TomlOnDisk_HasLiveTable_NoDefaultId) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    store.Save({}, std::string(kDefaultPresetId), MakeDefaultPreset().config);

    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString text = QString::fromUtf8(f.readAll());
    EXPECT_TRUE(text.contains(QStringLiteral("[live]")));
    EXPECT_TRUE(text.contains(QStringLiteral("schema_version = 27")));
    EXPECT_FALSE(text.contains(QStringLiteral("default_id")));
    CleanupFile(path);
}

// Field-wise keep replaces the full reset on version mismatch, and a clean
// version re-stamp alone is not reported as a repair — every field here
// parses cleanly and nothing is dropped.
// Production call site: MainWindow ctor load — a schema-22 file keeps its
// user presets and live values instead of resetting.
TEST(RecordingPresetStore, SchemaMismatch_KeepsData_NotRepaired) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    RecordingPreset user = MakeRegionPreset();
    RecordingPresetConfig live = MakeDefaultPreset().config;
    live.audio_intent.reset();
    live.video.cq = 27;
    store.Save({user}, user.id, live);

    // Rewrite the version stamp to the previous schema.
    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
    QString text = QString::fromUtf8(f.readAll());
    f.close();
    text.replace(QStringLiteral("schema_version = 27"), QStringLiteral("schema_version = 22"));
    ASSERT_TRUE(WriteTomlString(path, text));

    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, user.id);
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->video.cq, 27u);
    CleanupFile(path);
}

// Case (a) of the spec: a corrupted live VALUE is clamped field-wise; a
// missing/unreadable [live] table yields nullopt (caller boots Default).
TEST(RecordingPresetStore, LiveTable_CorruptField_ClampedNotReset) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = 23\n"
                                                     "selected_id = \"preset.default\"\n"
                                                     "presets = []\n"
                                                     "[live]\n"
                                                     "countdown_seconds = 7\n" // invalid -> clamped to 0
                                                     "[live.video]\n"
                                                     "cq = 9999\n"))); // out of range -> struct default kept
    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->countdown_seconds, 0);
    // Out-of-range cq is dropped by the field parser, leaving the struct
    // default (VideoSettingsModel's Balanced CQ), not the built-in Default
    // preset's High CQ — SanitizePresetConfig does not range-clamp cq itself.
    EXPECT_EQ(state.live->video.cq, exosnap::engine::CanonicalCq(exosnap::engine::QualityPreset::Balanced));
    CleanupFile(path);
}

// Extends the original contract pin: a file with no [live] table and no
// stored "preset.default" entry leaves the live config absent (the caller
// boots the built-in Default) and every ordinary user preset still loads —
// nothing is dropped, so this is not a repair.
TEST(RecordingPresetStore, LiveTable_Missing_ReturnsNullopt) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = 23\n"
                                                     "selected_id = \"preset.userpreset9999\"\n"
                                                     "\n"
                                                     "[[presets]]\n"
                                                     "id = \"preset.userpreset9999\"\n"
                                                     "name = \"Mine\"\n")));
    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_FALSE(state.live.has_value());
    EXPECT_FALSE(state.repaired);
    ASSERT_EQ(state.user_presets.size(), 1u);
    EXPECT_EQ(state.user_presets[0].id, "preset.userpreset9999");
    CleanupFile(path);
}

// ===========================================================================
// preset.default carry-over (pre-built-in-rework files)
//
// preset.default used to be an ordinary, editable preset before the built-in
// rework seeded four read-only presets under reserved ids. A pre-upgrade
// presets.toml still has no [live] table but does have a stored
// "preset.default" entry holding whatever the user last edited it to. That
// config becomes the live config once; the entry itself never survives into
// the loaded preset list (built-ins are never persisted, carried-over or
// not); and nothing is reported as repaired, since nothing the user would
// miss was lost.
// ===========================================================================

TEST(RecordingPresetStore, PreUpgradeDefaultEntry_NoLiveTable_BecomesLiveConfig) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = 22\n"
                                                     "selected_id = \"preset.default\"\n"
                                                     "\n"
                                                     "[[presets]]\n"
                                                     "id = \"preset.default\"\n"
                                                     "name = \"Default\"\n"
                                                     "[presets.video]\n"
                                                     "cq = 37\n")));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();

    EXPECT_FALSE(state.repaired);
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->video.cq, 37u);

    // The preset.default entry itself does not survive into the loaded list.
    bool has_default_entry = false;
    for (const auto& p : state.user_presets) {
        if (p.id == kDefaultPresetId)
            has_default_entry = true;
    }
    EXPECT_FALSE(has_default_entry);
    EXPECT_TRUE(state.user_presets.empty());

    CleanupFile(path);
}

// When [live] IS present, it wins over a stray preset.default entry (which
// can now only arise from hand-editing, since current Save() never writes a
// built-in id) — the entry is skipped silently, same as the other three
// built-in ids always are.
TEST(RecordingPresetStore, LiveTablePresent_StrayDefaultEntry_LiveWins_NoRepair) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = %1\n"
                                                     "selected_id = \"preset.default\"\n"
                                                     "\n"
                                                     "[live]\n"
                                                     "[live.video]\n"
                                                     "cq = 11\n"
                                                     "\n"
                                                     "[[presets]]\n"
                                                     "id = \"preset.default\"\n"
                                                     "name = \"Default\"\n"
                                                     "[presets.video]\n"
                                                     "cq = 44\n")
                                          .arg(kPresetSchemaVersion)));

    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();

    EXPECT_FALSE(state.repaired);
    ASSERT_TRUE(state.live.has_value());
    EXPECT_EQ(state.live->video.cq, 11u);    // [live] wins over the stray entry
    EXPECT_TRUE(state.user_presets.empty()); // the stray entry is skipped, not carried

    CleanupFile(path);
}

TEST(RecordingPresetStore, UnparseableFile_ReturnsDefaults_Repaired) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("this is not toml [ ===")));
    RecordingPresetStore store(path);
    const PersistedPresetState state = store.Load();
    EXPECT_TRUE(state.user_presets.empty());
    EXPECT_FALSE(state.live.has_value());
    EXPECT_EQ(state.selected_id, kDefaultPresetId);
    EXPECT_TRUE(state.repaired);
    CleanupFile(path);
}

TEST(RecordingPresetStore, AutoLookaheadPreservesTheExplicitWishAndDepth) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("presets.toml"));
    exosnap::PersistedPresetState state;
    state.live = exosnap::MakeDefaultPreset().config;
    state.live->output.nvenc_lookahead_policy = exosnap::capability::NvencLookaheadPolicy::Auto;
    state.live->output.nvenc_tuning.lookahead = true;
    state.live->output.nvenc_tuning.lookahead_depth = 5;
    exosnap::RecordingPresetStore store(path);
    ASSERT_TRUE(store.Save({}, "", *state.live));
    const auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    EXPECT_EQ(loaded.live->output.nvenc_lookahead_policy, exosnap::capability::NvencLookaheadPolicy::Auto);
    EXPECT_TRUE(loaded.live->output.nvenc_tuning.lookahead);
    EXPECT_EQ(loaded.live->output.nvenc_tuning.lookahead_depth, 5u);
}

TEST(RecordingPresetStore, MissingOrInvalidLookaheadPolicyKeepsLegacyBooleanExplicit) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    for (const bool on : {false, true}) {
        for (const QString& replacement : {QString(), QStringLiteral("lookahead_policy = \"invalid\"")}) {
            auto config = MakeDefaultPreset().config;
            config.output.nvenc_tuning.lookahead = on;
            config.output.nvenc_tuning.lookahead_depth = 5;
            ASSERT_TRUE(store.Save({}, "", config));
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
            QString text = QString::fromUtf8(file.readAll());
            file.close();
            const QRegularExpression policy_line(QStringLiteral("lookahead_policy = [^\\r\\n]+"));
            ASSERT_TRUE(text.contains(policy_line));
            text.replace(policy_line, replacement);
            ASSERT_TRUE(WriteTomlString(path, text));
            const auto loaded = store.Load();
            ASSERT_TRUE(loaded.live.has_value());
            EXPECT_EQ(loaded.live->output.nvenc_lookahead_policy, capability::NvencLookaheadPolicy::Explicit);
            EXPECT_EQ(loaded.live->output.nvenc_tuning.lookahead, on);
            EXPECT_EQ(loaded.live->output.nvenc_tuning.lookahead_depth, 5u);
        }
    }
    CleanupFile(path);
}

TEST(RecordingPresetStore, LookaheadPolicyParticipatesInPresetDirtyStateAndFormatMerge) {
    const auto automatic = MakeDefaultPreset().config;
    auto explicit_off = automatic;
    explicit_off.output.nvenc_lookahead_policy = capability::NvencLookaheadPolicy::Explicit;
    EXPECT_FALSE(ConfigDirtyEquivalent(automatic, explicit_off));
    EXPECT_EQ(ConfigDirtyDifference(automatic, explicit_off), "output.nvenc_lookahead_policy");
    auto merged = automatic.output;
    MergeFormatSelection(merged, explicit_off.output);
    EXPECT_EQ(merged.nvenc_lookahead_policy, capability::NvencLookaheadPolicy::Explicit);
}

TEST(RecordingPresetStore, FutureSchemaCannotBeOverwritten) {
    const QString path = UniqueTempPath();
    const QString original = QStringLiteral("schema_version = 99\nopaque = 'preserve'\n");
    ASSERT_TRUE(WriteTomlString(path, original));
    QFile before(path);
    ASSERT_TRUE(before.open(QIODevice::ReadOnly));
    const auto original_bytes = before.readAll();
    before.close();
    RecordingPresetStore store(path);
    const auto loaded = store.Load();
    QString error;
    EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), MakeDefaultPreset().config, &error));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), original_bytes);
}

TEST(RecordingPresetStore, UnknownNestedFieldsSurviveKnownFieldEdit) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(
        path, QStringLiteral("schema_version = 25\n[future]\nkey = [1, 2]\n[live.audio.vendor]\nmode = 'custom'\n")));
    RecordingPresetStore store(path);
    auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    loaded.live->video.cq = 29;
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    const auto doc = toml::parse_file(path.toStdString());
    EXPECT_EQ(doc["live"]["audio"]["vendor"]["mode"].value<std::string>(), "custom");
    ASSERT_TRUE(doc["future"]["key"].is_array());
    EXPECT_EQ(doc["future"]["key"].as_array()->size(), 2u);
}
TEST(RecordingPresetStore, LegacyAnchorToggleSurvivesEverySaveReload) {
    using namespace engine;
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(
        path, QStringLiteral(
                  "schema_version = "
                  "25\n[[live.audio.sources]]\nkind='mic'\nenabled=true\n[[live.audio.sources]]\nkind='mic'\nenabled="
                  "false\n[[live.audio.sources]]\nkind='mic'\nenabled=true\nmerge=true\nvendor_hint='keep'\n")));
    RecordingPresetStore store(path);
    auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    ASSERT_TRUE(loaded.live->audio_intent.has_value());
    auto legacy = std::get<LegacyRows25Intent>(*loaded.live->audio_intent);
    const auto row_id = legacy.rows[1].row_id;
    const auto first_anchor = legacy.rows[0].anchor_track_id;
    const auto middle_anchor = legacy.rows[1].anchor_track_id;
    AudioEnvironmentSnapshot env;
    env.default_microphone_endpoint = "mic";
    env.microphone_endpoints = {"mic"};
    for (const bool enabled : {false, true, false, true}) {
        LegacyRowPatch patch;
        patch.enabled = enabled;
        auto edited = ApplyLegacyRowEdit(legacy, row_id, patch);
        ASSERT_TRUE(edited.succeeded());
        loaded.live->audio_intent = *edited.value();
        ProjectLegacyAudioIntent(*edited.value(), loaded.live->audio);
        ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
        loaded = store.Load();
        ASSERT_TRUE(loaded.live.has_value());
        ASSERT_FALSE(loaded.live->audio_read_only) << loaded.live->audio_validation_error;
        legacy = std::get<LegacyRows25Intent>(*loaded.live->audio_intent);
        EXPECT_EQ(legacy.rows[1].row_id, row_id);
        auto resolved = ResolveAudioIntent(legacy, env);
        ASSERT_TRUE(resolved.succeeded());
        ASSERT_EQ(resolved.value()->tracks.size(), enabled ? 2u : 1u);
        EXPECT_EQ(resolved.value()->tracks[0].id, first_anchor);
        if (enabled)
            EXPECT_EQ(resolved.value()->tracks[1].id, middle_anchor);
    }
    const auto doc = toml::parse_file(path.toStdString());
    EXPECT_FALSE(doc["live"]["audio"]["sources"]);
    EXPECT_EQ((*(*doc["live"]["audio"]["intent"]["rows"].as_array())[2].as_table())["vendor_hint"].value<std::string>(),
              "keep");
    EXPECT_EQ(QDir(QFileInfo(path).absolutePath())
                  .entryList({QFileInfo(path).fileName() + ".schema25.*.bak"}, QDir::Files)
                  .size(),
              1);
}

TEST(RecordingPresetStore, UnknownSchema26DiscriminatorIsProtected) {
    const QString path = UniqueTempPath();
    const QString original = QStringLiteral("schema_version = 26\naudio_contract = 'unrecognized'\n");
    ASSERT_TRUE(WriteTomlString(path, original));
    QFile before(path);
    ASSERT_TRUE(before.open(QIODevice::ReadOnly));
    const auto original_bytes = before.readAll();
    before.close();
    RecordingPresetStore store(path);
    EXPECT_TRUE(store.Load().read_only);
    EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), MakeDefaultPreset().config));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), original_bytes);
}

TEST(RecordingPresetStore, ConversionKeepsUndoAndRejectsDanglingRoute) {
    using namespace engine;
    capability::AudioUiState audio;
    audio.source_rows = {{AudioSourceKind::Mic, true, false}};
    const auto legacy = CreateLegacyAudioIntent(audio, NewId<PresetNamespaceId>());
    auto failed = PrepareAudioIntentConversion(
        legacy, {}, [](TrackGraph1Intent& graph) { graph.routes[0].track_id = NewId<AudioTrackId>(); });
    EXPECT_FALSE(failed.succeeded());
    auto success = PrepareAudioIntentConversion(legacy, {}, [](TrackGraph1Intent& graph) {
        AudioTrackSpec track;
        track.id = NewId<AudioTrackId>();
        track.order = 1;
        graph.tracks.push_back(track);
    });
    ASSERT_TRUE(success.succeeded());
    EXPECT_EQ(std::get<LegacyRows25Intent>(success.value()->before), legacy);
    EXPECT_EQ(std::get<TrackGraph1Intent>(success.value()->after).tracks.size(), 2u);
}
TEST(RecordingPresetStore, LoadedIndependentProcessNeedsFreshSelectionDespiteMatchingNativeInstance) {
    using namespace engine;
    FILETIME creation{}, exit_time{}, kernel{}, user{};
    ASSERT_TRUE(GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user));
    std::wstring executable(32768, L'\0');
    DWORD size = static_cast<DWORD>(executable.size());
    ASSERT_TRUE(QueryFullProcessImageNameW(GetCurrentProcess(), 0, executable.data(), &size));
    const ProcessInstanceIdentity process{
        GetCurrentProcessId(), (uint64_t{creation.dwHighDateTime} << 32) | creation.dwLowDateTime,
        QString::fromWCharArray(executable.data(), static_cast<int>(size)).toStdString()};
    TrackGraph1Intent graph;
    AudioSourceSpec source;
    source.id = NewId<AudioSourceId>();
    source.binding.kind = AudioBindingKind::IndependentProcess;
    source.binding.process = process;
    graph.sources.push_back(source);
    AudioTrackSpec track;
    track.id = NewId<AudioTrackId>();
    graph.tracks.push_back(track);
    graph.routes.push_back({NewId<AudioRouteId>(), source.id, track.id});
    auto live = MakeDefaultPreset().config;
    live.audio_intent = graph;
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), live));
    auto loaded = store.Load();
    ASSERT_TRUE(loaded.live && loaded.live->audio_intent);
    auto& restored = std::get<TrackGraph1Intent>(*loaded.live->audio_intent);
    ASSERT_EQ(restored.sources.size(), 1u);
    EXPECT_EQ(restored.sources[0].id, source.id);
    EXPECT_EQ(restored.sources[0].binding.process, source.binding.process);
    EXPECT_FALSE(restored.sources[0].binding.process_selection_confirmed);
    EXPECT_EQ(restored.tracks, graph.tracks);
    EXPECT_EQ(restored.routes, graph.routes);
    AudioEnvironmentSnapshot environment;
    environment.process_loopback_supported = true;
    environment.window_target = true;
    environment.capture_target_process = process;
    environment.confirmed_processes = {process};
    EXPECT_FALSE(ResolveAudioIntent(*loaded.live->audio_intent, environment).succeeded());
    restored.sources[0].binding = source.binding;
    EXPECT_TRUE(restored.sources[0].binding.process_selection_confirmed);
    EXPECT_TRUE(ResolveAudioIntent(*loaded.live->audio_intent, environment).succeeded());
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    const auto reloaded = store.Load();
    ASSERT_TRUE(reloaded.live && reloaded.live->audio_intent);
    EXPECT_FALSE(ResolveAudioIntent(*reloaded.live->audio_intent, environment).succeeded());
    EXPECT_EQ(std::get<TrackGraph1Intent>(*reloaded.live->audio_intent).sources[0].binding.process,
              source.binding.process);
    CleanupFile(path);
}

TEST(RecordingPresetStore, BackupFailureLeavesOriginalBytesUnchanged) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version = 25\n[live.video]\ncq=27\n")));
    QFile before(path);
    ASSERT_TRUE(before.open(QIODevice::ReadOnly));
    const auto bytes = before.readAll();
    before.close();
    const auto hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    const QString backup = path + QStringLiteral(".schema25.%1.bak").arg(QString::fromLatin1(hash));
    ASSERT_TRUE(QDir().mkpath(backup));
    RecordingPresetStore store(path);
    const auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    QString error;
    EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), *loaded.live, &error));
    EXPECT_FALSE(error.isEmpty());
    QFile after(path);
    ASSERT_TRUE(after.open(QIODevice::ReadOnly));
    EXPECT_EQ(after.readAll(), bytes);
}

TEST(RecordingPresetStore, NativeUnknownSourceFieldsSurviveEditedRouteAndExport) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    RecordingPreset preset = MakeDefaultPreset();
    preset.id = "preset.native";
    ASSERT_TRUE(store.Save({preset}, preset.id, preset.config));
    auto doc = toml::parse_file(path.toStdString());
    auto* sources = (*doc["presets"].as_array())[0].as_table()->operator[]("audio")["intent"]["sources"].as_array();
    ASSERT_NE(sources, nullptr);
    (*sources)[0].as_table()->insert("vendor", toml::table{{"opaque", "preserve"}});
    std::ostringstream text;
    text << doc;
    ASSERT_TRUE(WriteTomlString(path, QString::fromStdString(text.str())));
    auto loaded = store.Load();
    ASSERT_EQ(loaded.user_presets.size(), 1u);
    auto& edited = loaded.user_presets[0];
    auto& graph = std::get<engine::TrackGraph1Intent>(*edited.config.audio_intent);
    graph.routes[0].gain_db = -6.0f;
    ASSERT_TRUE(store.Save(loaded.user_presets, edited.id, *loaded.live));
    const QString export_path = UniqueTempPath();
    ASSERT_TRUE(RecordingPresetStore::ExportPresetToFile(edited, export_path, nullptr));
    const auto exported = toml::parse_file(export_path.toStdString());
    const auto* exported_preset = (*exported["presets"].as_array())[0].as_table();
    const auto* exported_sources = (*exported_preset)["audio"]["intent"]["sources"].as_array();
    ASSERT_NE(exported_sources, nullptr);
    EXPECT_EQ((*(*exported_sources)[0].as_table())["vendor"]["opaque"].value<std::string>(), "preserve");
    const auto reloaded = store.Load();
    EXPECT_EQ(std::get<engine::TrackGraph1Intent>(*reloaded.user_presets[0].config.audio_intent).routes[0].gain_db,
              -6.0f);
}
TEST(RecordingPresetStore, InvalidNativePresetSurvivesRepeatedSaveWithoutDuplication) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    RecordingPreset preset = MakeDefaultPreset();
    preset.id = "preset.invalid";
    ASSERT_TRUE(store.Save({preset}, preset.id, preset.config));
    auto doc = toml::parse_file(path.toStdString());
    auto* item = (*doc["presets"].as_array())[0].as_table();
    auto* sources = (*item)["audio"]["intent"]["sources"].as_array();
    ASSERT_NE(sources, nullptr);
    sources->push_back(*(*sources)[0].as_table());
    std::ostringstream text;
    text << doc;
    ASSERT_TRUE(WriteTomlString(path, QString::fromStdString(text.str())));
    for (int save = 0; save < 3; ++save) {
        auto loaded = store.Load();
        ASSERT_EQ(loaded.user_presets.size(), 1u);
        EXPECT_TRUE(loaded.user_presets[0].config.audio_read_only);
        ASSERT_TRUE(loaded.live.has_value());
        ASSERT_TRUE(store.Save(loaded.user_presets, loaded.selected_id, *loaded.live));
    }
    const auto persisted = toml::parse_file(path.toStdString());
    ASSERT_EQ(persisted["presets"].as_array()->size(), 1u);
    const auto* persisted_item = (*persisted["presets"].as_array())[0].as_table();
    EXPECT_EQ((*persisted_item)["audio"]["intent"]["sources"].as_array()->size(), 3u);
}

TEST(RecordingPresetStore, MigrationWithoutAudioTableStillPersistsOneIntent) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(WriteTomlString(path, QStringLiteral("schema_version=25\n[live.video]\ncq=27\n")));
    RecordingPresetStore store(path);
    const auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    const auto persisted = toml::parse_file(path.toStdString());
    EXPECT_EQ(persisted["live"]["audio"]["intent"]["kind"].value<std::string>(), "LegacyRows25");
    EXPECT_FALSE(persisted["live"]["audio"]["sources"]);
    EXPECT_EQ(store.Load().live->audio_intent, loaded.live->audio_intent);
}

TEST(RecordingPresetStore, FreshGraphIdentityAndDuplicationPreserveActualLayout) {
    const auto first = MakeNewAudioIntent();
    const auto second = MakeNewAudioIntent();
    EXPECT_NE(first.tracks[0].id, second.tracks[0].id);
    EXPECT_NE(first.sources[0].id, second.sources[0].id);
    const auto duplicate = first;
    EXPECT_EQ(duplicate, first);
    ASSERT_EQ(first.routes.size(), 1u);
    EXPECT_EQ(first.routes[0].track_id, first.tracks[0].id);
    EXPECT_EQ(first.default_monitor_track_ids, std::vector{first.tracks[0].id});
    EXPECT_FALSE(first.sources[1].participation);
}
TEST(RecordingPresetStore, NamedLegacyUpgradeDoesNotRetainSecondTopology) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(
        WriteTomlString(path, QStringLiteral("schema_version=25\n[[presets]]\nid='preset.legacy'\nname='Legacy'\n[["
                                             "presets.audio.sources]]\nkind='mic'\nenabled=true\n[live]\n")));
    RecordingPresetStore store(path);
    const auto loaded = store.Load();
    ASSERT_EQ(loaded.user_presets.size(), 1u);
    ASSERT_TRUE(loaded.live.has_value());
    ASSERT_TRUE(store.Save(loaded.user_presets, loaded.selected_id, *loaded.live));
    const auto persisted = toml::parse_file(path.toStdString());
    const auto* preset = (*persisted["presets"].as_array())[0].as_table();
    EXPECT_FALSE((*preset)["audio"]["sources"]);
    EXPECT_EQ((*preset)["audio"]["intent"]["kind"].value<std::string>(), "LegacyRows25");
}
TEST(RecordingPresetStore, UnsupportedLegacySourceArrayCannotBeDestructivelyMigrated) {
    const QString path = UniqueTempPath();
    ASSERT_TRUE(
        WriteTomlString(path, QStringLiteral("schema_version=25\n[live.audio]\nsources='opaque source contract'\n")));
    QFile before(path);
    ASSERT_TRUE(before.open(QIODevice::ReadOnly));
    const auto bytes = before.readAll();
    before.close();
    RecordingPresetStore store(path);
    const auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    EXPECT_TRUE(loaded.live->audio_read_only);
    EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    QFile after(path);
    ASSERT_TRUE(after.open(QIODevice::ReadOnly));
    EXPECT_EQ(after.readAll(), bytes);
}

TEST(RecordingPresetStore, ExplicitInvalidSchemaCannotBeOverwritten) {
    for (const QString version : {QStringLiteral("'unknown'"), QStringLiteral("-1")}) {
        const QString path = UniqueTempPath();
        ASSERT_TRUE(WriteTomlString(path, "schema_version=" + version + "\n[future]\nvalue='keep'\n"));
        QFile before(path);
        ASSERT_TRUE(before.open(QIODevice::ReadOnly));
        const auto bytes = before.readAll();
        before.close();
        RecordingPresetStore store(path);
        EXPECT_TRUE(store.Load().read_only);
        EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), MakeDefaultPreset().config));
        QFile after(path);
        ASSERT_TRUE(after.open(QIODevice::ReadOnly));
        EXPECT_EQ(after.readAll(), bytes);
    }
}
TEST(RecordingPresetStore, ClearingWebcamControlsSurvivesSaveReload) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    auto live = MakeDefaultPreset().config;
    live.visual_scene.sources[0].settings.insert_or_assign(
        "controls", toml::table{{"brightness", toml::table{{"auto", false}, {"value", -12}}},
                                {"future_control", toml::table{{"vendor", "keep"}}}});
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), live));
    auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    ASSERT_EQ(ProjectedWebcam(*loaded.live).controls.size(), 1u);
    loaded.live->visual_scene.sources[0].settings["controls"].as_table()->erase("brightness");
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    const auto reloaded = store.Load();
    ASSERT_TRUE(reloaded.live.has_value());
    EXPECT_TRUE(ProjectedWebcam(*reloaded.live).controls.empty());
    EXPECT_EQ(
        reloaded.live->visual_scene.sources[0].settings["controls"]["future_control"]["vendor"].value<std::string>(),
        "keep");
}

TEST(RecordingPresetStore, InvalidNativeSceneDoesNotOverwriteSavedConfiguration) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    auto live = MakeDefaultPreset().config;
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), live));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto original = file.readAll();
    file.close();
    for (const auto opacity : {std::numeric_limits<float>::quiet_NaN(), -0.5f, 3.0f}) {
        live.visual_scene.items.front().properties.opacity = opacity;
        QString error;
        EXPECT_FALSE(store.Save({}, std::string(kDefaultPresetId), live, &error));
        EXPECT_FALSE(error.isEmpty());
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_EQ(file.readAll(), original);
        file.close();
    }
    CleanupFile(path);
}

TEST(RecordingPresetStore, LegacyLimiterProjectsBeforeUnrelatedSettingsEdits) {
    auto audio = MakeDefaultPreset().config.audio;
    auto intent = CreateLegacyAudioIntent(audio, engine::NewId<engine::PresetNamespaceId>());
    intent.limiter = {false, -3.0f};
    audio.limiter_enabled = true;
    audio.limiter_ceiling_db = 0;
    ProjectLegacyAudioIntent(intent, audio);
    EXPECT_FALSE(audio.limiter_enabled);
    EXPECT_FLOAT_EQ(audio.limiter_ceiling_db, -3.0f);
    audio.mic_gain_linear = 0.5f;
    const auto edited = SynchronizeLegacyAudioRows(intent, audio);
    ASSERT_TRUE(edited.succeeded());
    EXPECT_FALSE(edited.value()->limiter.enabled);
    EXPECT_FLOAT_EQ(edited.value()->limiter.ceiling_db, -3.0f);
}

TEST(RecordingPresetStore, ClearingNativeOptionalSourceFieldsSurvivesSaveReload) {
    const QString path = UniqueTempPath();
    RecordingPresetStore store(path);
    auto live = MakeDefaultPreset().config;
    auto& source = std::get<engine::TrackGraph1Intent>(*live.audio_intent).sources[0];
    source.binding.kind = engine::AudioBindingKind::IndependentProcess;
    source.binding.process = engine::ProcessInstanceIdentity{123, 456, "player"};
    source.legacy_row_id = engine::NewId<engine::LegacyRowId>();
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), live));
    auto loaded = store.Load();
    ASSERT_TRUE(loaded.live.has_value());
    auto& edited = std::get<engine::TrackGraph1Intent>(*loaded.live->audio_intent).sources[0];
    ASSERT_TRUE(edited.binding.process.has_value());
    ASSERT_TRUE(edited.legacy_row_id.has_value());
    edited.binding.kind = engine::AudioBindingKind::PlaybackEndpoint;
    edited.binding.process.reset();
    edited.legacy_row_id.reset();
    ASSERT_TRUE(store.Save({}, std::string(kDefaultPresetId), *loaded.live));
    const auto reloaded = store.Load();
    ASSERT_TRUE(reloaded.live.has_value());
    const auto& saved = std::get<engine::TrackGraph1Intent>(*reloaded.live->audio_intent).sources[0];
    EXPECT_FALSE(saved.binding.process.has_value());
    EXPECT_FALSE(saved.legacy_row_id.has_value());
}
} // namespace
} // namespace exosnap
