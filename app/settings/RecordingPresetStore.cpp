#include "RecordingPresetStore.h"
#include "extensions/BuiltinVisualSettings.h"
#include "models/GamepadOverlaySettings.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QStringView>
#include <QTextStream>
#include <QVector>

#include "models/AudioRoutingMigration.h"
#include "settings/ConfigPaths.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace exosnap {

struct PresetRawDocument {
    toml::table original;
    toml::table known;
};

namespace {

// ---------------------------------------------------------------------------
// Enum serializers (self-contained; mirrors AppSettingsStore converters)
// ---------------------------------------------------------------------------

QString ContainerToString(capability::Container v) {
    switch (v) {
    case capability::Container::Matroska:
        return QStringLiteral("mkv");
    case capability::Container::Mp4:
        return QStringLiteral("mp4");
    case capability::Container::WebM:
        return QStringLiteral("webm");
    }
    return QStringLiteral("mkv");
}

std::optional<capability::Container> ContainerFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("mkv"))
        return capability::Container::Matroska;
    if (n == QStringLiteral("mp4"))
        return capability::Container::Mp4;
    if (n == QStringLiteral("webm"))
        return capability::Container::WebM;
    return std::nullopt;
}

QString VideoCodecToString(capability::VideoCodec v) {
    switch (v) {
    case capability::VideoCodec::H264:
        return QStringLiteral("h264");
    case capability::VideoCodec::Hevc:
        return QStringLiteral("hevc");
    case capability::VideoCodec::Av1:
        return QStringLiteral("av1");
    }
    return QStringLiteral("h264");
}

std::optional<capability::VideoCodec> VideoCodecFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("h264"))
        return capability::VideoCodec::H264;
    if (n == QStringLiteral("hevc"))
        return capability::VideoCodec::Hevc;
    if (n == QStringLiteral("av1"))
        return capability::VideoCodec::Av1;
    return std::nullopt;
}

QString VideoBitDepthToString(capability::BitDepth v) {
    switch (v) {
    case capability::BitDepth::Bit8:
        return QStringLiteral("8");
    case capability::BitDepth::Bit10:
        return QStringLiteral("10");
    }
    return QStringLiteral("8");
}

std::optional<capability::BitDepth> VideoBitDepthFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("8"))
        return capability::BitDepth::Bit8;
    if (n == QStringLiteral("10"))
        return capability::BitDepth::Bit10;
    return std::nullopt;
}

QString ChromaSubsamplingToString(capability::ChromaSubsampling v) {
    switch (v) {
    case capability::ChromaSubsampling::Cs420:
        return QStringLiteral("420");
    case capability::ChromaSubsampling::Cs422:
        return QStringLiteral("422");
    case capability::ChromaSubsampling::Cs444:
        return QStringLiteral("444");
    }
    return QStringLiteral("420");
}

std::optional<capability::ChromaSubsampling> ChromaSubsamplingFromString(QStringView s) {
    const QString n = s.trimmed().toString();
    if (n == QStringLiteral("420"))
        return capability::ChromaSubsampling::Cs420;
    if (n == QStringLiteral("422"))
        return capability::ChromaSubsampling::Cs422;
    if (n == QStringLiteral("444"))
        return capability::ChromaSubsampling::Cs444;
    return std::nullopt;
}

QString ColorRangeToString(capability::ColorRange v) {
    switch (v) {
    case capability::ColorRange::Full:
        return QStringLiteral("full");
    case capability::ColorRange::Limited:
        return QStringLiteral("limited");
    }
    return QStringLiteral("full");
}

std::optional<capability::ColorRange> ColorRangeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("full"))
        return capability::ColorRange::Full;
    if (n == QStringLiteral("limited"))
        return capability::ColorRange::Limited;
    return std::nullopt;
}

QString AudioCodecToString(capability::AudioCodec v) {
    switch (v) {
    case capability::AudioCodec::Aac:
        return QStringLiteral("aac");
    case capability::AudioCodec::Opus:
        return QStringLiteral("opus");
    case capability::AudioCodec::Pcm:
        return QStringLiteral("pcm");
    case capability::AudioCodec::Flac:
        return QStringLiteral("flac");
    }
    return QStringLiteral("aac");
}

std::optional<capability::AudioCodec> AudioCodecFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("opus"))
        return capability::AudioCodec::Opus;
    if (n == QStringLiteral("aac"))
        return capability::AudioCodec::Aac;
    if (n == QStringLiteral("pcm"))
        return capability::AudioCodec::Pcm;
    if (n == QStringLiteral("flac"))
        return capability::AudioCodec::Flac;
    return std::nullopt;
}

QString NvencPresetToString(exosnap::engine::NvencPreset v) {
    switch (v) {
    case exosnap::engine::NvencPreset::P1:
        return QStringLiteral("p1");
    case exosnap::engine::NvencPreset::P2:
        return QStringLiteral("p2");
    case exosnap::engine::NvencPreset::P3:
        return QStringLiteral("p3");
    case exosnap::engine::NvencPreset::P4:
        return QStringLiteral("p4");
    case exosnap::engine::NvencPreset::P5:
        return QStringLiteral("p5");
    case exosnap::engine::NvencPreset::P6:
        return QStringLiteral("p6");
    case exosnap::engine::NvencPreset::P7:
        return QStringLiteral("p7");
    }
    return QStringLiteral("p4");
}

QString EncoderDeviceModeToString(exosnap::engine::EncoderDevicePreference::Mode mode) {
    return mode == exosnap::engine::EncoderDevicePreference::Mode::Explicit ? QStringLiteral("explicit")
                                                                            : QStringLiteral("auto");
}

std::optional<exosnap::engine::EncoderDevicePreference::Mode> EncoderDeviceModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("auto"))
        return exosnap::engine::EncoderDevicePreference::Mode::Auto;
    if (n == QStringLiteral("explicit"))
        return exosnap::engine::EncoderDevicePreference::Mode::Explicit;
    return std::nullopt;
}

std::optional<exosnap::engine::NvencPreset> NvencPresetFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("p1"))
        return exosnap::engine::NvencPreset::P1;
    if (n == QStringLiteral("p2"))
        return exosnap::engine::NvencPreset::P2;
    if (n == QStringLiteral("p3"))
        return exosnap::engine::NvencPreset::P3;
    if (n == QStringLiteral("p4"))
        return exosnap::engine::NvencPreset::P4;
    if (n == QStringLiteral("p5"))
        return exosnap::engine::NvencPreset::P5;
    if (n == QStringLiteral("p6"))
        return exosnap::engine::NvencPreset::P6;
    if (n == QStringLiteral("p7"))
        return exosnap::engine::NvencPreset::P7;
    return std::nullopt;
}

QString HdrModeToString(exosnap::engine::HdrMode v) {
    switch (v) {
    case exosnap::engine::HdrMode::Off:
        return QStringLiteral("off");
    case exosnap::engine::HdrMode::TonemapSdr:
        return QStringLiteral("tonemap_sdr");
    case exosnap::engine::HdrMode::Hdr10:
        return QStringLiteral("hdr10");
    }
    return QStringLiteral("tonemap_sdr");
}

std::optional<exosnap::engine::HdrMode> HdrModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("off"))
        return exosnap::engine::HdrMode::Off;
    if (n == QStringLiteral("tonemap_sdr"))
        return exosnap::engine::HdrMode::TonemapSdr;
    if (n == QStringLiteral("hdr10"))
        return exosnap::engine::HdrMode::Hdr10;
    return std::nullopt;
}

QString RateControlModeToString(exosnap::engine::RateControlMode v) {
    switch (v) {
    case exosnap::engine::RateControlMode::ConstantQuality:
        return QStringLiteral("cq");
    case exosnap::engine::RateControlMode::VariableBitrate:
        return QStringLiteral("vbr");
    case exosnap::engine::RateControlMode::ConstantBitrate:
        return QStringLiteral("cbr");
    case exosnap::engine::RateControlMode::Lossless:
        return QStringLiteral("lossless");
    }
    return QStringLiteral("cq");
}

std::optional<exosnap::engine::RateControlMode> RateControlModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("cq"))
        return exosnap::engine::RateControlMode::ConstantQuality;
    if (n == QStringLiteral("vbr"))
        return exosnap::engine::RateControlMode::VariableBitrate;
    if (n == QStringLiteral("cbr"))
        return exosnap::engine::RateControlMode::ConstantBitrate;
    if (n == QStringLiteral("lossless"))
        return exosnap::engine::RateControlMode::Lossless;
    return std::nullopt;
}

QString MicChannelModeToString(exosnap::engine::MicChannelMode v) {
    switch (v) {
    case exosnap::engine::MicChannelMode::Auto:
        return QStringLiteral("auto");
    case exosnap::engine::MicChannelMode::PreserveStereo:
        return QStringLiteral("preserve");
    case exosnap::engine::MicChannelMode::MonoMix:
        return QStringLiteral("mono_mix");
    case exosnap::engine::MicChannelMode::LeftToStereo:
        return QStringLiteral("left");
    case exosnap::engine::MicChannelMode::RightToStereo:
        return QStringLiteral("right");
    }
    return QStringLiteral("auto");
}

std::optional<exosnap::engine::MicChannelMode> MicChannelModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("auto"))
        return exosnap::engine::MicChannelMode::Auto;
    if (n == QStringLiteral("preserve"))
        return exosnap::engine::MicChannelMode::PreserveStereo;
    if (n == QStringLiteral("mono_mix"))
        return exosnap::engine::MicChannelMode::MonoMix;
    if (n == QStringLiteral("left"))
        return exosnap::engine::MicChannelMode::LeftToStereo;
    if (n == QStringLiteral("right"))
        return exosnap::engine::MicChannelMode::RightToStereo;
    return std::nullopt;
}

QString CaptureTargetKindToString(capability::CaptureTargetKind v) {
    switch (v) {
    case capability::CaptureTargetKind::Window:
        return QStringLiteral("window");
    case capability::CaptureTargetKind::Display:
        return QStringLiteral("display");
    }
    return QStringLiteral("display");
}

std::optional<capability::CaptureTargetKind> CaptureTargetKindFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("window"))
        return capability::CaptureTargetKind::Window;
    if (n == QStringLiteral("display"))
        return capability::CaptureTargetKind::Display;
    return std::nullopt;
}

QString AudioSourceKindToString(exosnap::engine::AudioSourceKind v) {
    switch (v) {
    case exosnap::engine::AudioSourceKind::App:
        return QStringLiteral("app");
    case exosnap::engine::AudioSourceKind::Mic:
        return QStringLiteral("mic");
    case exosnap::engine::AudioSourceKind::Sys:
        return QStringLiteral("sys");
    case exosnap::engine::AudioSourceKind::SystemOutput:
        return QStringLiteral("system_output");
    }
    return QStringLiteral("sys");
}

std::optional<exosnap::engine::AudioSourceKind> AudioSourceKindFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("app"))
        return exosnap::engine::AudioSourceKind::App;
    if (n == QStringLiteral("mic"))
        return exosnap::engine::AudioSourceKind::Mic;
    if (n == QStringLiteral("sys"))
        return exosnap::engine::AudioSourceKind::Sys;
    if (n == QStringLiteral("system_output"))
        return exosnap::engine::AudioSourceKind::SystemOutput;
    return std::nullopt;
}

QString WebcamChromaKeyColorModeToString(WebcamChromaKeyColorMode v) {
    switch (v) {
    case WebcamChromaKeyColorMode::Green:
        return QStringLiteral("green");
    case WebcamChromaKeyColorMode::Blue:
        return QStringLiteral("blue");
    case WebcamChromaKeyColorMode::Magenta:
        return QStringLiteral("magenta");
    case WebcamChromaKeyColorMode::Custom:
        return QStringLiteral("custom");
    }
    return QStringLiteral("green");
}

std::optional<WebcamChromaKeyColorMode> WebcamChromaKeyColorModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("green"))
        return WebcamChromaKeyColorMode::Green;
    if (n == QStringLiteral("blue"))
        return WebcamChromaKeyColorMode::Blue;
    if (n == QStringLiteral("magenta"))
        return WebcamChromaKeyColorMode::Magenta;
    if (n == QStringLiteral("custom"))
        return WebcamChromaKeyColorMode::Custom;
    return std::nullopt;
}

QString PresetCaptureKindToString(PresetCaptureKind v) {
    switch (v) {
    case PresetCaptureKind::Display:
        return QStringLiteral("display");
    case PresetCaptureKind::Window:
        return QStringLiteral("window");
    case PresetCaptureKind::Region:
        return QStringLiteral("region");
    }
    return QStringLiteral("display");
}

std::optional<PresetCaptureKind> PresetCaptureKindFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("display"))
        return PresetCaptureKind::Display;
    if (n == QStringLiteral("window"))
        return PresetCaptureKind::Window;
    if (n == QStringLiteral("region"))
        return PresetCaptureKind::Region;
    return std::nullopt;
}

QString OutputResolutionModeToString(OutputResolutionMode v) {
    switch (v) {
    case OutputResolutionMode::Native:
        return QStringLiteral("native");
    case OutputResolutionMode::UHD2160:
        return QStringLiteral("uhd2160");
    case OutputResolutionMode::QHD1440:
        return QStringLiteral("qhd1440");
    case OutputResolutionMode::FHD1080:
        return QStringLiteral("fhd1080");
    case OutputResolutionMode::HD720:
        return QStringLiteral("hd720");
    case OutputResolutionMode::Custom:
        return QStringLiteral("custom");
    }
    return QStringLiteral("native");
}

std::optional<OutputResolutionMode> OutputResolutionModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("native"))
        return OutputResolutionMode::Native;
    if (n == QStringLiteral("uhd2160") || n == QStringLiteral("4k"))
        return OutputResolutionMode::UHD2160;
    if (n == QStringLiteral("qhd1440") || n == QStringLiteral("1440p"))
        return OutputResolutionMode::QHD1440;
    if (n == QStringLiteral("fhd1080") || n == QStringLiteral("1080p"))
        return OutputResolutionMode::FHD1080;
    if (n == QStringLiteral("hd720") || n == QStringLiteral("720p"))
        return OutputResolutionMode::HD720;
    if (n == QStringLiteral("custom"))
        return OutputResolutionMode::Custom;
    return std::nullopt;
}

QString SplitRecordingModeToString(SplitRecordingMode v) {
    switch (v) {
    case SplitRecordingMode::Off:
        return QStringLiteral("off");
    case SplitRecordingMode::Every15Min:
        return QStringLiteral("every15");
    case SplitRecordingMode::Every30Min:
        return QStringLiteral("every30");
    case SplitRecordingMode::Every60Min:
        return QStringLiteral("every60");
    case SplitRecordingMode::Custom:
        return QStringLiteral("custom");
    }
    return QStringLiteral("off");
}

std::optional<SplitRecordingMode> SplitRecordingModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("off"))
        return SplitRecordingMode::Off;
    if (n == QStringLiteral("every15"))
        return SplitRecordingMode::Every15Min;
    if (n == QStringLiteral("every30"))
        return SplitRecordingMode::Every30Min;
    if (n == QStringLiteral("every60"))
        return SplitRecordingMode::Every60Min;
    if (n == QStringLiteral("custom"))
        return SplitRecordingMode::Custom;
    return std::nullopt;
}

QString SplitSizeModeToString(SplitSizeMode v) {
    switch (v) {
    case SplitSizeMode::Off:
        return QStringLiteral("off");
    case SplitSizeMode::Custom:
        return QStringLiteral("custom");
    }
    return QStringLiteral("off");
}

std::optional<SplitSizeMode> SplitSizeModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("off"))
        return SplitSizeMode::Off;
    if (n == QStringLiteral("custom"))
        return SplitSizeMode::Custom;
    return std::nullopt;
}

QString OutputFitModeToString(exosnap::engine::OutputFitMode v) {
    switch (v) {
    case exosnap::engine::OutputFitMode::Contain:
        return QStringLiteral("contain");
    }
    return QStringLiteral("contain");
}

std::optional<exosnap::engine::OutputFitMode> OutputFitModeFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("contain") || n == QStringLiteral("fit"))
        return exosnap::engine::OutputFitMode::Contain;
    return std::nullopt;
}

QString OpusFrameDurationToString(exosnap::engine::OpusFrameDuration v) {
    switch (v) {
    case exosnap::engine::OpusFrameDuration::Ms20:
        return QStringLiteral("20ms");
    case exosnap::engine::OpusFrameDuration::Ms10:
        return QStringLiteral("10ms");
    case exosnap::engine::OpusFrameDuration::Ms5:
        return QStringLiteral("5ms");
    case exosnap::engine::OpusFrameDuration::Ms2_5:
        return QStringLiteral("2.5ms");
    }
    return QStringLiteral("20ms");
}

std::optional<exosnap::engine::OpusFrameDuration> OpusFrameDurationFromString(QStringView s) {
    const QString n = s.trimmed().toString().toLower();
    if (n == QStringLiteral("20ms"))
        return exosnap::engine::OpusFrameDuration::Ms20;
    if (n == QStringLiteral("10ms"))
        return exosnap::engine::OpusFrameDuration::Ms10;
    if (n == QStringLiteral("5ms"))
        return exosnap::engine::OpusFrameDuration::Ms5;
    if (n == QStringLiteral("2.5ms"))
        return exosnap::engine::OpusFrameDuration::Ms2_5;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// TOML helpers — safe node readers with defaults
// ---------------------------------------------------------------------------

// Read a string from a toml node, returning default_val when missing or
// wrong type.
std::string TomlStr(const toml::node_view<const toml::node>& node, std::string_view default_val = "") {
    if (const auto* s = node.as_string())
        return **s;
    return std::string(default_val);
}

bool TomlBool(const toml::node_view<const toml::node>& node, bool default_val = false) {
    if (const auto* b = node.as_boolean())
        return **b;
    return default_val;
}

int64_t TomlInt(const toml::node_view<const toml::node>& node, int64_t default_val = 0) {
    if (const auto* i = node.as_integer())
        return **i;
    return default_val;
}

double TomlFloat(const toml::node_view<const toml::node>& node, double default_val = 0.0) {
    if (const auto* f = node.as_floating_point())
        return **f;
    // Also accept integer nodes (no decimal in TOML) — convert silently.
    if (const auto* i = node.as_integer())
        return static_cast<double>(**i);
    return default_val;
}

// ---------------------------------------------------------------------------
// Per-item TOML serialization helpers
// ---------------------------------------------------------------------------

// A StableDisplayId round-trips as its own sub-table. A missing sub-table (older
// pre-v25 file) simply yields an empty() identity — "no stored preference".
toml::table StableDisplayIdToToml(const StableDisplayId& id) {
    toml::table t;
    t.emplace("device_path", id.device_path);
    t.emplace("edid_vendor", id.edid_vendor);
    t.emplace("edid_product", static_cast<int64_t>(id.edid_product));
    t.emplace("serial", id.serial);
    t.emplace("friendly_name", id.friendly_name);
    t.emplace("gdi_name", id.gdi_name);
    t.emplace("seq_hint", static_cast<int64_t>(id.seq_hint));
    return t;
}

StableDisplayId StableDisplayIdFromToml(const toml::node_view<const toml::node>& node) {
    StableDisplayId id;
    id.device_path = TomlStr(node["device_path"]);
    id.edid_vendor = TomlStr(node["edid_vendor"]);
    id.edid_product = static_cast<uint32_t>(TomlInt(node["edid_product"], 0));
    id.serial = TomlStr(node["serial"]);
    id.friendly_name = TomlStr(node["friendly_name"]);
    id.gdi_name = TomlStr(node["gdi_name"]);
    id.seq_hint = static_cast<int>(TomlInt(node["seq_hint"], 0));
    return id;
}

// Serializes the config body shared by every stored preset AND the [live]
// table — capture/output/video/audio/webcam/countdown. No id/name here: those
// are preset-only identity, not part of the config.
template <typename Enum> std::string EnumText(Enum value, std::initializer_list<const char*> names) {
    const auto index = static_cast<size_t>(value);
    if (index >= names.size())
        throw std::invalid_argument("Unknown audio enum value");
    return *(names.begin() + index);
}

template <typename Enum>
Enum ReadEnum(const toml::node_view<const toml::node>& node, std::initializer_list<const char*> names,
              Enum fallback = {}) {
    if (!node)
        return fallback;
    const auto text = node.value<std::string>();
    size_t index = 0;
    for (const auto* name : names) {
        if (text && *text == name)
            return static_cast<Enum>(index);
        ++index;
    }
    throw std::invalid_argument("Unknown audio enum value");
}

template <typename Id> Id ReadId(const toml::node_view<const toml::node>& node) {
    auto id = engine::FromUuid<Id>(TomlStr(node));
    if (!id)
        throw std::invalid_argument("Invalid audio identity");
    return *id;
}

engine::MicChannelMode ReadAudioChannelMode(const toml::node_view<const toml::node>& node) {
    if (!node)
        return engine::MicChannelMode::Auto;
    const auto channel = MicChannelModeFromString(QString::fromStdString(TomlStr(node)));
    if (!channel)
        throw std::invalid_argument("Unknown logical audio channel mode");
    return *channel;
}

double ReadAudioFloat(const toml::node_view<const toml::node>& node, double fallback) {
    if (node && !node.is_integer() && !node.is_floating_point())
        throw std::invalid_argument("Invalid audio numeric parameter");
    return TomlFloat(node, fallback);
}

bool ReadAudioBool(const toml::node_view<const toml::node>& node, bool fallback) {
    if (node && !node.is_boolean())
        throw std::invalid_argument("Invalid audio boolean parameter");
    return TomlBool(node, fallback);
}

toml::table BindingToToml(const engine::AudioSourceBinding& binding) {
    toml::table table;
    table.insert("kind", EnumText(binding.kind, {"PlaybackEndpoint", "MicrophoneEndpoint", "CaptureTargetProcess",
                                                 "IndependentProcess", "LegacyExcludeTarget"}));
    table.insert("follow_default", binding.follow_default);
    table.insert("endpoint_role", EnumText(binding.endpoint_role, {"console", "multimedia", "communications"}));
    table.insert("endpoint_id", binding.endpoint_id);
    if (binding.process) {
        toml::table process;
        process.insert("pid", static_cast<int64_t>(binding.process->process_id));
        process.insert("creation_time", std::to_string(binding.process->creation_time));
        process.insert("identity_hint", binding.process->identity_hint);
        table.insert("process", std::move(process));
    }
    return table;
}

engine::AudioSourceBinding BindingFromToml(const toml::node_view<const toml::node>& node) {
    if (!node.is_table())
        throw std::invalid_argument("Audio source binding is missing");
    engine::AudioSourceBinding binding;
    binding.kind = ReadEnum<engine::AudioBindingKind>(node["kind"],
                                                      {"PlaybackEndpoint", "MicrophoneEndpoint", "CaptureTargetProcess",
                                                       "IndependentProcess", "LegacyExcludeTarget"});
    binding.follow_default = ReadAudioBool(node["follow_default"], true);
    binding.endpoint_role = ReadEnum<engine::AudioEndpointRole>(
        node["endpoint_role"], {"console", "multimedia", "communications"}, engine::AudioEndpointRole::Multimedia);
    binding.endpoint_id = TomlStr(node["endpoint_id"]);
    if (node["process"].is_table()) {
        engine::ProcessInstanceIdentity process;
        const auto pid = TomlInt(node["process"]["pid"], 0);
        if (pid <= 0 || pid > UINT32_MAX)
            throw std::invalid_argument("Invalid audio process identity");
        process.process_id = static_cast<uint32_t>(pid);
        const auto text = TomlStr(node["process"]["creation_time"]);
        size_t parsed = 0;
        process.creation_time = std::stoull(text, &parsed);
        if (parsed != text.size() || process.creation_time == 0)
            throw std::invalid_argument("Invalid audio process creation time");
        process.identity_hint = TomlStr(node["process"]["identity_hint"]);
        binding.process = process;
    }
    if (binding.kind == engine::AudioBindingKind::IndependentProcess && !binding.process)
        throw std::invalid_argument("Independent audio source process identity is missing");
    if (binding.kind == engine::AudioBindingKind::IndependentProcess)
        binding.process_selection_confirmed = false;
    return binding;
}

toml::table DspToToml(const engine::MicDspConfig& dsp) {
    return toml::table{{"hpf_enabled", dsp.hpf_enabled},        {"hpf_cutoff_hz", double(dsp.hpf_cutoff_hz)},
                       {"gate_enabled", dsp.gate_enabled},      {"gate_threshold_db", double(dsp.gate_threshold_db)},
                       {"agc_enabled", dsp.agc_enabled},        {"agc_target_db", double(dsp.agc_target_db)},
                       {"rnnoise_enabled", dsp.rnnoise_enabled}};
}

engine::MicDspConfig DspFromToml(const toml::node_view<const toml::node>& node) {
    return {ReadAudioBool(node["hpf_enabled"], false),    float(ReadAudioFloat(node["hpf_cutoff_hz"], 80)),
            ReadAudioBool(node["gate_enabled"], false),   float(ReadAudioFloat(node["gate_threshold_db"], -45)),
            ReadAudioBool(node["agc_enabled"], false),    float(ReadAudioFloat(node["agc_target_db"], -18)),
            ReadAudioBool(node["rnnoise_enabled"], false)};
}

toml::table IntentToToml(const engine::AudioIntent& intent) {
    using namespace engine;
    toml::table table;
    const auto common = [&](const auto& value) {
        toml::array monitor;
        for (const auto& id : value.default_monitor_track_ids)
            monitor.push_back(ToUuid(id));
        table.insert("default_monitor_track_ids", std::move(monitor));
        table.insert("monitor_selection_origin", EnumText(value.monitor_selection_origin, {"default", "user"}));
        table.insert("limiter",
                     toml::table{{"enabled", value.limiter.enabled}, {"ceiling_db", double(value.limiter.ceiling_db)}});
    };
    if (const auto* legacy = std::get_if<LegacyRows25Intent>(&intent)) {
        table.insert("kind", "LegacyRows25");
        table.insert("namespace", ToUuid(legacy->id_namespace));
        table.insert("microphone_binding", BindingToToml(legacy->microphone_binding));
        table.insert("microphone_channel_mode", MicChannelModeToString(legacy->microphone_channel_mode).toStdString());
        table.insert("microphone_dsp", DspToToml(legacy->microphone_dsp));
        table.insert("microphone_gain_linear", double(legacy->microphone_gain_linear));
        toml::array rows;
        for (const auto& row : legacy->rows) {
            rows.push_back(toml::table{{"row_id", ToUuid(row.row_id)},
                                       {"source_id", ToUuid(row.source_id)},
                                       {"anchor_track_id", ToUuid(row.anchor_track_id)},
                                       {"kind", AudioSourceKindToString(row.row.kind).toStdString()},
                                       {"enabled", row.row.enabled},
                                       {"merge", row.row.merge_with_above},
                                       {"gain_db", double(row.row.gain_db)},
                                       {"muted", row.row.muted},
                                       {"name_kind", EnumText(row.name_kind, {"automatic", "custom"})},
                                       {"name", row.name},
                                       {"role", EnumText(row.role, {"standard", "stem", "mix"})},
                                       {"record_enabled", row.record_enabled}});
        }
        table.insert("rows", std::move(rows));
        common(*legacy);
    } else {
        const auto& graph = std::get<TrackGraph1Intent>(intent);
        table.insert("kind", "TrackGraph1");
        toml::array sources, tracks, routes;
        for (const auto& source : graph.sources) {
            toml::table item{{"id", ToUuid(source.id)},
                             {"name", source.name},
                             {"binding", BindingToToml(source.binding)},
                             {"channel_mode", MicChannelModeToString(source.channel_mode).toStdString()},
                             {"dsp", DspToToml(source.dsp)},
                             {"post_dsp_gain_linear", double(source.post_dsp_gain_linear)},
                             {"participation", source.participation},
                             {"muted", source.muted}};
            if (source.legacy_row_id)
                item.insert("legacy_row_id", ToUuid(*source.legacy_row_id));
            sources.push_back(std::move(item));
        }
        for (const auto& track : graph.tracks)
            tracks.push_back(toml::table{{"id", ToUuid(track.id)},
                                         {"order", int64_t(track.order)},
                                         {"name_kind", EnumText(track.name_kind, {"automatic", "custom"})},
                                         {"name", track.name},
                                         {"record_enabled", track.record_enabled},
                                         {"role", EnumText(track.role, {"standard", "stem", "mix"})}});
        for (const auto& route : graph.routes)
            routes.push_back(toml::table{{"id", ToUuid(route.id)},
                                         {"source_id", ToUuid(route.source_id)},
                                         {"track_id", ToUuid(route.track_id)},
                                         {"gain_db", double(route.gain_db)},
                                         {"muted", route.muted},
                                         {"enabled", route.enabled}});
        table.insert("sources", std::move(sources));
        table.insert("tracks", std::move(tracks));
        table.insert("routes", std::move(routes));
        common(graph);
    }
    return table;
}

engine::AudioIntent IntentFromToml(const toml::node_view<const toml::node>& node) {
    using namespace engine;
    const auto common = [&](auto& value) {
        if (auto* ids = node["default_monitor_track_ids"].as_array())
            for (const auto& id : *ids)
                value.default_monitor_track_ids.push_back(ReadId<AudioTrackId>(toml::node_view<const toml::node>{id}));
        value.monitor_selection_origin =
            ReadEnum<MonitorSelectionOrigin>(node["monitor_selection_origin"], {"default", "user"});
        value.limiter = {ReadAudioBool(node["limiter"]["enabled"], true),
                         float(ReadAudioFloat(node["limiter"]["ceiling_db"], 0))};
    };
    if (TomlStr(node["kind"]) == "LegacyRows25") {
        LegacyRows25Intent legacy;
        legacy.id_namespace = ReadId<PresetNamespaceId>(node["namespace"]);
        legacy.microphone_binding = BindingFromToml(node["microphone_binding"]);
        if (legacy.microphone_binding.kind != AudioBindingKind::MicrophoneEndpoint)
            throw std::invalid_argument("Legacy microphone binding has wrong kind");
        legacy.microphone_channel_mode = ReadAudioChannelMode(node["microphone_channel_mode"]);
        legacy.microphone_dsp = DspFromToml(node["microphone_dsp"]);
        legacy.microphone_gain_linear = float(ReadAudioFloat(node["microphone_gain_linear"], 1));
        const auto* rows = node["rows"].as_array();
        if (!rows)
            throw std::invalid_argument("Legacy audio rows are missing");
        for (const auto& value : *rows) {
            const auto* item = value.as_table();
            if (!item)
                throw std::invalid_argument("Invalid legacy row table");
            LegacyAudioRow row;
            row.row_id = ReadId<LegacyRowId>((*item)["row_id"]);
            row.source_id = ReadId<AudioSourceId>((*item)["source_id"]);
            row.anchor_track_id = ReadId<AudioTrackId>((*item)["anchor_track_id"]);
            const auto kind = AudioSourceKindFromString(QString::fromStdString(TomlStr((*item)["kind"])));
            if (!kind)
                throw std::invalid_argument("Unknown legacy source kind");
            row.row = {*kind, ReadAudioBool((*item)["enabled"], true), ReadAudioBool((*item)["merge"], false),
                       float(ReadAudioFloat((*item)["gain_db"], 0)), ReadAudioBool((*item)["muted"], false)};
            row.name_kind = ReadEnum<AudioTrackNameKind>((*item)["name_kind"], {"automatic", "custom"});
            row.name = TomlStr((*item)["name"]);
            row.role = ReadEnum<AudioTrackRole>((*item)["role"], {"standard", "stem", "mix"});
            row.record_enabled = ReadAudioBool((*item)["record_enabled"], true);
            legacy.rows.push_back(row);
        }
        common(legacy);
        auto validated = MaterializeLegacyIntent(legacy, AudioEnvironmentSnapshot{true});
        if (!validated.succeeded())
            throw std::invalid_argument(validated.error()->context);
        return legacy;
    }
    if (TomlStr(node["kind"]) != "TrackGraph1")
        throw std::invalid_argument("Unknown audio intent contract");
    TrackGraph1Intent graph;
    const auto parse_array = [&](const char* key, const auto& parse) {
        const auto* array = node[key].as_array();
        if (!array)
            throw std::invalid_argument("Audio graph array is missing");
        for (const auto& value : *array) {
            const auto* item = value.as_table();
            if (!item)
                throw std::invalid_argument("Invalid audio graph table");
            parse(*item);
        }
    };
    parse_array("sources", [&](const toml::table& item) {
        AudioSourceSpec source;
        source.id = ReadId<AudioSourceId>(item["id"]);
        if (item["legacy_row_id"])
            source.legacy_row_id = ReadId<LegacyRowId>(item["legacy_row_id"]);
        source.name = TomlStr(item["name"]);
        source.binding = BindingFromToml(item["binding"]);
        source.channel_mode = ReadAudioChannelMode(item["channel_mode"]);
        source.dsp = DspFromToml(item["dsp"]);
        source.post_dsp_gain_linear = float(ReadAudioFloat(item["post_dsp_gain_linear"], 1));
        source.participation = ReadAudioBool(item["participation"], true);
        source.muted = ReadAudioBool(item["muted"], false);
        graph.sources.push_back(source);
    });
    parse_array("tracks", [&](const toml::table& item) {
        AudioTrackSpec track;
        track.id = ReadId<AudioTrackId>(item["id"]);
        const auto order = TomlInt(item["order"], -1);
        if (order < 0 || order > UINT32_MAX)
            throw std::invalid_argument("Invalid audio track order");
        track.order = uint32_t(order);
        track.name_kind = ReadEnum<AudioTrackNameKind>(item["name_kind"], {"automatic", "custom"});
        track.name = TomlStr(item["name"]);
        track.role = ReadEnum<AudioTrackRole>(item["role"], {"standard", "stem", "mix"});
        track.record_enabled = ReadAudioBool(item["record_enabled"], true);
        graph.tracks.push_back(track);
    });
    parse_array("routes", [&](const toml::table& item) {
        graph.routes.push_back({ReadId<AudioRouteId>(item["id"]), ReadId<AudioSourceId>(item["source_id"]),
                                ReadId<AudioTrackId>(item["track_id"]), float(ReadAudioFloat(item["gain_db"], 0)),
                                ReadAudioBool(item["muted"], false), ReadAudioBool(item["enabled"], true)});
    });
    common(graph);
    const auto valid = ValidateTrackGraph1Intent(graph);
    if (!valid.succeeded())
        throw std::invalid_argument(valid.error()->context);
    return graph;
}

void MergeKnown(toml::table& destination, const toml::table& replacement, const toml::table* before = nullptr) {
    if (before) {
        for (const auto& [key, value] : *before)
            if (!replacement.contains(key))
                destination.erase(key);
    }
    for (const auto& [key, value] : replacement) {
        const auto* prior = before ? before->get(key) : nullptr;
        if (prior && toml::node_view<const toml::node>{*prior} == toml::node_view<const toml::node>{value})
            continue;
        auto* current = destination.get(key);
        if (current && current->is_table() && value.is_table()) {
            MergeKnown(*current->as_table(), *value.as_table(), prior ? prior->as_table() : nullptr);
        } else if (current && current->is_array() && value.is_array()) {
            toml::array merged;
            const auto* old_array = current->as_array();
            const auto* prior_array = prior ? prior->as_array() : nullptr;
            size_t ordinal = 0;
            std::map<std::string, size_t> object_occurrences;
            for (const auto& next : *value.as_array()) {
                if (!next.is_table()) {
                    merged.push_back(next);
                    ++ordinal;
                    continue;
                }
                const auto& next_table = *next.as_table();
                const auto object_id = TomlStr(next_table["id"], TomlStr(next_table["row_id"]));
                const size_t occurrence = object_occurrences[object_id]++;
                const toml::table* old = nullptr;
                const toml::table* old_known = nullptr;
                const auto find = [&](const toml::array* array) -> const toml::table* {
                    if (!array)
                        return nullptr;
                    size_t matching = 0;
                    for (size_t i = 0; i < array->size(); ++i) {
                        const auto* candidate = (*array)[i].as_table();
                        if (candidate && (object_id.empty() ? i == ordinal
                                                            : TomlStr((*candidate)["id"],
                                                                      TomlStr((*candidate)["row_id"])) == object_id &&
                                                                  matching++ == occurrence))
                            return candidate;
                    }
                    return nullptr;
                };
                old = find(old_array);
                old_known = find(prior_array);
                toml::table item = old ? *old : toml::table{};
                MergeKnown(item, next_table, old_known);
                merged.push_back(std::move(item));
                ++ordinal;
            }
            destination.insert_or_assign(key, std::move(merged));
        } else {
            destination.insert_or_assign(key, value);
        }
    }
}

toml::table LegacyVisualKnownFields(const WebcamSettings& wc, const GamepadOverlaySettings& pad) {
    toml::table tbl;

    tbl.emplace("gamepad", toml::table{{"enabled", pad.enabled},
                                       {"output_visible", pad.output_visible},
                                       {"device", pad.device},
                                       {"layout", pad.layout >= 12 ? pad.layout + 1 : pad.layout},
                                       {"glass", pad.glass},
                                       {"glow", pad.glow},
                                       {"opacity", static_cast<double>(pad.opacity)},
                                       {"x", static_cast<double>(pad.x)},
                                       {"y", static_cast<double>(pad.y)},
                                       {"width", static_cast<double>(pad.width)},
                                       {"height", static_cast<double>(pad.height)}});

    // --- Webcam ---

    toml::table wc_tbl;
    wc_tbl.emplace("enabled", wc.enabled);
    wc_tbl.emplace("output_visible", wc.output_visible);
    wc_tbl.emplace("device_id", wc.device_id);
    wc_tbl.emplace("width", static_cast<int64_t>(wc.width));
    wc_tbl.emplace("height", static_cast<int64_t>(wc.height));
    wc_tbl.emplace("fps", static_cast<int64_t>(wc.fps));
    wc_tbl.emplace("overlay_x", static_cast<double>(wc.overlay.x_norm));
    wc_tbl.emplace("overlay_y", static_cast<double>(wc.overlay.y_norm));
    wc_tbl.emplace("overlay_w", static_cast<double>(wc.overlay.w_norm));
    wc_tbl.emplace("overlay_h", static_cast<double>(wc.overlay.h_norm));
    wc_tbl.emplace("overlay_user_placed", wc.overlay_user_placed);
    wc_tbl.emplace("aspect_ratio_locked", wc.aspect_ratio_locked);
    wc_tbl.emplace("mirror", wc.mirror);
    wc_tbl.emplace("opacity", static_cast<double>(wc.opacity));

    toml::table ck_tbl;
    ck_tbl.emplace("enabled", wc.chroma_key.enabled);
    ck_tbl.emplace("color_mode", WebcamChromaKeyColorModeToString(wc.chroma_key.color_mode).toStdString());
    ck_tbl.emplace("custom_r", static_cast<int64_t>(wc.chroma_key.custom_r));
    ck_tbl.emplace("custom_g", static_cast<int64_t>(wc.chroma_key.custom_g));
    ck_tbl.emplace("custom_b", static_cast<int64_t>(wc.chroma_key.custom_b));
    ck_tbl.emplace("tolerance", static_cast<double>(wc.chroma_key.tolerance));
    ck_tbl.emplace("softness", static_cast<double>(wc.chroma_key.softness));
    ck_tbl.emplace("spill", static_cast<double>(wc.chroma_key.spill_reduction));
    wc_tbl.emplace("chroma_key", std::move(ck_tbl));

    // Only the controls the user set; a missing key means "as the camera has it".
    toml::table controls_tbl;
    for (const WebcamControlSetting& control : wc.controls) {
        toml::table control_tbl;
        control_tbl.emplace("auto", control.automatic);
        control_tbl.emplace("value", static_cast<int64_t>(control.value));
        controls_tbl.emplace(std::string(WebcamControlKey(control.control)), std::move(control_tbl));
    }
    wc_tbl.emplace("controls", std::move(controls_tbl));

    tbl.emplace("webcam", std::move(wc_tbl));

    return tbl;
}

void RemoveKnownFields(toml::table& original, const toml::table& known) {
    for (const auto& [key, value] : known) {
        auto* current = original.get(key);
        if (current && current->is_table() && value.is_table()) {
            RemoveKnownFields(*current->as_table(), *value.as_table());
            if (current->as_table()->empty())
                original.erase(key);
        } else {
            original.erase(key);
        }
    }
}

std::optional<engine::EngineError> InvalidKnownVisualSettings(const VisualSceneConfig& scene) {
    for (const auto& source : scene.sources) {
        if (source.settings_version != 1)
            continue;
        if (source.type_id == "org.exosnap.webcam/camera") {
            const auto projected = ProjectWebcamSettings(source.settings);
            if (!projected.succeeded())
                return *projected.error();
        } else if (source.type_id == "org.exosnap.gamepad/controller") {
            const auto projected = ProjectGamepadSettings(source.settings);
            if (!projected.succeeded())
                return *projected.error();
        }
    }
    return std::nullopt;
}

toml::table ConfigToToml(const RecordingPresetConfig& config) {
    if ((config.audio_read_only || config.visual_read_only) && config.raw_document)
        return config.raw_document->original;
    toml::table tbl;

    // --- Capture ---
    const auto& cap = config.capture;
    toml::table cap_tbl;
    cap_tbl.emplace("kind", PresetCaptureKindToString(cap.kind).toStdString());
    cap_tbl.emplace("display_id", StableDisplayIdToToml(cap.display_id));
    cap_tbl.emplace("window_key", cap.window_key);
    cap_tbl.emplace("has_region", cap.has_region);
    cap_tbl.emplace("region_display_id", StableDisplayIdToToml(cap.region_display_id));
    cap_tbl.emplace("region_x_norm", static_cast<double>(cap.region_x_norm));
    cap_tbl.emplace("region_y_norm", static_cast<double>(cap.region_y_norm));
    cap_tbl.emplace("region_w_norm", static_cast<double>(cap.region_w_norm));
    cap_tbl.emplace("region_h_norm", static_cast<double>(cap.region_h_norm));
    tbl.emplace("capture", std::move(cap_tbl));

    // --- Output ---
    const auto& out = config.output;
    toml::table out_tbl;
    out_tbl.emplace("folder", QString::fromStdWString(out.output_folder.wstring()).toStdString());
    out_tbl.emplace("naming_pattern", QString::fromStdWString(out.naming_pattern).toStdString());
    out_tbl.emplace("container", ContainerToString(out.container).toStdString());
    out_tbl.emplace("video_codec", VideoCodecToString(out.video_codec).toStdString());
    out_tbl.emplace("bit_depth", VideoBitDepthToString(out.bit_depth).toStdString());
    out_tbl.emplace("chroma_subsampling", ChromaSubsamplingToString(out.chroma_subsampling).toStdString());
    out_tbl.emplace("color_range", ColorRangeToString(out.color_range).toStdString());
    out_tbl.emplace("nvenc_preset", NvencPresetToString(out.nvenc_preset).toStdString());
    const auto& tuning = out.nvenc_tuning;
    toml::table nvenc;
    nvenc.emplace("bframes", static_cast<int64_t>(tuning.bframes));
    nvenc.emplace("b_ref_mode", tuning.b_ref_mode == exosnap::engine::NvencBRefMode::Each     ? "each"
                                : tuning.b_ref_mode == exosnap::engine::NvencBRefMode::Middle ? "middle"
                                                                                              : "off");
    nvenc.emplace("lookahead", tuning.lookahead);
    nvenc.emplace("lookahead_policy",
                  out.nvenc_lookahead_policy == capability::NvencLookaheadPolicy::Auto ? "auto" : "explicit");
    nvenc.emplace("lookahead_depth", static_cast<int64_t>(tuning.lookahead_depth));
    nvenc.emplace("spatial_aq", tuning.spatial_aq);
    nvenc.emplace("temporal_aq", tuning.temporal_aq);
    nvenc.emplace("multipass", tuning.multipass == exosnap::engine::NvencMultipass::QuarterResolution ? "quarter"
                               : tuning.multipass == exosnap::engine::NvencMultipass::FullResolution  ? "full"
                                                                                                      : "single");
    out_tbl.emplace("nvenc", std::move(nvenc));
    out_tbl.emplace("hdr_mode", HdrModeToString(out.hdr_mode).toStdString());
    out_tbl.emplace("audio_codec", AudioCodecToString(out.audio_codec).toStdString());
    out_tbl.emplace("resolution_mode", OutputResolutionModeToString(out.resolution.mode).toStdString());
    out_tbl.emplace("custom_width", static_cast<int64_t>(out.resolution.custom_width));
    out_tbl.emplace("custom_height", static_cast<int64_t>(out.resolution.custom_height));
    out_tbl.emplace("fit_mode", OutputFitModeToString(out.resolution.fit).toStdString());
    out_tbl.emplace("split_mode", SplitRecordingModeToString(out.split.mode).toStdString());
    out_tbl.emplace("split_custom_minutes", static_cast<int64_t>(out.split.custom_minutes));
    out_tbl.emplace("split_size_mode", SplitSizeModeToString(out.split.size_mode).toStdString());
    out_tbl.emplace("split_custom_size_mb", static_cast<int64_t>(out.split.custom_size_mb));
    tbl.emplace("output", std::move(out_tbl));

    // --- Video ---
    const auto& vid = config.video;
    toml::table vid_tbl;
    vid_tbl.emplace("cq", static_cast<int64_t>(vid.cq));
    vid_tbl.emplace("rate_control", RateControlModeToString(vid.rate_control).toStdString());
    vid_tbl.emplace("bitrate_kbps", static_cast<int64_t>(vid.bitrate_kbps));
    vid_tbl.emplace("cfr", vid.cfr);
    vid_tbl.emplace("frame_pacing", static_cast<int64_t>(static_cast<int>(vid.frame_pacing)));
    vid_tbl.emplace("capture_cursor", vid.capture_cursor);
    vid_tbl.emplace("frame_rate_num", static_cast<int64_t>(vid.frame_rate_num));
    vid_tbl.emplace("frame_rate_den", static_cast<int64_t>(vid.frame_rate_den));
    // Encoder-device preference. Additive fields: files without them keep the
    // Auto default. The boot-scoped LUID is deliberately not persisted; the
    // fingerprint is the PCI identity plus display context.
    vid_tbl.emplace("encoder_device", EncoderDeviceModeToString(vid.encoder_device.mode).toStdString());
    vid_tbl.emplace("encoder_device_vendor_id", static_cast<int64_t>(vid.encoder_device.device.vendor_id));
    vid_tbl.emplace("encoder_device_id", static_cast<int64_t>(vid.encoder_device.device.device_id));
    vid_tbl.emplace("encoder_device_subsystem_id", static_cast<int64_t>(vid.encoder_device.device.subsystem_id));
    vid_tbl.emplace("encoder_device_name", vid.encoder_device.device.name);
    tbl.emplace("video", std::move(vid_tbl));

    // --- Audio ---
    const auto& aud = config.audio;
    toml::table aud_tbl;
    aud_tbl.emplace("target_kind", CaptureTargetKindToString(aud.target_kind).toStdString());
    aud_tbl.emplace("mic_channel_mode", MicChannelModeToString(aud.mic_channel_mode).toStdString());
    aud_tbl.emplace("selected_mic_device_id",
                    aud.selected_mic_device_id.has_value() ? *aud.selected_mic_device_id : std::string());
    aud_tbl.emplace("mic_gain_linear", static_cast<double>(aud.mic_gain_linear));
    aud_tbl.emplace("has_window_pid", aud.selected_window_pid.has_value());
    aud_tbl.emplace("window_pid",
                    static_cast<int64_t>(aud.selected_window_pid.has_value() ? aud.selected_window_pid.value() : 0u));
    aud_tbl.emplace("audio_bitrate_kbps", static_cast<int64_t>(aud.audio_bitrate_kbps));
    aud_tbl.emplace("opus_frame_duration", OpusFrameDurationToString(aud.opus_frame_duration).toStdString());
    aud_tbl.emplace("opus_complexity", static_cast<int64_t>(aud.opus_complexity));
    // Brickwall limiter (Audio v2 — 0.6.0).
    aud_tbl.emplace("limiter_enabled", aud.limiter_enabled);
    aud_tbl.emplace("limiter_ceiling_db", static_cast<double>(aud.limiter_ceiling_db));
    // A/V clock slaving (H-3).
    aud_tbl.emplace("clock_slaving_enabled", aud.clock_slaving_enabled);
    // Microphone high-pass filter (Audio v2 — 0.6.0).
    aud_tbl.emplace("mic_hpf_enabled", aud.mic_hpf_enabled);
    aud_tbl.emplace("mic_hpf_cutoff_hz", static_cast<double>(aud.mic_hpf_cutoff_hz));
    // Microphone noise gate (Audio v2 — 0.6.0).
    aud_tbl.emplace("mic_gate_enabled", aud.mic_gate_enabled);
    aud_tbl.emplace("mic_gate_threshold_db", static_cast<double>(aud.mic_gate_threshold_db));
    // Microphone automatic gain control (Audio v2 — 0.6.0).
    aud_tbl.emplace("mic_agc_enabled", aud.mic_agc_enabled);
    aud_tbl.emplace("mic_agc_target_db", static_cast<double>(aud.mic_agc_target_db));
    // Microphone RNNoise neural noise suppression (Audio v2 — 0.6.0). Bool only.
    aud_tbl.emplace("mic_rnnoise_enabled", aud.mic_rnnoise_enabled);
    // Channel / sample-format model.
    aud_tbl.emplace("audio_sample_rate", static_cast<int64_t>(aud.audio_sample_rate));
    aud_tbl.emplace("audio_channels", static_cast<int64_t>(aud.audio_channels));
    aud_tbl.emplace("audio_bit_depth", static_cast<int64_t>(aud.audio_bit_depth));
    aud_tbl.emplace("pcm_float", aud.audio_pcm_float);
    aud_tbl.emplace("flac_compression_level", static_cast<int64_t>(aud.flac_compression_level));

    const engine::AudioIntent intent = config.audio_intent.value_or(engine::AudioIntent{
        CreateLegacyAudioIntent(SanitizePresetConfig(config).audio, engine::NewId<engine::PresetNamespaceId>())});
    aud_tbl.emplace("intent", IntentToToml(intent));
    tbl.emplace("audio", std::move(aud_tbl));

    const auto visual = WriteVisualScene(config.visual_scene);
    if (!visual.succeeded())
        throw std::invalid_argument(visual.error()->context);
    tbl.emplace("visual", *visual.value());
    // --- Countdown ---
    tbl.emplace("countdown_seconds", static_cast<int64_t>(config.countdown_seconds));

    if (config.raw_document) {
        auto merged = config.raw_document->original;
        MergeKnown(merged, tbl, &config.raw_document->known);
        if (!merged["audio"].is_table())
            merged.insert_or_assign("audio", toml::table{});
        auto* audio_table = merged["audio"].as_table();
        if (!(*audio_table)["intent"])
            audio_table->insert("intent", IntentToToml(intent));
        audio_table->erase("sources");
        return merged;
    }
    return tbl;
}

// A stored preset is just an id + name wrapped around a config body.
toml::table PresetToToml(const RecordingPreset& preset) {
    toml::table tbl = ConfigToToml(preset.config);
    tbl.emplace("id", preset.id);
    tbl.emplace("name", preset.name);
    return tbl;
}

// Parses the config body shared by every stored preset AND the [live] table.
// Field-wise: a missing or wrong-typed key leaves that field at its model
// default instead of failing the whole parse.
bool HasLegacyPilotShape(const VisualSceneConfig& scene) {
    if (scene.sources.size() != 2 || scene.items.size() != 2)
        return false;
    for (const auto type : {"org.exosnap.webcam/camera", "org.exosnap.gamepad/controller"}) {
        const auto source = std::find_if(scene.sources.begin(), scene.sources.end(),
                                         [&](const auto& entry) { return entry.type_id == type; });
        if (source == scene.sources.end() || source->settings_version != 1 ||
            std::count_if(scene.items.begin(), scene.items.end(),
                          [&](const auto& item) { return item.source == source->id; }) != 1)
            return false;
    }
    return true;
}

// Legacy snapshots need one shared identity template so equal saved/live values remain equal.
engine::Outcome<VisualSceneConfig> LoadLegacyVisualIdentities(const toml::table& doc) {
    const auto selected = TomlStr(doc["selected_id"]);
    if (selected.empty())
        return MakeDefaultPreset().config.visual_scene;
    for (const auto& preset : MakeBuiltInPresets()) {
        if (preset.id == selected)
            return preset.config.visual_scene;
    }
    if (const auto* presets = doc["presets"].as_array()) {
        for (const auto& entry : *presets) {
            const auto* table = entry.as_table();
            if (!table || QString::fromStdString(TomlStr((*table)["id"])).trimmed().toStdString() != selected)
                continue;
            if (const auto* visual = (*table)["visual"].as_table()) {
                auto scene = ReadVisualScene(*visual);
                if (scene.succeeded() && HasLegacyPilotShape(*scene.value()))
                    return std::move(*scene.value());
            }
            return MigrateLegacyVisualConfig({}, {});
        }
    }
    return MakeDefaultPreset().config.visual_scene;
}

RecordingPresetConfig ConfigFromToml(const toml::table& tbl,
                                     const VisualSceneConfig* legacy_visual_identities = nullptr) {
    RecordingPresetConfig config;

    // --- Capture ---
    auto& cap = config.capture;
    {
        const auto kind = PresetCaptureKindFromString(QString::fromStdString(TomlStr(tbl["capture"]["kind"])));
        cap.kind = kind.value_or(PresetCaptureKind::Display);
    }
    cap.display_id = StableDisplayIdFromToml(tbl["capture"]["display_id"]);
    cap.window_key = TomlStr(tbl["capture"]["window_key"]);
    cap.has_region = TomlBool(tbl["capture"]["has_region"], false);
    cap.region_display_id = StableDisplayIdFromToml(tbl["capture"]["region_display_id"]);
    cap.region_x_norm = static_cast<float>(TomlFloat(tbl["capture"]["region_x_norm"], 0.0));
    cap.region_y_norm = static_cast<float>(TomlFloat(tbl["capture"]["region_y_norm"], 0.0));
    cap.region_w_norm = static_cast<float>(TomlFloat(tbl["capture"]["region_w_norm"], 0.0));
    cap.region_h_norm = static_cast<float>(TomlFloat(tbl["capture"]["region_h_norm"], 0.0));

    // --- Output ---
    auto& out = config.output;
    {
        const std::string folder = TomlStr(tbl["output"]["folder"]);
        if (!folder.empty()) {
            out.output_folder = std::filesystem::path(QString::fromStdString(folder).toStdWString());
        }
    }
    {
        const std::string pat = TomlStr(tbl["output"]["naming_pattern"]);
        if (!pat.empty()) {
            out.naming_pattern = QString::fromStdString(pat).toStdWString();
        }
    }
    {
        const auto c = ContainerFromString(QString::fromStdString(TomlStr(tbl["output"]["container"])));
        if (c.has_value())
            out.container = *c;
    }
    {
        const auto c = VideoCodecFromString(QString::fromStdString(TomlStr(tbl["output"]["video_codec"])));
        if (c.has_value())
            out.video_codec = *c;
    }
    {
        const auto bd = VideoBitDepthFromString(QString::fromStdString(TomlStr(tbl["output"]["bit_depth"])));
        if (bd.has_value())
            out.bit_depth = *bd;
    }
    {
        // Additive field — missing key (older preset files) leaves out.chroma_subsampling
        // at its struct default (Cs420). No schema bump needed.
        const auto cs =
            ChromaSubsamplingFromString(QString::fromStdString(TomlStr(tbl["output"]["chroma_subsampling"])));
        if (cs.has_value())
            out.chroma_subsampling = *cs;
    }
    {
        const auto cr = ColorRangeFromString(QString::fromStdString(TomlStr(tbl["output"]["color_range"])));
        if (cr.has_value())
            out.color_range = *cr;
    }
    {
        // NVENC-PRESET-R1: additive field — missing key (older preset files) leaves
        // out.nvenc_preset at its struct default (P4). No schema bump needed.
        const auto np = NvencPresetFromString(QString::fromStdString(TomlStr(tbl["output"]["nvenc_preset"])));
        if (np.has_value())
            out.nvenc_preset = *np;
    }
    {
        auto& tuning = out.nvenc_tuning;
        const auto nvenc = tbl["output"]["nvenc"];
        const int64_t bframes = TomlInt(nvenc["bframes"], 0);
        if (bframes >= 0 && bframes <= UINT32_MAX)
            tuning.bframes = static_cast<uint32_t>(bframes);
        const std::string b_ref = TomlStr(nvenc["b_ref_mode"]);
        if (b_ref == "each")
            tuning.b_ref_mode = exosnap::engine::NvencBRefMode::Each;
        else if (b_ref == "middle")
            tuning.b_ref_mode = exosnap::engine::NvencBRefMode::Middle;
        out.nvenc_lookahead_policy = TomlStr(nvenc["lookahead_policy"]) == "auto"
                                         ? capability::NvencLookaheadPolicy::Auto
                                         : capability::NvencLookaheadPolicy::Explicit;
        tuning.lookahead = TomlBool(nvenc["lookahead"]);
        const int64_t depth = TomlInt(nvenc["lookahead_depth"], 16);
        if (depth >= 1 && depth <= 31)
            tuning.lookahead_depth = static_cast<uint32_t>(depth);
        tuning.spatial_aq = TomlBool(nvenc["spatial_aq"]);
        tuning.temporal_aq = TomlBool(nvenc["temporal_aq"]);
        const std::string multipass = TomlStr(nvenc["multipass"]);
        if (multipass == "quarter")
            tuning.multipass = exosnap::engine::NvencMultipass::QuarterResolution;
        else if (multipass == "full")
            tuning.multipass = exosnap::engine::NvencMultipass::FullResolution;
    }
    {
        // A missing/invalid key (schema-20-and-older files, which reset before
        // reaching here anyway — see kPresetSchemaVersion — or a hand-edited/
        // corrupt value) leaves out.hdr_mode at its struct default (TonemapSdr).
        const auto hm = HdrModeFromString(QString::fromStdString(TomlStr(tbl["output"]["hdr_mode"])));
        if (hm.has_value())
            out.hdr_mode = *hm;
    }
    {
        const auto c = AudioCodecFromString(QString::fromStdString(TomlStr(tbl["output"]["audio_codec"])));
        if (c.has_value())
            out.audio_codec = *c;
    }
    {
        const auto m =
            OutputResolutionModeFromString(QString::fromStdString(TomlStr(tbl["output"]["resolution_mode"])));
        if (m.has_value())
            out.resolution.mode = *m;
    }
    {
        const int64_t w = TomlInt(tbl["output"]["custom_width"], 0);
        const int64_t h = TomlInt(tbl["output"]["custom_height"], 0);
        if (w >= 0 && h >= 0) {
            out.resolution.custom_width = static_cast<uint32_t>(w);
            out.resolution.custom_height = static_cast<uint32_t>(h);
        }
    }
    {
        const auto fit = OutputFitModeFromString(QString::fromStdString(TomlStr(tbl["output"]["fit_mode"])));
        if (fit.has_value())
            out.resolution.fit = *fit;
    }
    {
        const auto sm = SplitRecordingModeFromString(QString::fromStdString(TomlStr(tbl["output"]["split_mode"])));
        if (sm.has_value())
            out.split.mode = *sm;
        const int64_t minutes = TomlInt(tbl["output"]["split_custom_minutes"], 30);
        if (minutes > 0)
            out.split.custom_minutes = static_cast<uint32_t>(minutes);
        const auto ssm = SplitSizeModeFromString(QString::fromStdString(TomlStr(tbl["output"]["split_size_mode"])));
        if (ssm.has_value())
            out.split.size_mode = *ssm;
        const int64_t size_mb = TomlInt(tbl["output"]["split_custom_size_mb"], 2048);
        if (size_mb > 0)
            out.split.custom_size_mb = static_cast<uint32_t>(size_mb);
    }

    // --- Video ---
    auto& vid = config.video;
    {
        const int64_t cq = TomlInt(tbl["video"]["cq"], static_cast<int64_t>(vid.cq));
        if (cq >= exosnap::engine::kCqMin && cq <= exosnap::engine::kCqMax)
            vid.cq = static_cast<uint32_t>(cq);
    }
    {
        const auto rc = RateControlModeFromString(QString::fromStdString(TomlStr(tbl["video"]["rate_control"])));
        if (rc.has_value())
            vid.rate_control = *rc;
    }
    {
        const int64_t bk = TomlInt(tbl["video"]["bitrate_kbps"], 20000);
        if (bk > 0)
            vid.bitrate_kbps = static_cast<uint32_t>(bk);
    }
    // cfr / capture_cursor: only override when the key is present.
    if (tbl["video"]["cfr"]) {
        vid.cfr = TomlBool(tbl["video"]["cfr"], true);
    }
    if (tbl["video"]["capture_cursor"]) {
        vid.capture_cursor = TomlBool(tbl["video"]["capture_cursor"], true);
    }
    {
        const int64_t num = TomlInt(tbl["video"]["frame_rate_num"], 60);
        const int64_t den = TomlInt(tbl["video"]["frame_rate_den"], 1);
        if (num > 0 && den > 0) {
            vid.frame_rate_num = static_cast<uint32_t>(num);
            vid.frame_rate_den = static_cast<uint32_t>(den);
        }
    }
    // CFR frame pacing. Default 0 = Smooth; out-of-range clamped by SanitizePresetConfig.
    vid.frame_pacing = static_cast<exosnap::engine::FramePacingMode>(TomlInt(tbl["video"]["frame_pacing"], 0));
    {
        // Additive: a missing key leaves the Auto default. An explicit entry
        // with no PCI vendor cannot match any adapter and stays explicit, so
        // the resolver reports it as absent instead of binding another GPU.
        const auto mode = EncoderDeviceModeFromString(QString::fromStdString(TomlStr(tbl["video"]["encoder_device"])));
        if (mode.has_value()) {
            vid.encoder_device.mode = *mode;
        }
        const int64_t vendor_id = TomlInt(tbl["video"]["encoder_device_vendor_id"], 0);
        const int64_t device_id = TomlInt(tbl["video"]["encoder_device_id"], 0);
        const int64_t subsystem_id = TomlInt(tbl["video"]["encoder_device_subsystem_id"], 0);
        if (vendor_id > 0)
            vid.encoder_device.device.vendor_id = static_cast<uint32_t>(vendor_id);
        if (device_id > 0)
            vid.encoder_device.device.device_id = static_cast<uint32_t>(device_id);
        if (subsystem_id > 0)
            vid.encoder_device.device.subsystem_id = static_cast<uint32_t>(subsystem_id);
        vid.encoder_device.device.name = TomlStr(tbl["video"]["encoder_device_name"]);
    }

    // --- Audio ---
    auto& aud = config.audio;
    {
        const auto k = CaptureTargetKindFromString(QString::fromStdString(TomlStr(tbl["audio"]["target_kind"])));
        if (k.has_value())
            aud.target_kind = *k;
    }
    {
        const auto m = MicChannelModeFromString(QString::fromStdString(TomlStr(tbl["audio"]["mic_channel_mode"])));
        if (m.has_value())
            aud.mic_channel_mode = *m;
    }
    {
        const std::string mic_dev =
            QString::fromStdString(TomlStr(tbl["audio"]["selected_mic_device_id"])).trimmed().toStdString();
        if (mic_dev.empty()) {
            aud.selected_mic_device_id = std::nullopt;
        } else {
            aud.selected_mic_device_id = mic_dev;
        }
    }
    {
        const double gain = TomlFloat(tbl["audio"]["mic_gain_linear"], 1.0);
        aud.mic_gain_linear = static_cast<float>(gain);
    }
    {
        const bool has_pid = TomlBool(tbl["audio"]["has_window_pid"], false);
        if (has_pid) {
            const int64_t pid = TomlInt(tbl["audio"]["window_pid"], 0);
            if (pid > 0) {
                aud.selected_window_pid = static_cast<uint32_t>(pid);
            } else {
                aud.selected_window_pid = std::nullopt;
            }
        } else {
            aud.selected_window_pid = std::nullopt;
        }
    }
    // Audio encoding params.
    {
        const int64_t bk = TomlInt(tbl["audio"]["audio_bitrate_kbps"], 160);
        aud.audio_bitrate_kbps = (bk >= 0) ? static_cast<uint32_t>(bk) : 160u;
    }
    {
        const auto fd =
            OpusFrameDurationFromString(QString::fromStdString(TomlStr(tbl["audio"]["opus_frame_duration"])));
        aud.opus_frame_duration = fd.value_or(exosnap::engine::OpusFrameDuration::Ms20);
    }
    {
        const int64_t cplx = TomlInt(tbl["audio"]["opus_complexity"], 10);
        aud.opus_complexity = (cplx >= 0 && cplx <= 10) ? static_cast<int>(cplx) : 10;
    }
    // Brickwall limiter (Audio v2 — 0.6.0). Older presets default to enabled /
    // 0.0 dBFS (no behavior change vs the previous hard clip at full scale).
    {
        aud.limiter_enabled = TomlBool(tbl["audio"]["limiter_enabled"], true);
        aud.limiter_ceiling_db = static_cast<float>(TomlFloat(tbl["audio"]["limiter_ceiling_db"], 0.0));
    }
    // A/V clock slaving (H-3). Missing key => default on (sync before bit-exactness);
    // pre-1.0, no migration.
    {
        aud.clock_slaving_enabled = TomlBool(tbl["audio"]["clock_slaving_enabled"], true);
    }
    // Microphone high-pass filter (Audio v2 — 0.6.0). Older presets default to
    // disabled / 80 Hz (no behavior change vs unfiltered mic capture).
    {
        aud.mic_hpf_enabled = TomlBool(tbl["audio"]["mic_hpf_enabled"], false);
        aud.mic_hpf_cutoff_hz = static_cast<float>(TomlFloat(tbl["audio"]["mic_hpf_cutoff_hz"], 80.0));
    }
    // Microphone noise gate (Audio v2 — 0.6.0). Older presets default to disabled
    // / -45 dB (no behavior change vs ungated mic capture).
    {
        aud.mic_gate_enabled = TomlBool(tbl["audio"]["mic_gate_enabled"], false);
        aud.mic_gate_threshold_db = static_cast<float>(TomlFloat(tbl["audio"]["mic_gate_threshold_db"], -45.0));
    }
    // Microphone automatic gain control (Audio v2 — 0.6.0). Older presets default
    // to disabled / -18 dB (no behavior change vs un-AGC'd mic capture).
    {
        aud.mic_agc_enabled = TomlBool(tbl["audio"]["mic_agc_enabled"], false);
        aud.mic_agc_target_db = static_cast<float>(TomlFloat(tbl["audio"]["mic_agc_target_db"], -18.0));
    }
    // Microphone RNNoise neural noise suppression (Audio v2 — 0.6.0). Older
    // presets default to disabled (no behavior change vs unsuppressed capture).
    {
        aud.mic_rnnoise_enabled = TomlBool(tbl["audio"]["mic_rnnoise_enabled"], false);
    }
    // Channel / sample-format model. Older presets default to
    // 48000 Hz / stereo / 16-bit / level 5 (no behavior change vs previous fixed values).
    {
        const int64_t sr = TomlInt(tbl["audio"]["audio_sample_rate"], 48000);
        aud.audio_sample_rate = (sr == 44100 || sr == 48000 || sr == 96000) ? static_cast<uint32_t>(sr) : 48000u;

        const int64_t ch = TomlInt(tbl["audio"]["audio_channels"], 2);
        aud.audio_channels = (ch == 1 || ch == 2) ? static_cast<uint32_t>(ch) : 2u;

        const int64_t bd = TomlInt(tbl["audio"]["audio_bit_depth"], 16);
        aud.audio_bit_depth = (bd == 16 || bd == 24 || bd == 32) ? static_cast<uint32_t>(bd) : 16u;

        // Float-PCM: older presets (schema < 24) have no "pcm_float" key and
        // default to false (no behavior change). Cross-field consistency
        // (Pcm-only, requires bit_depth==32) is repaired by
        // RecordingPreset.cpp's SanitizePresetConfig, not here.
        aud.audio_pcm_float = TomlBool(tbl["audio"]["pcm_float"], false);

        const int64_t fl = TomlInt(tbl["audio"]["flac_compression_level"], 5);
        aud.flac_compression_level = (fl >= 0 && fl <= 8) ? static_cast<int>(fl) : 5;
    }
    // Audio source rows — array-of-tables [[audio.sources]]
    {
        aud.source_rows.clear();
        if (const auto* sources_node = tbl["audio"]["sources"].as_array()) {
            for (const auto& elem : *sources_node) {
                if (const auto* row_tbl = elem.as_table()) {
                    const auto kind = AudioSourceKindFromString(QString::fromStdString(TomlStr((*row_tbl)["kind"])));
                    if (!kind.has_value())
                        continue;
                    exosnap::engine::AudioSourceRow row;
                    row.kind = *kind;
                    row.enabled = TomlBool((*row_tbl)["enabled"], true);
                    row.merge_with_above = TomlBool((*row_tbl)["merge"], false);
                    // Audio v2 (0.6.0): per-row gain + mute. Older presets that
                    // lack these keys default to 0 dB / not muted (no behavior change).
                    row.gain_db = static_cast<float>(TomlFloat((*row_tbl)["gain_db"], 0.0));
                    row.muted = TomlBool((*row_tbl)["muted"], false);
                    aud.source_rows.push_back(row);
                }
            }
        }
    }

    // --- Webcam ---
    GamepadOverlaySettings pad;
    pad.enabled = TomlBool(tbl["gamepad"]["enabled"], false);
    pad.output_visible = TomlBool(tbl["gamepad"]["output_visible"], true);
    pad.device = TomlStr(tbl["gamepad"]["device"]);
    // Preserve an invalid sentinel so sanitization chooses the generic fallback.
    pad.layout = static_cast<int>(std::clamp<int64_t>(TomlInt(tbl["gamepad"]["layout"], -1), -1,
                                                      static_cast<int64_t>(kGamepadOverlayArtworkIds.size()) + 1));
    if (pad.layout == 12)
        pad.layout = 2;
    else if (pad.layout > 12)
        --pad.layout;
    pad.glass = TomlBool(tbl["gamepad"]["glass"], false);
    pad.glow = TomlBool(tbl["gamepad"]["glow"], false);
    pad.opacity = static_cast<float>(TomlFloat(tbl["gamepad"]["opacity"], 1));
    pad.x = static_cast<float>(TomlFloat(tbl["gamepad"]["x"], 0.70));
    pad.y = static_cast<float>(TomlFloat(tbl["gamepad"]["y"], 0.65));
    pad.width = static_cast<float>(TomlFloat(tbl["gamepad"]["width"], 0.25));
    pad.height = static_cast<float>(TomlFloat(tbl["gamepad"]["height"], 0.30));
    pad = SanitizeGamepadOverlaySettings(std::move(pad));

    WebcamSettings wc;
    wc.enabled = TomlBool(tbl["webcam"]["enabled"], false);
    wc.output_visible = TomlBool(tbl["webcam"]["output_visible"], true);
    wc.device_id = TomlStr(tbl["webcam"]["device_id"]);
    wc.width = static_cast<int>(TomlInt(tbl["webcam"]["width"], 1280));
    wc.height = static_cast<int>(TomlInt(tbl["webcam"]["height"], 720));
    wc.fps = static_cast<int>(TomlInt(tbl["webcam"]["fps"], 30));
    wc.overlay.x_norm = static_cast<float>(TomlFloat(tbl["webcam"]["overlay_x"], 0.0));
    wc.overlay.y_norm = static_cast<float>(TomlFloat(tbl["webcam"]["overlay_y"], 0.0));
    wc.overlay.w_norm = static_cast<float>(TomlFloat(tbl["webcam"]["overlay_w"], 0.25));
    wc.overlay.h_norm = static_cast<float>(TomlFloat(tbl["webcam"]["overlay_h"], 0.25));
    wc.overlay_user_placed = TomlBool(tbl["webcam"]["overlay_user_placed"], false);
    wc.aspect_ratio_locked = TomlBool(tbl["webcam"]["aspect_ratio_locked"], true);
    wc.mirror = TomlBool(tbl["webcam"]["mirror"], false);
    wc.opacity = static_cast<float>(TomlFloat(tbl["webcam"]["opacity"], 1.0));
    wc.chroma_key.enabled = TomlBool(tbl["webcam"]["chroma_key"]["enabled"], false);
    {
        const auto m = WebcamChromaKeyColorModeFromString(
            QString::fromStdString(TomlStr(tbl["webcam"]["chroma_key"]["color_mode"])));
        if (m.has_value())
            wc.chroma_key.color_mode = *m;
    }
    wc.chroma_key.custom_r = static_cast<uint8_t>(TomlInt(tbl["webcam"]["chroma_key"]["custom_r"], 0));
    wc.chroma_key.custom_g = static_cast<uint8_t>(TomlInt(tbl["webcam"]["chroma_key"]["custom_g"], 255));
    wc.chroma_key.custom_b = static_cast<uint8_t>(TomlInt(tbl["webcam"]["chroma_key"]["custom_b"], 0));
    wc.chroma_key.tolerance = static_cast<float>(TomlFloat(tbl["webcam"]["chroma_key"]["tolerance"], 0.40));
    wc.chroma_key.softness = static_cast<float>(TomlFloat(tbl["webcam"]["chroma_key"]["softness"], 0.15));
    wc.chroma_key.spill_reduction = static_cast<float>(TomlFloat(tbl["webcam"]["chroma_key"]["spill"], 0.30));
    wc.controls.clear();
    if (const toml::table* controls_tbl = tbl["webcam"]["controls"].as_table()) {
        for (const auto& [key, node] : *controls_tbl) {
            const std::optional<WebcamControl> control = WebcamControlFromKey(key.str());
            if (!control.has_value() || !node.is_table())
                continue;
            WebcamControlSetting setting;
            setting.control = *control;
            const toml::node_view<const toml::node> entry{node};
            setting.automatic = TomlBool(entry["auto"], false);
            setting.value = static_cast<long>(TomlInt(entry["value"], 0));
            wc.controls.push_back(setting);
        }
    }

    // --- Countdown ---
    config.countdown_seconds = static_cast<int>(TomlInt(tbl["countdown_seconds"], 0));

    try {
        if (tbl["audio"]["intent"]) {
            config.audio_intent = IntentFromToml(tbl["audio"]["intent"]);
            if (const auto* legacy = std::get_if<engine::LegacyRows25Intent>(&*config.audio_intent))
                ProjectLegacyAudioIntent(*legacy, config.audio);
            else
                ProjectNativeAudioIntent(std::get<engine::TrackGraph1Intent>(*config.audio_intent), config.audio);
        } else {
            if (tbl["audio"]["sources"] && !tbl["audio"]["sources"].is_array())
                throw std::invalid_argument("Legacy audio source array has an unsupported type");
            if (const auto* rows = tbl["audio"]["sources"].as_array()) {
                if (rows->size() != config.audio.source_rows.size())
                    throw std::invalid_argument("Unknown legacy audio source semantics");
            }
            config = SanitizePresetConfig(std::move(config));
            std::ostringstream identity_text;
            identity_text << tbl;
            const auto identity_string = identity_text.str();
            const auto hash =
                QCryptographicHash::hash(QByteArray::fromStdString(identity_string), QCryptographicHash::Sha256);
            engine::PresetNamespaceId id_namespace;
            for (size_t i = 0; i < id_namespace.bytes.size(); ++i)
                id_namespace.bytes[i] = static_cast<uint8_t>(hash[static_cast<qsizetype>(i)]);
            id_namespace.bytes[6] = (id_namespace.bytes[6] & 0x0f) | 0x80;
            id_namespace.bytes[8] = (id_namespace.bytes[8] & 0x3f) | 0x80;
            config.audio_intent = CreateLegacyAudioIntent(config.audio, id_namespace);
        }
    } catch (const std::exception& error) {
        config.audio_read_only = true;
        config.audio_validation_error = error.what();
    }
    const bool legacy_visual = !tbl.contains("visual");
    if (legacy_visual || tbl["visual"].is_table()) {
        auto visual = legacy_visual
                          ? (legacy_visual_identities ? ProjectLegacyVisualConfig(wc, pad, *legacy_visual_identities)
                                                      : MigrateLegacyVisualConfig(wc, pad))
                          : ReadVisualScene(*tbl["visual"].as_table());
        if (visual.succeeded()) {
            if (const auto invalid = InvalidKnownVisualSettings(*visual.value()))
                visual = *invalid;
        }
        if (visual.succeeded()) {
            config.visual_scene = std::move(*visual.value());
            if (legacy_visual) {
                if (const auto* controls = tbl["webcam"]["controls"].as_table()) {
                    auto preserved = *controls;
                    MergeKnown(preserved, *config.visual_scene.sources[0].settings["controls"].as_table());
                    config.visual_scene.sources[0].settings.insert_or_assign("controls", std::move(preserved));
                }
            }
        } else {
            config.visual_read_only = true;
            config.visual_validation_error = visual.error()->context;
        }
    } else {
        config.visual_read_only = true;
        config.visual_validation_error = "Visual configuration must be a table";
    }
    auto raw = std::make_shared<PresetRawDocument>();
    raw->original = tbl;
    if (!config.visual_read_only) {
        RemoveKnownFields(raw->original, LegacyVisualKnownFields(wc, pad));
        if (legacy_visual)
            raw->original.insert_or_assign("visual", *WriteVisualScene(config.visual_scene).value());
    }
    if (!tbl["audio"]["intent"] && config.audio_intent && !config.audio_read_only) {
        auto intent_table = IntentToToml(*config.audio_intent);
        if (auto* old_rows = tbl["audio"]["sources"].as_array()) {
            auto* new_rows = intent_table["rows"].as_array();
            for (size_t ordinal = 0; new_rows && ordinal < old_rows->size() && ordinal < new_rows->size(); ++ordinal) {
                if (const auto* original_row = (*old_rows)[ordinal].as_table()) {
                    auto merged_row = *original_row;
                    MergeKnown(merged_row, *(*new_rows)[ordinal].as_table());
                    (*new_rows)[ordinal].as_table()->operator=(std::move(merged_row));
                }
            }
        }
        if (auto* original_audio = raw->original["audio"].as_table())
            original_audio->insert_or_assign("intent", std::move(intent_table));
    }
    if (!config.audio_read_only && !config.visual_read_only)
        raw->known = ConfigToToml(config);
    config.raw_document = std::move(raw);
    return config;
}

// Parse a single TOML preset table into a RecordingPreset.
// Returns nullopt if the item is malformed (empty id).
std::optional<RecordingPreset> PresetFromToml(const toml::table& tbl,
                                              const VisualSceneConfig* legacy_visual_identities = nullptr) {
    RecordingPreset preset;

    preset.id = QString::fromStdString(TomlStr(tbl["id"])).trimmed().toStdString();
    if (preset.id.empty()) {
        return std::nullopt; // Malformed — skip.
    }
    preset.name = TomlStr(tbl["name"]);
    preset.config = ConfigFromToml(tbl, legacy_visual_identities);

    return preset;
}

// ---------------------------------------------------------------------------
// Serialize a document to a UTF-8 string (toml++ << operator).
// ---------------------------------------------------------------------------

std::string TomlDocToString(const toml::table& doc) {
    std::ostringstream oss;
    oss << doc;
    return oss.str();
}

// ---------------------------------------------------------------------------
// Atomic write: serialise `doc` and write via QSaveFile.
// Returns true on success; on failure sets *err (if non-null) and returns false.
// ---------------------------------------------------------------------------

bool WriteTomlAtomic(const toml::table& doc, const QString& path, QString* err,
                     const std::optional<QByteArray>* original = nullptr) {
    const std::string toml_str = TomlDocToString(doc);

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (err)
            *err = QStringLiteral("Could not open file for writing: %1").arg(path);
        return false;
    }
    const QByteArray bytes = QByteArray::fromStdString(toml_str);
    if (file.write(bytes) != bytes.size()) {
        if (err)
            *err = QStringLiteral("Failed to write preset data to: %1").arg(path);
        file.cancelWriting();
        return false;
    }
    if (original) {
        QFile current(path);
        const bool exists = QFileInfo::exists(path);
        if (exists != original->has_value() ||
            (exists && (!current.open(QIODevice::ReadOnly) || current.readAll() != **original ||
                        current.error() != QFileDevice::NoError))) {
            if (err)
                *err = QStringLiteral("Preset file changed before commit. Reload before saving.");
            file.cancelWriting();
            return false;
        }
        current.close();
    }
    if (!file.commit()) {
        if (err)
            *err = QStringLiteral("Failed to commit preset file (atomic rename): %1").arg(path);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Parse a TOML file non-throwingly.
// Returns an empty optional on any parse error; sets *parse_failed.
//
// Note: toml++ uses exceptions by default on MSVC (TOML_EXCEPTIONS=1).
// When exceptions are enabled, toml::parse_result IS toml::table, and
// toml::parse_file throws toml::parse_error on failure instead of returning
// a discriminated union.  We always wrap in try/catch for robustness.
// ---------------------------------------------------------------------------

std::optional<toml::table> ParseTomlFile(const QString& path, bool* parse_failed) {
    *parse_failed = false;
    try {
        return toml::parse_file(path.toStdString());
    } catch (const toml::parse_error&) {
        *parse_failed = true;
        return std::nullopt;
    } catch (...) {
        *parse_failed = true;
        return std::nullopt;
    }
}

bool IsProtectedDocument(const toml::table& doc) {
    if (doc["schema_version"] && (!doc["schema_version"].is_integer() || TomlInt(doc["schema_version"], -1) < 0))
        return true;
    const auto version = TomlInt(doc["schema_version"], -1);
    return version > kPresetSchemaVersion || (version >= 26 && TomlStr(doc["audio_contract"]) != kAudioContract) ||
           (version == kPresetSchemaVersion && TomlStr(doc["visual_contract"]) != kVisualContract);
}

bool EnsureOriginalBackup(const QString& path, int64_t version, QString* error) {
    QFile original(path);
    if (!original.open(QIODevice::ReadOnly)) {
        if (error)
            *error = original.errorString();
        return false;
    }
    const auto bytes = original.readAll();
    if (original.error() != QFileDevice::NoError) {
        if (error)
            *error = original.errorString();
        return false;
    }
    const auto hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    QFile backup(path + QStringLiteral(".schema%1.%2.bak").arg(version).arg(QString::fromLatin1(hash)));
    if (backup.exists()) {
        if (backup.open(QIODevice::ReadOnly) && backup.readAll() == bytes)
            return true;
        if (error)
            *error = QStringLiteral("Original backup exists with different or unreadable bytes.");
        return false;
    }
    if (!backup.open(QIODevice::WriteOnly | QIODevice::NewOnly) || backup.write(bytes) != bytes.size() ||
        !backup.flush()) {
        if (error)
            *error = backup.errorString();
        return false;
    }
    return true;
}

// A first run (no file yet) is not a repair — there is nothing to fix.
PersistedPresetState MakeFirstRunState() {
    PersistedPresetState state;
    state.selected_id = std::string(kDefaultPresetId);
    return state;
}

} // namespace

// ---------------------------------------------------------------------------
// RecordingPresetStore — constructors
// ---------------------------------------------------------------------------

RecordingPresetStore::RecordingPresetStore() {
    const QString config_dir = settings::ResolveAppConfigDir();
    if (!config_dir.isEmpty()) {
        QDir().mkpath(config_dir);
        file_path_ = QDir(config_dir).filePath(QStringLiteral("presets.toml"));
    } else {
        file_path_ = QStringLiteral("presets.toml");
    }
}

RecordingPresetStore::RecordingPresetStore(QString file_path) : file_path_(std::move(file_path)) {
}

// ---------------------------------------------------------------------------
// Load
// ---------------------------------------------------------------------------

PersistedPresetState RecordingPresetStore::Load() const {
    if (file_path_.isEmpty()) {
        return MakeFirstRunState();
    }

    // No file yet (first run) — nothing to repair.
    if (!QFileInfo::exists(file_path_)) {
        return MakeFirstRunState();
    }

    bool parse_failed = false;
    const auto maybe_doc = ParseTomlFile(file_path_, &parse_failed);
    if (!maybe_doc.has_value()) {
        PersistedPresetState state;
        state.selected_id = std::string(kDefaultPresetId);
        state.read_only = true;
        state.validation_error = "Unsupported or unparseable preset syntax";
        state.repaired = true; // Unparseable file — nothing survived.
        return state;
    }
    const toml::table& doc = *maybe_doc;
    const bool protected_document = IsProtectedDocument(doc);
    QString backup_error;
    if (protected_document)
        EnsureOriginalBackup(file_path_, TomlInt(doc["schema_version"], -1), &backup_error);

    // A schema mismatch alone is a routine version re-stamp, not a repair —
    // every field still parses cleanly and nothing is discarded. `repaired`
    // instead tracks whether an item actually had to be dropped below.
    const int64_t schema_version = TomlInt(doc["schema_version"], -1);
    // Files at or below this schema carry the targeted color-range
    // rewrite on top of the ordinary field-wise repair (see RecordingPreset.h).
    const bool migrate_color_range = (schema_version >= 0 && schema_version <= kPresetSchemaColorRangeMigratedThrough);

    const auto legacy_visual_identities = LoadLegacyVisualIdentities(doc);
    if (!legacy_visual_identities.succeeded()) {
        PersistedPresetState state;
        state.selected_id = std::string(kDefaultPresetId);
        state.read_only = true;
        state.validation_error = legacy_visual_identities.error()->context;
        return state;
    }

    bool item_dropped = false;
    std::vector<RecordingPreset> accepted;
    std::set<std::string> seen_ids;

    // preset.default used to be an ordinary, editable preset before built-in
    // presets existed; every pre-upgrade presets.toml still carries one. It is
    // captured here (first occurrence wins) so its configuration can become
    // the live config below when the file predates [live] entirely — instead
    // of being silently discarded like the other three built-in ids, which no
    // released version ever wrote.
    std::optional<RecordingPresetConfig> carried_over_default_config;

    if (const toml::array* presets_arr = doc["presets"].as_array()) {
        for (const auto& elem : *presets_arr) {
            const auto* item_tbl = elem.as_table();
            if (!item_tbl) {
                item_dropped = true; // Malformed item — not even a table.
                continue;
            }
            const auto maybe = PresetFromToml(*item_tbl, &*legacy_visual_identities.value());
            if (!maybe.has_value()) {
                item_dropped = true; // Malformed item — skip.
                continue;
            }
            const RecordingPreset& raw = *maybe;
            if (raw.id.empty()) {
                item_dropped = true;
                continue;
            }
            if (IsBuiltInPresetId(raw.id)) {
                if (raw.id == kDefaultPresetId && !carried_over_default_config.has_value()) {
                    carried_over_default_config = raw.config;
                }
                continue; // Built-ins are code-defined — never loaded from disk.
            }
            if (seen_ids.count(raw.id) > 0) {
                item_dropped = true; // Duplicate id — drop later occurrence.
                continue;
            }
            seen_ids.insert(raw.id);
            RecordingPreset sanitized = SanitizePreset(raw);
            // under schema <=19 "full" was the materialized old code
            // default — never an informed user choice (the colour-range combo
            // had a hydration bug and always displayed "Full (PC)" regardless
            // of the stored value). Rewrite it to the new Limited default; an
            // explicit "limited" is kept.
            if (migrate_color_range && sanitized.config.output.color_range == capability::ColorRange::Full) {
                sanitized.config.output.color_range = capability::ColorRange::Limited;
            }
            accepted.push_back(std::move(sanitized));
        }
    }

    // Shared by both the [live] table and the preset.default carry-over below
    // — one path applies the color-range migration and sanitization
    // to a parsed config, regardless of which table it came from.
    const auto migrate_and_sanitize_live = [&](RecordingPresetConfig cfg) {
        if (migrate_color_range && cfg.output.color_range == capability::ColorRange::Full) {
            cfg.output.color_range = capability::ColorRange::Limited;
        }
        return SanitizePresetConfig(std::move(cfg));
    };

    std::optional<RecordingPresetConfig> live;
    if (const toml::table* live_tbl = doc["live"].as_table()) {
        live = migrate_and_sanitize_live(ConfigFromToml(*live_tbl, &*legacy_visual_identities.value()));
    } else if (carried_over_default_config.has_value()) {
        // No [live] table: this is a pre-rework file. Its preset.default entry
        // (captured above) becomes the live config, once — the entry itself
        // does not survive into the new file, and this is not a repair since
        // nothing the user would notice was lost.
        live = migrate_and_sanitize_live(*carried_over_default_config);
    }

    // Repair selected_id: keep it if it names a built-in (always present) or a
    // surviving user preset; otherwise fall back to the built-in Default. The
    // registry re-repairs this independently, but the store keeps its own
    // contract self-consistent.
    std::string selected_id = TomlStr(doc["selected_id"]);
    const bool selected_is_builtin = IsBuiltInPresetId(selected_id);
    const bool selected_in_user_list =
        std::any_of(accepted.begin(), accepted.end(), [&](const RecordingPreset& p) { return p.id == selected_id; });
    if (!selected_is_builtin && !selected_in_user_list) {
        selected_id = std::string(kDefaultPresetId);
    }

    PersistedPresetState state;
    state.user_presets = std::move(accepted);
    state.selected_id = std::move(selected_id);
    state.live = std::move(live);
    state.read_only = protected_document || (state.live && state.live->visual_read_only);
    if (state.live && state.live->visual_read_only)
        state.validation_error = state.live->visual_validation_error;
    for (const auto& preset : state.user_presets) {
        if (preset.config.visual_read_only) {
            state.read_only = true;
            state.validation_error = preset.config.visual_validation_error;
            break;
        }
    }
    if (protected_document) {
        state.validation_error =
            backup_error.isEmpty() ? "Unknown preset schema, audio contract or visual contract requires explicit import"
                                   : backup_error.toStdString();
        const auto protect_visual = [&](RecordingPresetConfig& config) {
            config.visual_read_only = true;
            config.visual_validation_error = state.validation_error;
        };
        if (state.live)
            protect_visual(*state.live);
        for (auto& preset : state.user_presets)
            protect_visual(preset.config);
    }
    state.repaired = item_dropped;
    return state;
}

// ---------------------------------------------------------------------------
// Save
// ---------------------------------------------------------------------------

bool RecordingPresetStore::Save(const std::vector<RecordingPreset>& presets, const std::string& selected_id,
                                const RecordingPresetConfig& live, QString* err) const {
    if (file_path_.isEmpty()) {
        return true; // Nothing to persist — not a failure.
    }

    const QFileInfo info(file_path_);
    if (!QDir().mkpath(info.absolutePath())) {
        if (err)
            *err = QStringLiteral("Could not create parent directory: %1").arg(info.absolutePath());
        return false;
    }

    QLockFile lock(file_path_ + QStringLiteral(".lock"));
    if (!lock.tryLock(0)) {
        if (err)
            *err = QStringLiteral("Preset file is being updated by another writer.");
        return false;
    }
    std::optional<QByteArray> original_bytes;
    if (QFileInfo::exists(file_path_)) {
        QFile file(file_path_);
        if (!file.open(QIODevice::ReadOnly)) {
            if (err)
                *err = file.errorString();
            return false;
        }
        original_bytes = file.readAll();
        if (file.error() != QFileDevice::NoError) {
            if (err)
                *err = file.errorString();
            return false;
        }
    }
    const auto validate_visual = [&](const RecordingPresetConfig& config) {
        if (config.visual_read_only) {
            if (err)
                *err = QString::fromStdString(config.visual_validation_error);
            return false;
        }
        if (const auto invalid = InvalidKnownVisualSettings(config.visual_scene)) {
            if (err)
                *err = QString::fromStdString(invalid->context);
            return false;
        }
        const auto written = WriteVisualScene(config.visual_scene);
        if (!written.succeeded() && err)
            *err = QString::fromStdString(written.error()->context);
        return written.succeeded();
    };
    if (!validate_visual(live))
        return false;
    for (const auto& preset : presets)
        if (!IsBuiltInPresetId(preset.id) && !validate_visual(preset.config))
            return false;

    std::optional<toml::table> existing;
    if (original_bytes) {
        try {
            existing = toml::parse(original_bytes->toStdString());
        } catch (const toml::parse_error&) {
            if (err)
                *err = QStringLiteral("Preset file contains unsupported syntax.");
            return false;
        }
        if (!existing || IsProtectedDocument(*existing)) {
            if (err)
                *err = QStringLiteral(
                    "Preset file is read-only: unknown schema, audio contract, visual contract or unsupported syntax.");
            return false;
        }
        const auto version = TomlInt(std::as_const(*existing)["schema_version"], -1);
        if (version < kPresetSchemaVersion && !EnsureOriginalBackup(file_path_, version, err))
            return false;
    }
    if (live.audio_read_only) {
        if (err)
            *err = QString::fromStdString(live.audio_validation_error);
        return false;
    }
    toml::table doc;
    doc.emplace("visual_contract", std::string(kVisualContract));
    doc.emplace("audio_contract", std::string(kAudioContract));
    doc.emplace("schema_version", static_cast<int64_t>(kPresetSchemaVersion));
    doc.emplace("selected_id", selected_id);
    doc.emplace("live", ConfigToToml(live));

    toml::array presets_arr;
    for (const auto& preset : presets) {
        if (IsBuiltInPresetId(preset.id))
            continue; // Built-ins are code-defined — never written to disk.
        presets_arr.push_back(PresetToToml(preset));
    }
    if (existing) {
        if (const auto* originals = (*existing)["presets"].as_array()) {
            std::map<std::string, size_t> original_ids;
            std::map<std::string, size_t> written_ids;
            for (const auto& item : presets_arr)
                if (const auto* table = item.as_table())
                    ++written_ids[TomlStr((*table)["id"])];
            for (const auto& original : *originals) {
                const auto* table = original.as_table();
                if (!table) {
                    presets_arr.push_back(original);
                    continue;
                }
                const auto legacy_visual_identities = MakeDefaultVisualScene();
                const auto parsed = PresetFromToml(*table, &legacy_visual_identities);
                const size_t ordinal = parsed ? ++original_ids[parsed->id] : 0;
                const bool duplicate = ordinal > 1;
                if (!parsed || ((parsed->config.audio_read_only || duplicate) && written_ids[parsed->id] < ordinal)) {
                    presets_arr.push_back(original);
                    if (parsed)
                        ++written_ids[parsed->id];
                }
            }
        }
    }
    doc.emplace("presets", std::move(presets_arr));

    if (existing) {
        auto merged = *existing;
        for (const auto& [key, value] : doc)
            merged.insert_or_assign(key, value);
        doc = std::move(merged);
    }
    return WriteTomlAtomic(doc, file_path_, err, &original_bytes);
}

// ---------------------------------------------------------------------------
// FilePath
// ---------------------------------------------------------------------------

const QString& RecordingPresetStore::FilePath() const {
    return file_path_;
}

// ---------------------------------------------------------------------------
// ExportPresetToFile
// ---------------------------------------------------------------------------

bool RecordingPresetStore::ExportPresetToFile(const RecordingPreset& preset, const QString& path, QString* err) {
    if (path.isEmpty()) {
        if (err)
            *err = QStringLiteral("Export path is empty.");
        return false;
    }

    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) {
        if (err)
            *err = QStringLiteral("Could not create parent directory: %1").arg(info.absolutePath());
        return false;
    }

    toml::table doc;
    doc.emplace("visual_contract", std::string(kVisualContract));
    doc.emplace("audio_contract", std::string(kAudioContract));
    doc.emplace("schema_version", static_cast<int64_t>(kPresetSchemaVersion));
    if (preset.config.visual_read_only) {
        if (err)
            *err = QString::fromStdString(preset.config.visual_validation_error);
        return false;
    }
    if (const auto invalid = InvalidKnownVisualSettings(preset.config.visual_scene)) {
        if (err)
            *err = QString::fromStdString(invalid->context);
        return false;
    }
    const auto visual = WriteVisualScene(preset.config.visual_scene);
    if (!visual.succeeded()) {
        if (err)
            *err = QString::fromStdString(visual.error()->context);
        return false;
    }
    doc.emplace("export_kind", std::string("single"));

    toml::array presets_arr;
    presets_arr.push_back(PresetToToml(preset));
    doc.emplace("presets", std::move(presets_arr));

    return WriteTomlAtomic(doc, path, err);
}

// ---------------------------------------------------------------------------
// ImportPresetsFromFile
// ---------------------------------------------------------------------------

QVector<RecordingPreset> RecordingPresetStore::ImportPresetsFromFile(const QString& path,
                                                                     const std::vector<std::string>& existing_ids,
                                                                     QString* err) {
    if (path.isEmpty()) {
        if (err)
            *err = QStringLiteral("Import path is empty.");
        return {};
    }

    if (!QFileInfo::exists(path)) {
        if (err)
            *err = QStringLiteral("File not found: %1").arg(path);
        return {};
    }

    bool parse_failed = false;
    const auto maybe_doc = ParseTomlFile(path, &parse_failed);
    if (!maybe_doc.has_value()) {
        if (err)
            *err = QStringLiteral("Could not parse preset file (invalid TOML): %1").arg(path);
        return {};
    }
    const toml::table& doc = *maybe_doc;
    if (IsProtectedDocument(doc)) {
        if (err)
            *err = QStringLiteral("Unknown preset schema, audio contract or visual contract requires explicit import.");
        return {};
    }

    // Schema version check: best-effort — attempt to parse regardless.
    const int64_t file_version = TomlInt(doc["schema_version"], -1);
    const bool version_mismatch = (file_version != kPresetSchemaVersion);

    const toml::array* presets_arr = doc["presets"].as_array();
    if (!presets_arr || presets_arr->empty()) {
        if (err) {
            if (version_mismatch) {
                *err = QStringLiteral("Preset file has an unsupported schema version (%1, expected %2). No items could "
                                      "be imported.")
                           .arg(file_version)
                           .arg(kPresetSchemaVersion);
            } else {
                *err = QStringLiteral("Preset file contains no items.");
            }
        }
        return {};
    }

    // Build a fast-lookup set of existing ids (plus ids we have already
    // assigned to earlier items in this import batch).
    std::set<std::string> used_ids(existing_ids.begin(), existing_ids.end());

    QVector<RecordingPreset> result;
    result.reserve(static_cast<qsizetype>(presets_arr->size()));

    const auto legacy_visual_identities = MigrateLegacyVisualConfig({}, {});
    if (!legacy_visual_identities.succeeded()) {
        if (err)
            *err = QString::fromStdString(legacy_visual_identities.error()->context);
        return {};
    }

    for (const auto& elem : *presets_arr) {
        const auto* item_tbl = elem.as_table();
        if (!item_tbl)
            continue;
        const auto maybe = PresetFromToml(*item_tbl, &*legacy_visual_identities.value());
        if (!maybe.has_value())
            continue; // Malformed — skip.

        RecordingPreset preset = SanitizePreset(*maybe);

        // Collision handling: if the id is already used, generate a fresh one.
        if (used_ids.count(preset.id) > 0) {
            preset.id = GeneratePresetId();
            // Name collisions are resolved by the registry's numeric dedupe
            // ("name (2)") at insert time — no marker suffix here.
        }
        used_ids.insert(preset.id);
        result.push_back(std::move(preset));
    }

    if (result.isEmpty()) {
        if (err) {
            if (version_mismatch) {
                *err = QStringLiteral("Preset file has an unsupported schema version (%1, expected %2). No valid items "
                                      "could be imported.")
                           .arg(file_version)
                           .arg(kPresetSchemaVersion);
            } else {
                *err = QStringLiteral("No valid presets found in file: %1").arg(path);
            }
        }
        return {};
    }

    return result;
}

} // namespace exosnap
