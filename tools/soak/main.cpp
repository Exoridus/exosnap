// exosnap-soak — headless reliability endurance ("soak") driver.
//
// Runs a long recording through the REAL RecorderSession pipeline (or the GPU-free
// synthetic twin), samples engine + host-process metrics on a fixed cadence into a
// JSON-Lines timeline, applies the advisory SoakAbortPolicy live, and writes a
// soak report (JSON + Markdown) at the end.
//
// Usage:
//   exosnap-soak --minutes 120 [--vcodec av1 --acodec opus --container mkv] --out C:\tmp\soak.mkv
//   exosnap-soak --synthetic --seconds 30 --realtime --out C:\tmp\syn.mkv
//   exosnap-soak --clapper --seconds 120         (emit start/end flash+beep; live only)
//   exosnap-soak --clapper --seconds 7200 --markers 3 --start-margin-seconds 10
//                --end-margin-seconds 10         (emit start/middle/end markers)
//   exosnap-soak --minutes 120 --audio-sources sys,mic --out C:\tmp\soak.mkv
//                                                 (SYS + MIC as separate tracks, not merged;
//                                                 omit --audio-sources for the legacy default of
//                                                 a single merged loopback track)
//
// Runtime gate: the REAL path needs an NVIDIA GPU. With no capture target it fails
// fast (non-zero exit) instead of hanging — a stray CI invocation dies deterministically.
// The --synthetic path needs the Windows build, but no capture device or GPU.

#define WIN32_LEAN_AND_MEAN
#include <objbase.h>
#include <windows.h>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

#include <exosnap/engine/codec_types.h>
#include <exosnap/engine/logging/logging.h>
#include <exosnap/engine/recorder_session.h>

#include "clapper_schedule.h"
#include "soak_execution_state.h"
#include "soak_metrics.h"
#include "soak_process_sampler.h"
#include "soak_runner.h"
#include "soak_stop_control.h"
#include "synthetic_session.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace exosnap::engine;

namespace {

std::atomic<std::shared_ptr<exosnap::soak::SoakStopControl>> g_stop_control;

BOOL WINAPI CtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        if (auto control = g_stop_control.load())
            control->RequestStop();
        return TRUE;
    }
    return FALSE;
}

// A console callback only retains a stop signal. This scope joins the callback
// worker while its captured session is still alive, including exception paths.
class ConsoleStopScope {
  public:
    explicit ConsoleStopScope(std::shared_ptr<exosnap::soak::SoakStopControl> control) : control_(std::move(control)) {
        g_stop_control.store(control_);
        if (!SetConsoleCtrlHandler(CtrlHandler, TRUE)) {
            g_stop_control.store(nullptr);
            throw std::runtime_error("Cannot register soak console stop handler");
        }
    }
    ~ConsoleStopScope() {
        SetConsoleCtrlHandler(CtrlHandler, FALSE);
        g_stop_control.store(nullptr);
        control_->Complete();
    }

  private:
    std::shared_ptr<exosnap::soak::SoakStopControl> control_;
};

bool ParseContainer(const std::string& s, Container& out) {
    if (s == "mkv" || s == "matroska") {
        out = Container::Matroska;
        return true;
    }
    if (s == "webm") {
        out = Container::WebM;
        return true;
    }
    if (s == "mp4") {
        out = Container::Mp4;
        return true;
    }
    return false;
}
bool ParseVideo(const std::string& s, VideoCodec& out) {
    if (s == "av1") {
        out = VideoCodec::Av1;
        return true;
    }
    if (s == "h264" || s == "avc") {
        out = VideoCodec::H264;
        return true;
    }
    if (s == "hevc" || s == "h265") {
        out = VideoCodec::Hevc;
        return true;
    }
    return false;
}
// Parses a comma-separated list of audio source names ("app", "sys", "mic")
// into un-merged AudioSourceRow entries (one resolved track per source, per
// the 0.9 release-gate soak requirement of SYS + MIC as separate tracks).
// Row order follows the given token order. Rejects empty/unknown tokens.
bool ParseAudioSources(const std::string& s, std::vector<AudioSourceRow>& out, std::string& error) {
    out.clear();
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t comma = s.find(',', start);
        const std::string token = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        AudioSourceRow row;
        row.enabled = true;
        row.merge_with_above = false;
        if (token == "app")
            row.kind = AudioSourceKind::App;
        else if (token == "sys")
            row.kind = AudioSourceKind::Sys;
        else if (token == "mic")
            row.kind = AudioSourceKind::Mic;
        else {
            error = "unknown audio source '" + token + "' (expected app, sys, or mic)";
            return false;
        }
        out.push_back(row);
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    if (out.empty()) {
        error = "--audio-sources requires at least one source";
        return false;
    }
    return true;
}

bool ParseAudio(const std::string& s, AudioCodec& out) {
    if (s == "opus") {
        out = AudioCodec::Opus;
        return true;
    }
    if (s == "aac") {
        out = AudioCodec::Aac;
        return true;
    }
    if (s == "flac") {
        out = AudioCodec::Flac;
        return true;
    }
    if (s == "pcm") {
        out = AudioCodec::Pcm;
        return true;
    }
    return false;
}

// Clean-EOF + media-duration probe via the vendored libavformat (no system ffprobe).
struct MediaProbe {
    bool ok = false;
    double duration_s = 0.0;
    uint64_t packets = 0;
};
MediaProbe ProbeMedia(const std::string& path) {
    MediaProbe p;
    av_log_set_level(AV_LOG_QUIET);
    AVFormatContext* ctx = nullptr;
    if (avformat_open_input(&ctx, path.c_str(), nullptr, nullptr) != 0)
        return p;
    const bool stream_info_ok = avformat_find_stream_info(ctx, nullptr) >= 0;
    if (stream_info_ok && ctx->duration > 0)
        p.duration_s = static_cast<double>(ctx->duration) / AV_TIME_BASE;
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        avformat_close_input(&ctx);
        return p;
    }
    int ret = 0;
    while ((ret = av_read_frame(ctx, pkt)) >= 0) {
        ++p.packets;
        av_packet_unref(pkt);
    }
    p.ok = stream_info_ok && p.packets > 0 && (ret == AVERROR_EOF);
    av_packet_free(&pkt);
    avformat_close_input(&ctx);
    return p;
}

std::string Timestamp() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

bool WriteReport(const exosnap::soak::SoakSummary& summary, const std::string& report_dir,
                 const std::vector<std::pair<std::string, std::string>>& metadata) {
    std::error_code error;
    std::filesystem::create_directories(report_dir, error);
    if (error)
        return false;
    const std::string base = report_dir + "/soak-report-" + Timestamp();
    {
        std::ofstream j(base + ".json", std::ios::binary);
        j << exosnap::soak::SummaryToJson(summary, metadata);
        j.close();
        if (!j)
            return false;
    }
    {
        std::ofstream m(base + ".md", std::ios::binary);
        m << exosnap::soak::SummaryToMarkdown(summary, metadata);
        m.close();
        if (!m)
            return false;
    }
    std::fprintf(stdout, "[soak] report: %s.json / .md\n", base.c_str());
    return true;
}

// --- Clapper: full-frame white flash + loud beep on a fixed schedule (live only) ---
void EmitFlash(int flash_ms) {
    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, sw, sh, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd)
        return;
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(+[](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
                          if (msg == WM_PAINT) {
                              PAINTSTRUCT ps;
                              HDC dc = BeginPaint(h, &ps);
                              FillRect(dc, &ps.rcPaint, reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                              EndPaint(h, &ps);
                              return 0;
                          }
                          return DefWindowProcW(h, msg, wp, lp);
                      }));
    ShowWindow(hwnd, SW_SHOWNA);
    UpdateWindow(hwnd);
    Beep(1000, static_cast<DWORD>(flash_ms));
    Sleep(static_cast<DWORD>(flash_ms));
    DestroyWindow(hwnd);
}

int RunClapper(const exosnap::soak::ClapperSchedule& schedule, int flash_ms) {
    std::fprintf(stdout, "[soak] clapper: %zu markers over %lld s at", schedule.marker_seconds.size(),
                 static_cast<long long>(schedule.total_seconds));
    for (const std::int64_t marker : schedule.marker_seconds)
        std::fprintf(stdout, " +%llds", static_cast<long long>(marker));
    std::fprintf(stdout, ". Point ExoSnap at the primary display.\n");
    std::fflush(stdout);

    const auto epoch = std::chrono::steady_clock::now();
    if (!exosnap::soak::SoakStopControl::ValidDuration(std::chrono::seconds(schedule.marker_seconds.back()))) {
        std::fprintf(stderr, "[soak] last marker exceeds the clock range\n");
        return 64;
    }
    for (std::size_t i = 0; i < schedule.marker_seconds.size(); ++i) {
        std::this_thread::sleep_until(epoch + std::chrono::seconds(schedule.marker_seconds[i]));
        std::fprintf(stdout, "[soak] clapper: marker %zu/%zu at +%llds\n", i + 1, schedule.marker_seconds.size(),
                     static_cast<long long>(schedule.marker_seconds[i]));
        std::fflush(stdout);
        EmitFlash(flash_ms);
    }
    std::fprintf(stdout, "[soak] clapper: all markers emitted. Analyze with cargo exo-dev av-sync-check\n");
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    bool synthetic = false, realtime = false, clapper = false, print_clapper_schedule = false;
    bool seconds_set = false, minutes_set = false;
    std::int64_t minutes = 0, seconds = 0, start_margin_seconds = 0, end_margin_seconds = 0;
    int marker_count = 2, flash_ms = 120, sample_ms = 1000;
    std::string container_s = "mkv", vcodec_s = "av1", acodec_s = "opus", out_s, report_dir, audio_sources_s;
    std::string output_fault_name;
    std::optional<exosnap::engine::testutil::SyntheticOutputFaultPoint> output_fault;
    uint64_t fault_occurrence = 1;
    uint64_t requested_reserve_bytes = 0;
    bool fault_occurrence_set = false;
    exosnap::soak::SoakThresholds thresholds;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (a == "--synthetic")
            synthetic = true;
        else if (a == "--realtime")
            realtime = true;
        else if (a == "--clapper")
            clapper = true;
        else if (a == "--minutes" || a == "--seconds" || a == "--markers" || a == "--flash-ms" || a == "--sample-ms" ||
                 a == "--start-margin-seconds" || a == "--end-margin-seconds") {
            const std::string value = next();
            std::int64_t parsed = 0;
            std::string parse_error;
            if (!exosnap::soak::ParsePositiveInt64(value, parsed, parse_error)) {
                std::fprintf(stderr, "[soak] %s: %s\n", a.c_str(), parse_error.c_str());
                return 64;
            }
            if (a == "--minutes") {
                minutes = parsed;
                minutes_set = true;
            } else if (a == "--seconds") {
                seconds = parsed;
                seconds_set = true;
            } else if (a == "--markers") {
                if (parsed > std::numeric_limits<int>::max()) {
                    std::fprintf(stderr, "[soak] --markers: value is out of range\n");
                    return 64;
                }
                marker_count = static_cast<int>(parsed);
            } else if (a == "--flash-ms") {
                if (parsed > std::numeric_limits<int>::max()) {
                    std::fprintf(stderr, "[soak] --flash-ms: value is out of range\n");
                    return 64;
                }
                flash_ms = static_cast<int>(parsed);
            } else if (a == "--sample-ms") {
                if (parsed > std::numeric_limits<int>::max()) {
                    std::fprintf(stderr, "[soak] --sample-ms: value is out of range\n");
                    return 64;
                }
                sample_ms = static_cast<int>(parsed);
            } else if (a == "--start-margin-seconds") {
                start_margin_seconds = parsed;
            } else {
                end_margin_seconds = parsed;
            }
        } else if (a == "--print-clapper-schedule")
            print_clapper_schedule = true;
        else if (a == "--container")
            container_s = next();
        else if (a == "--vcodec")
            vcodec_s = next();
        else if (a == "--acodec")
            acodec_s = next();
        else if (a == "--out")
            out_s = next();
        else if (a == "--report-dir")
            report_dir = next();
        else if (a == "--audio-sources")
            audio_sources_s = next();
        else if (a == "--min-free-gib") {
            std::int64_t value = 0;
            std::string parse_error;
            if (!exosnap::soak::ParsePositiveInt64(next(), value, parse_error) ||
                static_cast<uint64_t>(value) > std::numeric_limits<uint64_t>::max() / (1024ULL * 1024 * 1024)) {
                std::fprintf(stderr, "[soak] --min-free-gib requires a positive representable GiB count\n");
                return 64;
            }
            requested_reserve_bytes = static_cast<uint64_t>(value) * 1024 * 1024 * 1024;
        } else if (a == "--output-fault") {
            output_fault_name = next();
            output_fault = exosnap::engine::testutil::ParseSyntheticOutputFault(output_fault_name);
            if (!output_fault) {
                std::fprintf(stderr,
                             "[soak] --output-fault: expected payload, cluster, trailer, flush, close or durability\n");
                return 64;
            }
        } else if (a == "--fault-after") {
            std::int64_t parsed = 0;
            std::string parse_error;
            if (!exosnap::soak::ParsePositiveInt64(next(), parsed, parse_error)) {
                std::fprintf(stderr, "[soak] --fault-after: %s\n", parse_error.c_str());
                return 64;
            }
            fault_occurrence = static_cast<uint64_t>(parsed);
            fault_occurrence_set = true;
        } else if (a == "--max-drift-ms")
            thresholds.av_drift_abort_ms = std::atof(next().c_str());
        else if (a == "--max-skew-ms")
            thresholds.duration_skew_abort_ms = std::atof(next().c_str());
        else {
            std::fprintf(stderr, "[soak] unknown arg: %s\n", a.c_str());
            return 64;
        }
    }

    if (seconds_set && minutes_set) {
        std::fprintf(stderr, "[soak] choose exactly one of --seconds or --minutes\n");
        return 64;
    }
    if ((output_fault && (!synthetic || clapper)) || (fault_occurrence_set && !output_fault)) {
        std::fprintf(stderr, "[soak] output faults require --synthetic and --output-fault\n");
        return 64;
    }
    if (minutes > std::numeric_limits<std::int64_t>::max() / 60) {
        std::fprintf(stderr, "[soak] --minutes: duration is out of range\n");
        return 64;
    }
    const std::int64_t duration_seconds = seconds_set ? seconds : (minutes_set ? minutes * 60 : 120);
    const double duration_s = static_cast<double>(duration_seconds);
    if (report_dir.empty())
        report_dir = out_s.empty() ? "." : std::filesystem::path(out_s).parent_path().string();
    if (report_dir.empty())
        report_dir = ".";

    if (clapper) {
        exosnap::soak::ClapperSchedule schedule;
        std::string schedule_error;
        if (!exosnap::soak::BuildClapperSchedule(duration_seconds, marker_count, start_margin_seconds,
                                                 end_margin_seconds, schedule, schedule_error)) {
            std::fprintf(stderr, "[soak] invalid clapper schedule: %s\n", schedule_error.c_str());
            return 64;
        }
        if (print_clapper_schedule) {
            std::fprintf(stdout, "clapper_schedule_seconds=");
            for (std::size_t i = 0; i < schedule.marker_seconds.size(); ++i)
                std::fprintf(stdout, "%s%lld", i == 0 ? "" : ",", static_cast<long long>(schedule.marker_seconds[i]));
            std::fprintf(stdout, "\n");
            return 0;
        }
        return RunClapper(schedule, flash_ms);
    }
    if (print_clapper_schedule) {
        std::fprintf(stderr, "[soak] --print-clapper-schedule requires --clapper\n");
        return 64;
    }

    exosnap::engine::testutil::SyntheticSessionConfig synthetic_config;
    synthetic_config.target_seconds = duration_s;
    if ((synthetic && !synthetic_config.validTiming()) ||
        (!synthetic && !exosnap::soak::SoakStopControl::ValidDuration(std::chrono::duration<double>(duration_s)))) {
        std::fprintf(stderr, "[soak] duration exceeds the recording time range\n");
        return 64;
    }

    Container container{};
    VideoCodec vcodec{};
    AudioCodec acodec{};
    if (!ParseContainer(container_s, container) || !ParseVideo(vcodec_s, vcodec) || !ParseAudio(acodec_s, acodec)) {
        std::fprintf(stderr, "[soak] bad container/vcodec/acodec\n");
        return 64;
    }
    std::vector<AudioSourceRow> audio_rows;
    if (!audio_sources_s.empty()) {
        std::string audio_error;
        if (!ParseAudioSources(audio_sources_s, audio_rows, audio_error)) {
            std::fprintf(stderr, "[soak] --audio-sources: %s\n", audio_error.c_str());
            return 64;
        }
    }
    if (synthetic && (container != Container::Matroska || vcodec == VideoCodec::Hevc || !audio_rows.empty())) {
        std::fprintf(stderr, "[soak] synthetic fixtures support MKV, AV1/H.264 and one synthetic audio source\n");
        return 64;
    }
    if (out_s.empty()) {
        char tmp[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp);
        out_s = (std::filesystem::path(tmp) / "exosnap-soak.mkv").string();
    }

    std::error_code path_error;
    const auto output = std::filesystem::absolute(out_s, path_error);
    if (path_error) {
        std::fprintf(stderr, "[soak] cannot resolve output path: %s\n", path_error.message().c_str());
        return 2;
    }
    std::filesystem::create_directories(output.parent_path(), path_error);
    if (path_error) {
        std::fprintf(stderr, "[soak] cannot prepare output directory: %s\n", path_error.message().c_str());
        return 2;
    }
    out_s = output.string();
    wchar_t windows_directory[MAX_PATH]{};
    if (GetWindowsDirectoryW(windows_directory, MAX_PATH) == 0) {
        std::fprintf(stderr, "[soak] cannot identify the system volume\n");
        return 2;
    }
    const auto system_volume = std::filesystem::path(windows_directory).root_path();
    const bool output_on_system =
        CompareStringOrdinal(output.root_path().c_str(), -1, system_volume.c_str(), -1, TRUE) == CSTR_EQUAL;
    constexpr uint64_t gib = 1024ULL * 1024 * 1024;
    exosnap::soak::StorageWatchConfig storage_config;
    storage_config.target_seconds = duration_s;
    storage_config.output_is_system_volume = output_on_system;
    storage_config.output_reserve_bytes = (output_on_system ? 50ULL : 30ULL) * gib;
    storage_config.system_reserve_bytes = 50ULL * gib;
    if (requested_reserve_bytes != 0 && requested_reserve_bytes < storage_config.output_reserve_bytes) {
        std::fprintf(stderr, "[soak] --min-free-gib cannot reduce the volume safety minimum\n");
        return 64;
    }
    if (requested_reserve_bytes > storage_config.output_reserve_bytes)
        storage_config.output_reserve_bytes = requested_reserve_bytes;

    exosnap::soak::WinProcessSampler win_sampler;
    const std::string jsonl = out_s + ".timeline.jsonl";
    exosnap::soak::SoakRunner runner(thresholds, win_sampler, jsonl, [] {
        if (auto control = g_stop_control.load())
            control->RequestStop();
    });

    const bool storage_watch_enabled = !synthetic || requested_reserve_bytes != 0;
    if (storage_watch_enabled) {
        if (sample_ms / 1000.0 > storage_config.poll_seconds) {
            std::fprintf(stderr, "[soak] --sample-ms cannot exceed the storage watch interval (60000 ms)\n");
            return 64;
        }
        runner.ConfigureStorageWatch(storage_config, [output, container, system_volume](double elapsed) {
            return exosnap::soak::ReadSoakStorage(output, container, system_volume, elapsed);
        });
    }

    std::vector<std::pair<std::string, std::string>> metadata = {
        {"mode", synthetic ? "synthetic" : "real"},
        {"container", container_s},
        {"vcodec", vcodec_s},
        {"acodec", acodec_s},
        {"audio_sources", audio_sources_s.empty() ? "legacy-single-track" : audio_sources_s},
        {"target_seconds", std::to_string(duration_s)},
        {"storage_watch", storage_watch_enabled ? "enabled" : "disabled-synthetic"},
        {"execution_state_guard", synthetic ? "not-requested" : "system-and-display-required"},
        {"storage_poll_seconds", std::to_string(storage_config.poll_seconds)},
        {"output_reserve_bytes", std::to_string(storage_config.output_reserve_bytes)},
        {"system_reserve_bytes", std::to_string(storage_config.system_reserve_bytes)},
        {"finalization_reserve_bytes", std::to_string(storage_config.finalization_reserve_bytes)},
        {"system_volume", system_volume.string()},
        {"output_validation", "container-demux-only"},
        {"video_decode", "not-run"},
        {"hardware_qualified", "false"},
        {"volume", std::filesystem::path(out_s).root_name().string()},
        {"advisory", "thresholds advisory for 0.10 — not a release gate"},
    };

    bool ok = false;
    bool fault_triggered = false;
    std::string err;

    try {
        logging::LoggerConfig logger;
        logger.filePath = out_s + ".engine.jsonl";
        logging::initialize(logger);
        if (synthetic) {
            auto& cfg = synthetic_config;
            cfg.video_codec = vcodec;
            cfg.audio_codec = acodec;
            cfg.output_path = out_s;
            cfg.realtime_pace = realtime;
            cfg.drive_stats_collector = true;
            if (output_fault)
                cfg.output_fault = exosnap::engine::testutil::SyntheticOutputFaultSpec{*output_fault, fault_occurrence};
            exosnap::engine::testutil::SyntheticSession session(cfg);
            auto control = std::make_shared<exosnap::soak::SoakStopControl>();
            ConsoleStopScope console_stop(control);
            session.SetStatsCallback([&](const SessionStats& s) { runner.OnStats(s); });
            session.SetDiagnosticsCallback([&](const RecordingDiagnosticsSnapshot& d) { runner.OnDiagnostics(d); });
            control->Start(std::nullopt, [&] { session.RequestStop(); });
            runner.Start(sample_ms / 1000.0);
            const auto r = session.Run();
            control->Complete();
            runner.Stop();
            ok = r.success;
            err = r.error;
            fault_triggered = r.output_fault_triggered;
            if (output_fault) {
                metadata.emplace_back("output_fault", output_fault_name);
                metadata.emplace_back("fault_after", std::to_string(fault_occurrence));
                metadata.emplace_back("fault_visits", std::to_string(r.output_fault_visits));
                metadata.emplace_back("fault_triggered", fault_triggered ? "true" : "false");
            }
        } else {
            auto targets = RecorderSession::EnumerateTargets();
            if (targets.empty()) {
                std::fprintf(stderr, "[soak] no capture targets (needs a GPU/display). The real path requires "
                                     "hardware; use --synthetic on a headless host.\n");
                return 2;
            }
            RecorderConfig cfg;
            cfg.output_path = out_s;
            cfg.target = targets[0];
            cfg.container = container;
            cfg.video_codec = vcodec;
            cfg.audio_codec = acodec;
            cfg.record_audio = true;
            cfg.frame_rate_num = 60;
            cfg.frame_rate_den = 1;
            cfg.cfr = true;
            if (!audio_rows.empty()) {
                const bool window_target = cfg.target.kind == CaptureTarget::Kind::Window;
                cfg.audio_track_plan = ResolveAudioTracks(NormalizeSourceRowsForTarget(audio_rows, window_target));
            }

            RecorderSession session;
            auto control = std::make_shared<exosnap::soak::SoakStopControl>();
            ConsoleStopScope console_stop(control);
            RecorderResult vr{};
            if (!session.Validate(cfg, &vr)) {
                std::fprintf(stderr, "[soak] validate rejected: %s\n", vr.error_detail.c_str());
                return 2;
            }
            exosnap::soak::SoakExecutionState execution_state;
            session.SetStatsCallback([&](const SessionStats& s) { runner.OnStats(s); });
            session.SetDiagnosticsCallback([&](const RecordingDiagnosticsSnapshot& d) { runner.OnDiagnostics(d); });
            control->Start(std::chrono::duration<double>(duration_s), [&] { session.Stop(); });
            runner.Start(sample_ms / 1000.0);
            const RecorderResult r = session.Record(cfg);
            control->Complete();
            runner.Stop();
            ok = r.succeeded;
            if (!ok)
                err = r.error_detail;
        }
    } catch (const std::exception& error) {
        runner.Stop();
        logging::shutdown();
        std::fprintf(stderr, "[soak] infrastructure failure: %s\n", error.what());
        return 2;
    }

    logging::shutdown();
    const MediaProbe probe = ProbeMedia(out_s);
    metadata.emplace_back("file", out_s);
    metadata.emplace_back("clean_eof", probe.ok ? "true" : "false");
    metadata.emplace_back("media_duration_s", std::to_string(probe.duration_s));
    metadata.emplace_back("demuxed_packets", std::to_string(probe.packets));
    metadata.emplace_back("session_ok", ok ? "true" : "false");
    if (!err.empty())
        metadata.emplace_back("error", err);

    const auto summary = runner.Summarize();
    const std::string runner_error = runner.error();
    if (!runner_error.empty())
        metadata.emplace_back("instrument_error", runner_error);
    const bool report_ok = WriteReport(summary, report_dir, metadata);
    const bool fault_covered = !output_fault || fault_triggered;
    const int exit_code =
        exosnap::soak::SoakExitCode(ok, probe.ok, report_ok && runner_error.empty() && fault_covered, runner.aborted());

    if (exit_code == 2) {
        std::fprintf(stderr, "[soak] output/evidence validation failed (demux=%s, report=%s): %s\n",
                     probe.ok ? "yes" : "no", report_ok ? "yes" : "no", runner_error.c_str());
        return exit_code;
    }

    if (runner.aborted()) {
        std::fprintf(stderr, "[soak] ABORTED (advisory): %s\n", runner.abort_decision().reason.c_str());
        return exit_code;
    }
    if (!ok) {
        std::fprintf(stderr, "[soak] session failed: %s\n", err.c_str());
        return exit_code;
    }
    std::fprintf(stdout, "[soak] OK — %s (clean_eof=%s, media=%.1fs)\n", out_s.c_str(), probe.ok ? "yes" : "no",
                 probe.duration_s);
    return 0;
}
