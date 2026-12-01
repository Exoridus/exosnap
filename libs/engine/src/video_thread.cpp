#include "video_thread.h"
#include "capability/adapter_enum.h"
#include "exosnap/engine/codec_types.h"
#include "exosnap/engine/color_metadata.h"
#include "exosnap/engine/encoder_device.h"
#include "exosnap/engine/encoder_input_requirements.h"
#include "exosnap/engine/error_types.h"
#include "exosnap/engine/output_geometry.h"
#include "exosnap/engine/pipeline_diagnostics.h"
#include "exosnap/engine/recorder_session.h"
#include "exosnap/engine/split_trigger_source.h"
#include "file_output.h"
#include "frame_luminance.h"
#include "mux_queue.h"
#include "premux_state.h"
#include "production_runtime.h"
#include "visual_scene_consumer.h"
#include <atomic>
#include <cstdint>
#include <exosnap/engine/gpu_surface_inventory.h>
#include <exosnap/engine/interfaces/IVideoEncoder.h>
#include <exosnap/engine/qpc_100ns.h>
#include <exosnap/engine/video_processor_color.h>
#include <iterator>

#include "annexb_to_avcc.h"
#include "annexb_to_hvcc.h"
#include "av_epoch_align.h"
#include "codec_private.h"
#include "d3d11_encoder_input.h"
#include "encoder_input_lifetime.h"
#include "encoder_packet_dispatch.h"
#include "gpu_frame_luminance.h"
#include "gpu_hdr_pq.h"
#include "gpu_rgb_to_ayuv.h"
#include "hdr_preview.h"
#include "hdr_session_dynamic.h"
#include "hdr_tonemap.h"
#include "thread_dpi_scope.h"
#include <exosnap/engine/device_generation.h>
#include <exosnap/engine/display_color_recheck.h>
#include <exosnap/engine/display_color_watch.h>
#include <exosnap/engine/dxgi_od_capture_src.h>
#include <exosnap/engine/gpu_compositor.h>
#include <exosnap/engine/render_demand.h>
#include <exosnap/engine/visual_frame.h>
#include <exosnap/engine/visual_scene.h>

#include "preview_publish_gate.h"
#include "session_internal.h"
#include "split_sentinel_policy.h"
#include "vfr_encode_policy.h"
#include "video_epoch_log.h"
#include "yuv_to_bgra.h"
#include <exosnap/engine/cursor_sprite.h>
#include <exosnap/engine/gpu_hdr_tonemap.h>
#include <exosnap/engine/gpu_timestamp_profiler.h>
#include <exosnap/engine/hdr_native.h>
#include <exosnap/engine/interfaces/VideoEncoderFactory.h>
#include <exosnap/engine/od_acquire_classify.h>
#include <exosnap/engine/preview_shared_texture.h>
#include <exosnap/engine/preview_tap.h>
#include <exosnap/engine/util/com_apartment.h>
#include <exosnap/engine/visual_generations.h>
#include <exosnap/engine/wgc_acquire_classify.h>
#include <exosnap/engine/wgc_frame_geometry.h>
#include <exosnap/engine/wgc_session_config.h>

#include <exosnap/engine/frame_pacing.h>
#include <exosnap/engine/logging/logging.h>
#include <exosnap/engine/packet_types.h>
#include <exosnap/engine/sdr_white_level.h>
#include <exosnap/engine/webcam_placement.h>

#include <algorithm>
#include <inspectable.h>
#include <ios>
#include <limits>
#include <memory>
#include <mutex>
#include <ratio>
#include <string>
#include <utility>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

// Public projections provide inline definitions beyond the SDK's impl declarations.
#include <winrt/Windows.Foundation.h>                  // IWYU pragma: keep
#include <winrt/Windows.Graphics.Capture.h>            // IWYU pragma: keep
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h> // IWYU pragma: keep

#include <d3d11.h>
#include <d3d11_1.h>
#include <dwmapi.h>
#include <dxgi.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <sstream>
#include <vector>
#include <winrt/base.h>

// ============================================================================
// D3D11 threading contract
// ============================================================================
// The D3D11 device (d3dDevice), its immediate context (d3dContext) and the
// video context (videoContext) are created locally in Run() and owned for the
// lifetime of that call.  They are used EXCLUSIVELY on this VideoThread — no
// other thread in RecorderSession may call any method on these interfaces.
// Nothing here is borrowed from the session; the device is not shared.
// ============================================================================

namespace exosnap::engine {

namespace {

// Returns QPC-derived time in 100 ns units. freq must be the cached QPC frequency.
static uint64_t Qpc100ns(uint64_t freq) noexcept {
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    return QpcTicksTo100ns(static_cast<uint64_t>(qpc.QuadPart), freq);
}

const char* TargetKindName(CaptureTarget::Kind kind) noexcept {
    switch (kind) {
    case CaptureTarget::Kind::Monitor:
        return "Monitor";
    case CaptureTarget::Kind::Window:
        return "Window";
    default:
        return "Unknown";
    }
}

const char* BoolText(bool value) noexcept {
    return value ? "true" : "false";
}

// Stable name for the process's effective DPI-awareness context. Per-monitor
// awareness is what keeps capture geometry at native pixels; if it were lost
// (e.g. a manifest/regression dropping to System-aware or Unaware) the OS would
// hand back virtualized/legacy-scaled surfaces. Logged once at capture start so
// such a regression is a visible log fact rather than mysterious scaling.
const char* DpiAwarenessName() noexcept {
    const DPI_AWARENESS_CONTEXT ctx = GetThreadDpiAwarenessContext();
    if (AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return "PerMonitorV2";
    if (AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE))
        return "PerMonitor";
    if (AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_SYSTEM_AWARE))
        return "System";
    if (AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED))
        return "UnawareGdiScaled";
    if (AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_UNAWARE))
        return "Unaware";
    return "Unknown";
}

int RectWidth(const RECT& r) noexcept {
    return r.right - r.left;
}

int RectHeight(const RECT& r) noexcept {
    return r.bottom - r.top;
}

std::optional<CaptureContentSize> WgcVisibleWindowSize(HWND hwnd) noexcept {
    RECT bounds{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) &&
        RectWidth(bounds) > 0 && RectHeight(bounds) > 0) {
        return CaptureContentSize{RectWidth(bounds), RectHeight(bounds)};
    }
    return std::nullopt;
}

// A cursor handle identifies the shape: the OS hands out one per loaded cursor
// resource, so Arrow and I-beam differ here even though neither carries a name.
// Logged so a shape change can be told apart from a position change without
// hashing the sprite.
std::string HandleToken(void* handle) {
    std::ostringstream out;
    out << "0x" << std::hex << reinterpret_cast<uintptr_t>(handle);
    return out.str();
}

// The per-session cursor-pipeline record. Named so a log reader matches the
// message rather than a substring of it.
constexpr const char* kWgcCursorSummaryLogMessage = "wgc cursor pipeline summary";

// The per-session overlay-generation record. Separate from the cursor summary
// because it answers a different question and applies to both backends.

std::string RectToken(const RECT& r) {
    std::ostringstream out;
    out << r.left << "," << r.top << "," << r.right << "," << r.bottom;
    return out.str();
}

// Win32CursorBitmap / CaptureWin32CursorBitmap / ScaleCoordinateToSource /
// ClipCursorSprite moved to <recorder_core/cursor_sprite.h>, shared with the
// DXGI preview's cursor sprite.

// A 10-bit R10G10B10A2 tone-map intermediate must be a supported VideoProcessor
// *input* on this driver, or every CreateVideoProcessorInputView call for it
// would fail per tick with no recorded failure — silent frame starvation. This
// demotes to BGRA8 (with a WARN log) when the check fails, and is a no-op for
// any other format. Shared by the OD first-frame negotiation and the WGC HDR
// tone-map init, since both choose the same toneMapIntermediateFormat and are
// exposed to the same driver limitation.
DXGI_FORMAT DemoteToneMapFormatIfUnsupportedVpInput(ID3D11VideoProcessorEnumerator* video_enum,
                                                    DXGI_FORMAT tone_map_intermediate_format) {
    if (tone_map_intermediate_format != DXGI_FORMAT_R10G10B10A2_UNORM)
        return tone_map_intermediate_format;
    UINT support = 0;
    const HRESULT hr = video_enum->CheckVideoProcessorFormat(tone_map_intermediate_format, &support);
    if (SUCCEEDED(hr) && (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0)
        return tone_map_intermediate_format;
    logging::log(logging::LogLevel::Warn, "video_thread",
                 "10-bit tone-map intermediate (R10G10B10A2) is not a supported VideoProcessor input on "
                 "this driver; falling back to BGRA8 (8-bit tone-map precision)",
                 {});
    return DXGI_FORMAT_B8G8R8A8_UNORM;
}

// Turns a caught WGC acquire exception into the session's own outcome.
//
// A swallowed exception here is invisible in the worst possible way: the encode
// loop keeps emitting the last held frame, so a source that has permanently
// stopped delivering looks like a healthy recording for as long as the user
// leaves it running. Every class therefore terminates the session -- source loss
// through the same clean path the item's Closed event uses (`source_lost`, no
// failure), device loss and anything unclassified as an explicit failure that
// names its HRESULT.
//
// `source_lost` is set for every class so the caller's existing loop exit runs
// unchanged; RecordFailure additionally raises stop_requested.
void HandleWgcAcquireException(SessionState& state, int32_t hr, const char* context, std::atomic<bool>& source_lost) {
    source_lost = true;
    char buf[160];
    switch (ClassifyWgcAcquireFailure(hr)) {
    case WgcAcquireFailure::SourceLost:
        snprintf(buf, sizeof(buf), "WGC %s: capture source lost 0x%08X", context, static_cast<unsigned int>(hr));
        logging::log(logging::LogLevel::Warn, "video_thread", buf, {});
        return;
    case WgcAcquireFailure::DeviceLost:
        snprintf(buf, sizeof(buf), "WGC %s: capture device lost 0x%08X", context, static_cast<unsigned int>(hr));
        state.RecordFailure(hr, ErrorPhase::VideoCapture, buf);
        return;
    case WgcAcquireFailure::Unexpected:
        snprintf(buf, sizeof(buf), "WGC %s: unexpected acquire failure 0x%08X", context, static_cast<unsigned int>(hr));
        state.RecordFailure(hr, ErrorPhase::VideoCapture, buf);
        return;
    }
}

// Non-WinRT exceptions carry no HRESULT to classify. They still must not be
// swallowed: the catch is a boundary, not a retry.
void HandleWgcUnknownException(SessionState& state, const char* context, std::atomic<bool>& source_lost) {
    source_lost = true;
    char buf[160];
    snprintf(buf, sizeof(buf), "WGC %s: non-WinRT exception during frame acquire", context);
    state.RecordFailure(E_UNEXPECTED, ErrorPhase::VideoCapture, buf);
}

} // namespace

struct VideoThread::NativeState {
    struct ExportTexture {
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::com_ptr<ID3D11Query> query;
        RuntimeCompletionToken completion;
        bool submitted = false;
        std::chrono::steady_clock::time_point submitted_at;
    };
    struct ExportConnection {
        explicit ExportConnection(std::shared_ptr<RawVideoReader> reader, uint64_t domain)
            : reader(std::move(reader)), pool(3, domain, {1}) {
        }
        std::weak_ptr<RawVideoReader> reader;
        RuntimeFramePool pool;
        std::array<std::shared_ptr<ExportTexture>, 3> textures;
        std::optional<D3D11_TEXTURE2D_DESC> format;
    };
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    DeviceGeneration device_generation;
    winrt::com_ptr<ID3D11VideoDevice> video_device;
    winrt::com_ptr<ID3D11VideoContext> video_context;
    winrt::com_ptr<ID3D11VideoContext1> video_context1;
    DxgiOdCaptureSrc od;
    bool od_open = false;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession capture_session{nullptr};
    winrt::event_token closed_token{};
    uint32_t wgc_width = 0, wgc_height = 0;
    DXGI_FORMAT wgc_format = DXGI_FORMAT_UNKNOWN;
    HWND window = nullptr;
    HMONITOR monitor = nullptr;
    std::atomic<bool> source_lost{false};
    winrt::com_ptr<ID3D11Texture2D> held;
    std::optional<RuntimeFrameLease> held_lease;
    std::vector<std::unique_ptr<ExportConnection>> exports;
    uint64_t sequence = 0;
    uint64_t domain = 0;
    bool source_hdr = false;
    std::weak_ptr<ProductionRuntime> runtime;

    NativeState() {
        static std::atomic<uint64_t> next_domain{0};
        domain = next_domain.fetch_add(1) + 1;
    }
    void CloseCapture() noexcept {
        od.Close();
        od_open = false;
        try {
            if (item && closed_token)
                item.Closed(closed_token);
            closed_token = {};
            if (capture_session)
                capture_session.Close();
            if (frame_pool)
                frame_pool.Close();
        } catch (...) {
        }
        capture_session = nullptr;
        frame_pool = nullptr;
        item = nullptr;
        wgc_width = wgc_height = 0;
        wgc_format = DXGI_FORMAT_UNKNOWN;
    }
    ~NativeState() {
        CloseCapture();
    }
    void Poll() {
        for (auto& connection : exports) {
            for (auto& resource : connection->textures) {
                if (!resource || !resource->submitted)
                    continue;
                BOOL completed = FALSE;
                const HRESULT result = context->GetData(resource->query.get(), &completed, sizeof(completed),
                                                        D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (result == S_OK && completed) {
                    connection->pool.Complete(resource->completion);
                    resource->submitted = false;
                } else if (FAILED(result)) {
                    if (auto owner = runtime.lock())
                        owner->MarkGpuStalled();
                    if (auto reader = connection->reader.lock())
                        reader->Close();
                } else if (std::chrono::steady_clock::now() - resource->submitted_at > std::chrono::milliseconds(500)) {
                    if (auto owner = runtime.lock())
                        owner->MarkGpuStalled();
                    if (auto reader = connection->reader.lock())
                        reader->Close();
                }
            }
        }
        std::erase_if(exports, [](const auto& connection) {
            auto reader = connection->reader.lock();
            return (!reader || reader->closed()) && connection->pool.reclaimable();
        });
    }
    bool PendingGpu() const {
        return std::any_of(exports.begin(), exports.end(),
                           [](const auto& connection) { return !connection->pool.idle(); });
    }
    bool OutstandingLeases() const {
        return std::any_of(exports.begin(), exports.end(),
                           [](const auto& connection) { return !connection->pool.reclaimable(); });
    }
    void TryExport(ProductionRuntime& owner, ID3D11Texture2D* source, RuntimeQpc100ns qpc) noexcept {
        try {
            Export(owner, source, qpc);
        } catch (...) {
            owner.MarkGpuStalled();
            for (auto& connection : exports)
                if (auto reader = connection->reader.lock())
                    reader->Close();
        }
    }
    void Export(ProductionRuntime& owner, ID3D11Texture2D* source, RuntimeQpc100ns qpc) {
        Poll();
        const auto readers = owner.RawReaders();
        if (readers.empty())
            return;
        D3D11_TEXTURE2D_DESC descriptor{};
        source->GetDesc(&descriptor);
        if (sequence == (std::numeric_limits<uint64_t>::max)()) {
            for (const auto& reader : readers)
                reader->Close();
            return;
        }
        ++sequence;
        for (const auto& reader : readers) {
            auto found = std::find_if(exports.begin(), exports.end(),
                                      [&](const auto& connection) { return connection->reader.lock() == reader; });
            if (found == exports.end()) {
                if (exports.size() >= 8) {
                    reader->Close();
                    continue;
                }
                exports.push_back(std::make_unique<ExportConnection>(reader, domain));
                found = std::prev(exports.end());
            }
            auto& connection = **found;
            if (connection.format &&
                (connection.format->Width != descriptor.Width || connection.format->Height != descriptor.Height ||
                 connection.format->Format != descriptor.Format)) {
                reader->Close();
                continue;
            }
            connection.format = descriptor;
            const auto slot = connection.pool.Reserve();
            if (!slot)
                continue;
            auto& resource = connection.textures[*slot];
            if (!resource) {
                resource = std::make_shared<ExportTexture>();
                auto owned = descriptor;
                owned.Usage = D3D11_USAGE_DEFAULT;
                owned.CPUAccessFlags = 0;
                owned.MiscFlags = 0;
                owned.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
                if (FAILED(CreateTrackedTexture2D(device.get(), &owned, nullptr, resource->texture.put(),
                                                  GpuSurfaceOwner::Preview)) ||
                    FAILED(device->CreateQuery(&query, resource->query.put()))) {
                    connection.pool.CancelReserved(*slot);
                    reader->Close();
                    resource.reset();
                    continue;
                }
            }
            const auto token =
                connection.pool.BeginWrite(*slot, std::shared_ptr<void>(resource, resource->texture.get()));
            if (!token.succeeded()) {
                connection.pool.CancelReserved(*slot);
                reader->Close();
                continue;
            }
            context->CopyResource(resource->texture.get(), source);
            context->End(resource->query.get());
            resource->completion = *token.value();
            resource->submitted = true;
            resource->submitted_at = std::chrono::steady_clock::now();
            owner.CountRawExport(LogicalSurfaceBytes(descriptor));
            auto metadata = ColorMetadata{};
            metadata.range = ColorRange::Full;
            metadata.matrix = MatrixCoefficients::Unspecified;
            metadata.transfer = TransferCharacteristics::Unspecified;
            RuntimeFrameGeometry::ColorSpace colorSpace = RuntimeFrameGeometry::ColorSpace::Srgb;
            if (descriptor.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                metadata.bits_per_channel = 16;
                metadata.hdr = source_hdr;
                colorSpace = RuntimeFrameGeometry::ColorSpace::LinearScrgb;
            } else if (descriptor.Format == DXGI_FORMAT_R10G10B10A2_UNORM && source_hdr) {
                metadata = MakeHdr10ColorMetadata(od.DisplayFacts());
                metadata.range = ColorRange::Full;
                metadata.matrix = MatrixCoefficients::Unspecified;
                colorSpace = RuntimeFrameGeometry::ColorSpace::Bt2020Pq;
            }
            auto frame = connection.pool.Publish(
                *slot, sequence, qpc,
                {descriptor.Width, descriptor.Height, static_cast<uint32_t>(descriptor.Format), metadata, colorSpace});
            if (frame.succeeded()) {
                held = resource->texture;
                held_lease = *frame.value();
                reader->TryPublish(std::move(*frame.value()));
            }
        }
    }
};

VideoThread::VideoThread(std::shared_ptr<SessionState> state)
    : m_state_ptr(std::move(state)), m_initial_output(m_state_ptr->file_output) {
}

VideoThread::~VideoThread() {
    // Start() gave the running thread shared ownership of this object, so a
    // joinable thread here has already returned from Run() (the final release
    // may even happen on the worker thread itself, where join() would
    // deadlock). Detaching a finished thread only releases its handle.
    if (m_thread.joinable())
        m_thread.detach();
}

void VideoThread::Start() {
    if (m_started.exchange(true, std::memory_order_acq_rel))
        return;
    // Self-ownership handoff: the lambda keeps this worker (and through
    // m_state_ptr the SessionState) alive until Run() returns, so dropping the
    // session's handle on a hung producer can never dangle the state the
    // thread still writes through.
    m_thread = std::thread([self = shared_from_this()] { self->Run(); });
}

bool VideoThread::Join(unsigned timeout_ms) {
    if (!m_thread.joinable())
        return true;
    // Windows thread join with timeout: use a timed wait on the native handle
    HANDLE h = m_thread.native_handle();
    DWORD r = WaitForSingleObject(h, static_cast<DWORD>(timeout_ms));
    if (r == WAIT_OBJECT_0) {
        m_thread.join();
        return true;
    }
    return false;
}

HANDLE VideoThread::OutputEndedHandle() const noexcept {
    return m_initial_output ? m_initial_output->VideoEndedHandle() : nullptr;
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

void VideoThread::Run() {
    const auto runtime = m_state_ptr->production_runtime;
    auto native = std::make_shared<NativeState>();
    native->runtime = runtime;
    ComApartment ownerApartment(COINIT_APARTMENTTHREADED);
    for (;;) {
        auto output = runtime ? runtime->TakePendingOutput() : m_state_ptr->file_output;
        bool haveState = true;
        if (output) {
            auto state = output->LockState();
            if (!state || output->phase() != FileOutputPhase::Attached || (runtime && runtime->stopping())) {
                haveState = false;
            } else
                m_state_ptr = std::move(state);
        }
        if (haveState)
            RunAttachment(native, output);
        if (output) {
            output->VideoDrained();
            if (runtime)
                runtime->OutputDetached(output);
        }
        if (!runtime)
            break;
        if (runtime->HasRawReaders() && !runtime->HasPendingOutput()) {
            if (native->od_open || native->capture_session)
                PumpRawReaders(*native);
            else
                for (auto& reader : runtime->RawReaders())
                    reader->Close();
        }
        if (!runtime->HasRawReaders()) {
            native->held_lease.reset();
            native->held = nullptr;
        }
        if (native->PendingGpu())
            native->context->Flush();
        while ((native->PendingGpu() || native->OutstandingLeases()) &&
               (runtime->stopping() || !runtime->HasPendingOutput())) {
            native->Poll();
            Sleep(1);
        }
        if (runtime->stopping()) {
            native->CloseCapture();
            break;
        }
        if (runtime->VideoWorkerMayExit(this))
            break;
    }
    if (runtime)
        runtime->VideoWorkerExited(this);
}

void VideoThread::PumpRawReaders(NativeState& native) {
    const auto runtime = m_state_ptr->production_runtime;
    if (!runtime || !native.device)
        return;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    WgcFrameGeometryTracker geometry({static_cast<int32_t>(native.wgc_width), static_cast<int32_t>(native.wgc_height)});
    auto lastColorCheck = std::chrono::steady_clock::now();
    while (!runtime->stopping() && !runtime->HasPendingOutput() && runtime->HasRawReaders()) {
        native.Poll();
        const auto now = std::chrono::steady_clock::now();
        if (now - lastColorCheck >= std::chrono::seconds(1)) {
            lastColorCheck = now;
            HdrDisplayFacts facts;
            const HMONITOR monitor =
                native.window ? MonitorFromWindow(native.window, MONITOR_DEFAULTTONEAREST) : native.monitor;
            if (QueryDisplayHdrFacts(monitor, facts) && facts.hdr_active != native.source_hdr)
                native.source_lost.store(true, std::memory_order_release);
        }
        if (native.source_lost.load(std::memory_order_acquire)) {
            for (auto& reader : runtime->RawReaders())
                reader->Close();
            break;
        }
        if (native.od_open) {
            ID3D11Texture2D* raw = nullptr;
            DXGI_OUTDUPL_FRAME_INFO info{};
            HRESULT result = S_OK;
            if (native.od.TryAcquireFrame(0, &raw, &info, &result)) {
                winrt::com_ptr<ID3D11Texture2D> source;
                source.attach(raw);
                try {
                    if (info.LastPresentTime.QuadPart != 0)
                        native.TryExport(*runtime, source.get(),
                                         {QpcTicksTo100ns(static_cast<uint64_t>(info.LastPresentTime.QuadPart),
                                                          static_cast<uint64_t>(frequency.QuadPart))});
                } catch (...) {
                    for (auto& reader : runtime->RawReaders())
                        reader->Close();
                }
                native.od.ReleaseFrame();
            } else if (result != DXGI_ERROR_WAIT_TIMEOUT && FAILED(result)) {
                for (auto& reader : runtime->RawReaders())
                    reader->Close();
                break;
            }
        } else if (native.frame_pool) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            try {
                auto frame = native.frame_pool.TryGetNextFrame();
                if (frame) {
                    const auto content = frame.ContentSize();
                    const bool minimized = native.window && IsIconic(native.window) != FALSE;
                    const auto verdict = geometry.Classify({content.Width, content.Height}, minimized);
                    if (verdict == WgcFrameGeometry::SourceResized) {
                        for (auto& reader : runtime->RawReaders())
                            reader->Close();
                        break;
                    }
                    if (verdict == WgcFrameGeometry::HoldLastFrame) {
                        Sleep(1);
                        continue;
                    }
                    auto access =
                        frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    winrt::com_ptr<ID3D11Texture2D> texture;
                    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));
                    D3D11_TEXTURE2D_DESC descriptor{};
                    texture->GetDesc(&descriptor);
                    if (descriptor.Width != native.wgc_width || descriptor.Height != native.wgc_height ||
                        descriptor.Format != native.wgc_format) {
                        for (auto& reader : runtime->RawReaders())
                            reader->Close();
                        break;
                    }
                    native.TryExport(*runtime, texture.get(),
                                     {static_cast<uint64_t>(frame.SystemRelativeTime().count())});
                }
            } catch (...) {
                for (auto& reader : runtime->RawReaders())
                    reader->Close();
                break;
            }
        }
        if (native.PendingGpu())
            native.context->Flush();
        Sleep(1);
    }
    if (native.PendingGpu())
        native.context->Flush();
}

void VideoThread::RunAttachment(const std::shared_ptr<NativeState>& native, const std::shared_ptr<FileOutput>& output) {
    auto& m_state = *m_state_ptr;
    const auto runtime = m_state.production_runtime;
    const bool hasOutput = !!output || !runtime;
    struct EncoderRelease {
        std::shared_ptr<FileOutput> output;
        ~EncoderRelease() {
            if (output)
                output->ReleaseEncoder();
        }
    } encoderRelease{output};
    const bool retainedCapture = native->od_open || !!native->capture_session;
    // Cache QPC frequency once — it is constant for the process lifetime.
    LARGE_INTEGER qpcFreqRaw;
    QueryPerformanceFrequency(&qpcFreqRaw);
    const uint64_t qpcFreq = static_cast<uint64_t>(qpcFreqRaw.QuadPart);

    // --- COM init (apartment-threaded for WinRT) ---
    // ComApartment's destructor calls CoUninitialize() exactly when this call
    // owned the reference (S_OK/S_FALSE) at every exit path below -- never on
    // RPC_E_CHANGED_MODE, where this call acquired no reference to release.
    exosnap::engine::ComApartment comApartment(COINIT_APARTMENTTHREADED);
    HRESULT hr = comApartment.result();
    if (!comApartment.usable()) {
        char buf[80];
        snprintf(buf, sizeof(buf), "CoInitializeEx failed 0x%08lX", static_cast<unsigned long>(hr));
        m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
        return;
    }

    const CaptureTarget& target = m_state.config.target;
    const bool targetIsMonitor = (target.kind == CaptureTarget::Kind::Monitor);
    const HWND targetHwnd =
        (target.kind == CaptureTarget::Kind::Window) ? reinterpret_cast<HWND>(target.native_id) : nullptr;
    // For Monitor targets, keep capture and encode on the adapter that owns the
    // HMONITOR. This is required by DXGI duplication and avoids a cross-adapter
    // WGC monitor texture when the harness selects that backend.
    //
    // The lookup happens before anything is opened, and its failure ends the
    // session here. Duplication requires a device built on the adapter that owns
    // the output; without one it acquires nothing for the whole start budget and
    // then reports that no frame was ever captured -- twenty seconds and a
    // zero-byte partial in place of an answer. Window capture is no remedy: an
    // HMONITOR whose adapter cannot be found is not a display this machine can
    // capture by any route, so the honest outcome is a named refusal now.
    winrt::com_ptr<IDXGIAdapter1> monitorAdapter;
    if (targetIsMonitor) {
        std::string adapterErr;
        if (!FindAdapterForMonitor(reinterpret_cast<HMONITOR>(target.native_id), monitorAdapter.put(), adapterErr) ||
            !monitorAdapter) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare,
                                  "the display's graphics adapter could not be identified: " + adapterErr);
            return;
        }
    }
    const EffectiveCaptureBackend captureBackend = ResolveCaptureBackend(m_state.config);
    const bool useOdCapture = (captureBackend == EffectiveCaptureBackend::DxgiOutputDuplication);

    {
        const char* backend = CaptureBackendName(captureBackend);
        logging::LogField fields[] = {{"backend", backend},
                                      {"target_kind", TargetKindName(target.kind)},
                                      {"target_desc", target.description},
                                      {"dpi_awareness", DpiAwarenessName()}};
        logging::log(logging::LogLevel::Info, "video_thread", "capture session starting",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    }

    // --- D3D11 video-capable device (exclusive to this thread's context) ---
    auto& d3dDevice = native->device;
    auto& d3dContext = native->context;
    auto& videoDevice = native->video_device;

    // Real GPU-execution-time profilers for the three GPU passes on the immediate
    // context (composite, scRGB->SDR tone-map, RGB->YUV blit). Strictly additive
    // and non-blocking: they only bracket the passes and harvest earlier frames'
    // results with DONOTFLUSH, never stalling the hot path. Init lazily once the
    // device exists (guarded below), staying inert if timestamp queries are
    // unsupported. Distinct from the existing CPU-submission windows.
    GpuStageTimer compositeGpuTimer;
    GpuStageTimer tonemapGpuTimer;
    GpuStageTimer luminanceGpuTimer;
    GpuStageTimer vpbltGpuTimer;
    auto& videoContext = native->video_context;
    // Optional newer interface: VideoProcessorSet{Stream,Output}ColorSpace1 takes
    // explicit DXGI_COLOR_SPACE_TYPE enums, which drivers honour for the YUV
    // quantization range. The legacy D3D11_VIDEO_PROCESSOR_COLOR_SPACE.Nominal_Range
    // is widely ignored on output (NVIDIA included), so the studio-range request was
    // silently dropped and full-range YUV was tagged as limited (washed-out / dark).
    auto& videoContext1 = native->video_context1;

    if (!d3dDevice) {
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

        if (monitorAdapter) {
            // Adapter-matched device: required for DuplicateOutput on multi-GPU systems.
            hr = D3D11CreateDevice(monitorAdapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, d3dDevice.put(), nullptr,
                                   d3dContext.put());
        } else {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, d3dDevice.put(), nullptr,
                                   d3dContext.put());
        }

        if (FAILED(hr) || !d3dDevice) {
            char buf[80];
            snprintf(buf, sizeof(buf), "D3D11CreateDevice failed 0x%08lX", static_cast<unsigned long>(hr));
            m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
            return;
        }
        native->device_generation = NextDeviceGeneration();
    }

    if (monitorAdapter) {
        winrt::com_ptr<IDXGIDevice> retainedDevice;
        winrt::com_ptr<IDXGIAdapter> retainedAdapter;
        DXGI_ADAPTER_DESC retainedDesc{};
        DXGI_ADAPTER_DESC1 targetDesc{};
        if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(retainedDevice.put()))) ||
            FAILED(retainedDevice->GetAdapter(retainedAdapter.put())) ||
            FAILED(retainedAdapter->GetDesc(&retainedDesc)) || FAILED(monitorAdapter->GetDesc1(&targetDesc)) ||
            retainedDesc.AdapterLuid.HighPart != targetDesc.AdapterLuid.HighPart ||
            retainedDesc.AdapterLuid.LowPart != targetDesc.AdapterLuid.LowPart) {
            m_state.RecordFailure(E_INVALIDARG, ErrorPhase::Prepare,
                                  "Retained capture adapter changed; close its readers before retargeting");
            return;
        }
    }

    if (hasOutput) {
        hr = videoDevice ? S_OK : d3dDevice->QueryInterface(IID_PPV_ARGS(videoDevice.put()));
        if (FAILED(hr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "QI ID3D11VideoDevice failed 0x%08lX", static_cast<unsigned long>(hr));
            m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
            return;
        }

        hr = videoContext ? S_OK : d3dContext->QueryInterface(IID_PPV_ARGS(videoContext.put()));
        if (FAILED(hr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "QI ID3D11VideoContext failed 0x%08lX", static_cast<unsigned long>(hr));
            m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
            return;
        }
        // Optional — present on all Windows 10+; failure is non-fatal (legacy path).
        if (!videoContext1)
            videoContext->QueryInterface(IID_PPV_ARGS(videoContext1.put()));
    }

    bool windowHandleValid = false;
    bool windowVisible = false;
    bool windowMinimized = false;
    bool windowCloaked = false;
    RECT windowRect{};
    RECT clientRect{};
    int windowWidth = 0;
    int windowHeight = 0;
    int clientWidth = 0;
    int clientHeight = 0;

    if (target.kind == CaptureTarget::Kind::Window) {
        windowHandleValid = (targetHwnd != nullptr && IsWindow(targetHwnd) != FALSE);
        if (!windowHandleValid) {
            std::ostringstream oss;
            oss << "Window target handle invalid before WGC init: native_id=0x" << std::hex << target.native_id
                << std::dec;
            m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, oss.str());
            return;
        }

        windowVisible = IsWindowVisible(targetHwnd) != FALSE;
        windowMinimized = IsIconic(targetHwnd) != FALSE;
        if (GetWindowRect(targetHwnd, &windowRect)) {
            windowWidth = RectWidth(windowRect);
            windowHeight = RectHeight(windowRect);
        }
        if (GetClientRect(targetHwnd, &clientRect)) {
            clientWidth = RectWidth(clientRect);
            clientHeight = RectHeight(clientRect);
        }
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(targetHwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
            windowCloaked = (cloaked != 0);
        }
    }

    // --- Capture backend init ---
    // Monitor defaults to DXGI Output Duplication; the harness may select WGC.
    // Window always uses WGC GraphicsCaptureSession.

    auto& odSrc = native->od;
    auto& item = native->item;

    // WGC path: HDR facts of the captured monitor, resolved once at session start.
    // That is the target monitor itself, or the window's host via MonitorFromWindow.
    // A mid-session window move to another monitor keeps this initial decision
    // (documented limitation). Unused on the OD path, which reads its facts from
    // odSrc.DisplayFacts() instead.
    HdrDisplayFacts wgcHdrFacts;
    HMONITOR wgcMonitor = nullptr;
    // WGC frame-pool format + capture mode. Defaults keep the historic BGRA8 / SDR
    // path; recomputed from wgcHdrFacts below on every WGC target.
    WgcCapturePlan wgcPlan;

    // scRGB->SDR tone-map knee, in reference-white multiples. Only an actively-
    // HDR display's reported peak is trusted; otherwise the documented fallback
    // is used (an SDR-mode display still reports inflated EDID luminance caps).
    float hdrPeakScale = HdrPeakScale(false, 0.0f, 0.0f);
    // The OS SDR reference white, in the same reference-white multiples. An HDR
    // desktop composes SDR content at that level rather than at scRGB's nominal
    // 80 nits, so the tone-map has to divide it back out; 1.0 is the
    // scene-referred identity used until the capture source is known.
    float hdrPaperWhiteScale = 1.0f;
    // Native HDR10 output is expected when HDR10 handling is selected, the
    // captured display is HDR-active, and the codec can encode HDR10. The
    // session colour metadata (BT.2020/PQ + mastering) and 10-bit pinning are
    // assembled by the caller before the session starts; this flag only drives
    // the capture-conversion path and is kept consistent by the same rule.
    bool expectNativeHdr = false;
    if (useOdCapture) {
        std::string odErr;
        if (!native->od_open && !odSrc.Open(d3dDevice.get(), reinterpret_cast<HMONITOR>(target.native_id), odErr)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "DXGI OD open: " + odErr);
            return;
        }
        native->od_open = true;
        hdrPeakScale =
            HdrPeakScale(odSrc.HdrActive(), odSrc.MaxLuminanceNits(), odSrc.DisplayFacts().sdr_white_level_nits);
        hdrPaperWhiteScale = SdrPaperWhiteScale(odSrc.DisplayFacts().sdr_white_level_nits);
        expectNativeHdr =
            IsHdr10NativeEffective(m_state.config.hdr_mode, odSrc.HdrActive(), m_state.config.video_codec);
    } else {
        try {
            if (!item) {
                auto interop = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
                                                             IGraphicsCaptureItemInterop>();
                if (targetIsMonitor) {
                    winrt::check_hresult(interop->CreateForMonitor(
                        reinterpret_cast<HMONITOR>(target.native_id),
                        winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
                        winrt::put_abi(item)));
                } else {
                    winrt::check_hresult(interop->CreateForWindow(
                        targetHwnd, winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
                        winrt::put_abi(item)));
                }
            }
        } catch (const winrt::hresult_error& e) {
            char buf[96];
            snprintf(buf, sizeof(buf), "WGC CreateFor%s failed 0x%08X", targetIsMonitor ? "Monitor" : "Window",
                     static_cast<unsigned int>(e.code().value));
            m_state.RecordFailure(static_cast<HRESULT>(e.code().value), ErrorPhase::VideoCapture, buf);
            return;
        }

        // Resolve the hosting monitor's HDR facts once, then decide the frame-pool
        // format + capture mode the same way the OD path does for a monitor. On an
        // HDR desktop this negotiates an FP16 pool so the real scRGB signal reaches
        // the shared tone-map / native-HDR10 machinery instead of DWM's SDR
        // tone-map; on an SDR desktop the plan stays BGRA8 / SDR (unchanged).
        wgcMonitor = targetIsMonitor ? reinterpret_cast<HMONITOR>(target.native_id)
                                     : MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
        QueryDisplayHdrFacts(wgcMonitor, wgcHdrFacts);
        wgcPlan = ResolveWgcCapturePlan(wgcHdrFacts.hdr_active, m_state.config.hdr_mode,
                                        CodecSupportsHdr10Native(m_state.config.video_codec));
        hdrPeakScale =
            HdrPeakScale(wgcHdrFacts.hdr_active, wgcHdrFacts.max_luminance_nits, wgcHdrFacts.sdr_white_level_nits);
        hdrPaperWhiteScale = SdrPaperWhiteScale(wgcHdrFacts.sdr_white_level_nits);
        expectNativeHdr =
            IsHdr10NativeEffective(m_state.config.hdr_mode, wgcHdrFacts.hdr_active, m_state.config.video_codec);

        char wgcFmtBuf[32];
        const logging::LogField wgcFields[] = {
            {"hdr_active", BoolText(wgcHdrFacts.hdr_active)},
            {"framePoolFormat", OdCaptureFormatName(wgcPlan.frame_pool_format, wgcFmtBuf, sizeof(wgcFmtBuf))},
            {"handling",
             wgcPlan.mode == OdCaptureMode::HdrNative
                 ? "native HDR10 PQ/BT.2020 -> P010"
                 : (wgcPlan.mode == OdCaptureMode::HdrToneMap ? "HDR scRGB -> SDR BT.709 tone-map" : "SDR")}};
        logging::log(logging::LogLevel::Info, "video_thread", "WGC capture plan resolved",
                     std::span<const logging::LogField>(wgcFields, std::size(wgcFields)));
    }

    // hdr_active as resolved above, kept for the periodic re-check below (same
    // monitor handle used on both paths — the WGC path's documented "resolved once
    // at session start" limitation applies here too).
    const bool initialHdrActive = useOdCapture ? odSrc.HdrActive() : wgcHdrFacts.hdr_active;
    if (retainedCapture && native->source_hdr != initialHdrActive) {
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::Prepare,
                              "Retained capture color mode changed; close its readers before retargeting");
        return;
    }
    native->source_hdr = initialHdrActive;
    native->window = targetHwnd;
    native->monitor = useOdCapture ? reinterpret_cast<HMONITOR>(target.native_id) : wgcMonitor;
    // The display state every consumer's colour scalars were resolved from, kept
    // so the periodic guard can say what changed rather than only whether HDR is
    // still on. Advanced by the guard itself when a change is one the session can
    // adopt, so the two never drift apart.
    HdrDisplayFacts sessionDisplayFacts = useOdCapture ? odSrc.DisplayFacts() : wgcHdrFacts;
    // Set by the guard, consumed by the encode loop: the scalars below are held
    // by GPU objects that are not built yet at the point the guard is declared.
    bool displayScalarsChanged = false;
    const HMONITOR hdrCheckMonitor = useOdCapture ? reinterpret_cast<HMONITOR>(target.native_id) : wgcMonitor;

    {
        // The state every later colour-scalar record is a delta FROM. Without it
        // a log shows only what the session changed to, so "the display moved
        // from A to B" cannot be read back out of a recording's own evidence --
        // which is the question any check of this behaviour asks first.
        const SessionHdrDynamicState initialState = ResolveSessionHdrDynamicState(sessionDisplayFacts);
        const logging::LogField fields[] = {
            {"hdr_active", BoolText(sessionDisplayFacts.hdr_active)},
            {"sdr_white_level_nits", std::to_string(sessionDisplayFacts.sdr_white_level_nits)},
            {"max_luminance_nits", std::to_string(sessionDisplayFacts.max_luminance_nits)},
            {"paper_white_scale", std::to_string(initialState.paper_white_scale)},
            {"peak_scale", std::to_string(initialState.peak_scale)}};
        logging::log(logging::LogLevel::Info, "video_thread", "captured display colour scalars resolved",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    }

    // Capture dimensions
    const auto initialVisibleWindowSize =
        targetHwnd != nullptr && !IsIconic(targetHwnd) ? WgcVisibleWindowSize(targetHwnd) : std::nullopt;
    const int32_t sourceWidthSigned =
        useOdCapture ? static_cast<int32_t>(odSrc.Width()) : static_cast<int32_t>(item.Size().Width);
    const int32_t sourceHeightSigned =
        useOdCapture ? static_cast<int32_t>(odSrc.Height()) : static_cast<int32_t>(item.Size().Height);

    // OD: the desktop's declared mode format (frames may still arrive in a
    // different format — negotiated from the first acquired frame, see below).
    // WGC: the frame pool is explicitly created as BGRA8.
    char formatNameBuf[32];
    const char* preInitFormatName = useOdCapture
                                        ? OdCaptureFormatName(odSrc.Format(), formatNameBuf, sizeof(formatNameBuf))
                                        : "B8G8R8A8_UNORM (8-bit SDR)";

    std::ostringstream diag;
    diag << "target.kind=" << TargetKindName(target.kind) << ", target.description=\"" << target.description
         << "\", target.native_id=0x" << std::hex << target.native_id << std::dec
         << ", capture.visibleContentSize=" << sourceWidthSigned << "x" << sourceHeightSigned
         << ", capture.modeDescFormat=" << preInitFormatName << ", videoCodec="
         << (m_state.config.video_codec == VideoCodec::H264
                 ? "H264"
                 : (m_state.config.video_codec == VideoCodec::Hevc ? "HEVC" : "AV1"))
         << ", chroma=4:2:0, bitDepth=8, frameRate=" << m_state.config.frame_rate_num << "/"
         << m_state.config.frame_rate_den;

    if (target.kind == CaptureTarget::Kind::Window) {
        diag << ", window.handleValid=" << BoolText(windowHandleValid) << ", window.visible=" << BoolText(windowVisible)
             << ", window.minimized=" << BoolText(windowMinimized) << ", window.cloaked=" << BoolText(windowCloaked)
             << ", window.windowRect=" << windowWidth << "x" << windowHeight << ", window.clientRect=" << clientWidth
             << "x" << clientHeight;
    }

    if (sourceWidthSigned <= 0 || sourceHeightSigned <= 0) {
        std::ostringstream err;
        err << "capture source size invalid (<=0): " << sourceWidthSigned << "x" << sourceHeightSigned << "; preInit={"
            << diag.str() << "}";
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
        return;
    }

    uint32_t sourceWidth = static_cast<uint32_t>(sourceWidthSigned);
    uint32_t sourceHeight = static_cast<uint32_t>(sourceHeightSigned);

    if (!useOdCapture && native->capture_session &&
        (native->wgc_width != sourceWidth || native->wgc_height != sourceHeight ||
         native->wgc_format != wgcPlan.frame_pool_format)) {
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::Prepare,
                              "Retained capture size or pixel format changed; close its readers before retargeting");
        return;
    }
    auto& framePool = native->frame_pool;
    auto& captureSession = native->capture_session;
    auto& closedToken = native->closed_token;
    auto initializeWgcCapture = [&](std::optional<winrt::Windows::Graphics::SizeInt32> recordingSize = {}) -> bool {
        if (!useOdCapture && !captureSession) {
            try {
                winrt::com_ptr<IDXGIDevice> dxgiDev = d3dDevice.as<IDXGIDevice>();
                winrt::com_ptr<IInspectable> insp;
                winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.get(), insp.put()));
                auto d3dWinRTDev = insp.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

                const auto capSz = recordingSize ? *recordingSize : item.Size();
                // BGRA8 for the SDR window path (unchanged); scRGB FP16 when the hosting
                // display is HDR-active and HDR handling is on (wgcPlan). FP16 delivers
                // the real HDR signal instead of DWM's silent SDR tone-map.
                const auto wgcPoolFormat =
                    (wgcPlan.frame_pool_format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                        ? winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float
                        : winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
                framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::Create(
                    d3dWinRTDev, wgcPoolFormat, 3, capSz);

                native->wgc_width = static_cast<uint32_t>(capSz.Width);
                native->wgc_height = static_cast<uint32_t>(capSz.Height);
                native->wgc_format = wgcPlan.frame_pool_format;
                captureSession = framePool.CreateCaptureSession(item);
                captureSession.IsBorderRequired(false);
                // Drawn by the GPU compositor instead, like DXGI Output Duplication,
                // so both backends share one cursor path and layer order.
                captureSession.IsCursorCaptureEnabled(false);
                WgcMinUpdateIntervalResult intervalResult;
                const HRESULT intervalHr = ConfigureWgcMinUpdateInterval(
                    captureSession.as<winrt::Windows::Foundation::IInspectable>(), &intervalResult);
                if (FAILED(intervalHr)) {
                    char buf[112];
                    snprintf(buf, sizeof(buf), "WGC MinUpdateInterval configuration failed 0x%08lX",
                             static_cast<unsigned long>(intervalHr));
                    m_state.RecordFailure(intervalHr, ErrorPhase::VideoCapture, buf);
                    return false;
                }

                char effectiveMs[32] = "default";
                if (intervalResult.supported) {
                    snprintf(effectiveMs, sizeof(effectiveMs), "%.3f",
                             static_cast<double>(intervalResult.effective_ticks) / 10'000.0);
                }
                char targetFps[32];
                snprintf(targetFps, sizeof(targetFps), "%.3f",
                         static_cast<double>(m_state.config.frame_rate_num) /
                             static_cast<double>(m_state.config.frame_rate_den));
                const logging::LogField intervalFields[] = {{"supported", BoolText(intervalResult.supported)},
                                                            {"requested_ms", "1.000"},
                                                            {"effective_ms", effectiveMs},
                                                            {"target_fps", targetFps}};
                logging::log(intervalResult.supported ? logging::LogLevel::Info : logging::LogLevel::Warn,
                             "video_thread",
                             intervalResult.supported ? "WGC minimum update interval configured"
                                                      : "WGC minimum update interval unsupported; using OS default",
                             std::span<const logging::LogField>(intervalFields, std::size(intervalFields)));
                captureSession.StartCapture();

                if (!closedToken) {
                    closedToken = item.Closed([weak = std::weak_ptr<NativeState>(native)](const auto&, const auto&) {
                        if (const auto owner = weak.lock())
                            owner->source_lost.store(true, std::memory_order_release);
                    });
                }
            } catch (const winrt::hresult_error& e) {
                char buf[96];
                snprintf(buf, sizeof(buf), "WGC frame pool init failed 0x%08X",
                         static_cast<unsigned int>(e.code().value));
                m_state.RecordFailure(static_cast<HRESULT>(e.code().value), ErrorPhase::VideoCapture, buf);
                return false;
            }
        }
        return true;
    };
    if (!hasOutput) {
        if (!initializeWgcCapture())
            return;
        PumpRawReaders(*native);
        return;
    }

    // The screen-to-source mapping for the manually drawn cursor. A captured
    // window can be dragged while recording, and WGC follows it, so this has to
    // be re-read per cursor sample rather than frozen at session start: bounds
    // from t=0 offset the sprite by the whole move for the rest of the session.
    RECT wgcCursorBounds{};
    auto refreshWgcCursorBounds = [&]() {
        if (useOdCapture) {
            return;
        }
        if (targetIsMonitor) {
            MONITORINFO monitorInfo{};
            monitorInfo.cbSize = sizeof(monitorInfo);
            if (GetMonitorInfoW(reinterpret_cast<HMONITOR>(target.native_id), &monitorInfo) != FALSE)
                wgcCursorBounds = monitorInfo.rcMonitor;
            return;
        }
        RECT extendedFrameBounds{};
        if (SUCCEEDED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extendedFrameBounds,
                                            sizeof(extendedFrameBounds))) &&
            RectWidth(extendedFrameBounds) > 0 && RectHeight(extendedFrameBounds) > 0) {
            wgcCursorBounds = extendedFrameBounds;
            return;
        }
        RECT current{};
        if (GetWindowRect(targetHwnd, &current) != FALSE && RectWidth(current) > 0 && RectHeight(current) > 0) {
            wgcCursorBounds = current;
        }
    };
    if (!useOdCapture && !targetIsMonitor) {
        wgcCursorBounds = windowRect;
    }
    refreshWgcCursorBounds();

    // Determine crop region in monitor-local pixel coordinates.
    // CaptureRegion uses virtual-screen coordinates; subtract the monitor origin.
    bool hasCrop = false;
    const bool cropRequested = m_state.config.crop_region.has_value() && target.kind == CaptureTarget::Kind::Monitor;
    int32_t cropX = 0, cropY = 0;
    int32_t cropW = static_cast<int32_t>(sourceWidth);
    int32_t cropH = static_cast<int32_t>(sourceHeight);

    if (cropRequested) {
        const auto& region = *m_state.config.crop_region;
        HMONITOR hmon = reinterpret_cast<HMONITOR>(target.native_id);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfo(hmon, &mi)) {
            cropX = region.x - static_cast<int32_t>(mi.rcMonitor.left);
            cropY = region.y - static_cast<int32_t>(mi.rcMonitor.top);
            cropW = region.width;
            cropH = region.height;
            // Clamp to monitor-local bounds (avoid std::min/max — Windows macros interfere).
            if (cropX < 0)
                cropX = 0;
            if (cropY < 0)
                cropY = 0;
            const int32_t maxW = static_cast<int32_t>(sourceWidth) - cropX;
            const int32_t maxH = static_cast<int32_t>(sourceHeight) - cropY;
            if (cropW > maxW)
                cropW = maxW;
            if (cropH > maxH)
                cropH = maxH;
            if (cropW >= CaptureRegion::kMinDimension && cropH >= CaptureRegion::kMinDimension) {
                hasCrop = true;
            }
        }
    }

    if (cropRequested && !hasCrop) {
        std::ostringstream err;
        err << "requested Region is outside the selected monitor or too small after clamping; preInit={" << diag.str()
            << "}";
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
        return;
    }

    const uint32_t sourceContentWidth = hasCrop ? static_cast<uint32_t>(cropW) : sourceWidth;
    const uint32_t sourceContentHeight = hasCrop ? static_cast<uint32_t>(cropH) : sourceHeight;
    const bool fixedOutputRequested = m_state.config.output_width != 0 || m_state.config.output_height != 0;
    uint32_t encodeWidth =
        fixedOutputRequested ? m_state.config.output_width : AlignOutputDimensionEven(sourceContentWidth);
    uint32_t encodeHeight =
        fixedOutputRequested ? m_state.config.output_height : AlignOutputDimensionEven(sourceContentHeight);

    const bool dimsZero = (encodeWidth == 0 || encodeHeight == 0);
    const bool dimsEven = ((encodeWidth % 2u) == 0u) && ((encodeHeight % 2u) == 0u);
    diag << ", sourceContentSize=" << sourceContentWidth << "x" << sourceContentHeight
         << ", requestedOutputSize=" << m_state.config.output_width << "x" << m_state.config.output_height
         << ", encodeSize=" << encodeWidth << "x" << encodeHeight << ", encode.dimsZero=" << BoolText(dimsZero)
         << ", encode.evenAligned=" << BoolText(dimsEven)
         << ", firstFrameTexture=unavailable_pre_init, firstFrameTextureFormat=unavailable_pre_init";

    if (encodeWidth < 2 || encodeHeight < 2) {
        std::ostringstream err;
        err << "source " << sourceWidth << "x" << sourceHeight << " rounds to " << encodeWidth << "x" << encodeHeight
            << " — too small for NV12; preInit={" << diag.str() << "}";
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
        return;
    }

    const std::optional<OutputGeometry> outputGeometry =
        ResolveOutputGeometry({sourceContentWidth, sourceContentHeight}, {encodeWidth, encodeHeight});
    if (!outputGeometry.has_value()) {
        std::ostringstream err;
        err << "output geometry invalid for source " << sourceContentWidth << "x" << sourceContentHeight
            << " and output " << encodeWidth << "x" << encodeHeight << "; preInit={" << diag.str() << "}";
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
        return;
    }
    const ContentRect contentRect = outputGeometry->content;

    {
        std::lock_guard lk(m_state.stats_mutex);
        m_state.encode_width = encodeWidth;
        m_state.encode_height = encodeHeight;
        m_state.stats.source_size = {sourceContentWidth, sourceContentHeight};
        m_state.stats.output_size = {encodeWidth, encodeHeight};
        m_state.stats.content_rect = contentRect;
        m_state.stats.frame_rate_num = m_state.config.frame_rate_num;
        m_state.stats.frame_rate_den = m_state.config.frame_rate_den;
        m_state.stats.cfr = m_state.config.cfr;
        m_state.stats.container = m_state.config.container;
        m_state.stats.video_codec = m_state.config.video_codec;
        m_state.stats.audio_codec = m_state.config.audio_codec;
    }

    winrt::com_ptr<IDXGIDevice> dxgiDevice;
    winrt::com_ptr<IDXGIAdapter> recordingAdapter;
    DXGI_ADAPTER_DESC adapterDesc{};
    if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) ||
        FAILED(dxgiDevice->GetAdapter(recordingAdapter.put())) || FAILED(recordingAdapter->GetDesc(&adapterDesc))) {
        m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "Cannot identify the recording graphics adapter");
        return;
    }
    const int64_t captureAdapterLuid =
        exosnap::capability::PackAdapterLuid(adapterDesc.AdapterLuid.HighPart, adapterDesc.AdapterLuid.LowPart);
    m_state.diagnostics.SetCaptureAdapter(captureAdapterLuid, adapterDesc.VendorId);

    // The surfaces belong to the capture D3D device, so an explicit device that
    // resolved elsewhere (or failed to resolve) is refused with its structured
    // reason rather than silently rerouted to another GPU. Auto resolves to the
    // capture adapter, so it always passes here.
    const EncoderDeviceValidation device_validation = ValidateEncoderDeviceForCapture(
        m_state.config.encoder_device, m_state.config.resolved_encoder_device, captureAdapterLuid);
    if (!device_validation.ok) {
        m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, device_validation.reason);
        return;
    }
    // Composition and color conversion run on the recording device in the only
    // executable topology, so the processing role reports the same adapter while
    // staying a separate field a future split can populate truthfully.
    m_state.diagnostics.SetProcessingAdapter(captureAdapterLuid, adapterDesc.VendorId);
    m_state.diagnostics.SetEncoderAdapter(captureAdapterLuid, adapterDesc.VendorId);
    std::unique_ptr<IVideoEncoder> standaloneEncoder;
    IVideoEncoder* encoder = nullptr;
    bool sequenceHeaderPublished = false;
    if (hasOutput) {
        std::string encoderError;
        standaloneEncoder =
            m_state.video_encoder_factory->CreateForAdapter(adapterDesc.VendorId, m_state.config, encoderError);
        if (!standaloneEncoder) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, encoderError);
            return;
        }
        encoder = output ? output->OwnEncoder(std::move(standaloneEncoder)) : standaloneEncoder.get();
        {
            encoder->SetCodec(m_state.config.video_codec);
            encoder->SetBitDepth(m_state.config.bit_depth);
            encoder->SetChroma(m_state.config.chroma);
            encoder->SetCq(m_state.config.cq);
            encoder->SetRateControl(m_state.config.rate_control_mode, m_state.config.target_bitrate_kbps);
            // Keyframe interval (Settings → Advanced → Video). Must be set before
            // Configure() so InitEncoder derives gopLength/idrPeriod from it; without
            // this the encoder silently stays at its 2 s default and the selector has
            // no effect.
            encoder->SetKeyframeIntervalSecs(m_state.config.keyframe_interval_secs);
            // Submission regime. The keyframe cadence is media-time based either way;
            // this controls whether the backend's frame-count backstop stays armed. Under VFR the loop below submits
            // every frame the source produces, so a source faster than the configured rate would trip that counter
            // before the media-time boundary.
            encoder->SetConstantFrameRate(m_state.config.cfr);
            // Color signaling (fix for color-range-signaling bug): the encoded
            // bitstream itself must carry the same color description as the
            // VideoProcessor conversion below and the Matroska Colour element
            // (mux_thread.cpp), otherwise players/ffprobe that read color info from
            // the bitstream (all of them for AV1 — verified; container tags are
            // ignored) see an untagged/wrong-range stream regardless of correct
            // container tagging.
            encoder->SetColor(m_state.config.color);

            std::string err;
            if (!encoder->Open(d3dDevice.get(), err)) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "Video encoder open: " + err);
                return;
            }
            if (!encoder->Configure(encodeWidth, encodeHeight, m_state.config.frame_rate_num,
                                    m_state.config.frame_rate_den, err)) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode,
                                      "Video encoder configure: " + err + "; preInit={" + diag.str() + "}");
                return;
            }

            const auto header = encoder->SequenceHeader();
            if (!header.empty()) {
                std::vector<uint8_t> cp;
                if (m_state.config.video_codec == VideoCodec::H264) {
                    sequenceHeaderPublished = annexb::ExtractH264SpsAndPps(header.data(), header.size(), cp);
                } else if (m_state.config.video_codec == VideoCodec::Hevc) {
                    sequenceHeaderPublished = annexb::ExtractHevcVpsSpsPps(header.data(), header.size(), cp);
                } else {
                    char reason[256]{};
                    sequenceHeaderPublished =
                        codec_private::DeriveAv1CodecPrivate(header.data(), header.size(), cp, reason, sizeof(reason));
                }
                if (!sequenceHeaderPublished) {
                    m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode,
                                          "Video encoder sequence header could not produce codec private data");
                    return;
                }
                m_state.premux.PublishVideo(m_state.config.video_codec, std::move(cp));
            }

            // Capture the resolved encoder init parameters for the live diagnostics
            // snapshot and the on-disk session report, and emit them once as a
            // structured event so they reach the JSONL even if a later failure means no
            // final snapshot is produced. hdr_mode is a session-level concept the
            // encoder does not know, so it is filled from the config here.
            EncoderInitInfo enc_init = encoder->GetInitInfo();
            enc_init.hdr_mode = m_state.config.hdr_mode;
            m_state.diagnostics.SetEncoderInitInfo(enc_init);

            const char* rc_name = enc_init.rc_mode == RateControlMode::ConstantQuality   ? "cq"
                                  : enc_init.rc_mode == RateControlMode::VariableBitrate ? "vbr"
                                  : enc_init.rc_mode == RateControlMode::ConstantBitrate ? "cbr"
                                                                                         : "lossless";
            const std::vector<exosnap::engine::logging::LogField> init_fields = {
                {"codec", std::to_string(static_cast<int>(enc_init.codec))},
                {"preset", std::string(enc_init.backend_preset)},
                {"rc", rc_name},
                {"target_kbps", std::to_string(enc_init.target_bitrate_kbps)},
                {"max_kbps", std::to_string(enc_init.max_bitrate_kbps)},
                {"gop", std::to_string(enc_init.gop_length)},
                {"bit_depth", enc_init.bit_depth == BitDepth::Bit10 ? "10" : "8"},
                {"spatial_aq", enc_init.spatial_aq ? "1" : "0"},
                {"backend_b_ref_mode", std::string(enc_init.backend_b_ref_mode)},
                {"backend_multipass", std::string(enc_init.backend_multipass)},
                {"input_slots", std::to_string(enc_init.input_slots)},
                {"output_depth", std::to_string(enc_init.output_depth)},
            };
            exosnap::engine::logging::log(
                exosnap::engine::logging::LogLevel::Info, "encoder", "encoder.init",
                std::span<const exosnap::engine::logging::LogField>(init_fields.data(), init_fields.size()));
        }
    }

    const auto encoderInput = encoder ? encoder->GetInputRequirements() : EncoderInputRequirements{};
    const int32_t kSlotCount = encoder ? encoder->SlotCount() : 0;
    const auto inputValidation =
        ValidateEncoderInputForHost(encoderInput, m_state.config.video_codec, m_state.config.bit_depth,
                                    m_state.config.chroma, {encodeWidth, encodeHeight}, kSlotCount, d3dDevice.get());
    if (!inputValidation) {
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::Prepare,
                              std::string("Video encoder input: ") + inputValidation.message);
        return;
    }

    // Conversion and the persistent pool follow the configured backend's
    // native input declaration. No padded/cropped allocation is admitted yet.
    const bool tenBit = encoderInput.format == EncoderInputFormat::P010;

    // Expert 4:4:4 (8-bit H.264/HEVC): the VideoProcessor cannot emit 4:4:4, so it
    // performs geometry (crop/scale/letterbox) into a full-range BGRA intermediate,
    // and a compute shader converts that into the packed AYUV encoder surface. The 4:2:0 path is untouched. 4:4:4 is
    // 8-bit only and mutually exclusive with 10-bit / native HDR (blocked upstream).
    const bool chroma444 = encoderInput.format == EncoderInputFormat::Ayuv;
    const DXGI_FORMAT encodeFormat = D3D11EncoderInputFormat(encoderInput.format);

    // 4:4:4: the VideoProcessor output is a separate BGRA intermediate (RGB, geometry
    // only); the shader then writes AYUV into the encode textures. RgbToAyuvConverter
    // carries the BT.709 + range conversion the VideoProcessor does for 4:2:0.
    std::vector<winrt::com_ptr<ID3D11Texture2D>> vpRgbTextures(static_cast<size_t>(kSlotCount));
    RgbToAyuvConverter rgbToAyuv;
    if (chroma444) {
        const bool fullRange = m_state.config.color.range != ColorRange::Limited;
        std::string ayuvErr;
        if (!rgbToAyuv.Init(d3dDevice.get(), d3dContext.get(), encodeWidth, encodeHeight, fullRange, ayuvErr)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "RGB->AYUV shader init: " + ayuvErr);
            return;
        }
    }

    // HDR->SDR tone-map intermediate depth follows the encode target: a 10-bit
    // encode (P010) tone-maps into R10G10B10A2 so the extra depth survives the
    // RGB->P010 conversion; 8-bit encodes keep BGRA8, byte-identical to before.
    // This is the pure choice; it may fall back to BGRA8 at runtime if the device
    // rejects R10G10B10A2 as a VideoProcessor input (OD format negotiation below)
    // or as a render target (tone-map texture creation below).
    DXGI_FORMAT toneMapIntermediateFormat = ToneMapIntermediateFormat(tenBit);

    // Native HDR10 (PQ/BT.2020) requires a 10-bit P010 encode target. The caller
    // assembles BT.2020/PQ colour metadata and pins 10-bit together (see the HDR10
    // metadata assembly). If a future caller engages the native HDR path without
    // pinning 10-bit, the PQ converter would bind an 8-bit NV12 render target and
    // fail cryptically at RTV creation — catch the inconsistency up front instead.
    if (NativeHdr10BitDepthViolation(expectNativeHdr, m_state.config.bit_depth)) {
        m_state.RecordFailure(E_INVALIDARG, ErrorPhase::Prepare,
                              "native HDR10 output requires 10-bit (P010) but the session bit depth is 8-bit; "
                              "pin 10-bit bit depth for HDR10 capture");
        return;
    }

    std::vector<winrt::com_ptr<ID3D11Texture2D>> nv12Textures(static_cast<size_t>(kSlotCount));
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> videoEnum;
    winrt::com_ptr<ID3D11VideoProcessor> videoProcessor;
    std::vector<winrt::com_ptr<ID3D11VideoProcessorOutputView>> videoOutputViews(static_cast<size_t>(kSlotCount));
    EncoderInputLifetime encoderInputLifetime(*encoder);

    {
        // Video processor enumerator (shared across all slots)
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputWidth = sourceWidth;
        contentDesc.InputHeight = sourceHeight;
        contentDesc.OutputWidth = encodeWidth;
        contentDesc.OutputHeight = encodeHeight;
        contentDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        hr = videoDevice->CreateVideoProcessorEnumerator(&contentDesc, videoEnum.put());
        if (FAILED(hr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "CreateVideoProcessorEnumerator failed 0x%08lX", static_cast<unsigned long>(hr));
            m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
            return;
        }

        hr = videoDevice->CreateVideoProcessor(videoEnum.get(), 0, videoProcessor.put());
        if (FAILED(hr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "CreateVideoProcessor failed 0x%08lX", static_cast<unsigned long>(hr));
            m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
            return;
        }

        // Create the encode textures + VideoProcessor output views for each slot.
        // 4:2:0: the VP output view targets the NV12/P010 encode texture directly.
        // 4:4:4: the VP output view targets a BGRA intermediate (geometry only); the
        //        shader converts it into the AYUV encode texture registered below.
        for (int32_t i = 0; i < kSlotCount; ++i) {
            const D3D11_TEXTURE2D_DESC desc = D3D11EncoderInputTextureDesc(encoderInput);

            hr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &desc, nullptr, nv12Textures[i].put(),
                                                         exosnap::engine::GpuSurfaceOwner::EncoderInputs);
            if (FAILED(hr)) {
                char buf[96];
                snprintf(buf, sizeof(buf), "CreateTexture2D(%s[%d]) failed 0x%08lX",
                         chroma444 ? "AYUV" : (tenBit ? "P010" : "NV12"), static_cast<int>(i),
                         static_cast<unsigned long>(hr));
                m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
                return;
            }

            // The VideoProcessor output view target: BGRA intermediate for 4:4:4,
            // else the encode texture itself.
            ID3D11Texture2D* vpOutTex = nv12Textures[i].get();
            if (chroma444) {
                D3D11_TEXTURE2D_DESC rgbDesc = desc;
                rgbDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                rgbDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                hr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &rgbDesc, nullptr, vpRgbTextures[i].put(),
                                                             exosnap::engine::GpuSurfaceOwner::EncoderInputs);
                if (FAILED(hr)) {
                    char buf[96];
                    snprintf(buf, sizeof(buf), "CreateTexture2D(vpRgb[%d]) failed 0x%08lX", static_cast<int>(i),
                             static_cast<unsigned long>(hr));
                    m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
                    return;
                }
                vpOutTex = vpRgbTextures[i].get();
            }

            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
            ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovDesc.Texture2D.MipSlice = 0;

            hr = videoDevice->CreateVideoProcessorOutputView(vpOutTex, videoEnum.get(), &ovDesc,
                                                             videoOutputViews[i].put());
            if (FAILED(hr)) {
                char buf[80];
                snprintf(buf, sizeof(buf), "CreateVideoProcessorOutputView[%d] failed 0x%08lX", static_cast<int>(i),
                         static_cast<unsigned long>(hr));
                m_state.RecordFailure(hr, ErrorPhase::Prepare, buf);
                return;
            }

            std::string err;
            if (!encoder->RegisterSlotTexture(i, nv12Textures[i].get(), err)) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "Video encoder register slot: " + err);
                return;
            }
        }
    }

    // Apply source crop, contain-fit destination, and black letterbox bars once.
    // VideoProcessorBlt handles RGB->NV12/P010 conversion and GPU scaling.
    {
        D3D11_VIDEO_COLOR background{};
        background.RGBA.A = 1.0f;
        videoContext->VideoProcessorSetOutputBackgroundColor(videoProcessor.get(), FALSE, &background);

        // Make the RGB->NV12/P010 conversion deterministic. Without an
        // explicit color space the driver picks an implementation-defined
        // matrix/range (BT.601 vs BT.709, full vs studio), so the same desktop
        // could encode to subtly different colors on different GPUs and the
        // container carried no color tags at all. Pin the input to full-range
        // RGB (the desktop composite) and the YUV output to BT.709 with the
        // user-selected quantization range — Limited (studio 16-235, broadcast
        // standard, the default as of fix/color-range-signaling — common
        // consumer players ignore the range flag and always expand limited to
        // full, so Full-range recordings look permanently crushed there) or
        // Full (0-255, native screen precision, opt-in). The output range here
        // MUST match the range the container/bitstream is tagged with (see
        // color_metadata.h / RecorderConfig::color), so the same config value
        // drives both; otherwise there is a black-level mismatch. `fullRange`
        // is read from the live config, not hardcoded, so it always follows
        // the current default/selection automatically.
        const bool fullRange = m_state.config.color.range != ColorRange::Limited;
        if (chroma444) {
            // 4:4:4: the VideoProcessor does geometry only, emitting full-range BGRA
            // (no chroma subsampling); the RGB->AYUV shader applies BT.709 + the
            // selected quantization range. Input and output are both full-range RGB.
            if (videoContext1) {
                videoContext1->VideoProcessorSetStreamColorSpace1(videoProcessor.get(), 0,
                                                                  DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                videoContext1->VideoProcessorSetOutputColorSpace1(videoProcessor.get(),
                                                                  DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            } else {
                D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgbColorSpace{};
                rgbColorSpace.Usage = 0;
                rgbColorSpace.RGB_Range = 0; // full-range RGB (0-255)
                rgbColorSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
                videoContext->VideoProcessorSetStreamColorSpace(videoProcessor.get(), 0, &rgbColorSpace);
                videoContext->VideoProcessorSetOutputColorSpace(videoProcessor.get(), &rgbColorSpace);
            }
        } else if (videoContext1) {
            // Preferred path: explicit DXGI colour spaces. Input is the desktop's
            // full-range BT.709 RGB; output is BT.709 YUV in the selected range.
            // Drivers honour the quantization range here, so the encoded NV12/P010
            // genuinely carries the chosen range and matches the container tag
            // — no full-vs-limited mismatch, no crushed/washed levels.
            ConfigureSdrVideoProcessorColor(videoContext1.get(), videoProcessor.get(), fullRange);
        } else {
            // Legacy fallback (pre-Win10 / no ID3D11VideoContext1). The output
            // Nominal_Range is widely ignored here, so the result may not honour
            // the requested range — best effort only.
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColorSpace{};
            inputColorSpace.Usage = 0;     // 0 = playback (full-precision conversion)
            inputColorSpace.RGB_Range = 0; // 0 = full-range RGB (0-255)
            inputColorSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            videoContext->VideoProcessorSetStreamColorSpace(videoProcessor.get(), 0, &inputColorSpace);

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputColorSpace{};
            outputColorSpace.Usage = 0;
            outputColorSpace.YCbCr_Matrix = 1; // 1 = BT.709
            outputColorSpace.Nominal_Range =
                fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            videoContext->VideoProcessorSetOutputColorSpace(videoProcessor.get(), &outputColorSpace);
        }

        const RECT targetRect = {0, 0, static_cast<LONG>(encodeWidth), static_cast<LONG>(encodeHeight)};
        videoContext->VideoProcessorSetOutputTargetRect(videoProcessor.get(), TRUE, &targetRect);

        const RECT srcRect = {static_cast<LONG>(hasCrop ? cropX : 0), static_cast<LONG>(hasCrop ? cropY : 0),
                              static_cast<LONG>((hasCrop ? cropX : 0) + static_cast<int32_t>(sourceContentWidth)),
                              static_cast<LONG>((hasCrop ? cropY : 0) + static_cast<int32_t>(sourceContentHeight))};
        videoContext->VideoProcessorSetStreamSourceRect(videoProcessor.get(), 0, TRUE, &srcRect);

        const RECT dstRect = {static_cast<LONG>(contentRect.x), static_cast<LONG>(contentRect.y),
                              static_cast<LONG>(contentRect.x + contentRect.width),
                              static_cast<LONG>(contentRect.y + contentRect.height)};
        videoContext->VideoProcessorSetStreamDestRect(videoProcessor.get(), 0, TRUE, &dstRect);
    }

    // --- DXGI OD captured frame texture + cursor resources ---
    // odCapturedTex: persistent texture we CopyResource into after each DXGI OD acquire.
    // DXGI OD textures are owned by the duplication interface and must be released before the
    // next AcquireNextFrame, so we always copy to this texture first.
    //
    // Format negotiation: the desktop framebuffer is BGRA8 on an 8-bit SDR
    // desktop but R10G10B10A2 on a 10 bpc SDR desktop (e.g. NVIDIA "Output
    // color depth: 10 bpc"). DXGI_OUTDUPL_DESC.ModeDesc.Format is NOT reliable
    // for this decision (measured: FP16 ModeDesc with BGRA8 frames on an
    // Advanced-Color desktop), so odCapturedTex is created lazily from the
    // FIRST acquired frame's actual texture desc. CopyResource silently does
    // nothing on format mismatch, which previously starved the encoder and
    // surfaced minutes later as an opaque mux timeout — an unsupported format
    // is now an explicit ErrorPhase::VideoCapture failure instead.
    //
    // Two roles, and they differ by pacing path. Without phase-correct pacing this is
    // the current captured desktop, rewritten by every acquire. With it, the ring
    // takes over the drain and this becomes the HELD SCREEN: the last emitted
    // desktop, rotated in by AdoptEmittedAsHeldScreen, which is what
    // ShouldRecompositeHeldScreen re-composites on a tick with no fresh capture but a
    // moved cursor or webcam. Either way it must track the newest screen the encode
    // has seen — a write that happens only once leaves the recording reverting to
    // that one frame for the rest of the session.
    winrt::com_ptr<ID3D11Texture2D> odCapturedTex;
    DXGI_FORMAT odFrameFormat = DXGI_FORMAT_UNKNOWN; // set when odCapturedTex is created
    bool odCapturedTexValid = false;
    int64_t odCapturedFrameTicks100ns = 0;

    // HDR (scRGB FP16) capture: odCapturedTex/ring textures hold the raw FP16
    // frames, and a per-emitted-frame tone-map pass converts them into hdrSdrTex
    // (an SDR BGRA8 surface) that then follows the normal SDR VideoProcessor
    // route. hdrToneMapActive is decided during first-frame negotiation.
    bool hdrToneMapActive = false;
    // The tone-map pass runs the SDR curve instead: the source is an SDR desktop
    // delivered as linear scRGB (Advanced Color Management), not an HDR one.
    bool hdrToneMapSdrSource = false;
    // The tone-map source is PQ-encoded R10G10B10A2 (an HDR desktop whose
    // duplication did not offer FP16), not linear scRGB.
    bool hdrToneMapPqSource = false;
    HdrToneMapper hdrToneMapper;
    winrt::com_ptr<ID3D11Texture2D> hdrSdrTex;

    // Native HDR10 (PQ/BT.2020 -> P010) capture: the captured HDR surface is
    // converted straight into the P010 encode slot, bypassing the SDR compositor
    // and the VideoProcessor (which cannot convert HDR colour spaces). Decided at
    // first-frame negotiation.
    bool hdrNativeActive = false;
    bool hdrPqInputIsPq = false; // true when the source is an already-PQ HDR10 R10G10B10A2 desktop
    HdrPqConverter hdrPqConverter;
    HdrToneMapper hdrPqLinearizer;
    winrt::com_ptr<ID3D11Texture2D> hdrLinearTex;

    // Per-frame content luminance. One compute dispatch over the pre-encode
    // surface feeds both consumers: the stream's content light levels, which
    // become the file's HDR10 MaxCLL/MaxFALL, and a smoothed content peak that
    // replaces the display-derived tone-map knee. Runs on a native HDR10 or a
    // tone-mapped HDR session only -- plain SDR has nothing to analyse, and an
    // SDR Advanced-Color desktop (OdCaptureMode::SdrScrgb) has no roll-off to
    // place. Everything that interprets the numbers lives in frame_luminance.h.
    FrameLuminanceAnalyzer frameLuminance;
    ContentPeakSmoother contentPeak;
    StreamLuminanceAccumulator contentLightLevels;
    bool frameLuminanceFailedLogged = false;
    // The knee the tone-map pass currently holds; a non-positive value means it
    // holds no measured one yet (see ContentPeakScaleChangedMaterially).
    float hdrToneMapAppliedPeakScale = 0.0f;

    // The WGC path decides its HDR handling up front from wgcPlan (the frame
    // pool format is *requested*, not negotiated from frames). A WGC FP16 pool is
    // always scRGB linear — never an already-PQ desktop — so hdrPqInputIsPq stays
    // false. The OD path leaves
    // these untouched here and sets them during first-frame negotiation instead.
    if (!useOdCapture) {
        hdrToneMapActive = (wgcPlan.mode == OdCaptureMode::HdrToneMap);
        hdrNativeActive = (wgcPlan.mode == OdCaptureMode::HdrNative);
    }

    bool odCursorShapeValid = false;
    bool odCursorVisible = false;
    int32_t odCursorPosX = 0;
    int32_t odCursorPosY = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO odCursorShapeInfo{};
    std::vector<uint8_t> odCursorBitmap;

    // --- Win32 seed for the OD cursor (see seedOdCursorFromWin32) -----------
    // Output Duplication reports pointer position and shape as CHANGES, never as
    // an initial state, so both flags above stay false until the pointer first
    // moves. A recording of a desktop nobody touches would therefore carry no
    // cursor at all despite capture_cursor being on. GetCursorInfo has the
    // current state at any instant and fills the gap until DXGI speaks.
    bool odPointerReportedByDxgi = false;
    HCURSOR odSeedCursorHandle = nullptr;
    Win32CursorBitmap odSeedCursorBitmap;
    // Screen coordinates from GetCursorInfo are virtual-desktop; DXGI pointer
    // positions are output-local. This origin is the one conversion between them
    // and is used by nothing else.
    POINT odDesktopOrigin{0, 0};
    bool odDesktopOriginValid = false;
    if (useOdCapture) {
        MONITORINFO odMonitorInfo{};
        odMonitorInfo.cbSize = sizeof(odMonitorInfo);
        if (GetMonitorInfoW(reinterpret_cast<HMONITOR>(target.native_id), &odMonitorInfo) != FALSE) {
            odDesktopOrigin.x = odMonitorInfo.rcMonitor.left;
            odDesktopOrigin.y = odMonitorInfo.rcMonitor.top;
            odDesktopOriginValid = true;
        }
    }
    std::vector<uint8_t> odCursorUploadBgra;
    HCURSOR wgcCursorHandle = nullptr;
    Win32CursorBitmap wgcCursorBitmap;
    std::vector<uint8_t> wgcCursorUploadBgra;
    std::vector<uint8_t> wgcCursorInvertUploadBgra;
    int32_t wgcCursorPosX = 0;
    int32_t wgcCursorPosY = 0;
    bool wgcCursorVisible = false;

    VisualGenerations visualGenerations{};

    struct VisualSceneTrace {
        uint64_t samples = 0;
        uint64_t changes = 0;
        uint64_t images_updated = 0;
        uint64_t history_busy = 0;
        uint64_t history_missing = 0;
        uint64_t held_recompositions = 0;
        uint64_t composites = 0;
    };
    VisualSceneTrace visualTrace;
    // Why the manually drawn WGC pointer is or is not in a frame. Every exit in
    // sampleWgcCursor below is silent by design -- an absent pointer is a normal
    // state, not a failure -- which leaves an absent pointer and a broken one
    // indistinguishable from the outside. These counters separate them: an OS
    // that reports no visible cursor, a sprite that will not rasterize, and a
    // mapping with no bounds to map into are three different answers, and only
    // the last two are defects. Reported once per session, plus one line per
    // change of outcome so a transition has a timestamp to correlate against.
    struct WgcCursorTrace {
        uint64_t samples = 0;
        uint64_t info_failed = 0;
        uint64_t not_showing = 0;
        uint64_t null_handle = 0;
        uint64_t bitmap_failed = 0;
        uint64_t bounds_invalid = 0;
        uint64_t dpi_scope_failed = 0;
        uint64_t handle_changes = 0;
        uint64_t position_changes = 0;
        uint64_t generation_bumps = 0;
        uint64_t recomposited_for_overlay = 0;
        uint64_t draw_calls = 0;
        uint64_t draw_clipped_out = 0;
        uint64_t draw_submitted = 0;
        uint64_t invert_submitted = 0;
        uint64_t draw_failed = 0;
        bool have_outcome = false;
        WgcCursorSampleOutcome outcome = WgcCursorSampleOutcome::Sampled;
    };
    WgcCursorTrace wgcCursorTrace;
    auto noteWgcCursorOutcome = [&](WgcCursorSampleOutcome outcome, const CURSORINFO& info) {
        if (wgcCursorTrace.have_outcome && outcome == wgcCursorTrace.outcome) {
            return;
        }
        wgcCursorTrace.have_outcome = true;
        wgcCursorTrace.outcome = outcome;
        const logging::LogField fields[] = {{"outcome", WgcCursorSampleOutcomeName(outcome)},
                                            {"sample", std::to_string(wgcCursorTrace.samples)},
                                            {"showing", (info.flags & CURSOR_SHOWING) != 0 ? "true" : "false"},
                                            {"cursor_handle", HandleToken(info.hCursor)},
                                            {"screen_x", std::to_string(info.ptScreenPos.x)},
                                            {"screen_y", std::to_string(info.ptScreenPos.y)},
                                            {"bounds", RectToken(wgcCursorBounds)},
                                            {"mapped_x", std::to_string(wgcCursorPosX)},
                                            {"mapped_y", std::to_string(wgcCursorPosY)},
                                            {"visible", wgcCursorVisible ? "true" : "false"},
                                            {"generation", std::to_string(visualGenerations.cursor)}};
        logging::log(logging::LogLevel::Info, "video_thread", "wgc cursor sample outcome changed",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    };
    VisualFrameKey lastCompositedKey{};
    bool haveLastCompositedKey = false;
    // Validate an acquired OD frame; on the FIRST frame, negotiate the session
    // capture format and create odCapturedTex to match it. Cheap on the
    // steady-state path (one CPU-side GetDesc + compare per acquire).
    //
    //   Ok    — frame matches the negotiated format; safe to CopyResource.
    //   Skip  — foreign-format frame interleaved into the stream (measured on
    //           a 10 bpc SDR desktop: the legacy duplication delivers a BGRA8
    //           stream with occasional FP16 frames). The caller releases the
    //           frame and continues; the negotiated stream keeps feeding the
    //           encoder and CFR duplication bridges the gap.
    //   Fatal — first frame in an unsupported format, or a size change. An
    //           explicit ErrorPhase::VideoCapture failure has been recorded
    //           (previously this starved the encoder silently and surfaced as
    //           an opaque "codec private data" mux error at stop).
    enum class OdFrameCheck { Ok, Skip, Fatal };
    bool odForeignFrameLogged = false;
    // On an HDR-active display, OD hands out BGRA8 SDR compatibility ("seed")
    // frames interleaved with the real scRGB FP16 desktop frames — reliably so
    // right after DuplicateOutput1. When HDR handling is on, the session must
    // negotiate its format from a real HDR frame, not lock onto an SDR seed, or
    // an HDR desktop would silently record as DWM-tone-mapped SDR (and native
    // HDR10 could never engage). Skip a bounded number of leading SDR frames
    // while waiting for the HDR format; if none arrives, fall through to normal
    // negotiation (SDR for tone-map; the native guard then reports honestly).
    int odHdrSeedSkips = 0;
    bool odHdrSeedLogged = false;
    constexpr int kMaxHdrSeedSkips = 240;
    auto checkOdFrame = [&](ID3D11Texture2D* rawTex) -> OdFrameCheck {
        D3D11_TEXTURE2D_DESC rawDesc{};
        rawTex->GetDesc(&rawDesc);

        if (odCapturedTex == nullptr && odSrc.HdrActive() && m_state.config.hdr_mode != HdrMode::Off &&
            rawDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM && odHdrSeedSkips < kMaxHdrSeedSkips) {
            ++odHdrSeedSkips;
            if (!odHdrSeedLogged) {
                odHdrSeedLogged = true;
                logging::log(logging::LogLevel::Info, "video_thread",
                             "HDR display delivered an SDR seed frame; waiting for the scRGB HDR format", {});
            }
            return OdFrameCheck::Skip;
        }

        if (odCapturedTex != nullptr) {
            if (rawDesc.Format == odFrameFormat && rawDesc.Width == sourceWidth && rawDesc.Height == sourceHeight) {
                return OdFrameCheck::Ok;
            }
            if (rawDesc.Width != sourceWidth || rawDesc.Height != sourceHeight) {
                std::ostringstream err;
                err << "DXGI OD: capture frame size changed during session to " << rawDesc.Width << "x"
                    << rawDesc.Height << " (expected " << sourceWidth << "x" << sourceHeight
                    << "); restart recording to reconfigure";
                m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
                return OdFrameCheck::Fatal;
            }
            if (!odForeignFrameLogged) {
                odForeignFrameLogged = true;
                char fmtBuf[32];
                char negBuf[32];
                const logging::LogField fields[] = {
                    {"frameFormat", OdCaptureFormatName(rawDesc.Format, fmtBuf, sizeof(fmtBuf))},
                    {"negotiatedFormat", OdCaptureFormatName(odFrameFormat, negBuf, sizeof(negBuf))}};
                logging::log(logging::LogLevel::Warn, "video_thread",
                             "DXGI OD delivered a frame in a foreign format; skipping such frames this session",
                             std::span<const logging::LogField>(fields, std::size(fields)));
            }
            // Frames discarded during pause are intentional, not drops (same
            // convention as the drain loops' diag_recording gating).
            if (!m_state.pause_requested.load()) {
                m_state.diagnostics.OnFrameDroppedCoalesced();
            }
            return OdFrameCheck::Skip;
        }

        OdCaptureMode capMode = OdCaptureMode::Sdr;
        const bool hdr10OutputSupported = CodecSupportsHdr10Native(m_state.config.video_codec);
        if (!ResolveOdCaptureMode(rawDesc.Format, m_state.config.hdr_mode, odSrc.HdrActive(), hdr10OutputSupported,
                                  capMode)) {
            char fmtBuf[32];
            std::ostringstream err;
            err << "DXGI OD: unsupported desktop capture format "
                << OdCaptureFormatName(rawDesc.Format, fmtBuf, sizeof(fmtBuf));
            if (rawDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                // FP16 arrives only on an HDR desktop; the sole way to reach here
                // is HdrMode::Off, where HDR handling is disabled by request.
                err << "; the capture display is in HDR mode but HDR handling is off. "
                    << "Enable HDR tone-mapping, or switch the display to SDR. preInit={" << diag.str() << "}";
            } else {
                err << "; supported: B8G8R8A8_UNORM (8-bit SDR), R10G10B10A2_UNORM (10 bpc SDR), "
                    << "R16G16B16A16_FLOAT (HDR, tone-mapped or native HDR10). preInit={" << diag.str() << "}";
            }
            m_state.RecordFailure(static_cast<int32_t>(DXGI_ERROR_UNSUPPORTED), ErrorPhase::VideoCapture, err.str());
            return OdFrameCheck::Fatal;
        }
        // An SDR scRGB (Advanced Color) desktop runs the same shader pass as the
        // tone-map — FP16 source -> SDR intermediate -> VideoProcessor — but with
        // the SDR curve (clamp + sRGB OETF, no roll-off).
        const bool sdrScrgb = (capMode == OdCaptureMode::SdrScrgb);
        const bool toneMap = (capMode == OdCaptureMode::HdrToneMap) || sdrScrgb;
        const bool nativeHdr = (capMode == OdCaptureMode::HdrNative);
        // The caller committed BT.2020/PQ colour metadata + 10-bit for a native
        // session; if the display instead delivered a surface that resolves to
        // something else, the tags would not match the pixels. Fail explicitly
        // rather than encode a mislabelled stream. Two distinct causes reach this
        // branch: the display never delivered a native-HDR-capable surface (a real
        // duplication/capability limitation), or the display's own HDR toggle was
        // switched off after expectNativeHdr was decided at session start (a live
        // state change, not a capability gap). odSrc.HdrActive() distinguishes
        // them: Open() AND Reopen() both re-read it live, so by the time the first
        // frame is finally negotiated (possibly after one or more start-hold
        // Reopen() retries) it reflects the display's CURRENT HDR state, while
        // expectNativeHdr stays frozen from the moment the session opened OD.
        if (expectNativeHdr && !nativeHdr) {
            char fmtBuf[32];
            std::ostringstream err;
            if (!odSrc.HdrActive()) {
                err << "DXGI OD: HDR was turned off on this display after the recording "
                    << "started, before the first frame could be captured; the session's "
                    << "already-committed HDR10 colour metadata no longer matches the "
                    << "desktop. Stop and restart the recording. preInit={" << diag.str() << "}";
            } else {
                err << "DXGI OD: native HDR10 output was configured but the display delivered a "
                    << OdCaptureFormatName(rawDesc.Format, fmtBuf, sizeof(fmtBuf))
                    << " surface that cannot carry it (Advanced-Color duplication unavailable). "
                    << "preInit={" << diag.str() << "}";
            }
            m_state.RecordFailure(static_cast<int32_t>(DXGI_ERROR_UNSUPPORTED), ErrorPhase::VideoCapture, err.str());
            return OdFrameCheck::Fatal;
        }
        // scRGB FP16 tone-map and native HDR10 both sample the capture texture as
        // a shader resource; only the plain SDR path feeds the VideoProcessor
        // directly from a render-target texture.
        const bool needsSrvSource = toneMap || nativeHdr;
        if (rawDesc.Width != sourceWidth || rawDesc.Height != sourceHeight) {
            std::ostringstream err;
            err << "DXGI OD: capture frame size " << rawDesc.Width << "x" << rawDesc.Height
                << " does not match duplicated output " << sourceWidth << "x" << sourceHeight << "; preInit={"
                << diag.str() << "}";
            m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
            return OdFrameCheck::Fatal;
        }

        // The format fed to the VideoProcessor must be a supported VP INPUT on
        // this driver, or every CreateVideoProcessorInputView would fail per tick
        // without a recorded failure — silent starvation one stage later. For a
        // tone-mapped HDR desktop the VP input is the tone-map output (BGRA8, or
        // R10G10B10A2 for a 10-bit encode), not the FP16 capture format (the D3D11
        // VP cannot convert scRGB HDR at all). The native HDR10 path never touches
        // the VP, so it skips this check.
        if (!nativeHdr) {
            auto vpInputSupported = [&](DXGI_FORMAT fmt, HRESULT& hr, UINT& support) {
                support = 0;
                hr = videoEnum->CheckVideoProcessorFormat(fmt, &support);
                return SUCCEEDED(hr) && (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0;
            };
            DXGI_FORMAT vpInputFormat = toneMap ? toneMapIntermediateFormat : rawDesc.Format;
            HRESULT supHr = S_OK;
            UINT formatSupport = 0;
            // Graceful fallback: a driver that rejects the 10-bit R10G10B10A2
            // tone-map intermediate as a VP input keeps recording at BGRA8 (the
            // historic default, universally supported) rather than failing.
            // Shared with the WGC HDR init path — see DemoteToneMapFormatIfUnsupportedVpInput.
            if (toneMap) {
                vpInputFormat = DemoteToneMapFormatIfUnsupportedVpInput(videoEnum.get(), vpInputFormat);
                toneMapIntermediateFormat = vpInputFormat;
            }
            if (!vpInputSupported(vpInputFormat, supHr, formatSupport)) {
                char fmtBuf[32];
                std::ostringstream err;
                err << "DXGI OD: capture format " << OdCaptureFormatName(vpInputFormat, fmtBuf, sizeof(fmtBuf))
                    << " is not a supported VideoProcessor input on this driver (CheckVideoProcessorFormat hr=0x"
                    << std::hex << static_cast<unsigned long>(supHr) << ", support=0x" << formatSupport << std::dec
                    << "); preInit={" << diag.str() << "}";
                m_state.RecordFailure(static_cast<int32_t>(DXGI_ERROR_UNSUPPORTED), ErrorPhase::VideoCapture,
                                      err.str());
                return OdFrameCheck::Fatal;
            }
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = sourceWidth;
        desc.Height = sourceHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = rawDesc.Format; // negotiated from the actual frame, not ModeDesc
        desc.SampleDesc = {1, 0};
        desc.Usage = D3D11_USAGE_DEFAULT;
        // SDR: the VP reads odCapturedTex directly (kept as a render target as
        // before). Tone-map and native HDR10: the shader pass samples
        // odCapturedTex/ring as a shader resource, so bind for SRV instead.
        desc.BindFlags = needsSrvSource ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_RENDER_TARGET;

        HRESULT odHr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &desc, nullptr, odCapturedTex.put(),
                                                               exosnap::engine::GpuSurfaceOwner::CaptureHeld);
        if (FAILED(odHr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "CreateTexture2D(odCapturedTex) failed 0x%08lX",
                     static_cast<unsigned long>(odHr));
            m_state.RecordFailure(odHr, ErrorPhase::Prepare, buf);
            return OdFrameCheck::Fatal;
        }
        odFrameFormat = rawDesc.Format;
        hdrToneMapActive = toneMap;
        hdrToneMapSdrSource = sdrScrgb;
        hdrToneMapPqSource = toneMap && !sdrScrgb && odSrc.Format() == DXGI_FORMAT_R10G10B10A2_UNORM;
        hdrNativeActive = nativeHdr;
        hdrPqInputIsPq = (rawDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);

        char fmtBuf[32];
        char modeBuf[32];
        const logging::LogField fields[] = {
            {"frameFormat", OdCaptureFormatName(odFrameFormat, fmtBuf, sizeof(fmtBuf))},
            {"modeDescFormat", OdCaptureFormatName(odSrc.Format(), modeBuf, sizeof(modeBuf))},
            {"handling",
             nativeHdr ? "native HDR10 PQ/BT.2020 -> P010" : (toneMap ? "HDR scRGB -> SDR BT.709 tone-map" : "SDR")}};
        logging::log(logging::LogLevel::Info, "video_thread", "DXGI OD capture format negotiated",
                     std::span<const logging::LogField>(fields, std::size(fields)));
        return OdFrameCheck::Ok;
    };

    // --- GPU compositing resources ---
    // OD and WGC compositing operate in source coordinates. VideoProcessorBlt then
    // applies crop, contain-fit scaling, letterbox background, and RGB->NV12/P010.
    // For OD the compositor's render target must match the negotiated capture
    // format, so Init is deferred until after the first frame (see below).
    const auto visualRuntime = m_state.config.visual_scene;
    const bool needsGpuCompositor = visualRuntime != nullptr || m_state.config.capture_cursor;
    const uint32_t compositorWidth = sourceWidth;
    const uint32_t compositorHeight = sourceHeight;

    GpuCompositor gpuCompositor;
    std::unique_ptr<GpuCompositor> reducedCompositor;
    GpuCompositor* activeGpuCompositor = &gpuCompositor;
    bool gpuCompositorReady = false;
    std::unique_ptr<VisualSceneConsumer> visualConsumer;
    bool visualCachesPending = false;
    auto previewAllowsReduced = [&]() {
        if (!m_state.preview_shared_handle_cb)
            return true;
        const auto demand = visualRuntime ? visualRuntime->PreviewPixelDemand() : std::nullopt;
        return demand && demand->width <= encodeWidth && demand->height <= encodeHeight;
    };
    auto maintainVisualScene = [&]() -> bool {
        if (reducedCompositor && activeGpuCompositor == reducedCompositor.get() && !previewAllowsReduced()) {
            // Promote once per session before sampling; later shrinking is deferred
            // to avoid resize oscillation and repeated GPU resource replacement.
            if (!gpuCompositor.TransferVisualCachesFrom(*reducedCompositor)) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "Composition demand cache transfer failed");
                return false;
            }
            activeGpuCompositor = &gpuCompositor;
            ++visualGenerations.overlay;
            const logging::LogField fields[] = {{"width", std::to_string(sourceWidth)},
                                                {"height", std::to_string(sourceHeight)}};
            logging::log(logging::LogLevel::Info, "video_thread", "Preview demand promoted composition to source size",
                         fields);
        }
        if (!visualRuntime)
            return true;
        if (!visualConsumer) {
            auto prepared = VisualSceneConsumer::Prepare(visualRuntime, {d3dContext.get(), native->device_generation});
            if (!prepared.succeeded()) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, prepared.error()->context);
                return false;
            }
            visualConsumer = std::move(*prepared.value());
            visualCachesPending = !visualConsumer->NeedsRefresh();
        } else if (visualConsumer->NeedsRefresh()) {
            auto refreshed = visualConsumer->Refresh();
            if (!refreshed.succeeded()) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, refreshed.error()->context);
                return false;
            }
            if (*refreshed.value() == ReadResult::Busy)
                return true;
            if (*refreshed.value() == ReadResult::Updated)
                visualCachesPending = true;
        }
        if (gpuCompositorReady && visualCachesPending) {
            std::string error;
            if (!activeGpuCompositor->PrepareVisualImages(visualConsumer->ImageSources(), error) ||
                !activeGpuCompositor->PrepareVisualSprites(visualConsumer->ItemCount(), error)) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU visual preparation: " + error);
                return false;
            }
            visualCachesPending = false;
        }
        return true;
    };
    auto sourceContentRect = [&]() {
        return WebcamPixelRect{hasCrop ? cropX : 0, hasCrop ? cropY : 0, static_cast<int>(sourceContentWidth),
                               static_cast<int>(sourceContentHeight)};
    };
    auto sampleVisualScene = [&](uint64_t time100ns) {
        VisualSceneConsumer::Frame frame;
        if (visualConsumer) {
            frame = visualConsumer->Sample(CaptureTime100ns{time100ns}, sourceContentRect(),
                                           VisualCompositionMode::Recording);
            ++visualTrace.samples;
            if (frame.Changed()) {
                ++visualGenerations.overlay;
                ++visualTrace.changes;
            }
            const auto items = frame.Items();
            for (size_t index = 0; index < items.size(); ++index) {
                const auto& item = items[index];
                if (item.image_result == ReadResult::Updated &&
                    std::ranges::none_of(items.first(index), [&](const auto& previous) {
                        return previous.image_result == ReadResult::Updated && previous.token == item.token &&
                               previous.resource_id == item.resource_id &&
                               previous.image_sequence == item.image_sequence;
                    })) {
                    ++visualTrace.images_updated;
                    m_state.diagnostics.OnWebcamGenerationChanged();
                }
                if (item.sprites)
                    m_state.diagnostics.OnVisualHistorySample(item.sample_result == ReadResult::Busy,
                                                              item.sample_result == ReadResult::NotReady);
                if (item.sprites && item.sample_result == ReadResult::Busy)
                    ++visualTrace.history_busy;
                if (item.sprites && item.sample_result == ReadResult::NotReady)
                    ++visualTrace.history_missing;
            }
        }
        return frame;
    };
    auto drawVisualScene = [&](const VisualSceneConsumer::Frame& frame) -> bool {
        size_t index = 0;
        for (const auto& view : frame.Items()) {
            std::string error;
            const bool drawn =
                view.sprites ? activeGpuCompositor->DrawVisualSprite(index, view.token, view.resource_id, *view.sprites,
                                                                     sourceContentRect(), error)
                : view.gpu   ? activeGpuCompositor->DrawVisualGpu(view.gpu->view, view.image_rect,
                                                                  view.item->properties.placement.mirror, error,
                                                                  view.image_opacity)
                             : !view.cache_valid || activeGpuCompositor->DrawVisualImage(
                                                      view.token, view.resource_id, view.image_sequence, view.image,
                                                      view.image_rect, view.item->properties.placement.mirror,
                                                      view.item->chroma_key, error, view.image_opacity);
            if (!drawn) {
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU visual composite: " + error);
                return false;
            }
            ++index;
        }
        return true;
    };
    auto noteVisualSceneComposited = [&](const VisualSceneConsumer::Frame& frame) {
        if (const auto sequence = frame.PublicationSequence(); sequence != 0) {
            m_state.composited_visual_scene_sequence.store(sequence, std::memory_order_release);
            m_state.composited_visual_scene_revision.store(frame.Revision().value, std::memory_order_release);
        }
        if (!frame.Items().empty())
            ++visualTrace.composites;
    };
    // Fill in the pointer state Output Duplication has not reported yet. Runs on
    // every composited frame until DXGI delivers its own pointer update, then
    // never again: DXGI's shape is the authoritative one (it carries masked and
    // monochrome types this synthesis cannot express), and a seed that kept
    // overwriting it would fight the capture backend.
    auto seedOdCursorFromWin32 = [&]() {
        if (!useOdCapture || !m_state.config.capture_cursor || odPointerReportedByDxgi || !odDesktopOriginValid) {
            return;
        }

        CURSORINFO cursorInfo{};
        cursorInfo.cbSize = sizeof(cursorInfo);
        if (GetCursorInfo(&cursorInfo) == FALSE || (cursorInfo.flags & CURSOR_SHOWING) == 0 ||
            cursorInfo.hCursor == nullptr) {
            if (odCursorVisible) {
                odCursorVisible = false;
                ++visualGenerations.cursor;
            }
            return;
        }

        if (cursorInfo.hCursor != odSeedCursorHandle || odSeedCursorBitmap.bgra.empty()) {
            Win32CursorBitmap next;
            if (!CaptureWin32CursorBitmap(cursorInfo.hCursor, next)) {
                return;
            }
            odSeedCursorHandle = cursorInfo.hCursor;
            odSeedCursorBitmap = std::move(next);
            odCursorShapeInfo = DXGI_OUTDUPL_POINTER_SHAPE_INFO{};
            odCursorShapeInfo.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
            odCursorShapeInfo.Width = static_cast<UINT>(odSeedCursorBitmap.width);
            odCursorShapeInfo.Height = static_cast<UINT>(odSeedCursorBitmap.height);
            odCursorShapeInfo.Pitch = static_cast<UINT>(odSeedCursorBitmap.width) * 4u;
            odCursorShapeInfo.HotSpot.x = static_cast<UINT>(odSeedCursorBitmap.hotspot_x);
            odCursorShapeInfo.HotSpot.y = static_cast<UINT>(odSeedCursorBitmap.hotspot_y);
            odCursorBitmap = odSeedCursorBitmap.bgra;
            odCursorShapeValid = true;
            ++visualGenerations.cursor;
        }

        // DXGI's PointerPosition is the sprite's top-left; GetCursorInfo reports
        // the hotspot. Subtracting it here keeps both producers on one
        // convention, which is what lets drawCursorGpu stay untouched.
        const int32_t x =
            static_cast<int32_t>(cursorInfo.ptScreenPos.x - odDesktopOrigin.x) - odSeedCursorBitmap.hotspot_x;
        const int32_t y =
            static_cast<int32_t>(cursorInfo.ptScreenPos.y - odDesktopOrigin.y) - odSeedCursorBitmap.hotspot_y;
        if (!odCursorVisible || x != odCursorPosX || y != odCursorPosY) {
            odCursorVisible = true;
            odCursorPosX = x;
            odCursorPosY = y;
            ++visualGenerations.cursor;
        }
    };

    auto drawCursorGpu = [&]() -> bool {
        if (!useOdCapture || !m_state.config.capture_cursor || !odCursorVisible || !odCursorShapeValid) {
            return true;
        }
        if (odCursorShapeInfo.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR &&
            odCursorShapeInfo.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            return true;
        }
        if (odCursorBitmap.empty()) {
            return true;
        }

        const CursorSpriteClip clip =
            ClipCursorSprite(odCursorPosX, odCursorPosY, static_cast<int32_t>(odCursorShapeInfo.Width),
                             static_cast<int32_t>(odCursorShapeInfo.Height), static_cast<int32_t>(compositorWidth),
                             static_cast<int32_t>(compositorHeight));
        if (!clip.visible)
            return true;

        const uint32_t pitch =
            odCursorShapeInfo.Pitch != 0 ? odCursorShapeInfo.Pitch : static_cast<uint32_t>(odCursorShapeInfo.Width * 4);
        const size_t minBytes = static_cast<size_t>(odCursorShapeInfo.Height - 1) * pitch +
                                static_cast<size_t>(odCursorShapeInfo.Width) * 4;
        if (odCursorBitmap.size() < minBytes) {
            return true;
        }

        odCursorUploadBgra.resize(static_cast<size_t>(clip.w) * clip.h * 4);
        for (int32_t row = 0; row < clip.h; ++row) {
            const size_t srcOff =
                static_cast<size_t>(clip.bitmap_off_y + row) * pitch + static_cast<size_t>(clip.bitmap_off_x) * 4;
            const uint8_t* srcRow = odCursorBitmap.data() + srcOff;
            uint8_t* dstRow = odCursorUploadBgra.data() + static_cast<size_t>(row) * clip.w * 4;
            std::memcpy(dstRow, srcRow, static_cast<size_t>(clip.w) * 4);
        }

        WebcamPixelRect rect;
        rect.x = clip.x;
        rect.y = clip.y;
        rect.w = clip.w;
        rect.h = clip.h;

        std::string compErr;
        if (!activeGpuCompositor->DrawCursor(odCursorUploadBgra.data(), clip.w, clip.h, rect, compErr)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU cursor composite: " + compErr);
            return false;
        }
        return true;
    };

    // WGC delivers no pointer events of its own; the session's built-in cursor
    // is off so the compositor owns z-order, so nothing else on this backend
    // advances the cursor generation. Sampling has to happen before the frame
    // key is taken, separately from drawing: a generation that stands still
    // leaves ShouldRecompositeHeldScreen false, and the pointer then freezes in
    // the recording while it keeps moving on screen.
    auto sampleWgcCursor = [&]() {
        if (useOdCapture || !m_state.config.capture_cursor) {
            return;
        }

        ++wgcCursorTrace.samples;
        // The pointer position and the bounds it is measured against, read in one
        // coordinate space. Without this the position is virtualised for whichever
        // monitor the pointer is over while the bounds are not, and the sprite
        // lands short by however much of the distance lies on a scaled display.
        // The scope covers the bounds refresh below as well: its GetWindowRect
        // fallback is virtualised too, and fixing only the cursor would reproduce
        // the same defect from the other side.
        const ScopedThreadDpiAwareness dpiScope(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (!dpiScope.active()) {
            // Not a fallback to the old behaviour. Mixed spaces put the pointer
            // somewhere it never was, and a recording with the cursor in the wrong
            // place is worse than one without it.
            ++wgcCursorTrace.dpi_scope_failed;
            noteWgcCursorOutcome(WgcCursorSampleOutcome::DpiScopeUnavailable, CURSORINFO{});
            return;
        }

        CURSORINFO cursorInfo{};
        cursorInfo.cbSize = sizeof(cursorInfo);
        const bool infoOk = GetCursorInfo(&cursorInfo) != FALSE;
        const WgcCursorSampleOutcome infoOutcome =
            ClassifyWgcCursorInfo(infoOk, (cursorInfo.flags & CURSOR_SHOWING) != 0, cursorInfo.hCursor != nullptr);
        if (infoOutcome != WgcCursorSampleOutcome::Sampled) {
            switch (infoOutcome) {
            case WgcCursorSampleOutcome::CursorInfoFailed:
                ++wgcCursorTrace.info_failed;
                break;
            case WgcCursorSampleOutcome::NotShowing:
                ++wgcCursorTrace.not_showing;
                break;
            default:
                ++wgcCursorTrace.null_handle;
                break;
            }
            if (wgcCursorVisible) {
                wgcCursorVisible = false;
                ++visualGenerations.cursor;
                ++wgcCursorTrace.generation_bumps;
            }
            noteWgcCursorOutcome(infoOutcome, cursorInfo);
            return;
        }

        if (cursorInfo.hCursor != wgcCursorHandle || wgcCursorBitmap.bgra.empty()) {
            Win32CursorBitmap next;
            if (!CaptureWin32CursorBitmap(cursorInfo.hCursor, next)) {
                ++wgcCursorTrace.bitmap_failed;
                noteWgcCursorOutcome(WgcCursorSampleOutcome::SpriteCaptureFailed, cursorInfo);
                return;
            }
            wgcCursorHandle = cursorInfo.hCursor;
            wgcCursorBitmap = std::move(next);
            ++visualGenerations.cursor;
            ++wgcCursorTrace.generation_bumps;
            ++wgcCursorTrace.handle_changes;
        }

        refreshWgcCursorBounds();
        const int boundsW = RectWidth(wgcCursorBounds);
        const int boundsH = RectHeight(wgcCursorBounds);
        if (boundsW <= 0 || boundsH <= 0) {
            ++wgcCursorTrace.bounds_invalid;
            noteWgcCursorOutcome(WgcCursorSampleOutcome::BoundsEmpty, cursorInfo);
            return;
        }

        const CursorSourcePoint mapped = MapCursorToSource(
            cursorInfo.ptScreenPos.x, cursorInfo.ptScreenPos.y, wgcCursorBounds, static_cast<int32_t>(sourceWidth),
            static_cast<int32_t>(sourceHeight), wgcCursorBitmap.hotspot_x, wgcCursorBitmap.hotspot_y);
        const int32_t cx = mapped.x;
        const int32_t cy = mapped.y;
        if (!wgcCursorVisible || cx != wgcCursorPosX || cy != wgcCursorPosY) {
            wgcCursorVisible = true;
            wgcCursorPosX = cx;
            wgcCursorPosY = cy;
            ++visualGenerations.cursor;
            ++wgcCursorTrace.generation_bumps;
            ++wgcCursorTrace.position_changes;
        }
        noteWgcCursorOutcome(WgcCursorSampleOutcome::Sampled, cursorInfo);
    };

    auto drawWin32CursorGpu = [&]() -> bool {
        if (useOdCapture || !m_state.config.capture_cursor || !wgcCursorVisible || wgcCursorBitmap.bgra.empty()) {
            return true;
        }

        ++wgcCursorTrace.draw_calls;
        const CursorSpriteClip clip =
            ClipCursorSprite(wgcCursorPosX, wgcCursorPosY, wgcCursorBitmap.width, wgcCursorBitmap.height,
                             static_cast<int32_t>(sourceWidth), static_cast<int32_t>(sourceHeight));
        if (!clip.visible) {
            ++wgcCursorTrace.draw_clipped_out;
            return true;
        }

        wgcCursorUploadBgra.resize(static_cast<size_t>(clip.w) * clip.h * 4);
        for (int32_t row = 0; row < clip.h; ++row) {
            const size_t srcOff =
                (static_cast<size_t>(clip.bitmap_off_y + row) * wgcCursorBitmap.width + clip.bitmap_off_x) * 4u;
            const uint8_t* srcRow = wgcCursorBitmap.bgra.data() + srcOff;
            uint8_t* dstRow = wgcCursorUploadBgra.data() + static_cast<size_t>(row) * clip.w * 4u;
            std::memcpy(dstRow, srcRow, static_cast<size_t>(clip.w) * 4u);
        }

        WebcamPixelRect rect;
        rect.x = clip.x;
        rect.y = clip.y;
        rect.w = clip.w;
        rect.h = clip.h;

        std::string compErr;
        if (!activeGpuCompositor->DrawCursor(wgcCursorUploadBgra.data(), clip.w, clip.h, rect, compErr)) {
            ++wgcCursorTrace.draw_failed;
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU WGC cursor composite: " + compErr);
            return false;
        }
        ++wgcCursorTrace.draw_submitted;

        // The inverting plane, when the cursor has one. Drawn after the sprite and
        // over the same rectangle: the two planes are disjoint by construction, so
        // the order only decides which blend each pixel goes through.
        if (!wgcCursorBitmap.invert.empty()) {
            wgcCursorInvertUploadBgra.resize(static_cast<size_t>(clip.w) * clip.h * 4);
            for (int32_t row = 0; row < clip.h; ++row) {
                const size_t srcOff =
                    (static_cast<size_t>(clip.bitmap_off_y + row) * wgcCursorBitmap.width + clip.bitmap_off_x) * 4u;
                const uint8_t* srcRow = wgcCursorBitmap.invert.data() + srcOff;
                uint8_t* dstRow = wgcCursorInvertUploadBgra.data() + static_cast<size_t>(row) * clip.w * 4u;
                std::memcpy(dstRow, srcRow, static_cast<size_t>(clip.w) * 4u);
            }
            if (!activeGpuCompositor->DrawCursorInvert(wgcCursorInvertUploadBgra.data(), clip.w, clip.h, rect,
                                                       compErr)) {
                ++wgcCursorTrace.draw_failed;
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU WGC cursor invert composite: " + compErr);
                return false;
            }
            ++wgcCursorTrace.invert_submitted;
        }
        return true;
    };

    // scRGB FP16 -> SDR BT.709 for an HDR desktop. Runs once per emitted frame,
    // replacing the FP16 capture texture with an SDR BGRA8 surface before
    // compositing/VideoProcessor. A no-op (returns source unchanged) on SDR
    // desktops. Returns nullptr and records the failure if the pass fails.
    // Bring up the GPU-execution-time profilers now the device exists. Inert (and
    // silently skipped at every call site) if the adapter cannot create timestamp
    // queries — measurement is best-effort and never a hard dependency.
    compositeGpuTimer.Init(d3dDevice.get());
    tonemapGpuTimer.Init(d3dDevice.get());
    luminanceGpuTimer.Init(d3dDevice.get());
    vpbltGpuTimer.Init(d3dDevice.get());

    // Measure one pre-encode frame. Inert until Init has run, which only happens
    // for the sessions the analysis is for, so no call site repeats that gate.
    //
    // A dispatch failure ends the analysis for the session rather than being
    // retried: the causes are all structural (a view the device refuses, a lost
    // device), so retrying would log once per frame and change nothing. The
    // recording continues on the display-derived knee, which is what it ran on
    // before this pass existed.
    auto analyseFrameLuminance = [&](ID3D11Texture2D* source) {
        if (!frameLuminance.Initialised() || source == nullptr) {
            return;
        }
        std::string lumErr;
        luminanceGpuTimer.Begin(d3dContext.get());
        const bool measured = frameLuminance.Dispatch(source, lumErr);
        luminanceGpuTimer.End(d3dContext.get());
        if (const auto gpu_ms = luminanceGpuTimer.Poll(d3dContext.get()))
            m_state.diagnostics.OnHdrLuminanceGpuTime(std::chrono::steady_clock::now(), *gpu_ms);
        if (measured) {
            return;
        }
        frameLuminance.Reset();
        if (!frameLuminanceFailedLogged) {
            frameLuminanceFailedLogged = true;
            logging::log(logging::LogLevel::Warn, "video_thread",
                         "per-frame luminance analysis stopped after a dispatch failure; the tone-map knee keeps its "
                         "display-derived value and the file carries no measured content light levels: " +
                             lumErr,
                         {});
        }
    };

    auto toneMapIfHdr = [&](ID3D11Texture2D* source) -> ID3D11Texture2D* {
        if (!hdrToneMapActive || source == nullptr) {
            return source;
        }
        // Before the roll-off, not after: the knee is placed on the luminance the
        // captured content reaches, and the tone-map output no longer carries it.
        analyseFrameLuminance(source);
        std::string tmErr;
        tonemapGpuTimer.Begin(d3dContext.get());
        const bool ok = hdrToneMapper.Convert(source, hdrSdrTex.get(), tmErr);
        tonemapGpuTimer.End(d3dContext.get());
        if (const auto gpu_ms = tonemapGpuTimer.Poll(d3dContext.get())) {
            m_state.diagnostics.OnHdrTonemapGpuTime(std::chrono::steady_clock::now(), *gpu_ms);
        }
        if (!ok) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "HDR tone-map: " + tmErr);
            return nullptr;
        }
        return hdrSdrTex.get();
    };

    // Native HDR10: convert the captured HDR surface straight into the P010
    // encode slot texture (colour + crop/scale/letterbox), replacing the
    // tone-map + compositor + VideoProcessor route. Records the failure and
    // returns false on error.
    auto encodeNativeHdrSlot = [&](ID3D11Texture2D* source, int32_t slot) -> bool {
        // The composited surface, so the content light levels describe what the
        // file actually contains rather than the desktop before overlays.
        analyseFrameLuminance(source);
        std::string pqErr;
        if (!hdrPqConverter.Convert(source, nv12Textures[slot].get(), pqErr)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode, "HDR10 native convert: " + pqErr);
            return false;
        }
        return true;
    };

    auto compositeFrameGpu = [&](ID3D11Texture2D* source, const VisualSceneConsumer::Frame& frame) -> ID3D11Texture2D* {
        if (source == nullptr)
            return nullptr;
        const bool linearizePq = hdrNativeActive && hdrPqInputIsPq;

        // Before cursorActive is decided, not after: on a desktop nobody touches
        // there is no pointer update to hang this off, and the frames that need
        // the cursor are exactly the ones nothing else refreshes.
        seedOdCursorFromWin32();

        const bool cursorActive =
            m_state.config.capture_cursor && (!useOdCapture || (odCursorVisible && odCursorShapeValid));
        const bool drawOverlays = gpuCompositorReady && (cursorActive || !frame.Items().empty());
        if (!linearizePq && !drawOverlays && activeGpuCompositor != reducedCompositor.get()) {
            noteVisualSceneComposited(frame);
            return source;
        }
        std::string compErr;
        // Bracket the whole composite pass for real GPU-execution time. End() is
        // issued on every return path so a failed draw never leaves the query pair
        // (and thus the disjoint query) unbalanced.
        compositeGpuTimer.Begin(d3dContext.get());
        auto endCompositeTimer = [&]() {
            compositeGpuTimer.End(d3dContext.get());
            if (const auto gpu_ms = compositeGpuTimer.Poll(d3dContext.get())) {
                m_state.diagnostics.OnCompositionGpuTime(std::chrono::steady_clock::now(), *gpu_ms);
            }
        };
        if (linearizePq) {
            std::string linearErr;
            if (!hdrPqLinearizer.Convert(source, hdrLinearTex.get(), linearErr)) {
                endCompositeTimer();
                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "HDR PQ linearization: " + linearErr);
                return nullptr;
            }
            source = hdrLinearTex.get();
        }
        if (!drawOverlays && activeGpuCompositor != reducedCompositor.get()) {
            noteVisualSceneComposited(frame);
            endCompositeTimer();
            return source;
        }
        if (!activeGpuCompositor->BeginFrame(source, compErr)) {
            endCompositeTimer();
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture, "GPU compositor begin: " + compErr);
            return nullptr;
        }
        // The cursor belongs to the desktop layer: overlays cover it, and a keyed
        // webcam lets it show through where the key made the camera transparent.
        if (!drawCursorGpu()) {
            endCompositeTimer();
            return nullptr;
        }
        if (!drawWin32CursorGpu()) {
            endCompositeTimer();
            return nullptr;
        }
        if (!drawVisualScene(frame)) {
            endCompositeTimer();
            return nullptr;
        }
        noteVisualSceneComposited(frame);
        endCompositeTimer();
        return activeGpuCompositor->Result();
    };

    // --- WGC frame pool and session ---
    auto& sourceLost = native->source_lost;
    // OD recovery hold state (Recover branch, i.e. DXGI_ERROR_ACCESS_LOST). While
    // holding, the encode loop keeps emitting at CFR cadence (the last frame is
    // held, not black) and retries Reopen() on a throttle instead of blocking —
    // blocking froze the whole recording for the gap and never recovered a monitor
    // that returned with a new HMONITOR. Cleared when Reopen() succeeds.
    bool odHolding = false;
    auto odLastReopenAttempt = std::chrono::steady_clock::now();
    // How long to wait between Reopen() attempts after a recoverable OD acquire
    // loss. The retry itself is UNBOUNDED (std::nullopt budget below): the output
    // can be absent briefly (a mode/topology flip, EDID/HPD re-negotiation blacking
    // the desktop for a moment) or indefinitely (a display left switched off), and
    // the recording keeps going — holding the last captured frame — until it
    // returns or the user stops. 250 ms is well inside the norm (OBS re-creates its
    // duplicator at most every 3 s); polling faster gains nothing because the OS
    // topology renegotiation dominates the recovery latency.
    constexpr auto kOdReopenPollDelay = std::chrono::milliseconds{250};
    // React to a DXGI OD TryAcquireFrame() failure HRESULT. ACCESS_LOST is a
    // transient loss (mode/topology change, device alive): rebuild the duplication
    // and continue the SAME encode session and output file, leaving a gap during
    // which the last captured frame is held (frozen, not black). DEVICE_REMOVED /
    // any unexpected HRESULT is unrecoverable: record a failure carrying the HRESULT
    // so it reaches the app log ([record.failure]) — the engine's logging::log
    // only feeds the ring buffer. Either way the segment is still finalised, so
    // footage is kept.
    const auto HandleOdAcquireFailure = [&](HRESULT hr) {
        switch (ClassifyOdAcquireFailure(hr)) {
        case OdAcquireFailAction::Idle:
            // No frame this poll. Normal on a desktop nobody is touching -- but
            // also what a duplication left behind by a topology change looks
            // like, because a mode switch does not always kill it with
            // ACCESS_LOST. Time alone cannot tell the two apart (an idle desktop
            // is legitimately silent for minutes); a changed topology can, so
            // that -- and only that -- enters the same recovery hold ACCESS_LOST
            // uses. Reopen() rebuilds the topology watch, so this fires once per
            // change and never on a static desktop.
            if (ShouldRecoverIdleOdAcquire(odHolding, odSrc.TopologyChangedSinceOpen())) {
                logging::log(logging::LogLevel::Info, "video_thread",
                             "DXGI OD delivered no frame after a display topology change — reopening", {});
                odHolding = true;
            }
            break;
        case OdAcquireFailAction::Recover:
            // Non-blocking: enter the holding state. The old inner poll loop blocked
            // here for the entire gap, so the encode loop never ran — the timeline
            // froze (recorded duration stopped at the moment of loss regardless of
            // gap length) and a monitor that returned with a new HMONITOR was never
            // re-resolved. Instead the outer encode loop keeps emitting at CFR
            // cadence (holding the last frame) and retries Reopen() on a throttle
            // (top of the encode loop) until the output returns or the user stops.
            // Unbounded by design; DEVICE_REMOVED / unexpected HRESULTs still end the
            // recording via the Fail branch below.
            odHolding = true;
            break;
        case OdAcquireFailAction::Fail: {
            char msg[96];
            snprintf(msg, sizeof(msg), "DXGI OD frame acquire lost: hr=0x%08X", static_cast<unsigned>(hr));
            m_state.RecordFailure(hr, ErrorPhase::VideoCapture, msg);
            break;
        }
        }
    };

    // Periodic HDR-state re-check: hdr_active is otherwise resolved once above and
    // never revisited, so a Windows HDR toggle mid-recording silently kept encoding
    // under stale tone-map/native-HDR10 decisions — the last pre-toggle frame
    // duplicated forever with only a one-time WARN log. Cleanly stop instead:
    // RecordFailure() finalizes the file normally (same as any other capture
    // failure) so the user can start a fresh recording with facts resolved anew.
    // Driven by the OS where it can be (DisplayColorWatch) and by a backstop
    // re-read everywhere, because the notification is not available on every
    // Windows build and is scoped to one monitor. Not acted on every frame either
    // way: re-querying the DXGI output description per frame would be wasted
    // GPU-adjacent work in the hot loop, and an interactive toggle does not need
    // sub-frame detection.
    DisplayColorWatch hdrColorWatch;
    hdrColorWatch.Watch(ResolveHdrGuardMonitor(useOdCapture, odSrc.Monitor(), hdrCheckMonitor));
    DisplayColorRecheckGate hdrCheckGate;
    hdrCheckGate.Start(std::chrono::steady_clock::now(), hdrColorWatch.Notified());
    // The subscription is established on the watch's own thread, so it is not live
    // the instant Watch() returns and the cadence has to be re-read rather than
    // decided once. Tracked so the change is logged when it happens.
    bool hdrWatchNotified = hdrColorWatch.Notified();
    HMONITOR hdrWatchMonitor = ResolveHdrGuardMonitor(useOdCapture, odSrc.Monitor(), hdrCheckMonitor);
    // Consecutive failed HDR queries. A streak means the guard has not been able
    // to answer for a while, which is not the same as "unchanged".
    uint32_t hdrCheckFailures = 0;
    constexpr uint32_t kHdrCheckFailureStreak = 5;

    const auto CheckHdrStateChanged = [&]() {
        // The monitor the capture is on RIGHT NOW. A reopen after a hot-plug or an
        // EDID renegotiation re-resolves the output by device name and comes back
        // on a new HMONITOR, so the handle from session start names a monitor that
        // no longer exists: every query against it fails, each failure is treated
        // as "nothing changed", and the guard silently stops guarding for the rest
        // of the recording. WGC sessions keep their documented fixed target.
        const HMONITOR currentMonitor = ResolveHdrGuardMonitor(useOdCapture, odSrc.Monitor(), hdrCheckMonitor);
        // The subscription names a monitor, so it has to follow the same handle the
        // query does -- otherwise a reopened capture would be watched on a display
        // it no longer captures, which is worse than not watching at all.
        if (currentMonitor != hdrWatchMonitor) {
            hdrWatchMonitor = currentMonitor;
            hdrColorWatch.Watch(currentMonitor);
        }
        const auto now = std::chrono::steady_clock::now();
        if (hdrColorWatch.Notified() != hdrWatchNotified) {
            hdrWatchNotified = hdrColorWatch.Notified();
            hdrCheckGate.SetNotified(now, hdrWatchNotified);
            const logging::LogField fields[] = {{"backstop_ms", std::to_string(hdrCheckGate.Backstop().count())}};
            logging::log(logging::LogLevel::Info, "video_thread",
                         hdrWatchNotified
                             ? "the OS reports this display's colour changes; the periodic re-read is now a backstop"
                             : "no colour-change notification for this display; the periodic re-read is the mechanism",
                         std::span<const logging::LogField>(fields, std::size(fields)));
        }
        if (!hdrCheckGate.TakeDue(now, hdrColorWatch.TakeSignalled())) {
            return;
        }
        HdrDisplayFacts freshFacts;
        if (!QueryDisplayHdrFacts(currentMonitor, freshFacts)) {
            // One failure is transient and must not stop a recording. A run of them
            // is not: it means this guard has not been able to answer its question
            // for a while, and saying nothing would pass that off as "HDR is
            // unchanged". The recording continues -- the colour description may
            // still be correct -- and the diagnostics carry that it went unchecked.
            ++hdrCheckFailures;
            if (hdrCheckFailures == kHdrCheckFailureStreak) {
                const logging::LogField fields[] = {{"consecutive_failures", std::to_string(hdrCheckFailures)},
                                                    {"backstop_ms", std::to_string(hdrCheckGate.Backstop().count())}};
                logging::log(logging::LogLevel::Warn, "video_thread",
                             "cannot read this display's HDR state; the recording continues but a mid-session HDR "
                             "change would not be noticed",
                             std::span<const logging::LogField>(fields, std::size(fields)));
            }
            return;
        }
        hdrCheckFailures = 0;
        const DisplayFactsChange change = ClassifyDisplayFactsChange(sessionDisplayFacts, freshFacts);
        if (change == DisplayFactsChange::LiveParameters) {
            // Scalars only -- the SDR content brightness slider, or a display that
            // reported a new peak. The desktop arrives composed at the new level
            // from here on, so every consumer holding the old one draws the same
            // frame at the wrong brightness. Applied together in the encode loop;
            // this only records that it is owed.
            sessionDisplayFacts = freshFacts;
            displayScalarsChanged = true;
            return;
        }
        if (change == DisplayFactsChange::SessionMode) {
            // Says what happened, what it cost and what to do. The colour
            // description is committed once into the encoder's bitstream, not
            // just the container, so continuing would mislabel every remaining
            // frame -- see the roadmap entry on a colour-pipeline rollover for
            // the alternative that keeps recording across the switch.
            m_state.RecordFailure(
                E_ABORT, ErrorPhase::VideoCapture,
                initialHdrActive ? "Windows HDR was turned off on this display during the recording. The colour "
                                   "description was committed when the recording started and no longer matches the "
                                   "desktop, so recording stopped here. Everything captured up to this point has been "
                                   "saved; start a new recording to continue in SDR."
                                 : "Windows HDR was turned on on this display during the recording. The colour "
                                   "description was committed when the recording started and no longer matches the "
                                   "desktop, so recording stopped here. Everything captured up to this point has been "
                                   "saved; start a new recording to capture in HDR.");
        }
    };

    if (!initializeWgcCapture())
        return;

    // The WGC frame pool RECYCLES its surfaces: once a frame object is
    // released, WGC renders future frames into the same texture. Anything the
    // encode loop keeps beyond the lifetime of the frame object must therefore
    // be a copy into an engine-owned texture — the same invariant the preview
    // producer follows (WgcSourceProducer). One persistent texture is
    // enough for seed/pending/held alike: they only ever mean "the latest
    // captured frame", exactly like the OD path's persistent odCapturedTex.
    // Sized from the SESSION's source size (the pool was created at exactly that
    // size and its surfaces never change size — a resize is reported by
    // ContentSize instead) and created lazily from the first frame's format;
    // returns nullptr after recording the failure.
    // Two buffers, not one. The CFR loop keeps the previous frame in heldWgcTex
    // while the next arrival lands in pendingWgcTex; with a single texture those
    // two handles alias, so moving pending into held transfers no content and a
    // recomposite of the "held" frame reads the newest capture instead of the
    // one it is holding. The caller names the buffer it is still reading.
    std::array<winrt::com_ptr<ID3D11Texture2D>, 2> wgcCapturedTex;
    auto copyWgcFrame = [&](ID3D11Texture2D* rawTex, ID3D11Texture2D* inUse) -> ID3D11Texture2D* {
        D3D11_TEXTURE2D_DESC rawDesc{};
        rawTex->GetDesc(&rawDesc);
        // The pool surface must be the session's source size, or CopyResource
        // below would silently no-op (mismatched dimensions) and the compositor
        // would read a stale/empty texture. Kept as an explicit check — the same
        // one the OD path applies to every acquired frame — so any divergence
        // surfaces as the honest size failure instead of an opaque black frame.
        if (rawDesc.Width != sourceWidth || rawDesc.Height != sourceHeight) {
            std::ostringstream err;
            err << "capture source size changed during session from " << sourceWidth << "x" << sourceHeight << " to "
                << rawDesc.Width << "x" << rawDesc.Height << "; restart recording to reconfigure encoder";
            m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
            return nullptr;
        }
        const size_t target = (inUse != nullptr && wgcCapturedTex[0].get() == inUse) ? 1 : 0;
        if (wgcCapturedTex[target] == nullptr) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = sourceWidth;
            desc.Height = sourceHeight;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = rawDesc.Format;
            desc.SampleDesc = {1, 0};
            desc.Usage = D3D11_USAGE_DEFAULT;
            // Same bind rule as odCapturedTex: tone-map / native-HDR shader
            // passes sample the capture as an SRV; the plain SDR path feeds
            // the VideoProcessor from a render-target texture.
            desc.BindFlags =
                (hdrToneMapActive || hdrNativeActive) ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_RENDER_TARGET;
            const HRESULT copyHr =
                exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &desc, nullptr, wgcCapturedTex[target].put(),
                                                        exosnap::engine::GpuSurfaceOwner::CaptureHeld);
            if (FAILED(copyHr)) {
                char buf[80];
                snprintf(buf, sizeof(buf), "CreateTexture2D(wgcCapturedTex) failed 0x%08lX",
                         static_cast<unsigned long>(copyHr));
                m_state.RecordFailure(copyHr, ErrorPhase::VideoCapture, buf);
                return nullptr;
            }
        }
        d3dContext->CopyResource(wgcCapturedTex[target].get(), rawTex);
        return wgcCapturedTex[target].get();
    };

    // First WGC frame captured by the wait loop below. WGC (like OD) only
    // delivers further frames when the source repaints, so the first frame
    // must be kept and seeded into the encode loop — discarding it starved a
    // fully static window into the opaque "codec private data" mux error
    // (same failure family as the OD phase-correct seed, measured live).
    winrt::com_ptr<ID3D11Texture2D> seedWgcTex;

    // A WGC pool surface never changes size on a window resize: WGC renders the
    // new-size content into a corner of the old-size surface, so the texture
    // descriptor can never signal it. The frame's ContentSize is what changes.
    // The encoder and compositor are fixed at the session's source size, so a
    // real change ends the recording explicitly (same contract as the OD path),
    // never silent corner content. A minimized window is not a resize: it keeps
    // delivering frames at its iconic caption size, and those are held back.
    const CaptureContentSize wgcSessionSize{sourceWidthSigned, sourceHeightSigned};
    WgcFrameGeometryTracker wgcGeometry(wgcSessionSize, initialVisibleWindowSize);
    bool wgcHoldingFrame = false;
    auto classifyWgcFrame = [&](winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame) {
        const auto content = frame.ContentSize();
        const CaptureContentSize contentSize{content.Width, content.Height};
        const bool minimized = targetHwnd != nullptr && IsIconic(targetHwnd) != FALSE;
        const bool checkVisibleSize = targetHwnd != nullptr && !minimized && contentSize != wgcSessionSize;
        const auto visibleSize = checkVisibleSize ? WgcVisibleWindowSize(targetHwnd) : std::nullopt;
        auto verdict = wgcGeometry.Classify(contentSize, minimized, visibleSize,
                                            visibleSize ? std::chrono::steady_clock::now()
                                                        : std::chrono::steady_clock::time_point{});
        if (verdict == WgcFrameGeometry::IncompatibleContent) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoCapture,
                                  "WGC did not recover compatible frames after a window geometry transition");
            return WgcFrameGeometry::SourceResized;
        }
        if (verdict == WgcFrameGeometry::RefreshCapture) {
            const logging::LogField fields[] = {
                {"content_size", std::to_string(content.Width) + "x" + std::to_string(content.Height)},
                {"session_size", std::to_string(sourceWidth) + "x" + std::to_string(sourceHeight)}};
            logging::log(logging::LogLevel::Info, "video_thread", "refreshing WGC for unchanged window geometry",
                         std::span<const logging::LogField>(fields, std::size(fields)));
            frame.Close();
            // Keep the existing item and its Closed subscription. Re-resolving
            // the HWND could attach the recorder to a different target.
            captureSession.Close();
            framePool.Close();
            captureSession = nullptr;
            framePool = nullptr;
            if (!initializeWgcCapture(winrt::Windows::Graphics::SizeInt32{wgcSessionSize.width, wgcSessionSize.height}))
                return WgcFrameGeometry::SourceResized;
            verdict = WgcFrameGeometry::HoldLastFrame;
        }
        const bool holding = verdict == WgcFrameGeometry::HoldLastFrame;
        if (holding != wgcHoldingFrame && verdict != WgcFrameGeometry::SourceResized) {
            const logging::LogField fields[] = {
                {"content_size", std::to_string(content.Width) + "x" + std::to_string(content.Height)},
                {"window_minimized", BoolText(minimized)}};
            logging::log(logging::LogLevel::Info, "video_thread",
                         holding ? "WGC window transition; holding last frame"
                                 : "captured window restored; encoding new frames",
                         std::span<const logging::LogField>(fields, std::size(fields)));
        }
        wgcHoldingFrame = holding;
        if (verdict == WgcFrameGeometry::SourceResized) {
            std::ostringstream err;
            err << "capture source size changed during session from " << sourceWidth << "x" << sourceHeight << " to "
                << content.Width << "x" << content.Height << "; restart recording to reconfigure encoder";
            m_state.RecordFailure(E_INVALIDARG, ErrorPhase::VideoCapture, err.str());
        }
        return verdict;
    };

    // --- Wait for first frame (5 s timeout) ---
    {
        LARGE_INTEGER freq{}, tStart{}, tNow{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&tStart);
        constexpr double kTimeoutSec = 5.0;
        bool gotFirst = false;
        if (native->held) {
            if (useOdCapture) {
                if (checkOdFrame(native->held.get()) != OdFrameCheck::Ok)
                    return;
                d3dContext->CopyResource(odCapturedTex.get(), native->held.get());
                odCapturedFrameTicks100ns = static_cast<int64_t>(
                    native->held_lease ? native->held_lease->capture_qpc().value : Qpc100ns(qpcFreq));
                odCapturedTexValid = true;
            } else {
                const auto copied = copyWgcFrame(native->held.get(), nullptr);
                if (!copied)
                    return;
                seedWgcTex.copy_from(copied);
            }
            ++visualGenerations.screen;
            gotFirst = true;
        }

        // OD start-hold recovery: a game entering exclusive fullscreen exactly as
        // recording starts throws ACCESS_LOST before the first frame. Rather than
        // failing the start, enter a bounded hold and poll Reopen() under
        // kOdStartHoldBudget (the same recovery the drain uses mid-session, but
        // bounded — the user is waiting on "Preparing"). While holding, the 5 s
        // first-frame guard is suspended (FirstFrameWaitStep); after a successful
        // reopen the deadline anchor (tStart) restarts, giving a fresh 5 s window.
        //
        // Both of those windows restart, so neither bounds the start by itself: a
        // display that reopens and immediately loses access again keeps each of
        // them young for as long as it likes. tOverall is set once here and never
        // again, and the bounded step below checks it before anything else --
        // including while a hold has the 5 s guard suspended.
        bool odStartHolding = false;
        auto odStartLossBegan = std::chrono::steady_clock::now();
        auto odStartLastReopen = odStartLossBegan;
        const LARGE_INTEGER tOverall = tStart;
        constexpr double kOverallBudgetSec = std::chrono::duration<double>(kFirstFrameOverallBudget).count();
        unsigned startHoldsEntered = 0;

        while (!gotFirst && !m_state.stop_requested.load() && (!runtime || !runtime->stopping())) {
            if (!useOdCapture) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            QueryPerformanceCounter(&tNow);
            double elapsed = static_cast<double>(tNow.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
            const double overallElapsed =
                static_cast<double>(tNow.QuadPart - tOverall.QuadPart) / static_cast<double>(freq.QuadPart);
            const FirstFrameWaitAction waitAction =
                FirstFrameWaitStepBounded(odStartHolding, elapsed, kTimeoutSec, overallElapsed, kOverallBudgetSec);
            if (waitAction == FirstFrameWaitAction::TimeoutFail && overallElapsed > kOverallBudgetSec) {
                // The overall bound, not the 5 s guard: name the holds so the
                // report reads as what happened rather than as a slow display.
                char buf[256];
                snprintf(buf, sizeof(buf),
                         "%s: no first frame within %.0f s of starting, across %u display-loss recover%s. The display "
                         "kept leaving and returning without settling (a fullscreen switch or mode change that did not "
                         "complete).",
                         useOdCapture ? "DXGI OD" : "WGC", kOverallBudgetSec, startHoldsEntered,
                         startHoldsEntered == 1 ? "y" : "ies");
                const logging::LogField fields[] = {{"backend", useOdCapture ? "dxgi_od" : "wgc"},
                                                    {"reason", "first_frame_overall_budget"},
                                                    {"holds_entered", std::to_string(startHoldsEntered)},
                                                    {"overall_elapsed_s", std::to_string(overallElapsed)}};
                logging::log(logging::LogLevel::Warn, "video_thread", "first-frame overall budget exhausted",
                             std::span<const logging::LogField>(fields, std::size(fields)));
                m_state.RecordFailure(HRESULT_FROM_WIN32(ERROR_TIMEOUT), ErrorPhase::VideoCapture, buf);
                if (!useOdCapture) {
                    if (captureSession != nullptr)
                        captureSession.Close();
                    if (framePool != nullptr)
                        framePool.Close();
                }
                return;
            }
            if (waitAction == FirstFrameWaitAction::TimeoutFail) {
                if (!useOdCapture) {
                    // Honest cause instead of a bare "timeout". The window-state facts
                    // are probed for window targets only, so a monitor WGC session must
                    // not quote them: on that path they are always false and would name
                    // a window that was never involved.
                    char buf[256];
                    if (targetIsMonitor) {
                        snprintf(buf, sizeof(buf),
                                 "WGC: no frame within 5 s for monitor target %s. The display may be asleep or "
                                 "delivering no updates.",
                                 target.description.c_str());
                    } else {
                        snprintf(buf, sizeof(buf),
                                 "WGC: no frame within 5 s (window minimized=%d cloaked=%d). A window in exclusive "
                                 "fullscreen cannot be captured — switch the game to borderless, or record the "
                                 "monitor instead.",
                                 windowMinimized ? 1 : 0, windowCloaked ? 1 : 0);
                    }
                    logging::LogField windowFields[] = {{"backend", "wgc"},
                                                        {"reason", "first_frame_timeout"},
                                                        {"target_kind", TargetKindName(target.kind)},
                                                        {"window_minimized", BoolText(windowMinimized)},
                                                        {"window_cloaked", BoolText(windowCloaked)}};
                    logging::LogField monitorFields[] = {{"backend", "wgc"},
                                                         {"reason", "first_frame_timeout"},
                                                         {"target_kind", TargetKindName(target.kind)}};
                    const std::span<const logging::LogField> fields =
                        targetIsMonitor ? std::span<const logging::LogField>(monitorFields, std::size(monitorFields))
                                        : std::span<const logging::LogField>(windowFields, std::size(windowFields));
                    logging::log(logging::LogLevel::Warn, "video_thread", "WGC first-frame timeout", fields);
                    m_state.RecordFailure(HRESULT_FROM_WIN32(ERROR_TIMEOUT), ErrorPhase::VideoCapture, buf);
                    if (captureSession != nullptr)
                        captureSession.Close();
                    if (framePool != nullptr)
                        framePool.Close();
                } else {
                    m_state.RecordFailure(HRESULT_FROM_WIN32(ERROR_TIMEOUT), ErrorPhase::VideoCapture,
                                          "DXGI OD: timeout waiting for first frame (5 s)");
                }
                return;
            }
            if (waitAction == FirstFrameWaitAction::HoldStep) {
                // Start-hold active: drive Reopen() under the bounded budget. The
                // 5 s guard is suspended so the deadline belongs to the reopen budget.
                const auto now = std::chrono::steady_clock::now();
                bool reopened = false;
                if (now - odStartLastReopen >= kOdReopenPollDelay) {
                    odStartLastReopen = now;
                    std::string reopenErr;
                    reopened = odSrc.Reopen(d3dDevice.get(), reopenErr);
                }
                const auto sinceLoss = std::chrono::duration_cast<std::chrono::milliseconds>(now - odStartLossBegan);
                const OdReopenDecision dec =
                    DecideOdReopen(reopened, sinceLoss, kOdStartHoldBudget, kOdReopenPollDelay);
                if (dec.action == OdReopenAction::Continue) {
                    odStartHolding = false;
                    QueryPerformanceCounter(&tStart); // fresh first-frame deadline
                } else if (dec.action == OdReopenAction::GiveUp) {
                    m_state.RecordFailure(DXGI_ERROR_ACCESS_LOST, ErrorPhase::VideoCapture,
                                          "DXGI OD: the display did not deliver a frame within 15 s of losing it at "
                                          "start (a fullscreen switch or a display-mode change was in progress).");
                    return;
                }
                Sleep(10); // keep stop-request latency low while holding
                continue;
            }

            if (!useOdCapture && sourceLost) {
                m_state.RecordFailure(E_ABORT, ErrorPhase::VideoCapture, "WGC: source lost before first frame");
                if (captureSession != nullptr)
                    captureSession.Close();
                if (framePool != nullptr)
                    framePool.Close();
                return;
            }

            if (useOdCapture) {
                // DXGI OD: try a 16ms blocking acquire (one-frame wait interval)
                ID3D11Texture2D* rawTex = nullptr;
                DXGI_OUTDUPL_FRAME_INFO info{};
                HRESULT odHr = S_OK;
                if (odSrc.TryAcquireFrame(16, &rawTex, &info, &odHr)) {
                    // Negotiate the capture format from the first real frame
                    // (creates odCapturedTex). Unsupported format => explicit
                    // failure here instead of a silent mux timeout later.
                    const OdFrameCheck check = checkOdFrame(rawTex);
                    if (check == OdFrameCheck::Fatal) {
                        rawTex->Release();
                        odSrc.ReleaseFrame();
                        return;
                    }
                    if (check == OdFrameCheck::Skip) {
                        rawTex->Release();
                        odSrc.ReleaseFrame();
                        continue;
                    }
                    d3dContext->CopyResource(odCapturedTex.get(), rawTex);
                    if (runtime && info.LastPresentTime.QuadPart != 0)
                        native->TryExport(
                            *runtime, rawTex,
                            {QpcTicksTo100ns(static_cast<uint64_t>(info.LastPresentTime.QuadPart), qpcFreq)});
                    rawTex->Release();
                    if (info.PointerShapeBufferSize > 0 && m_state.config.capture_cursor) {
                        if (odSrc.GetFramePointerShape(&odCursorShapeInfo, odCursorBitmap))
                            odCursorShapeValid = true;
                    }
                    if (info.LastMouseUpdateTime.QuadPart != 0) {
                        odPointerReportedByDxgi = true;
                        odCursorVisible = info.PointerPosition.Visible != FALSE;
                        odCursorPosX = info.PointerPosition.Position.x;
                        odCursorPosY = info.PointerPosition.Position.y;
                    }
                    odSrc.ReleaseFrame();
                    odCapturedFrameTicks100ns = static_cast<int64_t>(
                        info.LastPresentTime.QuadPart != 0
                            ? QpcTicksTo100ns(static_cast<uint64_t>(info.LastPresentTime.QuadPart), qpcFreq)
                            : Qpc100ns(qpcFreq));
                    odCapturedTexValid = true;
                    gotFirst = true;
                } else if (odHr == DXGI_ERROR_ACCESS_LOST) {
                    // A fullscreen/mode transition is in progress. Do not fail the
                    // start: enter the bounded start-hold and poll Reopen() (handled
                    // by the HoldStep branch above) until the display returns or the
                    // 15 s budget is exhausted.
                    if (!odStartHolding) {
                        odStartHolding = true;
                        ++startHoldsEntered;
                        odStartLossBegan = std::chrono::steady_clock::now();
                        odStartLastReopen = odStartLossBegan;
                        logging::log(logging::LogLevel::Info, "video_thread",
                                     "DXGI OD access lost before first frame — entering bounded start-hold", {});
                    }
                    if (StartHoldsExhausted(startHoldsEntered, gotFirst)) {
                        // Granting duplication and revoking it again without ever
                        // presenting is what an indirect display does, and it does
                        // not stop. Spending the rest of the budget on it buys a
                        // longer wait and the same empty file.
                        const logging::LogField fields[] = {{"backend", "dxgi_od"},
                                                            {"target_desc", target.description},
                                                            {"holds_entered", std::to_string(startHoldsEntered)}};
                        logging::log(logging::LogLevel::Warn, "video_thread",
                                     "DXGI OD keeps losing access before the first frame; duplication is not "
                                     "available for this display",
                                     std::span<const logging::LogField>(fields, std::size(fields)));
                        char buf[256];
                        snprintf(buf, sizeof(buf),
                                 "This display cannot be captured with desktop duplication: it granted and revoked "
                                 "access %u times without delivering a frame. Displays served by an indirect display "
                                 "driver behave this way.",
                                 startHoldsEntered);
                        m_state.RecordFailure(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), ErrorPhase::VideoCapture, buf);
                        return;
                    }
                } else if (odHr == DXGI_ERROR_WAIT_TIMEOUT &&
                           ShouldRecoverIdleOdAcquire(odStartHolding, odSrc.TopologyChangedSinceOpen())) {
                    // Opened onto a topology that has since changed and never
                    // presented (see HandleOdAcquireFailure): recover through the
                    // same bounded start-hold instead of sitting out the 5 s
                    // first-frame guard for a duplication that cannot deliver.
                    odStartHolding = true;
                    ++startHoldsEntered;
                    odStartLossBegan = std::chrono::steady_clock::now();
                    odStartLastReopen = odStartLossBegan;
                    logging::log(logging::LogLevel::Info, "video_thread",
                                 "DXGI OD delivered no first frame after a display topology change — "
                                 "entering bounded start-hold",
                                 {});
                }
                // DXGI_ERROR_WAIT_TIMEOUT on an unchanged topology: no frame yet,
                // loop again
            } else {
                try {
                    auto frame = framePool.TryGetNextFrame();
                    if (frame != nullptr) {
                        // Copy the frame out of the pool as the encode-loop
                        // seed (see seedWgcTex above) — the pool recycles the
                        // surface, so borrowing it would let WGC render future
                        // frames into the held seed. Only a frame whose visible
                        // content matches the configured capture size may seed
                        // the encoder (see wgcGeometry); on mismatch the drain
                        // loop reports the honest size-changed failure on the
                        // next frame.
                        const auto seedContent = frame.ContentSize();
                        if (wgcGeometry.Classify({seedContent.Width, seedContent.Height}, false) ==
                            WgcFrameGeometry::Encode) {
                            auto surface = frame.Surface();
                            auto access =
                                surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                            winrt::com_ptr<ID3D11Texture2D> tex;
                            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(tex.put())))) {
                                if (runtime)
                                    native->TryExport(*runtime, tex.get(),
                                                      {static_cast<uint64_t>(frame.SystemRelativeTime().count())});
                                ID3D11Texture2D* const copied = copyWgcFrame(tex.get(), nullptr);
                                if (copied == nullptr) {
                                    // copyWgcFrame already recorded the failure.
                                    if (captureSession != nullptr)
                                        captureSession.Close();
                                    if (framePool != nullptr)
                                        framePool.Close();
                                    return;
                                }
                                seedWgcTex.copy_from(copied);
                                ++visualGenerations.screen;
                            }
                        }
                        gotFirst = true;
                    } else {
                        Sleep(1);
                    }
                } catch (const winrt::hresult_error& e) {
                    // Without this the real cause would be masked: the loop would
                    // keep retrying until the 5 s guard expired and then report a
                    // first-frame timeout for a device that was already gone.
                    HandleWgcAcquireException(m_state, e.code().value, "first frame", sourceLost);
                } catch (...) {
                    HandleWgcUnknownException(m_state, "first frame", sourceLost);
                }
            }
        }
    }

    // --- HDR tone-map init (deferred until the capture format is negotiated) ---
    // On an HDR desktop the negotiated frames are scRGB FP16; convert each
    // emitted frame to an SDR surface (hdrSdrTex) that the compositor and
    // VideoProcessor then treat as an ordinary SDR desktop. The surface is
    // R10G10B10A2 for a 10-bit encode (preserving tone-map precision into P010)
    // or BGRA8 for an 8-bit encode / after a device-capability fallback.
    if (hdrToneMapActive) {
        // Probe the VP input support for the chosen tone-map intermediate before
        // using it. The OD path performs this same check as part of its
        // first-frame negotiation (see the vpInputSupported lambda above); WGC
        // has no equivalent negotiation step, so without this check a driver
        // that rejects R10G10B10A2 as a VideoProcessor input would fail
        // CreateVideoProcessorInputView on every tick with no recorded failure
        // — frames dropping silently instead of falling back to BGRA8.
        toneMapIntermediateFormat = DemoteToneMapFormatIfUnsupportedVpInput(videoEnum.get(), toneMapIntermediateFormat);

        D3D11_TEXTURE2D_DESC sdrDesc{};
        sdrDesc.Width = sourceWidth;
        sdrDesc.Height = sourceHeight;
        sdrDesc.MipLevels = 1;
        sdrDesc.ArraySize = 1;
        sdrDesc.Format = toneMapIntermediateFormat;
        sdrDesc.SampleDesc = {1, 0};
        sdrDesc.Usage = D3D11_USAGE_DEFAULT;
        sdrDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT sdrHr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &sdrDesc, nullptr, hdrSdrTex.put(),
                                                                exosnap::engine::GpuSurfaceOwner::Hdr);
        // Graceful fallback: a device that rejects R10G10B10A2 as a render target
        // reverts to BGRA8 rather than failing the recording. BGRA8 VP-input support
        // is assumed here (universal in practice), not re-checked: negotiation only
        // probed BGRA8 when R10G10B10A2 was rejected as VP input.
        if (FAILED(sdrHr) && toneMapIntermediateFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
            logging::log(logging::LogLevel::Warn, "video_thread",
                         "10-bit tone-map intermediate (R10G10B10A2) could not be created as a render target on this "
                         "device; falling back to BGRA8 (8-bit tone-map precision)",
                         {});
            toneMapIntermediateFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
            sdrDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            hdrSdrTex = nullptr;
            sdrHr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &sdrDesc, nullptr, hdrSdrTex.put(),
                                                            exosnap::engine::GpuSurfaceOwner::Hdr);
        }
        std::string tmErr;
        if (FAILED(sdrHr)) {
            char buf[80];
            snprintf(buf, sizeof(buf), "CreateTexture2D(hdrSdrTex) failed 0x%08lX", static_cast<unsigned long>(sdrHr));
            m_state.RecordFailure(sdrHr, ErrorPhase::Prepare, buf);
            if (!useOdCapture) {
                if (captureSession != nullptr)
                    captureSession.Close();
                if (framePool != nullptr)
                    framePool.Close();
            }
            return;
        }
        if (!hdrToneMapper.Init(d3dDevice.get(), d3dContext.get(), sourceWidth, sourceHeight, hdrPeakScale,
                                hdrToneMapSdrSource, tmErr, hdrPaperWhiteScale, hdrToneMapPqSource)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "HDR tone-map init: " + tmErr);
            if (!useOdCapture) {
                if (captureSession != nullptr)
                    captureSession.Close();
                if (framePool != nullptr)
                    framePool.Close();
            }
            return;
        }
    }

    // --- Native HDR10 converter init (deferred until the capture format is
    // negotiated) --- The captured HDR surface is converted directly to a
    // PQ/BT.2020 P010 encode frame (colour + crop / contain-fit scale /
    // letterbox), bypassing the SDR compositor and VideoProcessor.
    if (hdrNativeActive) {
        if (hdrPqInputIsPq) {
            D3D11_TEXTURE2D_DESC linearDesc{};
            linearDesc.Width = sourceWidth;
            linearDesc.Height = sourceHeight;
            linearDesc.MipLevels = linearDesc.ArraySize = linearDesc.SampleDesc.Count = 1;
            linearDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            linearDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            const HRESULT linearHr =
                CreateTrackedTexture2D(d3dDevice.get(), &linearDesc, nullptr, hdrLinearTex.put(), GpuSurfaceOwner::Hdr);
            std::string linearErr;
            if (FAILED(linearHr) ||
                !hdrPqLinearizer.Init(d3dDevice.get(), d3dContext.get(), sourceWidth, sourceHeight, hdrPeakScale, false,
                                      linearErr, hdrPaperWhiteScale, true, HdrToneMapper::Output::LinearScrgb)) {
                m_state.RecordFailure(FAILED(linearHr) ? linearHr : E_FAIL, ErrorPhase::Prepare,
                                      "HDR PQ linearization init: " + linearErr);
                return;
            }
            logging::log(logging::LogLevel::Warn, "video_thread",
                         "native HDR10 from a PQ10 desktop uses GPU linear-light composition; encoded webcam and "
                         "cursor output on this capture variant still requires hardware qualification",
                         {});
        }
        HdrPqConverter::Geometry geom;
        geom.src_crop_x = hasCrop ? static_cast<uint32_t>(cropX) : 0u;
        geom.src_crop_y = hasCrop ? static_cast<uint32_t>(cropY) : 0u;
        geom.src_crop_w = sourceContentWidth;
        geom.src_crop_h = sourceContentHeight;
        geom.src_width = sourceWidth;
        geom.src_height = sourceHeight;
        geom.content_x = static_cast<uint32_t>(contentRect.x);
        geom.content_y = static_cast<uint32_t>(contentRect.y);
        geom.content_w = static_cast<uint32_t>(contentRect.width);
        geom.content_h = static_cast<uint32_t>(contentRect.height);
        geom.encode_width = encodeWidth;
        geom.encode_height = encodeHeight;
        std::string pqErr;
        if (!hdrPqConverter.Init(d3dDevice.get(), d3dContext.get(), geom, false, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 pqErr)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "HDR10 native converter init: " + pqErr);
            if (!useOdCapture) {
                if (captureSession != nullptr)
                    captureSession.Close();
                if (framePool != nullptr)
                    framePool.Close();
            }
            return;
        }
    }

    // --- GPU compositor init (deferred until the capture format is known) ---
    // WGC frames use the requested frame-pool format (BGRA8 on SDR, scRGB FP16 when
    // wgcPlan chose HDR); OD frames use the format negotiated from the first
    // acquired frame above. If stop was requested before the first OD frame arrived
    // the format is unknown — skip init; the encode loop below will not run.
    // Native PQ capture is linearized before this compositor, including ticks
    // with no active overlays, so encode, preview and metering share one format.
    if (needsGpuCompositor && (!useOdCapture || odCapturedTex != nullptr)) {
        // Native HDR10 (FP16): overlays are composited in linear scRGB FP16 before
        // the PQ conversion. Tone-mapped HDR: composited on the SDR tone-map
        // surface (R10G10B10A2 for a 10-bit encode, else BGRA8). The compositor
        // background CopyResource requires this to match hdrSdrTex exactly.
        // Plain SDR: the negotiated capture format.
        const DXGI_FORMAT compositorFormat =
            hdrNativeActive ? DXGI_FORMAT_R16G16B16A16_FLOAT
                            : (hdrToneMapActive ? toneMapIntermediateFormat
                                                : (useOdCapture ? odFrameFormat : DXGI_FORMAT_B8G8R8A8_UNORM));
        // Only the native-HDR FP16 path uses the SDR white level (linear-light
        // overlay compositing); every other path keeps the 203-nit default,
        // which Init ignores for non-FP16 render formats anyway. The facts come
        // from the capture path's own source: odSrc for a monitor, the window's
        // hosting-monitor facts for WGC.
        const float overlayRefWhiteNits =
            hdrNativeActive ? EffectiveOverlayReferenceWhiteNits(
                                  (useOdCapture ? odSrc.DisplayFacts() : wgcHdrFacts).sdr_white_level_nits)
                            : kDefaultSdrWhiteLevelNits;
        std::string compErr;
        if (!activeGpuCompositor->Init(d3dDevice.get(), d3dContext.get(), compositorWidth, compositorHeight, compErr,
                                       compositorFormat, overlayRefWhiteNits)) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::Prepare, "GPU compositor init: " + compErr);
            if (!useOdCapture) {
                if (captureSession != nullptr)
                    captureSession.Close();
                if (framePool != nullptr)
                    framePool.Close();
            }
            return;
        }
        char demandGate[2]{};
        const bool demandEnabled =
            GetEnvironmentVariableA("EXOSNAP_DEMAND_COMPOSITION", demandGate, 2) == 1 && demandGate[0] == '1';
        RenderDemand recordingDemand{1,
                                     1,
                                     visualRuntime ? visualRuntime->PublishedSceneSequence() : 0,
                                     {encodeWidth, encodeHeight},
                                     m_state.config.frame_rate_num};
        recordingDemand.cadence_denominator = m_state.config.frame_rate_den;
        const auto demandPlan = ResolveCompositionDemand(
            {sourceWidth, sourceHeight}, std::span(&recordingDemand, 1),
            demandEnabled && !hasCrop && !m_state.config.capture_cursor && !chroma444 && !tenBit && !hdrNativeActive &&
                !hdrToneMapActive && previewAllowsReduced() && compositorFormat == DXGI_FORMAT_B8G8R8A8_UNORM);
        if (demandEnabled) {
            const logging::LogField fields[] = {
                {"source_width", std::to_string(sourceWidth)},
                {"source_height", std::to_string(sourceHeight)},
                {"composition_width", std::to_string(demandPlan.pixels.width)},
                {"composition_height", std::to_string(demandPlan.pixels.height)},
                {"output_width", std::to_string(encodeWidth)},
                {"output_height", std::to_string(encodeHeight)},
                {"reason", demandPlan.reduced                                           ? "compatible-sdr-demand"
                           : hasCrop                                                    ? "crop"
                           : m_state.config.capture_cursor                              ? "cursor"
                           : chroma444 || tenBit || hdrNativeActive || hdrToneMapActive ? "color-representation"
                           : !previewAllowsReduced()                                    ? "preview-demand"
                           : compositorFormat != DXGI_FORMAT_B8G8R8A8_UNORM             ? "capture-format"
                                                                                        : "aspect-or-no-reduction"}};
            logging::log(logging::LogLevel::Info, "video_thread", "Experimental composition demand resolved", fields);
        }
        if (demandPlan.reduced) {
            auto candidate = std::make_unique<GpuCompositor>();
            if (candidate->Init(d3dDevice.get(), d3dContext.get(), demandPlan.pixels.width, demandPlan.pixels.height,
                                compErr, compositorFormat, overlayRefWhiteNits, sourceWidth, sourceHeight)) {
                reducedCompositor = std::move(candidate);
                activeGpuCompositor = reducedCompositor.get();
                logging::log(logging::LogLevel::Info, "video_thread",
                             "Experimental output-size SDR composition active");
            } else {
                logging::log(logging::LogLevel::Warn, "video_thread",
                             "Demand composition initialization failed; retaining source-size composition: " + compErr);
            }
        }
        gpuCompositorReady = true;
    }
    if (!maintainVisualScene())
        return;

    // --- Per-frame luminance analysis init (deferred: the mode and the source
    // format are only known once the capture format is negotiated) ---
    //
    // Not fatal when it fails. Every consumer has a defined answer without it --
    // the knee keeps the display-derived value and the file carries no content
    // light levels, which is what every release before this one shipped -- and
    // failing a recording over a measurement would trade the footage for it.
    if (hdrNativeActive || (hdrToneMapActive && !hdrToneMapSdrSource)) {
        // The pre-encode surface is the composited FP16 frame on the native path
        // and the raw capture on the tone-mapped one; both are sourceWidth x
        // sourceHeight (the compositor is sized from the same pair). Only the
        // encoding differs, and only for the desktops duplication hands out as
        // PQ R10G10B10A2 instead of linear FP16.
        const RECT luminanceRegion = {hasCrop ? cropX : 0, hasCrop ? cropY : 0,
                                      (hasCrop ? cropX : 0) + static_cast<LONG>(sourceContentWidth),
                                      (hasCrop ? cropY : 0) + static_cast<LONG>(sourceContentHeight)};
        const bool luminancePqSource = !hdrNativeActive && hdrToneMapPqSource;
        std::string lumErr;
        if (!frameLuminance.Init(d3dDevice.get(), d3dContext.get(), sourceWidth, sourceHeight, luminancePqSource,
                                 lumErr, &luminanceRegion)) {
            frameLuminanceFailedLogged = true;
            logging::log(logging::LogLevel::Warn, "video_thread",
                         "per-frame luminance analysis is unavailable on this device; the tone-map knee keeps its "
                         "display-derived value and the file carries no measured content light levels: " +
                             lumErr,
                         {});
        }
    }

    // --- Capture + encode loop ---
    bool av1CodecPrivateReady = sequenceHeaderPublished;
    bool h264CodecPrivateReady = sequenceHeaderPublished;
    bool hevcCodecPrivateReady = sequenceHeaderPublished;
    bool videoPacketProduced = false;
    uint64_t lastVideoPts = 0;
    uint64_t videoFramesCaptured = 0;
    uint64_t droppedFrames = 0;
    uint64_t duplicatedFrames = 0;
    uint64_t slotStallCount = 0;

    // --- Split-recording boundary coordination (SPLIT-RECORDING-R1) ---
    // VideoThread owns the segment boundary because it owns both the media
    // timeline (encoded-frame session PTS) and the forced-IDR arming point.
    //
    // current_segment_index: 0-based index of the segment currently being filled.
    // segment_start_session_pts_ns: session PTS at which the current segment began
    //   (0 for the first segment); used to keep the auto interval per-segment so a
    //   manual split resets the auto timer.
    // next_auto_threshold_ns: session PTS at which the next AUTOMATIC split fires;
    //   UINT64_MAX disables (mode Off). Recomputed after every boundary.
    // split_last_seq: last split_request sequence VideoThread has acted on.
    // split_armed: a boundary has been decided and a forced IDR requested; the next
    //   routed keyframe is the first frame of the new segment.
    // split_armed_trigger: trigger that armed the pending boundary (for logging).
    uint32_t current_segment_index = 0;
    uint64_t segment_start_session_pts_ns = 0;
    uint64_t split_last_seq = UnpackSplitRequest(m_state.split_request.load()).sequence;
    bool split_armed = false;
    // The PTS of the specific frame whose submission consumes the forced-
    // IDR request — set by maybeArmSplit, consumed by ShouldEmitSplitSentinel
    // in routePacket. Binds the sentinel to that exact frame instead of
    // whichever keyframe happens to route next, which is required once
    // ReapCompleted can surface earlier, already-in-flight packets in the same
    // iteration (see split_sentinel_policy.h).
    uint64_t split_forced_pts_ns = 0;
    SplitTriggerSource split_armed_trigger = SplitTriggerSource::ManualButton;
    // Whether an additional trigger arriving while `split_armed` is already
    // pending has been logged for the current boundary (see maybeArmSplit).
    // Reset every time a new boundary arms so the next coalesced trigger, if
    // any, is reported too instead of only ever the first one.
    bool split_armed_secondary_logged = false;

    const bool split_auto_enabled = (m_state.config.split.duration_ms > 0);
    const uint64_t split_auto_interval_ns = split_auto_enabled ? (m_state.config.split.duration_ms * 1000000ULL) : 0ULL;
    uint64_t next_auto_threshold_ns =
        split_auto_enabled ? split_auto_interval_ns : (~0ULL); // first auto split one interval in

    // Decide whether a split boundary should be armed for the frame about to be
    // encoded at session PTS `pts_ns`. Arms the encoder forced-IDR exactly once
    // per boundary. Manual (seq bump) and automatic (media-time threshold) share
    // this single arming point; manual implicitly resets the auto interval because
    // the threshold is recomputed off the new segment start when the boundary
    // actually lands (in routePacket).
    // 4:4:4: after the VideoProcessorBlt produced the geometry-corrected BGRA
    // intermediate for `slot`, convert it into the AYUV encode texture the encoder
    // registered. No-op (returns true) for the 4:2:0 path, which keeps writing the
    // NV12/P010 texture directly. Called right after each successful Blt, before the
    // reference-save and encode.
    auto finalizeEncodeSurface = [&](int32_t slot, std::string& err) -> bool {
        if (!chroma444)
            return true;
        return rgbToAyuv.Convert(vpRgbTextures[slot].get(), nv12Textures[slot].get(), err);
    };

    auto maybeArmSplit = [&](uint64_t pts_ns) {
        // ONE load. The sequence and the trigger that produced it come out of the
        // same word, so a request landing right now cannot make this call
        // attribute its sequence to the next request's reason.
        const SplitRequestState request = UnpackSplitRequest(m_state.split_request.load(std::memory_order_acquire));
        const uint64_t seq = request.sequence;
        const bool manual = (seq != split_last_seq);
        const bool automatic = (pts_ns >= next_auto_threshold_ns);
        if (split_armed) {
            // A boundary is already pending (forced IDR requested, waiting for the
            // next keyframe to land). A second trigger landing in this window still
            // coalesces into the same boundary -- one forced IDR is correct, the
            // segment split itself is unaffected -- but it previously vanished from
            // the log with no trace. Note it once per pending boundary so a manual
            // split and an automatic split that land close together are both
            // visible instead of only whichever one armed first.
            if ((manual || automatic) && !split_armed_secondary_logged) {
                split_armed_secondary_logged = true;
                logging::LogField fields[] = {{"segment_index", std::to_string(current_segment_index + 1u)},
                                              {"trigger", manual ? "manual" : "automatic"},
                                              {"session_pts_ms", std::to_string(pts_ns / 1000000ULL)}};
                logging::log(logging::LogLevel::Info, "video_thread",
                             "additional split trigger coalesced into pending boundary",
                             std::span<const logging::LogField>(fields, std::size(fields)));
            }
            return; // a boundary is already pending; coalesce further requests
        }
        if (!manual && !automatic)
            return;
        split_last_seq = seq; // consume manual requests up to here (coalesced)
        split_armed = true;
        split_forced_pts_ns = pts_ns; // this call's frame is the one that will carry FORCEIDR
        split_armed_secondary_logged = false;
        split_armed_trigger =
            manual ? static_cast<SplitTriggerSource>(request.primary_trigger) : SplitTriggerSource::AutomaticDuration;
        // Consumed: clear the coalesce mask so the NEXT boundary reports its own
        // requests rather than inheriting this one's. Pinned to the word this call
        // read, so a request that arrived since is left for the next boundary
        // instead of being silently swallowed.
        if (manual) {
            uint64_t observed = PackSplitRequest(request);
            m_state.split_request.compare_exchange_strong(observed, SplitRequestConsumed(request),
                                                          std::memory_order_release, std::memory_order_relaxed);
        }
        encoder->RequestKeyframe();
        m_state.diagnostics.OnForcedKeyframe();
        m_state.diagnostics.SetSplitPending(true);
        // Both conditions can be true in the same call (e.g. a seq-based split --
        // manual button, hotkey, or automatic size-split -- coincides with the
        // independent duration timer crossing its threshold); name both triggers
        // instead of letting the ternary silently pick one.
        const char* trigger_label = (manual && automatic) ? "manual+automatic" : (manual ? "manual" : "automatic");
        // What actually coalesced into this boundary, rather than one arbitrary
        // winner. Several bits set means several requests collapsed into this
        // split, which is correct behaviour that used to leave no trace.
        const std::string coalesced_label = SplitTriggerMaskText(request.coalesced_triggers);
        logging::LogField fields[] = {{"segment_index", std::to_string(current_segment_index + 1u)},
                                      {"trigger", trigger_label},
                                      {"coalesced_triggers", coalesced_label},
                                      {"session_pts_ms", std::to_string(pts_ns / 1000000ULL)}};
        logging::log(logging::LogLevel::Info, "video_thread", "split boundary armed (forced keyframe requested)",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    };

    // CFR timing constants (computed once; valid for both paths)
    const uint64_t frame_interval_100ns =
        (m_state.config.frame_rate_den > 0 && m_state.config.frame_rate_num > 0)
            ? (10000000ULL * m_state.config.frame_rate_den / m_state.config.frame_rate_num)
            : 166667ULL; // 60 fps fallback
    const uint64_t frame_interval_ns = frame_interval_100ns * 100ULL;
    // Maximum catch-up frames emitted per outer-loop iteration (1 second).
    // Prevents burst GPU workload after process suspension.
    const uint64_t kMaxCatchUpFrames = (m_state.config.frame_rate_den > 0 && m_state.config.frame_rate_num > 0)
                                           ? m_state.config.frame_rate_num / m_state.config.frame_rate_den
                                           : 60u;

    // What one tick's drain is allowed to spend. Both drains below used to run
    // until the source reported empty, which terminates only while the source
    // does run out: a permanently ready one starved the encode step, the pacing
    // tick and the stop check that follow them.
    const DrainBudget drainBudget =
        DrainBudgetForFrameInterval(std::chrono::microseconds{frame_interval_100ns / 10ULL});
    // Logged once per session, not per tick: a source that keeps the drain at its
    // budget would otherwise write a line every frame.
    bool drainBudgetReported = false;
    const auto reportDrainBudget = [&](const char* where, DrainContinuation why, uint32_t frames) {
        if (drainBudgetReported || why == DrainContinuation::Continue || why == DrainContinuation::Stopped)
            return;
        drainBudgetReported = true;
        const logging::LogField fields[] = {
            {"where", where},
            {"reason", why == DrainContinuation::FrameBudget ? "frame_budget" : "time_budget"},
            {"frames", std::to_string(frames)},
            {"frame_budget", std::to_string(drainBudget.frames)},
            {"time_budget_us", std::to_string(drainBudget.time.count())},
        };
        logging::log(logging::LogLevel::Info, "video_thread",
                     "capture drain hit its per-tick budget; the source is producing faster than this session encodes",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    };

    // Publishes the codec private data the mux waits for from the first keyframe
    // that carries it. One place for the live route and the flush drain, so a
    // keyframe that only arrives in the drain gets the same extraction and the
    // same diagnosis when it fails.
    auto captureCodecPrivateFromKeyframe = [&](const EncodedVideoPacket& pkt) {
        if (!pkt.keyframe)
            return;
        if (m_state.config.video_codec == VideoCodec::H264 && !h264CodecPrivateReady) {
            std::vector<uint8_t> spsPps;
            if (annexb::ExtractH264SpsAndPps(pkt.bytes.data(), pkt.bytes.size(), spsPps)) {
                m_state.premux.PublishVideo(VideoCodec::H264, std::move(spsPps));
                h264CodecPrivateReady = true;
            }
        } else if (m_state.config.video_codec == VideoCodec::Hevc && !hevcCodecPrivateReady) {
            std::vector<uint8_t> vpsSpsPps;
            if (annexb::ExtractHevcVpsSpsPps(pkt.bytes.data(), pkt.bytes.size(), vpsSpsPps)) {
                m_state.premux.PublishVideo(VideoCodec::Hevc, std::move(vpsSpsPps));
                hevcCodecPrivateReady = true;
            } else {
                logging::log(logging::LogLevel::Warn, "video_thread", "HEVC VPS/SPS/PPS extraction failed on keyframe");
            }
        } else if (m_state.config.video_codec == VideoCodec::Av1 && !av1CodecPrivateReady) {
            char reason[256] = {};
            std::vector<uint8_t> cp;
            if (codec_private::DeriveAv1CodecPrivate(pkt.bytes.data(), pkt.bytes.size(), cp, reason, sizeof(reason))) {
                m_state.premux.PublishVideo(VideoCodec::Av1, std::move(cp));
                av1CodecPrivateReady = true;
            } else {
                logging::LogField fields[] = {{"reason", reason}};
                logging::log(logging::LogLevel::Warn, "video_thread", "AV1 codec private derivation failed on keyframe",
                             std::span<const logging::LogField>(fields, std::size(fields)));
            }
        }
    };

    // Helper lambda: push an encoded packet to premux or mux queue.
    // Uses h264CodecPrivateReady, hevcCodecPrivateReady, and av1CodecPrivateReady by reference.
    auto routePacket = [&](EncodedVideoPacket pkt, std::string& route_error) -> bool {
        const size_t pkt_bytes_count = pkt.bytes.size();
        if (pkt.bytes.empty())
            return true;

        captureCodecPrivateFromKeyframe(pkt);

        {
            const auto route = m_state.premux.Route(pkt, m_state.config.video_codec, m_state.audio_track_count);
            if (route != PremuxRoute::Mux) {
                if (route == PremuxRoute::Full) {
                    route_error = "Pre-mux video buffer limit (120 packets) exceeded "
                                  "before codec private data was ready";
                    return false;
                }
            } else {
                // Segment boundary: if a split is armed and THIS packet is the
                // forced keyframe, emit a SplitSentinel into the mux queue
                // immediately before the keyframe so the mux thread finalizes the
                // current container and opens the next one, with this keyframe as
                // the new segment's first (self-contained) frame. The new segment
                // epoch is this packet's session PTS, so the auto interval resets
                // off the actual boundary (manual splits therefore push the next
                // auto split out by a full interval).
                // Bounded steady-state queue: wait for room BEFORE the split
                // sentinel so the sentinel and its keyframe stay adjacent; block
                // briefly, then fail cleanly — never drop frames or grow without
                // limit.
                std::optional<SplitSentinel> split;
                if (ShouldEmitSplitSentinel(split_armed, split_forced_pts_ns, pkt.keyframe, pkt.pts_ns)) {
                    split = SplitSentinel{current_segment_index + 1, split_armed_trigger};
                }
                const uint64_t packet_pts_ns = pkt.pts_ns;
                const MuxQueueWait room = m_state.PushMuxItem(MuxItem{std::move(pkt)}, split);
                if (room != MuxQueueWait::Ready) {
                    // Only a genuine timeout is backpressure; while stopping, a
                    // mux that stopped consuming is the shutdown policy's report to
                    // make, and an existing failure already names the cause.
                    if (room == MuxQueueWait::TimedOut) {
                        route_error = "Mux queue limit exceeded: the output destination "
                                      "cannot keep up with the recording";
                    } else if (room == MuxQueueWait::Stopping) {
                        logging::log(logging::LogLevel::Warn, "video_thread",
                                     "mux queue still full at stop; the tail of the video stream was not written", {});
                    }
                    return false;
                }
                if (split) {
                    ++current_segment_index;
                    segment_start_session_pts_ns = packet_pts_ns;
                    if (split_auto_enabled) {
                        next_auto_threshold_ns = segment_start_session_pts_ns + split_auto_interval_ns;
                    }
                    split_armed = false;
                }
            }
        }

        videoPacketProduced = true;
        {
            std::lock_guard slk(m_state.stats_mutex);
            m_state.stats.video_frames_captured = videoFramesCaptured;
            m_state.stats.duplicated_video_frames = duplicatedFrames;
            m_state.stats.dropped_or_skipped_video_frames = droppedFrames + slotStallCount;
            m_state.stats.encoded_video_packets++;
            m_state.stats.video_bytes += pkt_bytes_count;
            m_state.stats.video_duration_ns = lastVideoPts;
        }
        return true;
    };

    // Defer failure publication until completed packets have reached the sink.
    // Publishing first can interrupt the bounded mux wait and discard them.
    auto routeEncoderPackets = [&](bool encoder_ok, std::vector<EncodedVideoPacket>& packets, std::string& error,
                                   const char* encode_context) -> bool {
        const bool routed = RouteEncoderPackets(encoder_ok, packets, error, routePacket);
        if (!encoder_ok) {
            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode, std::string(encode_context) + error);
        } else if (!routed && !error.empty()) {
            m_state.RecordFailure(E_OUTOFMEMORY, ErrorPhase::Mux, error);
        }
        return routed;
    };

    // Report per-packet diagnostics (encode latency, order-validation
    // mismatch counters) — shared between the EncodeFrame submit path and
    // the ReapCompleted drain path below so both origins account
    // identically.
    auto reportPacketDiagnostics = [&](const EncodedVideoPacket& pkt, std::chrono::steady_clock::time_point now) {
        if (pkt.encode_latency_ms >= 0.0)
            m_state.diagnostics.OnEncodeLatency(now, pkt.encode_latency_ms);
        if (pkt.output_ts_mismatch)
            m_state.diagnostics.OnOutputTsMismatch();
        if (pkt.keyframe_prediction_mismatch)
            m_state.diagnostics.OnKeyframePredictionMismatch();
    };

    // Drain packets completed since the last EncodeFrame/ReapCompleted call:
    // async encoders may signal completions of earlier submissions here
    // rather than returning them inline from EncodeFrame. Called once per
    // outer loop iteration with wait_head_ms=0 (non-blocking) so freed
    // output/input slots are visible before this iteration's tick-emit, and
    // again with a bounded wait when AcquireFreeSlot finds no free slot,
    // before that counts as a backpressure drop. Sync encoders (and the sync
    // fallback) no-op here — they already returned their packet(s) inline
    // from EncodeFrame.
    auto reapAndRoute = [&](uint32_t wait_head_ms) -> bool {
        std::vector<EncodedVideoPacket> reaped;
        std::string reapErr;
        const bool reapOk = encoder->ReapCompleted(reaped, reapErr, wait_head_ms);
        const auto reap_t = std::chrono::steady_clock::now();
        for (const EncodedVideoPacket& pkt : reaped)
            reportPacketDiagnostics(pkt, reap_t);
        return routeEncoderPackets(reapOk, reaped, reapErr, "Video encoder async reap: ");
    };

    // Bounded wait for ReapCompleted when a slot acquisition fails before
    // counting it as a backpressure drop. Kept short: this blocks the outer
    // loop, and a real encoder stall is better served by the existing
    // sustained-lag resync than by a longer per-tick wait here.
    constexpr uint32_t kSlotWaitMs = 4;

    // --- Frame snapshot (CaptureFrame) ---
    // Lazily created staging texture (USAGE_STAGING + CPU_ACCESS_READ) for the
    // NV12/P010/AYUV→BGRA readback (format follows encodeFormat).
    // Lives until the encode loop exits; reused across multiple snapshot requests.
    winrt::com_ptr<ID3D11Texture2D> snapshotStagingTex;

    // Native HDR10 monitoring decode (PQ/BT.2020 P010 -> tone-mapped SDR BGRA),
    // shared by the snapshot readback and the live preview tap. Its transfer
    // tables depend only on the session display peak, so it is built once on
    // first use and reused for every frame. Never engaged on SDR sessions.
    std::optional<P010PqMonitorConverter> hdrMonitorConverter;
    auto hdrMonitorConvert = [&](const PlanarYuv420Frame& yuvSrc, uint8_t* out_bgra, uint32_t out_stride_bytes) {
        if (!hdrMonitorConverter)
            hdrMonitorConverter.emplace(hdrPeakScale);
        hdrMonitorConverter->Convert(yuvSrc, out_bgra, out_stride_bytes);
    };

    // Perform a one-shot encode-surface→BGRA readback (NV12/P010/AYUV) if a
    // snapshot is pending. Normal recording calls this on a real frame. Pause
    // calls it with the last completed real-frame slot, which remains owned by
    // this VideoThread and is not overwritten while the encode loop is paused.
    // NOTE: The Map(D3D11_MAP_READ) call below provides the minimal synchronization point;
    //       it stalls the thread until the GPU completes the CopyResource, typically <1 ms.
    auto performSnapshotIfRequested = [&](ID3D11Texture2D* source) {
        if (!m_state.HasPendingSnapshot() || source == nullptr)
            return;

        // Lazily allocate the staging texture on first use. Matches encodeFormat
        // (NV12 for 8-bit, P010 for 10-bit, AYUV for 4:4:4) so every encode
        // surface layout can snapshot.
        if (!snapshotStagingTex) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = encodeWidth;
            sd.Height = encodeHeight;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = encodeFormat;
            sd.SampleDesc = {1, 0};
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.BindFlags = 0;
            HRESULT shr = exosnap::engine::CreateTrackedTexture2D(
                d3dDevice.get(), &sd, nullptr, snapshotStagingTex.put(), exosnap::engine::GpuSurfaceOwner::Readback);
            if (FAILED(shr)) {
                char errbuf[80];
                snprintf(errbuf, sizeof(errbuf), "snapshot staging tex failed 0x%08lX",
                         static_cast<unsigned long>(shr));
                m_state.CompleteSnapshot(false, 0, 0, {}, errbuf);
                return;
            }
        }

        // Copy the final encode-ready frame (NV12/P010/AYUV) to the staging texture.
        d3dContext->CopyResource(snapshotStagingTex.get(), source);

        // Map for CPU read (synchronization point — stalls until GPU copy completes).
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT mhr = d3dContext->Map(snapshotStagingTex.get(), 0, D3D11_MAP_READ, 0, &mapped);

        if (FAILED(mhr)) {
            char errbuf[80];
            snprintf(errbuf, sizeof(errbuf), "snapshot map failed 0x%08lX", static_cast<unsigned long>(mhr));
            m_state.CompleteSnapshot(false, 0, 0, {}, errbuf);
            return;
        }

        std::vector<uint8_t> bgra;
        bgra.resize(static_cast<size_t>(encodeWidth) * encodeHeight * 4u);

        // The encode-surface layouts are mutually exclusive:
        //   - 4:4:4 -> AYUV, single plane, 4 bytes/pixel [V, U, Y, A]; always
        //     8-bit SDR (native HDR10 snaps chroma to 4:2:0, see
        //     ApplyHdr10NativeEncode), so it never overlaps the HDR branch.
        //   - 4:2:0 -> planar NV12 (8-bit) / P010 (10-bit), where native HDR10
        //     P010 holds PQ/BT.2020 and needs the tone-mapping decode.
        if (chroma444) {
            // Decode the packed AYUV encode surface with the exact inverse of
            // the RGB->AYUV shader, using the color space the session actually
            // configured (see color_metadata.h / RecorderConfig::color).
            PackedAyuvFrame ayuvSrc;
            ayuvSrc.data = static_cast<const uint8_t*>(mapped.pData);
            ayuvSrc.stride_bytes = mapped.RowPitch;
            ayuvSrc.width = encodeWidth;
            ayuvSrc.height = encodeHeight;

            YuvToBgraParams colorParams;
            colorParams.matrix = m_state.config.color.matrix;
            colorParams.range = m_state.config.color.range;
            ConvertAyuvToBgra(ayuvSrc, colorParams, bgra.data(), encodeWidth * 4u);
        } else {
            // NV12/P010 layout:
            //   Plane Y:  rows 0 .. height-1, each row = RowPitch bytes
            //   Plane UV: rows height .. height+height/2-1, interleaved U V, same RowPitch
            const auto* y_plane = static_cast<const uint8_t*>(mapped.pData);
            const auto* uv_plane = y_plane + static_cast<size_t>(mapped.RowPitch) * encodeHeight;

            PlanarYuv420Frame yuvSrc;
            yuvSrc.y_plane = y_plane;
            yuvSrc.y_stride_bytes = mapped.RowPitch;
            yuvSrc.uv_plane = uv_plane;
            yuvSrc.uv_stride_bytes = mapped.RowPitch;
            yuvSrc.width = encodeWidth;
            yuvSrc.height = encodeHeight;
            yuvSrc.bits_per_sample = tenBit ? 10u : 8u;

            if (hdrNativeActive) {
                // Native HDR10: the P010 holds PQ/BT.2020, not SDR BT.709. Decode and
                // tone-map to SDR for on-screen monitoring (approximate; see
                // hdr_preview.h) at the session display peak.
                hdrMonitorConvert(yuvSrc, bgra.data(), encodeWidth * 4u);
            } else {
                // Convert using the color space the session actually configured
                // (see color_metadata.h / RecorderConfig::color) rather than a
                // hard-coded assumption — the encoder always writes BT.709-tagged
                // output with the user-selected range, so the readback must match.
                YuvToBgraParams colorParams;
                colorParams.matrix = m_state.config.color.matrix;
                colorParams.range = m_state.config.color.range;
                ConvertYuv420ToBgra(yuvSrc, colorParams, bgra.data(), encodeWidth * 4u);
            }
        }

        d3dContext->Unmap(snapshotStagingTex.get(), 0);

        m_state.CompleteSnapshot(true, encodeWidth, encodeHeight, std::move(bgra), {});
    };
    int32_t lastRealFrameSlot = -1;

    // --- Live WYSIWYG preview tap: shared GPU texture ---
    // The preview shows exactly what the encoder receives by sharing the
    // composited, pre-encode source frame with the preview renderer via an
    // NT-handle + keyed-mutex texture. Zero CPU copies; the encode path is never
    // stalled (0 ms keyed-mutex acquire, drop on contention). Zero cost when no
    // consumer registered the callback.
    //
    // The shared texture is created lazily from the FIRST tapped frame so it
    // matches that surface's exact format (B8G8R8A8 for SDR/tone-map, R10G10B10A2
    // for 10-bit, R16G16B16A16_FLOAT for native HDR10). The NT handle is handed
    // to the consumer once, on creation, together with the display transform the
    // consumer must apply (an FP16 scRGB tap is tone-mapped preview-side).
    //
    // Native capture reaches this tap as linear FP16, including PQ desktops.
    PreviewTapPlan previewTapPlan = ResolvePreviewTapPlan(hdrNativeActive, hdrPeakScale, hdrPaperWhiteScale);
    auto previewSharedTex = std::make_unique<PreviewSharedTexture>();
    bool previewSharedInitFailed = false;
    bool previewTransportPoisoned = false;
    PreviewPublishGate previewGate(kPreviewMinIntervalNs);

    // The other half of the periodic display guard: every consumer of the
    // display's colour scalars takes the new ones in the same tick.
    //
    // Nothing here rebuilds a GPU object. The tone-map pass rewrites two floats
    // in its constant buffer, the compositor reads its reference white per
    // sprite draw, and the preview tap re-announces itself -- the transform it
    // publishes travels with the shared handle, so a fresh announcement is how
    // the consumer learns a new one. Splitting the update across ticks is what
    // must not happen: the preview and the file would disagree until the next.
    const auto applyDisplayScalarChange = [&]() {
        if (!displayScalarsChanged)
            return;
        displayScalarsChanged = false;

        // Resolved WITH the measurement, because the two are not independent: the
        // knee is divided by the paper-white scale in the shader, so adopting a
        // new white while leaving a measured knee behind would place the roll-off
        // at a luminance neither value describes.
        const SessionHdrDynamicState state =
            ResolveSessionHdrDynamicState(sessionDisplayFacts, contentPeak.ValueNits());
        hdrPeakScale = state.peak_scale;
        hdrPaperWhiteScale = state.paper_white_scale;

        if (hdrToneMapActive) {
            hdrToneMapAppliedPeakScale = state.tone_map_peak_scale;
            hdrToneMapper.SetDisplayScales(state.tone_map_peak_scale, state.paper_white_scale);
        }
        if (gpuCompositorReady && hdrNativeActive)
            activeGpuCompositor->SetOverlayReferenceWhiteNits(state.overlay_reference_white_nits);

        // Re-resolved rather than assigned field by field: which scalars are
        // meaningful for this session is the plan's decision, and there must not
        // be a second copy of it here.
        previewTapPlan = ResolvePreviewTapPlan(hdrNativeActive, state.peak_scale, state.paper_white_scale);
        // Dropping the shared texture is what re-announces the descriptor: the
        // handle callback is one-shot by contract, so the next tapped frame
        // creates a texture and hands the consumer the new transform with it.
        previewSharedTex->Reset();

        const logging::LogField fields[] = {
            {"sdr_white_level_nits", std::to_string(sessionDisplayFacts.sdr_white_level_nits)},
            {"paper_white_scale", std::to_string(state.paper_white_scale)},
            {"peak_scale", std::to_string(state.peak_scale)},
            {"tone_map_peak_scale", std::to_string(state.tone_map_peak_scale)}};
        logging::log(logging::LogLevel::Info, "video_thread",
                     "the captured display changed its colour scalars; tone-map, overlays and preview updated",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    };

    // The other end of the luminance pass: collect every measurement that has
    // landed since the last tick and let it reach its consumers.
    //
    // Every completed result is drained rather than one per tick. The ring is
    // three deep and a full ring makes Dispatch skip the frame, so leaving
    // results behind would throttle the measurement down to the tick rate of the
    // slowest consumer and lose exactly the bright frames MaxCLL is about.
    //
    // The knee is only rewritten when it has moved outside the update band; the
    // overlay reference white and the preview transform are not touched at all,
    // because what the content reaches says nothing about what the panel in front
    // of the user can show.
    const auto pumpFrameLuminance = [&]() {
        if (!frameLuminance.Initialised())
            return;
        const float dt_seconds = static_cast<float>(static_cast<double>(frame_interval_ns) * 1e-9);
        FrameLuminanceStats stats;
        bool measured = false;
        while (frameLuminance.TryTakeResult(&stats)) {
            contentLightLevels.Accumulate(stats);
            contentPeak.Update(HistogramPercentileNits(stats.histogram, kContentPeakPercentile), dt_seconds);
            measured = true;
        }
        if (!measured)
            return;
        // Published every tick rather than once at the end: the mux thread reads
        // these when it finalises a segment, and a split recording finalises the
        // first segment long before the capture stops.
        m_state.measured_max_cll_nits.store(ContentLightLevelCode(contentLightLevels.max_cll_nits),
                                            std::memory_order_relaxed);
        m_state.measured_max_fall_nits.store(ContentLightLevelCode(contentLightLevels.max_fall_nits),
                                             std::memory_order_relaxed);
        if (!hdrToneMapActive)
            return;
        const SessionHdrDynamicState state =
            ResolveSessionHdrDynamicState(sessionDisplayFacts, contentPeak.ValueNits());
        if (!ContentPeakScaleChangedMaterially(hdrToneMapAppliedPeakScale, state.tone_map_peak_scale))
            return;
        hdrToneMapAppliedPeakScale = state.tone_map_peak_scale;
        hdrToneMapper.SetDisplayScales(state.tone_map_peak_scale, state.paper_white_scale);
    };

    auto tapPreviewSource = [&](ID3D11Texture2D* vpInput, uint64_t pts_ns) {
        if (!m_state.preview_shared_handle_cb)
            return; // no consumer registered -- zero cost beyond this check
        if (activeGpuCompositor == reducedCompositor.get() && !previewAllowsReduced())
            return;
        if (previewSharedInitFailed || vpInput == nullptr)
            return;
        // Counted AFTER the cheap disqualifiers and BEFORE the gate: a zero here
        // says the tap never had a frame to offer, which is a different defect
        // from a tap that offered frames the transport then refused.
        m_state.diagnostics.OnPreviewTapFrameSeen();
        if (!previewGate.ShouldPublish(pts_ns))
            return; // throttle to ~30 Hz
        m_state.diagnostics.OnPreviewTapGatePass();

        D3D11_TEXTURE2D_DESC srcDesc{};
        vpInput->GetDesc(&srcDesc);
        std::optional<PreviewSharedTexture::PublishResult> firstPublish;
        double firstPublishMs = 0;
        if (!previewSharedTex->Valid() || previewSharedTex->Width() != srcDesc.Width ||
            previewSharedTex->Height() != srcDesc.Height || previewSharedTex->Format() != srcDesc.Format) {
            auto replacement = std::make_unique<PreviewSharedTexture>();
            HANDLE ntHandle = nullptr;
            std::string err;
            if (!replacement->Create(d3dDevice.get(), srcDesc.Width, srcDesc.Height, srcDesc.Format, &ntHandle, err)) {
                previewSharedInitFailed = true;
                logging::log(logging::LogLevel::Warn, "video_thread",
                             "preview shared texture replacement failed: " + err, {});
                return;
            }
            if (reducedCompositor) {
                const auto start = std::chrono::steady_clock::now();
                firstPublish = replacement->TryPublish(d3dContext.get(), vpInput);
                firstPublishMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            }
            if (firstPublish && !firstPublish->published()) {
                CloseHandle(ntHandle);
                previewSharedInitFailed = true;
                return;
            }
            previewSharedTex = std::move(replacement);
            auto tap = previewTapPlan.desc;
            tap.logical_width = sourceWidth;
            tap.logical_height = sourceHeight;
            m_state.preview_shared_handle_cb(ntHandle, srcDesc.Width, srcDesc.Height, tap);
            m_state.diagnostics.OnPreviewTapSharedTextureReady();
        }
        // Non-blocking publish of the composited frame (observation-only; the encode
        // path continues regardless of whether the preview picked up this frame).
        // Time the CPU submission cost of the copy; the display present itself runs
        // on the consumer's (UI) render thread, outside this engine path.
        const auto prev_t0 = std::chrono::steady_clock::now();
        const PreviewSharedTexture::PublishResult publish =
            firstPublish ? *firstPublish : previewSharedTex->TryPublish(d3dContext.get(), vpInput);
        const bool published = publish.published();
        const auto prev_t1 = std::chrono::steady_clock::now();
        m_state.diagnostics.OnPreviewCopy(
            prev_t1,
            firstPublish ? firstPublishMs : std::chrono::duration<double, std::milli>(prev_t1 - prev_t0).count());
        m_state.diagnostics.OnPreviewTapPublish(publish.acquire, publish.released_ok);
        // Logged once per session, not per frame: an abandoned keyed mutex or a
        // failed release does not recover, so every later tick would repeat it.
        if (!previewTransportPoisoned && (publish.acquire == PreviewAcquireOutcome::Abandoned ||
                                          publish.acquire == PreviewAcquireOutcome::Failed || !publish.released_ok)) {
            previewTransportPoisoned = true;
            logging::log(logging::LogLevel::Warn, "video_thread",
                         std::string("preview transport failed and will not recover this session: ") +
                             (publish.acquire == PreviewAcquireOutcome::Abandoned ? "keyed mutex abandoned"
                              : publish.acquire == PreviewAcquireOutcome::Failed  ? "acquire failed"
                                                                                  : "release failed"),
                         {});
        }
        // Only a frame that reached the shared texture is worth waking the
        // consumer for. A contention drop means the consumer has not taken the
        // PREVIOUS frame yet, so its redraw is already pending — signalling it
        // again would add a render without adding a picture.
        if (published && m_state.preview_frame_published_cb) {
            m_state.preview_frame_published_cb();
            m_state.diagnostics.OnPreviewTapPublishedEdge();
        }
    };

    // Cache the VideoProcessor input view across ticks. The encode input handed to
    // VideoProcessorBlt is usually the SAME texture object every tick — the
    // compositor's stable Result() texture, or (still desktop / newest-at-tick) the
    // persistent capture texture — so recreating the input view per frame was pure
    // churn. The view is a light wrapper that reads the texture's current contents at
    // Blt time, so reusing it across re-blts is correct. Keyed by the texture pointer;
    // a new pointer (a phase-correct ring entry or a format/size change — distinct
    // texture objects; WGC frames land in one persistent copy texture) rebuilds it. Returns nullptr
    // if the view cannot be created (the caller then skips the tick, as before).
    winrt::com_ptr<ID3D11VideoProcessorInputView> cachedInputView;
    ID3D11Texture2D* cachedInputViewTex = nullptr;
    auto acquireInputView = [&](ID3D11Texture2D* vpInput) -> ID3D11VideoProcessorInputView* {
        if (cachedInputViewTex == vpInput && cachedInputView != nullptr)
            return cachedInputView.get();
        cachedInputView = nullptr;
        cachedInputViewTex = nullptr;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
        ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivDesc.Texture2D.MipSlice = 0;
        ivDesc.Texture2D.ArraySlice = 0;
        winrt::com_ptr<ID3D11VideoProcessorInputView> view;
        HRESULT ivHr = videoDevice->CreateVideoProcessorInputView(vpInput, videoEnum.get(), &ivDesc, view.put());
        if (FAILED(ivHr) || view == nullptr)
            return nullptr;
        if (reducedCompositor) {
            D3D11_TEXTURE2D_DESC inputDesc{};
            vpInput->GetDesc(&inputDesc);
            const RECT inputRect{0, 0, static_cast<LONG>(inputDesc.Width), static_cast<LONG>(inputDesc.Height)};
            videoContext->VideoProcessorSetStreamSourceRect(videoProcessor.get(), 0, TRUE, &inputRect);
        }
        cachedInputView = view;
        cachedInputViewTex = vpInput;
        return cachedInputView.get();
    };

    if (m_state.config.cfr) {
        // ====================================================================
        // CFR path: QPC-driven scheduler — duplicate/drop to hit constant rate
        // ====================================================================

        // Reference encode texture for frame duplication (NV12 8-bit / P010 10-bit)
        winrt::com_ptr<ID3D11Texture2D> refNv12;
        bool refNv12Valid = false;
        VisualFrameKey refNv12Key{}; // what refNv12 currently contains, once refNv12Valid

        // A duplicate can reuse an input surface only when that slot already
        // contains the same composited image. Slot capacity belongs to the backend.
        std::vector<VisualFrameKey> slotContainedKey(static_cast<size_t>(kSlotCount));
        std::vector<bool> slotContainedValid(static_cast<size_t>(kSlotCount));

        {
            D3D11_TEXTURE2D_DESC refDesc{};
            refDesc.Width = encodeWidth;
            refDesc.Height = encodeHeight;
            refDesc.MipLevels = 1;
            refDesc.ArraySize = 1;
            refDesc.Format = encodeFormat;
            refDesc.SampleDesc = {1, 0};
            refDesc.Usage = D3D11_USAGE_DEFAULT;
            refDesc.BindFlags = 0; // only used as CopyResource source/dest

            HRESULT refHr = exosnap::engine::CreateTrackedTexture2D(d3dDevice.get(), &refDesc, nullptr, refNv12.put(),
                                                                    exosnap::engine::GpuSurfaceOwner::EncoderInputs);
            if (FAILED(refHr)) {
                // Non-fatal: refNv12 stays null; duplication silently drops ticks
                // without a reference frame (until the first real frame arrives).
                refNv12 = nullptr;
            }
        }

        bool videoEpochSet = false;
        uint64_t epochQpc100ns = 0;
        uint64_t cfr_frame_idx = 0;
        uint64_t next_tick_100ns = 0; // relative to epoch

        bool cfr_was_paused = false;
        uint64_t cfr_pause_start_100ns = 0;

        // --- Sustained-encoder-lag resync (honest timeline) ---
        // The catch-up loop below emits at most kMaxCatchUpFrames per outer iteration
        // so a brief stall cannot burst the GPU. If the encoder is *persistently*
        // slower than real time, that cap is hit every iteration and the media clock
        // (cfr_frame_idx x frame_interval) falls ever further behind the wall clock —
        // the file would end with less video than audio, silently out of sync. When
        // the media clock has trailed the wall clock by more than one full catch-up
        // budget for kSustainedLagResyncTicks consecutive iterations, the timeline is
        // resynchronised: the frame indices that could never be emitted in real time
        // are skipped and counted as real (backpressure) drops so media time snaps
        // back to the wall clock instead of compressing it. The threshold is one
        // budget because a shorter lag is, by construction, recoverable within a
        // single catch-up iteration and needs no resync.
        constexpr int kSustainedLagResyncTicks = 3;
        int sustainedLagTicks = 0;

        // Seed the first WGC frame from the wait loop so a static source still
        // encodes from t=0 (WGC only delivers frames on repaint).
        winrt::com_ptr<ID3D11Texture2D> pendingWgcTex = std::move(seedWgcTex);
        // The seed is consumed. The drain path below tests seedWgcTex against
        // nullptr to decide whether it still has to be picked up, so say so
        // explicitly rather than leaning on the moved-from state.
        seedWgcTex = nullptr;
        // The last screen frame that was encoded, kept alive after it was consumed.
        // A still desktop produces no new frames, but the webcam keeps moving; the
        // held screen is what the live webcam gets composited onto. The OD path needs
        // no equivalent — odCapturedTex is persistent and already holds the last frame.
        winrt::com_ptr<ID3D11Texture2D> heldWgcTex;

        // Present-cadence tap state (DXGI OD only): previous frame's LastPresentTime (QPC).
        uint64_t cfrLastPresentQpc = 0;

        // --- Phase-correct CFR pacing (DXGI-OD + Smooth mode only) ---
        // Ring of captured frames (negotiated capture format) keyed by their source present-QPC. Each CFR
        // slot then encodes the frame whose present time is nearest the slot's ideal
        // present time, instead of newest-at-tick. WGC capture and Newest mode keep
        // the single-texture (odCapturedTex / pendingWgcTex) path verbatim.
        struct CaptureRingEntry {
            winrt::com_ptr<ID3D11Texture2D> tex;
            uint64_t presentQpc = 0; // raw QPC of source present; 0 == empty / consumed slot
        };
        std::vector<CaptureRingEntry> captureRing;
        size_t ringHead = 0;                // next physical slot to overwrite (round-robin)
        uint64_t lastEmittedPresentQpc = 0; // Selection watermark, including a deferred composition.
        uint64_t lastCompositedPresentQpc = 0;
        bool selectedDesktopPending = false;
        bool phaseRingHasFrame = false; // true once any live entry exists since last reset
        // Reused scratch for linearising the round-robin ring into ascending present
        // order each tick — hoisted out of the hot loop so the two vectors are
        // allocated once (reserved to the ring size) and only cleared per tick.
        std::vector<uint64_t> presentQpcsAscending;
        std::vector<size_t> liveIndexToRingSlot;
        // odCapturedTex is null only if stop was requested before the first OD
        // frame arrived (lazy format negotiation) — no ring needed then.
        bool usePhaseCorrect =
            useOdCapture && odCapturedTex != nullptr && m_state.config.cfr_pacing_mode == FramePacingMode::Smooth;
        if (usePhaseCorrect) {
            const uint32_t outFps = (m_state.config.frame_rate_den > 0)
                                        ? (m_state.config.frame_rate_num / m_state.config.frame_rate_den)
                                        : 0u;
            // Use the actual refresh rate from the OD descriptor (available after odSrc.Open()).
            // Non-fatal: if 0, ComputePacingRingSize falls back to a safe ring of 8.
            const size_t ringN = ComputePacingRingSize(odSrc.RefreshRateHz(), outFps);
            D3D11_TEXTURE2D_DESC ringDesc{};
            odCapturedTex->GetDesc(&ringDesc); // mirror the OD capture texture exactly
            captureRing.resize(ringN);
            presentQpcsAscending.reserve(ringN);
            liveIndexToRingSlot.reserve(ringN);
            for (auto& entry : captureRing) {
                HRESULT ringHr = exosnap::engine::CreateTrackedTexture2D(
                    d3dDevice.get(), &ringDesc, nullptr, entry.tex.put(), exosnap::engine::GpuSurfaceOwner::PacingRing);
                if (FAILED(ringHr)) {
                    // Non-fatal: disable phase-correct for the session and fall back to
                    // the single-texture newest-at-tick path. Recording must never fail
                    // because the pacing ring could not be allocated.
                    captureRing.clear();
                    usePhaseCorrect = false;
                    break;
                }
            }
        }

        while (!m_state.stop_requested.load() && (!runtime || !runtime->stopping())) {
            if (!maintainVisualScene())
                goto end_encode_loop;
            if (runtime)
                native->Poll();
            const uint64_t workerWake100ns = Qpc100ns(qpcFreq);
            if (!useOdCapture) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            if (sourceLost) {
                {
                    std::lock_guard lk(m_state.stats_mutex);
                    m_state.stats.source_loss = true;
                }
                // Through the session's own stop, not a bare flag store: a clean
                // source loss ends the capture exactly like a user stop, and the
                // capture end instant it records is what the reported duration is
                // measured to. Storing the flag alone left that instant unset, so
                // the duration ran on to the end of finalize -- the very error the
                // instant exists to prevent.
                m_state.RequestCleanStop();
                break;
            }

            CheckHdrStateChanged();
            applyDisplayScalarChange();
            pumpFrameLuminance();
            if (m_state.stop_requested.load()) {
                break;
            }

            // OD recovery: while holding after a recoverable acquire loss, retry
            // Reopen() on a throttle rather than draining a dead/closed source. On
            // success the drain below resumes on the fresh duplication (same encode
            // session, same file); until then the loop still emits held frames.
            if (odHolding) {
                const auto reopen_now = std::chrono::steady_clock::now();
                if (reopen_now - odLastReopenAttempt >= kOdReopenPollDelay) {
                    odLastReopenAttempt = reopen_now;
                    std::string reopenErr;
                    if (odSrc.Reopen(d3dDevice.get(), reopenErr))
                        odHolding = false;
                }
            }

            const CaptureDrainStep drainStep = NextCaptureDrainStep(useOdCapture, odHolding);
            if (drainStep == CaptureDrainStep::DrainOd) {
                // DXGI OD: drain all available frames. Newest-at-tick copies into
                // odCapturedTex; phase-correct copies into the present-QPC ring.
                const auto acq_t0 = std::chrono::steady_clock::now();
                uint32_t odDrained = 0;
                while (true) {
                    // Between acquisitions, never inside one: nothing here can
                    // cancel a driver call that is already blocked in
                    // TryAcquireFrame. This bounds how many more the loop starts.
                    const DrainContinuation odCont =
                        NextDrainContinuation(m_state.stop_requested.load(), odDrained, drainBudget.frames,
                                              std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - acq_t0),
                                              drainBudget.time);
                    if (odCont != DrainContinuation::Continue) {
                        reportDrainBudget("dxgi_od", odCont, odDrained);
                        break;
                    }
                    ID3D11Texture2D* rawTex = nullptr;
                    DXGI_OUTDUPL_FRAME_INFO info{};
                    HRESULT odHr = S_OK;
                    if (!odSrc.TryAcquireFrame(0, &rawTex, &info, &odHr)) {
                        // Previously only DXGI_ERROR_ACCESS_LOST set sourceLost; every
                        // other HRESULT (notably DXGI_ERROR_DEVICE_REMOVED) fell through
                        // this bare break with no source-loss, so the worker looped
                        // through a dead source until the fixed join budget detached it.
                        HandleOdAcquireFailure(odHr);
                        break;
                    }
                    ++odDrained;
                    // Format guard: skip foreign-format frames; fatal on size
                    // change (explicit failure, not a silent CopyResource no-op).
                    {
                        const OdFrameCheck check = checkOdFrame(rawTex);
                        if (check != OdFrameCheck::Ok) {
                            rawTex->Release();
                            odSrc.ReleaseFrame();
                            if (check == OdFrameCheck::Fatal)
                                break; // RecordFailure has set stop_requested
                            continue;  // Skip: try the next frame
                        }
                    }
                    // Only count capture/coalesce while actively recording — frames the
                    // backend produces during pause are intentionally discarded, not drops.
                    const bool diag_recording = !m_state.pause_requested.load();
                    const OdAcquireKind acquireKind =
                        ClassifyOdAcquire(info.LastPresentTime.QuadPart != 0, info.LastMouseUpdateTime.QuadPart != 0,
                                          m_state.config.capture_cursor);
                    if (acquireKind == OdAcquireKind::Ignorable) {
                        rawTex->Release();
                        odSrc.ReleaseFrame();
                        if (diag_recording)
                            m_state.diagnostics.OnCursorOnlyCaptureEventIgnored();
                        continue;
                    }
                    if (acquireKind == OdAcquireKind::DesktopPresent) {
                        if (usePhaseCorrect) {
                            // Round-robin write into the ring keyed by source present-QPC.
                            CaptureRingEntry& entry = captureRing[ringHead];
                            // Evicting a fresh, never-emitted frame is a genuine drop: it
                            // is booked as one, not as the benign coalescing bucket every
                            // drop surface excludes.
                            if (entry.presentQpc != 0 && entry.presentQpc > lastEmittedPresentQpc) {
                                ++droppedFrames;
                                if (diag_recording)
                                    m_state.diagnostics.OnFrameDroppedRingEviction();
                            }
                            d3dContext->CopyResource(entry.tex.get(), rawTex);
                            entry.presentQpc = static_cast<uint64_t>(info.LastPresentTime.QuadPart);
                            ringHead = (ringHead + 1) % captureRing.size();
                            phaseRingHasFrame = true;
                        } else {
                            d3dContext->CopyResource(odCapturedTex.get(), rawTex);
                        }
                        ++visualGenerations.screen;
                        if (diag_recording)
                            m_state.diagnostics.OnScreenGenerationChanged();
                    } else {
                        // CursorOnly: no desktop texture copy, no ring entry — the held
                        // frame (screen unchanged) gets recomposited with the new cursor
                        // by ShouldRecompositeHeldScreen instead (Task 6).
                        if (diag_recording)
                            m_state.diagnostics.OnPhaseRingCursorOnlyEventIgnored();
                    }
                    if (runtime && info.LastPresentTime.QuadPart != 0)
                        native->TryExport(
                            *runtime, rawTex,
                            {QpcTicksTo100ns(static_cast<uint64_t>(info.LastPresentTime.QuadPart), qpcFreq)});
                    rawTex->Release();
                    if (info.PointerShapeBufferSize > 0 && m_state.config.capture_cursor) {
                        if (odSrc.GetFramePointerShape(&odCursorShapeInfo, odCursorBitmap)) {
                            odCursorShapeValid = true;
                            ++visualGenerations.cursor; // shape/bitmap changed
                        }
                    }
                    if (info.LastMouseUpdateTime.QuadPart != 0) {
                        odPointerReportedByDxgi = true;
                        const bool visibilityChanged = odCursorVisible != (info.PointerPosition.Visible != FALSE);
                        const bool positionChanged = odCursorPosX != info.PointerPosition.Position.x ||
                                                     odCursorPosY != info.PointerPosition.Position.y;
                        odCursorVisible = info.PointerPosition.Visible != FALSE;
                        odCursorPosX = info.PointerPosition.Position.x;
                        odCursorPosY = info.PointerPosition.Position.y;
                        if (visibilityChanged || positionChanged)
                            ++visualGenerations.cursor;
                    }
                    odSrc.ReleaseFrame();
                    if (diag_recording && acquireKind == OdAcquireKind::DesktopPresent)
                        m_state.diagnostics.OnFrameCaptured();
                    // Present-cadence tap (VRR/CFR judder correlation). DXGI OD exposes the
                    // source's last present timestamp (QPC) plus the coalesced-update count.
                    // O(1): derive the inter-present delta and hand raw numbers to the
                    // aggregator. Skip null/non-advancing presents — never fabricate a value.
                    if (diag_recording && info.LastPresentTime.QuadPart != 0 && qpcFreq != 0) {
                        const auto presentQpc = static_cast<uint64_t>(info.LastPresentTime.QuadPart);
                        if (cfrLastPresentQpc != 0 && presentQpc > cfrLastPresentQpc) {
                            const double intervalMs = static_cast<double>(presentQpc - cfrLastPresentQpc) * 1000.0 /
                                                      static_cast<double>(qpcFreq);
                            m_state.diagnostics.OnSourcePresentInterval(std::chrono::steady_clock::now(), intervalMs,
                                                                        info.AccumulatedFrames);
                        }
                        cfrLastPresentQpc = presentQpc;
                    }
                    if (!usePhaseCorrect && acquireKind == OdAcquireKind::DesktopPresent) {
                        if (odCapturedTexValid) {
                            ++droppedFrames;
                            if (diag_recording)
                                m_state.diagnostics.OnFrameDroppedCoalesced();
                        }
                        odCapturedTexValid = true;
                    }
                }
                if (!m_state.pause_requested.load()) {
                    const auto acq_t1 = std::chrono::steady_clock::now();
                    m_state.diagnostics.OnAcquireLatency(
                        acq_t1, std::chrono::duration<double, std::milli>(acq_t1 - acq_t0).count());
                }
            } else if (drainStep == CaptureDrainStep::DrainWgc) {
                // WGC: drain frame pool — keep latest (always drain, even when paused)
                const auto acq_t0 = std::chrono::steady_clock::now();
                try {
                    // TryGetNextFrame hands back the OLDEST queued frame, and
                    // only the newest is ever encoded. Walk to the newest first
                    // and copy that one — copying every queued frame would burn
                    // a full-surface GPU copy per coalesced frame (the preview
                    // producer drains the same way, WgcSourceProducer::PollFrame).
                    // Every frame walked past still counts as captured and, if
                    // it displaced an unencoded one, as a coalesce drop.
                    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
                    uint32_t wgcDrained = 0;
                    for (;;) {
                        // Same bound as the OD drain, for the same reason: a pool
                        // that is never empty would keep this walk going past the
                        // encode step, the pacing tick and the stop check.
                        const DrainContinuation wgcCont =
                            NextDrainContinuation(m_state.stop_requested.load(), wgcDrained, drainBudget.frames,
                                                  std::chrono::duration_cast<std::chrono::microseconds>(
                                                      std::chrono::steady_clock::now() - acq_t0),
                                                  drainBudget.time);
                        if (wgcCont != DrainContinuation::Continue) {
                            reportDrainBudget("wgc", wgcCont, wgcDrained);
                            break;
                        }
                        auto next = framePool.TryGetNextFrame();
                        if (next == nullptr)
                            break;
                        ++wgcDrained;
                        const bool diag_recording = !m_state.pause_requested.load();
                        if (diag_recording)
                            m_state.diagnostics.OnFrameCaptured();
                        if (frame != nullptr || pendingWgcTex != nullptr) {
                            ++droppedFrames;
                            if (diag_recording)
                                m_state.diagnostics.OnFrameDroppedCoalesced();
                        }
                        frame = next;
                    }
                    if (frame != nullptr) {
                        const WgcFrameGeometry geometry = classifyWgcFrame(frame);
                        if (geometry == WgcFrameGeometry::SourceResized) {
                            sourceLost = true;
                        } else if (geometry == WgcFrameGeometry::Encode) {
                            auto surface = frame.Surface();
                            auto access =
                                surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                            winrt::com_ptr<ID3D11Texture2D> tex;
                            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(tex.put())))) {
                                // Copy out of the pool while the frame object is
                                // still alive — the pool recycles this surface as
                                // soon as the frame is released (see wgcCapturedTex).
                                if (runtime)
                                    native->TryExport(*runtime, tex.get(),
                                                      {static_cast<uint64_t>(frame.SystemRelativeTime().count())});
                                ID3D11Texture2D* const copied = copyWgcFrame(tex.get(), heldWgcTex.get());
                                if (copied == nullptr) {
                                    // copyWgcFrame already recorded the failure.
                                    sourceLost = true;
                                } else {
                                    pendingWgcTex.copy_from(copied);
                                    // Every accepted screen sample advances the
                                    // generation, exactly as the OD path does. The
                                    // encoder-slot reuse test below compares frame
                                    // keys, so a generation that stands still lets
                                    // two different frames compare equal and an old
                                    // slot be re-submitted instead of overwritten.
                                    ++visualGenerations.screen;
                                    if (!m_state.pause_requested.load())
                                        m_state.diagnostics.OnScreenGenerationChanged();
                                }
                            }
                        }
                    }
                } catch (const winrt::hresult_error& e) {
                    HandleWgcAcquireException(m_state, e.code().value, "CFR drain", sourceLost);
                } catch (...) {
                    HandleWgcUnknownException(m_state, "CFR drain", sourceLost);
                }
                if (!m_state.pause_requested.load()) {
                    const auto acq_t1 = std::chrono::steady_clock::now();
                    m_state.diagnostics.OnAcquireLatency(
                        acq_t1, std::chrono::duration<double, std::milli>(acq_t1 - acq_t0).count());
                }
            }

            // Pause: discard frames and track paused duration for epoch adjustment on resume
            const bool cfr_paused = m_state.pause_requested.load();
            if (cfr_paused) {
                if (!cfr_was_paused) {
                    cfr_was_paused = true;
                    cfr_pause_start_100ns = Qpc100ns(qpcFreq);
                }
                pendingWgcTex = nullptr;
                odCapturedTexValid = false;
                if (usePhaseCorrect) {
                    // Discard frames captured during pause; the epoch shifts on resume.
                    for (auto& entry : captureRing)
                        entry.presentQpc = 0;
                    ringHead = 0;
                    phaseRingHasFrame = false;
                }
                if (lastRealFrameSlot >= 0)
                    performSnapshotIfRequested(nv12Textures[static_cast<size_t>(lastRealFrameSlot)].get());
                Sleep(1);
                continue;
            }
            if (cfr_was_paused) {
                m_state.diagnostics.OnPacingResumed();
                epochQpc100ns += Qpc100ns(qpcFreq) - cfr_pause_start_100ns;
                cfr_was_paused = false;
            }

            // Set epoch on first frame arrival (OD or WGC). In phase-correct
            // mode the first frame lives in odCapturedTex (seeded by the
            // wait-for-first-frame loop), NOT in the present-QPC ring — it must
            // still open the epoch, otherwise a monitor that stays static after
            // the first frame never encodes anything and the session dies
            // minutes later as an opaque "codec private data" mux error
            // (measured live on a 10 bpc SDR desktop, fix/od-10bit-desktop).
            const bool odHasFrame = usePhaseCorrect ? (phaseRingHasFrame || odCapturedTexValid) : odCapturedTexValid;
            const bool hasNewFrame = useOdCapture ? odHasFrame : (pendingWgcTex != nullptr);
            if (!videoEpochSet && hasNewFrame) {
                epochQpc100ns = Qpc100ns(qpcFreq);
                videoEpochSet = true;
                next_tick_100ns = 0; // first tick at t=0 relative to epoch
                m_state.video_epoch_qpc_100ns.store(epochQpc100ns);
                lastVideoPts = 0;
                const auto epochFields = VideoEpochLogFields(epochQpc100ns, qpcFreq, VideoEpochSource::CaptureObserved);
                logging::log(logging::LogLevel::Info, "video_thread", kVideoEpochLogMessage, epochFields);
            }

            if (!videoEpochSet) {
                Sleep(1);
                continue;
            }

            if (workerWake100ns >= epochQpc100ns + next_tick_100ns) {
                m_state.diagnostics.OnWorkerWake(
                    std::chrono::steady_clock::now(),
                    static_cast<double>(workerWake100ns - epochQpc100ns - next_tick_100ns) / 10000.0);
            }
            const uint64_t currentElapsed100ns = Qpc100ns(qpcFreq) - epochQpc100ns;
            bool anyWork = false;

            // Drain any async completions before this iteration's tick-emit
            // so freed slots are available to the catch-up loop below.
            if (!reapAndRoute(0))
                goto end_encode_loop;

            // Sustained-encoder-lag resync: keep the media clock honest against the
            // wall clock (see the state declaration above). The lag is how far media
            // time (next_tick) trails the wall clock right now.
            const uint64_t lag100ns =
                (currentElapsed100ns > next_tick_100ns) ? (currentElapsed100ns - next_tick_100ns) : 0;
            if (lag100ns > kMaxCatchUpFrames * frame_interval_100ns) {
                ++sustainedLagTicks;
            } else {
                sustainedLagTicks = 0;
            }
            if (sustainedLagTicks >= kSustainedLagResyncTicks) {
                const uint64_t skip = ComputeCatchUpSkip(lag100ns, frame_interval_100ns, kMaxCatchUpFrames);
                if (skip > 0) {
                    cfr_frame_idx += skip;
                    next_tick_100ns += skip * frame_interval_100ns;
                    droppedFrames += skip;
                    m_state.diagnostics.OnPacingSlotsSkipped(std::chrono::steady_clock::now(), skip);
                    for (uint64_t d = 0; d < skip; ++d)
                        m_state.diagnostics.OnFrameDroppedBackpressure();
                    logging::LogField fields[] = {{"skipped_frames", std::to_string(skip)},
                                                  {"lag_ms", std::to_string(lag100ns / 10000ULL)}};
                    logging::log(logging::LogLevel::Info, "video_thread",
                                 "sustained encoder lag: resynchronised the CFR timeline to the wall clock "
                                 "(skipped frames counted as drops)",
                                 std::span<const logging::LogField>(fields, std::size(fields)));
                }
                sustainedLagTicks = 0;
            }

            // Emit CFR frames while we're behind, capped at 1 second to avoid
            // burst workload after process suspension.
            uint64_t catchUpFrames = 0;
            while (currentElapsed100ns >= next_tick_100ns && catchUpFrames < kMaxCatchUpFrames) {
                if (!maintainVisualScene())
                    goto end_encode_loop;
                // Whole-tick frame-time bracket (composite + tonemap + VP-Blt +
                // encode + route). Emitted only on the emit path below, so dropped
                // ticks are not counted as frame-time samples.
                const auto tick_t0 = std::chrono::steady_clock::now();
                const uint64_t pts_ns = cfr_frame_idx * frame_interval_ns;

                auto acquired = encoder->AcquireInputSlot();
                if (acquired.status == EncoderInputSlotStatus::Busy) {
                    // No free input slot: give the async encoder a bounded chance to
                    // reap a completion and free one before counting a drop.
                    if (!reapAndRoute(kSlotWaitMs))
                        goto end_encode_loop;
                    acquired = encoder->AcquireInputSlot();
                }
                if (acquired.status == EncoderInputSlotStatus::Invalid) {
                    m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode,
                                          "Video encoder returned an invalid input slot");
                    goto end_encode_loop;
                }
                if (acquired.status == EncoderInputSlotStatus::Busy) {
                    ++slotStallCount;
                    m_state.diagnostics.OnSlotStall();
                    break; // retry this tick next outer iteration once a slot is free
                }
                const int32_t slot = acquired.index;

                bool frameWritten = false;
                uint64_t selectedPresentNs = 0;
                uint64_t idealSlotNs = 0;
                bool freshSelection = false;
                uint32_t ringOccupancy = 0;

                // Determine source texture for this tick
                ID3D11Texture2D* rawSourceTex = nullptr;
                if (usePhaseCorrect) {
                    // Linearise the round-robin ring to ascending (oldest -> newest)
                    // present order; ringHead points at the oldest physical slot.
                    // Reuses the hoisted scratch (allocated once, cleared per tick).
                    presentQpcsAscending.clear();
                    liveIndexToRingSlot.clear();
                    const size_t ringN = captureRing.size();
                    for (size_t i = 0; i < ringN; ++i) {
                        const size_t phys = (ringHead + i) % ringN;
                        if (captureRing[phys].presentQpc != 0) {
                            presentQpcsAscending.push_back(captureRing[phys].presentQpc);
                            liveIndexToRingSlot.push_back(phys);
                        }
                    }
                    // slotQpc: this tick's ideal present time in the raw-QPC present-time
                    // domain (same clock as info.LastPresentTime). The epoch is tracked
                    // in 100ns; convert epoch + relative offset back to QPC ticks.
                    const uint64_t slotRel100ns = cfr_frame_idx * frame_interval_100ns;
                    const uint64_t epochRawQpc =
                        (epochQpc100ns / 10000000ULL) * qpcFreq + (epochQpc100ns % 10000000ULL) * qpcFreq / 10000000ULL;
                    const uint64_t slotRelRawQpc =
                        (slotRel100ns / 10000000ULL) * qpcFreq + (slotRel100ns % 10000000ULL) * qpcFreq / 10000000ULL;
                    const uint64_t slotQpc = epochRawQpc + slotRelRawQpc;
                    idealSlotNs = (epochQpc100ns + slotRel100ns) * 100;
                    ringOccupancy = static_cast<uint32_t>(presentQpcsAscending.size());

                    const PacingDecision dec = SelectFrameForSlot(presentQpcsAscending, slotQpc, lastEmittedPresentQpc,
                                                                  FramePacingMode::Smooth);
                    // Unselected source updates are ordinary frame-rate coalescing.
                    droppedFrames += dec.newly_dropped;
                    for (uint32_t d = 0; d < dec.newly_dropped; ++d)
                        m_state.diagnostics.OnFrameDroppedCoalesced();
                    freshSelection = dec.emit;
                    if (dec.emit) {
                        if (selectedDesktopPending) {
                            ++droppedFrames;
                            m_state.diagnostics.OnFrameDroppedCoalesced();
                        }
                        selectedDesktopPending = true;
                        lastEmittedPresentQpc = presentQpcsAscending[dec.index];
                        // Consume the emitted entry and every skipped/older one so they
                        // are not re-selected or counted again as eviction drops.
                        for (auto& entry : captureRing) {
                            if (entry.presentQpc != 0 && entry.presentQpc <= lastEmittedPresentQpc)
                                entry.presentQpc = 0;
                        }
                        // odCapturedTex doubles as the held screen (see its declaration).
                        // The entry was consumed by the loop above, so rotating it in here
                        // hands the drain back a free slot of identical description.
                        AdoptEmittedAsHeldScreen(captureRing[liveIndexToRingSlot[dec.index]].tex, odCapturedTex);
                        rawSourceTex = odCapturedTex.get();
                    } else {
                        // No fresh frame near this slot -> existing duplicate / CFR-skip path.
                        rawSourceTex = nullptr;
                    }

                    // Seed: until a reference NV12 exists (session start) the
                    // ring may be empty while odCapturedTex already holds the
                    // first frame from the wait loop — use it so a static
                    // desktop encodes real content from t=0 instead of
                    // silently dropping every tick.
                    if (rawSourceTex == nullptr && !refNv12Valid && odCapturedTexValid) {
                        rawSourceTex = odCapturedTex.get();
                    }
                } else {
                    rawSourceTex =
                        useOdCapture ? (odCapturedTexValid ? odCapturedTex.get() : nullptr) : pendingWgcTex.get();
                }

                ID3D11Texture2D* const heldScreenTex = useOdCapture ? odCapturedTex.get() : heldWgcTex.get();
                sampleWgcCursor();
                VisualSceneConsumer::Frame visualFrame;
                if (!odHolding && (rawSourceTex != nullptr || heldScreenTex != nullptr))
                    visualFrame = sampleVisualScene(epochQpc100ns + cfr_frame_idx * frame_interval_100ns);
                const VisualFrameKey currentVisualKey = MakeVisualFrameKey(visualGenerations);
                const bool dynamicOverlayChanged =
                    !haveLastCompositedKey ||
                    currentVisualKey.cursor_generation != lastCompositedKey.cursor_generation ||
                    currentVisualKey.overlay_generation != lastCompositedKey.overlay_generation;
                const bool visualDeferred = visualFrame.Deferred();
                if (visualDeferred) {
                    visualFrame = {};
                    rawSourceTex = nullptr;
                    freshSelection = false;
                    selectedPresentNs = 0;
                    if (useOdCapture)
                        odCapturedTexValid = true;
                }
                if (!visualDeferred &&
                    ShouldRecompositeHeldScreen(rawSourceTex != nullptr, odHolding, dynamicOverlayChanged,
                                                heldScreenTex != nullptr, selectedDesktopPending)) {
                    if (dynamicOverlayChanged)
                        ++wgcCursorTrace.recomposited_for_overlay;
                    if (visualFrame.Changed())
                        ++visualTrace.held_recompositions;
                    rawSourceTex = heldScreenTex;
                    freshSelection = usePhaseCorrect && selectedDesktopPending;
                }
                if (rawSourceTex != nullptr && hdrNativeActive) {
                    // Native HDR10: composite webcam/cursor in linear scRGB FP16,
                    // then convert straight into the P010 slot (colour + geometry).
                    const auto comp_t0 = std::chrono::steady_clock::now();
                    ID3D11Texture2D* nativeSrc = compositeFrameGpu(rawSourceTex, visualFrame);
                    visualFrame = {};
                    const auto comp_t1 = std::chrono::steady_clock::now();
                    m_state.diagnostics.OnCompositorSubmit(
                        comp_t1, std::chrono::duration<double, std::milli>(comp_t1 - comp_t0).count(),
                        needsGpuCompositor || hdrPqInputIsPq);
                    if (nativeSrc == nullptr) {
                        encoder->ReleaseSlot(slot);
                        goto end_encode_loop;
                    }
                    if (useOdCapture) {
                        odCapturedTexValid = false;
                    } else if (pendingWgcTex != nullptr) {
                        // Only when there IS a fresh frame to rotate in. This tick
                        // may have recomposited the HELD frame instead (no fresh
                        // source), and rotating a null pending over it would throw
                        // the held frame away -- leaving the next tick with nothing
                        // to recomposite, so a still source freezes the cursor and
                        // the webcam overlay until it next repaints.
                        heldWgcTex = std::move(pendingWgcTex);
                        // Consumed. The next iteration tests pendingWgcTex against
                        // nullptr to detect a fresh frame, so clear it explicitly
                        // instead of relying on the moved-from state.
                        pendingWgcTex = nullptr;
                    }

                    // Live WYSIWYG preview tap: share the composited (or raw) FP16
                    // scRGB frame; the preview tone-maps it for display. Throttled and
                    // non-blocking; never stalls the encode below.
                    tapPreviewSource(nativeSrc, pts_ns);

                    const auto conv_t0 = std::chrono::steady_clock::now();
                    if (!encodeNativeHdrSlot(nativeSrc, slot)) {
                        encoder->ReleaseSlot(slot);
                        goto end_encode_loop;
                    }
                    const auto conv_t1 = std::chrono::steady_clock::now();
                    m_state.diagnostics.OnVpbltSubmit(
                        conv_t1, std::chrono::duration<double, std::milli>(conv_t1 - conv_t0).count());
                    if (refNv12 != nullptr) {
                        d3dContext->CopyResource(refNv12.get(), nv12Textures[slot].get());
                        refNv12Valid = true;
                        refNv12Key = currentVisualKey; // from Task 6, computed earlier this tick
                    }
                    if (slot >= 0 && static_cast<size_t>(slot) < slotContainedKey.size()) {
                        slotContainedKey[slot] = currentVisualKey;
                        slotContainedValid[slot] = true;
                    }
                    lastRealFrameSlot = slot;
                    performSnapshotIfRequested(nv12Textures[static_cast<size_t>(slot)].get());
                    frameWritten = true;
                    lastCompositedKey = currentVisualKey;
                    haveLastCompositedKey = true;
                    m_state.diagnostics.OnFullComposition();
                } else if (rawSourceTex != nullptr) {
                    const auto comp_t0 = std::chrono::steady_clock::now();
                    ID3D11Texture2D* sdrSourceTex = toneMapIfHdr(rawSourceTex);
                    if (sdrSourceTex == nullptr) {
                        encoder->ReleaseSlot(slot);
                        goto end_encode_loop;
                    }
                    ID3D11Texture2D* vpInput = compositeFrameGpu(sdrSourceTex, visualFrame);
                    visualFrame = {};
                    const auto comp_t1 = std::chrono::steady_clock::now();
                    m_state.diagnostics.OnCompositorSubmit(
                        comp_t1, std::chrono::duration<double, std::milli>(comp_t1 - comp_t0).count(),
                        needsGpuCompositor);
                    if (vpInput == nullptr) {
                        encoder->ReleaseSlot(slot);
                        goto end_encode_loop;
                    }
                    if (useOdCapture) {
                        odCapturedTexValid = false;
                    } else if (pendingWgcTex != nullptr) {
                        // Only when there IS a fresh frame to rotate in. This tick
                        // may have recomposited the HELD frame instead (no fresh
                        // source), and rotating a null pending over it would throw
                        // the held frame away -- leaving the next tick with nothing
                        // to recomposite, so a still source freezes the cursor and
                        // the webcam overlay until it next repaints.
                        heldWgcTex = std::move(pendingWgcTex);
                        // Consumed. The next iteration tests pendingWgcTex against
                        // nullptr to detect a fresh frame, so clear it explicitly
                        // instead of relying on the moved-from state.
                        pendingWgcTex = nullptr;
                    }

                    // Live WYSIWYG preview tap: share the composited pre-encode frame.
                    // Works for 4:2:0/4:2:2 AND 4:4:4 (tapped before RGB->AYUV). Throttled
                    // and non-blocking; never stalls the encode below.
                    tapPreviewSource(vpInput, pts_ns);

                    // Convert RGB frame to NV12/P010 via VideoProcessorBlt using the
                    // per-tick-cached input view (recreated only when vpInput changes).
                    ID3D11VideoProcessorInputView* inputView = acquireInputView(vpInput);

                    if (inputView != nullptr) {
                        D3D11_VIDEO_PROCESSOR_STREAM stream{};
                        stream.Enable = TRUE;
                        stream.pInputSurface = inputView;

                        const auto vp_t0 = std::chrono::steady_clock::now();
                        vpbltGpuTimer.Begin(d3dContext.get());
                        hr = videoContext->VideoProcessorBlt(videoProcessor.get(), videoOutputViews[slot].get(), 0, 1,
                                                             &stream);
                        vpbltGpuTimer.End(d3dContext.get());
                        const auto vp_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnVpbltSubmit(
                            vp_t1, std::chrono::duration<double, std::milli>(vp_t1 - vp_t0).count());
                        if (const auto vp_gpu_ms = vpbltGpuTimer.Poll(d3dContext.get())) {
                            m_state.diagnostics.OnRgbToYuvGpuTime(vp_t1, *vp_gpu_ms);
                        }

                        std::string ayuvErr;
                        if (SUCCEEDED(hr) && !finalizeEncodeSurface(slot, ayuvErr)) {
                            m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode, "RGB->AYUV convert: " + ayuvErr);
                            encoder->ReleaseSlot(slot);
                            goto end_encode_loop;
                        }
                        if (SUCCEEDED(hr)) {
                            // Save the encode surface as reference for future duplicate frames
                            if (refNv12 != nullptr) {
                                d3dContext->CopyResource(refNv12.get(), nv12Textures[slot].get());
                                refNv12Valid = true;
                                refNv12Key = currentVisualKey; // from Task 6, computed earlier this tick
                            }
                            if (slot >= 0 && static_cast<size_t>(slot) < slotContainedKey.size()) {
                                slotContainedKey[slot] = currentVisualKey;
                                slotContainedValid[slot] = true;
                            }
                            // Capture frame snapshot on real (non-duplicate) frames.
                            lastRealFrameSlot = slot;
                            performSnapshotIfRequested(nv12Textures[static_cast<size_t>(slot)].get());
                            frameWritten = true;
                            lastCompositedKey = currentVisualKey;
                            haveLastCompositedKey = true;
                            m_state.diagnostics.OnFullComposition();
                        }
                    }
                } else if (refNv12Valid) {
                    // Duplicate: the slot may already hold exactly what refNv12
                    // holds (from a previous real composite or a previous
                    // duplicate copy) — if so, skip the redundant GPU copy and
                    // just re-submit the slot's existing content.
                    const bool slotAlreadyCurrent = slot >= 0 && static_cast<size_t>(slot) < slotContainedKey.size() &&
                                                    slotContainedValid[static_cast<size_t>(slot)] &&
                                                    slotContainedKey[static_cast<size_t>(slot)] == refNv12Key;
                    if (!slotAlreadyCurrent) {
                        d3dContext->CopyResource(nv12Textures[slot].get(), refNv12.get());
                        if (slot >= 0 && static_cast<size_t>(slot) < slotContainedKey.size()) {
                            slotContainedKey[static_cast<size_t>(slot)] = refNv12Key;
                            slotContainedValid[static_cast<size_t>(slot)] = true;
                        }
                        m_state.diagnostics.OnYuvSlotCopy();
                    } else {
                        m_state.diagnostics.OnYuvSlotCopySkipped();
                    }
                    frameWritten = true;
                    ++duplicatedFrames;
                    m_state.diagnostics.OnFrameDuplicated();
                    m_state.diagnostics.OnReusedYuvFrame();
                }

                visualFrame = {};
                if (usePhaseCorrect) {
                    if (frameWritten && rawSourceTex != nullptr) {
                        lastCompositedPresentQpc = lastEmittedPresentQpc;
                        selectedDesktopPending = false;
                    }
                    if (lastCompositedPresentQpc != 0) {
                        selectedPresentNs = (lastCompositedPresentQpc / qpcFreq) * 1000000000ULL +
                                            (lastCompositedPresentQpc % qpcFreq) * 1000000000ULL / qpcFreq;
                    }
                }
                if (!frameWritten) {
                    // Release the slot and skip the tick. Two very different causes end
                    // up here and must not share a counter: a source frame was available
                    // and its conversion (input view / VideoProcessorBlt) failed, which
                    // costs real picture, versus nothing to encode yet at session start,
                    // which is benign pacing. See ClassifyCfrTickDrop.
                    encoder->ReleaseSlot(slot);
                    ++droppedFrames;
                    if (ClassifyCfrTickDrop(rawSourceTex != nullptr, refNv12 != nullptr) ==
                        CfrTickDropCause::ProcessingFailure) {
                        m_state.diagnostics.OnFrameDroppedProcessingFailure();
                    } else {
                        m_state.diagnostics.OnFrameDroppedCfr();
                    }
                    cfr_frame_idx++;
                    next_tick_100ns += frame_interval_100ns;
                    anyWork = true;
                    continue;
                }

                // Arm a split boundary (manual or automatic) for this submission
                // so its forced IDR opens the next segment. Done before encode.
                maybeArmSplit(pts_ns);

                std::vector<EncodedVideoPacket> pkts;
                std::string encErr;
                m_state.diagnostics.OnEncodeSubmitted();
                const auto enc_t0 = std::chrono::steady_clock::now();
                bool encOk = encoder->EncodeFrame(slot, pts_ns, encodeWidth, encodeHeight, pkts, encErr);
                const auto enc_t1 = std::chrono::steady_clock::now();
                // Call-site CPU cost of the submit; the true submit->ready latency
                // (P5-P7-correct) travels on each packet and is reported only when set.
                m_state.diagnostics.OnEncodeSubmitCost(
                    enc_t1, std::chrono::duration<double, std::milli>(enc_t1 - enc_t0).count());
                for (const EncodedVideoPacket& pkt : pkts)
                    reportPacketDiagnostics(pkt, enc_t1);

                if (encOk) {
                    m_state.diagnostics.OnCfrOutput(enc_t1, idealSlotNs, selectedPresentNs,
                                                    usePhaseCorrect ? freshSelection : frameWritten, ringOccupancy,
                                                    frame_interval_ns, Qpc100ns(qpcFreq) * 100);
                    ++videoFramesCaptured;
                    lastVideoPts = pts_ns;
                }

                if (!routeEncoderPackets(encOk, pkts, encErr, "Video encoder encode (CFR): "))
                    goto end_encode_loop;

                const auto tick_t1 = std::chrono::steady_clock::now();
                m_state.diagnostics.OnVideoTickTime(
                    tick_t1, std::chrono::duration<double, std::milli>(tick_t1 - tick_t0).count());

                cfr_frame_idx++;
                next_tick_100ns += frame_interval_100ns;
                anyWork = true;
                ++catchUpFrames;
            }

            if (!anyWork)
                Sleep(1);
        }
    } else {
        // ====================================================================
        // VFR path: WGC timestamps passed directly as PTS (explicit passthrough)
        // ====================================================================

        bool videoEpochSet = false;
        int64_t videoEpochTicks100ns = 0;
        // Floor for the not-yet-established epoch: the session start, advanced
        // by any pause that happens BEFORE the first frame arrives. Without the
        // advance, an early pause would sit before the clamped epoch and be
        // burned into the file as a lead-in.
        uint64_t vfrEpochFloor100ns = m_state.session_start_qpc_100ns;

        bool vfr_was_paused = false;
        uint64_t vfr_pause_start_100ns = 0;

        // Present-cadence tap state (DXGI OD only): previous frame's LastPresentTime (QPC).
        uint64_t vfrLastPresentQpc = 0;
        uint64_t vfrLastSubmissionNs = 0;
        uint64_t vfrMuxProgressFloorNs = 0;
        winrt::com_ptr<ID3D11Texture2D> vfrCachedPicture;
        bool vfrCachedPictureValid = false;
        winrt::com_ptr<ID3D11Texture2D> vfrHeldDesktop;
        int64_t vfrHeldDesktopTicks100ns = 0;
        uint64_t vfrHeldDesktopGeneration = 0;
        bool vfrDesktopPending = false;
        uint64_t vfrNextVisualSample100ns = 0;
        {
            D3D11_TEXTURE2D_DESC cacheDesc{};
            nv12Textures.front()->GetDesc(&cacheDesc);
            cacheDesc.BindFlags = 0;
            const HRESULT cacheHr = CreateTrackedTexture2D(d3dDevice.get(), &cacheDesc, nullptr, vfrCachedPicture.put(),
                                                           GpuSurfaceOwner::EncoderInputs);
            if (FAILED(cacheHr)) {
                m_state.RecordFailure(cacheHr, ErrorPhase::Prepare, "VFR encoder heartbeat picture allocation failed");
                goto end_encode_loop;
            }
        }

        while (!m_state.stop_requested.load() && (!runtime || !runtime->stopping())) {
            if (!maintainVisualScene())
                goto end_encode_loop;
            if (runtime)
                native->Poll();
            if (!useOdCapture) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            if (sourceLost) {
                {
                    std::lock_guard lk(m_state.stats_mutex);
                    m_state.stats.source_loss = true;
                }
                // Through the session's own stop, not a bare flag store: a clean
                // source loss ends the capture exactly like a user stop, and the
                // capture end instant it records is what the reported duration is
                // measured to. Storing the flag alone left that instant unset, so
                // the duration ran on to the end of finalize -- the very error the
                // instant exists to prevent.
                m_state.RequestCleanStop();
                break;
            }

            CheckHdrStateChanged();
            applyDisplayScalarChange();
            pumpFrameLuminance();
            if (m_state.stop_requested.load()) {
                break;
            }

            // OD recovery: throttled Reopen() while holding (see the CFR loop above).
            if (odHolding) {
                const auto reopen_now = std::chrono::steady_clock::now();
                if (reopen_now - odLastReopenAttempt >= kOdReopenPollDelay) {
                    odLastReopenAttempt = reopen_now;
                    std::string reopenErr;
                    if (odSrc.Reopen(d3dDevice.get(), reopenErr))
                        odHolding = false;
                }
            }

            bool anyWork = false;

            // Drain any async completions before this iteration's tick-emit
            // so freed slots are available to the encode branches below.
            if (!reapAndRoute(0))
                goto end_encode_loop;

            winrt::com_ptr<ID3D11Texture2D> latestTex;
            int64_t latestFrameTicks100ns = 0;
            // Last WGC frame time, for the source-cadence tap (WGC has no present
            // timestamp; the frame's own SystemRelativeTime is the delivery time).
            int64_t wgcLastFrameTicks100ns = 0;

            const CaptureDrainStep drainStep = NextCaptureDrainStep(useOdCapture, odHolding);
            if (drainStep == CaptureDrainStep::DrainOd) {
                // DXGI OD: drain available frames, copy to odCapturedTex, keep newest
                const auto acq_t0 = std::chrono::steady_clock::now();
                uint32_t odDrained = 0;
                while (true) {
                    // Between acquisitions, never inside one: nothing here can
                    // cancel a driver call that is already blocked in
                    // TryAcquireFrame. This bounds how many more the loop starts.
                    const DrainContinuation odCont =
                        NextDrainContinuation(m_state.stop_requested.load(), odDrained, drainBudget.frames,
                                              std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - acq_t0),
                                              drainBudget.time);
                    if (odCont != DrainContinuation::Continue) {
                        reportDrainBudget("dxgi_od", odCont, odDrained);
                        break;
                    }
                    ID3D11Texture2D* rawTex = nullptr;
                    DXGI_OUTDUPL_FRAME_INFO info{};
                    HRESULT odHr = S_OK;
                    if (!odSrc.TryAcquireFrame(0, &rawTex, &info, &odHr)) {
                        // See the phase-correct drain above: DEVICE_REMOVED (and any
                        // unexpected HRESULT) ends the recording with the HRESULT recorded
                        // instead of looping through a dead source.
                        HandleOdAcquireFailure(odHr);
                        break;
                    }
                    ++odDrained;
                    // Format guard: skip foreign-format frames; fatal on size
                    // change (explicit failure, not a silent CopyResource no-op).
                    {
                        const OdFrameCheck check = checkOdFrame(rawTex);
                        if (check != OdFrameCheck::Ok) {
                            rawTex->Release();
                            odSrc.ReleaseFrame();
                            if (check == OdFrameCheck::Fatal)
                                break; // RecordFailure has set stop_requested
                            continue;  // Skip: try the next frame
                        }
                    }
                    const bool diag_recording = !m_state.pause_requested.load();
                    const OdAcquireKind acquireKind =
                        ClassifyOdAcquire(info.LastPresentTime.QuadPart != 0, info.LastMouseUpdateTime.QuadPart != 0,
                                          m_state.config.capture_cursor);
                    if (acquireKind == OdAcquireKind::Ignorable) {
                        rawTex->Release();
                        odSrc.ReleaseFrame();
                        if (diag_recording)
                            m_state.diagnostics.OnCursorOnlyCaptureEventIgnored();
                        continue;
                    }
                    if (acquireKind == OdAcquireKind::DesktopPresent) {
                        d3dContext->CopyResource(odCapturedTex.get(), rawTex);
                        ++visualGenerations.screen;
                        if (diag_recording)
                            m_state.diagnostics.OnScreenGenerationChanged();
                    }
                    if (runtime && info.LastPresentTime.QuadPart != 0)
                        native->TryExport(
                            *runtime, rawTex,
                            {QpcTicksTo100ns(static_cast<uint64_t>(info.LastPresentTime.QuadPart), qpcFreq)});
                    rawTex->Release();
                    if (info.PointerShapeBufferSize > 0 && m_state.config.capture_cursor) {
                        if (odSrc.GetFramePointerShape(&odCursorShapeInfo, odCursorBitmap)) {
                            odCursorShapeValid = true;
                            ++visualGenerations.cursor;
                        }
                    }
                    if (info.LastMouseUpdateTime.QuadPart != 0) {
                        odPointerReportedByDxgi = true;
                        const bool visibilityChanged = odCursorVisible != (info.PointerPosition.Visible != FALSE);
                        const bool positionChanged = odCursorPosX != info.PointerPosition.Position.x ||
                                                     odCursorPosY != info.PointerPosition.Position.y;
                        odCursorVisible = info.PointerPosition.Visible != FALSE;
                        odCursorPosX = info.PointerPosition.Position.x;
                        odCursorPosY = info.PointerPosition.Position.y;
                        if (visibilityChanged || positionChanged)
                            ++visualGenerations.cursor;
                    }
                    // Convert DXGI LastPresentTime (QPC ticks) to 100ns units — only
                    // meaningful for a real desktop present.
                    if (acquireKind == OdAcquireKind::DesktopPresent) {
                        const auto lpt = static_cast<uint64_t>(info.LastPresentTime.QuadPart);
                        latestFrameTicks100ns = static_cast<int64_t>(QpcTicksTo100ns(lpt, qpcFreq));
                        odCapturedFrameTicks100ns = latestFrameTicks100ns;
                    }
                    odSrc.ReleaseFrame();
                    if (diag_recording && acquireKind == OdAcquireKind::DesktopPresent)
                        m_state.diagnostics.OnFrameCaptured();
                    // Present-cadence tap (VRR/CFR judder correlation), mirroring the CFR path.
                    if (diag_recording && info.LastPresentTime.QuadPart != 0 && qpcFreq != 0) {
                        const auto presentQpc = static_cast<uint64_t>(info.LastPresentTime.QuadPart);
                        if (vfrLastPresentQpc != 0 && presentQpc > vfrLastPresentQpc) {
                            const double intervalMs = static_cast<double>(presentQpc - vfrLastPresentQpc) * 1000.0 /
                                                      static_cast<double>(qpcFreq);
                            m_state.diagnostics.OnSourcePresentInterval(std::chrono::steady_clock::now(), intervalMs,
                                                                        info.AccumulatedFrames);
                        }
                        vfrLastPresentQpc = presentQpc;
                    }
                    if (acquireKind == OdAcquireKind::DesktopPresent) {
                        if (odCapturedTexValid) {
                            ++droppedFrames;
                            if (diag_recording)
                                m_state.diagnostics.OnFrameDroppedCoalesced();
                        }
                        odCapturedTexValid = true;
                    }
                }
                if (odCapturedTexValid) {
                    latestTex = odCapturedTex; // Retained engine-owned capture.
                    latestFrameTicks100ns = odCapturedFrameTicks100ns;
                }
            } else if (drainStep == CaptureDrainStep::DrainWgc) {
                // WGC: drain frame pool — keep latest (always drain, even when paused)
                const auto acq_t0 = std::chrono::steady_clock::now();
                try {
                    // Drain to the newest queued frame before copying — see the
                    // CFR drain above (and WgcSourceProducer::PollFrame): only
                    // the newest is encoded, so only the newest is worth a
                    // full-surface GPU copy.
                    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
                    uint32_t wgcDrained = 0;
                    for (;;) {
                        // Same bound as the OD drain, for the same reason: a pool
                        // that is never empty would keep this walk going past the
                        // encode step, the pacing tick and the stop check.
                        const DrainContinuation wgcCont =
                            NextDrainContinuation(m_state.stop_requested.load(), wgcDrained, drainBudget.frames,
                                                  std::chrono::duration_cast<std::chrono::microseconds>(
                                                      std::chrono::steady_clock::now() - acq_t0),
                                                  drainBudget.time);
                        if (wgcCont != DrainContinuation::Continue) {
                            reportDrainBudget("wgc", wgcCont, wgcDrained);
                            break;
                        }
                        auto next = framePool.TryGetNextFrame();
                        if (next == nullptr)
                            break;
                        ++wgcDrained;
                        const bool diag_recording = !m_state.pause_requested.load();
                        if (diag_recording)
                            m_state.diagnostics.OnFrameCaptured();
                        if (frame != nullptr || latestTex != nullptr) {
                            ++droppedFrames;
                            if (diag_recording)
                                m_state.diagnostics.OnFrameDroppedCoalesced();
                        }
                        frame = next;
                    }
                    if (frame != nullptr) {
                        // The surface is recycled by the pool, so the kept frame
                        // must be a copy (see wgcCapturedTex).
                        const WgcFrameGeometry geometry = classifyWgcFrame(frame);
                        if (geometry == WgcFrameGeometry::SourceResized) {
                            sourceLost = true;
                        } else if (geometry == WgcFrameGeometry::Encode) {
                            auto surface = frame.Surface();
                            auto access =
                                surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                            winrt::com_ptr<ID3D11Texture2D> tex;
                            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(tex.put())))) {
                                if (runtime)
                                    native->TryExport(*runtime, tex.get(),
                                                      {static_cast<uint64_t>(frame.SystemRelativeTime().count())});
                                ID3D11Texture2D* const copied = copyWgcFrame(tex.get(), nullptr);
                                if (copied == nullptr) {
                                    // copyWgcFrame already recorded the failure.
                                    sourceLost = true;
                                } else {
                                    latestTex.copy_from(copied);
                                    ++visualGenerations.screen;
                                    if (!m_state.pause_requested.load())
                                        m_state.diagnostics.OnScreenGenerationChanged();
                                    latestFrameTicks100ns = frame.SystemRelativeTime().count();
                                    if (!m_state.pause_requested.load() && wgcLastFrameTicks100ns != 0 &&
                                        latestFrameTicks100ns > wgcLastFrameTicks100ns) {
                                        m_state.diagnostics.OnSourcePresentInterval(
                                            std::chrono::steady_clock::now(),
                                            static_cast<double>(latestFrameTicks100ns - wgcLastFrameTicks100ns) /
                                                10000.0,
                                            1);
                                    }
                                    wgcLastFrameTicks100ns = latestFrameTicks100ns;
                                }
                            }
                        }
                    }
                } catch (const winrt::hresult_error& e) {
                    HandleWgcAcquireException(m_state, e.code().value, "VFR drain", sourceLost);
                } catch (...) {
                    HandleWgcUnknownException(m_state, "VFR drain", sourceLost);
                }
                // Seed the first WGC frame from the wait loop so a static
                // source still encodes at least one real frame (WGC only
                // delivers frames on repaint).
                if (latestTex == nullptr && seedWgcTex != nullptr) {
                    latestTex = std::move(seedWgcTex);
                    // The seed is a one-shot. This drain runs once per iteration
                    // and the guard above is what stops it from firing again, so
                    // clear the handle explicitly rather than relying on the
                    // moved-from state to keep the guard false.
                    seedWgcTex = nullptr;
                    latestFrameTicks100ns = static_cast<int64_t>(Qpc100ns(qpcFreq));
                }
            }

            // Pause: discard frames and track paused duration for epoch adjustment on resume
            const bool vfr_paused = m_state.pause_requested.load();
            if (vfr_paused) {
                if (!vfr_was_paused) {
                    vfr_was_paused = true;
                    vfr_pause_start_100ns = Qpc100ns(qpcFreq);
                }
                odCapturedTexValid = false;
                if (lastRealFrameSlot >= 0)
                    performSnapshotIfRequested(nv12Textures[static_cast<size_t>(lastRealFrameSlot)].get());
                Sleep(1);
                continue;
            }
            if (vfr_was_paused) {
                const uint64_t paused100ns = Qpc100ns(qpcFreq) - vfr_pause_start_100ns;
                if (videoEpochSet) {
                    videoEpochTicks100ns += static_cast<int64_t>(paused100ns);
                } else {
                    vfrEpochFloor100ns += paused100ns;
                }
                vfr_was_paused = false;
            }

            const bool desktopArrived = latestTex != nullptr && (vfrHeldDesktop == nullptr ||
                                                                 visualGenerations.screen != vfrHeldDesktopGeneration);
            if (desktopArrived) {
                vfrHeldDesktop = latestTex;
                vfrHeldDesktopTicks100ns = latestFrameTicks100ns;
                vfrHeldDesktopGeneration = visualGenerations.screen;
                vfrDesktopPending = true;
            }
            const uint64_t visualNow100ns = Qpc100ns(qpcFreq);
            if (vfrHeldDesktop != nullptr && !odHolding &&
                (desktopArrived || visualNow100ns >= vfrNextVisualSample100ns)) {
                vfrNextVisualSample100ns = visualNow100ns + frame_interval_100ns;
                auto acquired = encoder->AcquireInputSlot();
                if (acquired.status == EncoderInputSlotStatus::Busy && vfrDesktopPending) {
                    if (!reapAndRoute(kSlotWaitMs))
                        goto end_encode_loop;
                    acquired = encoder->AcquireInputSlot();
                }
                if (acquired.status == EncoderInputSlotStatus::Invalid) {
                    m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode,
                                          "Video encoder returned an invalid input slot");
                    goto end_encode_loop;
                }
                if (acquired.status == EncoderInputSlotStatus::Busy) {
                    if (vfrDesktopPending) {
                        ++slotStallCount;
                        m_state.diagnostics.OnSlotStall();
                        m_state.diagnostics.OnFrameDroppedBackpressure();
                        vfrDesktopPending = false;
                        odCapturedTexValid = false;
                    }
                    Sleep(1);
                    continue;
                }
                const int32_t slot = acquired.index;
                sampleWgcCursor();
                latestFrameTicks100ns =
                    vfrDesktopPending ? vfrHeldDesktopTicks100ns : static_cast<int64_t>(visualNow100ns);
                auto visualFrame = sampleVisualScene(static_cast<uint64_t>(latestFrameTicks100ns));
                const auto currentVisualKey = MakeVisualFrameKey(visualGenerations);
                const bool overlayChanged = !haveLastCompositedKey ||
                                            currentVisualKey.cursor_generation != lastCompositedKey.cursor_generation ||
                                            currentVisualKey.overlay_generation != lastCompositedKey.overlay_generation;
                if (visualFrame.Deferred() || (!vfrDesktopPending && !overlayChanged)) {
                    visualFrame = {};
                    encoder->ReleaseSlot(slot);
                } else {
                    if (!vfrDesktopPending)
                        ++visualTrace.held_recompositions;
                    latestTex = vfrHeldDesktop;
                    // A static desktop may report a present time before recording began.
                    // Packet timestamps and A/V alignment must use the same clamped epoch.
                    if (!videoEpochSet) {
                        videoEpochTicks100ns =
                            ClampedVfrVideoEpochTicks100ns(latestFrameTicks100ns, vfrEpochFloor100ns);
                        videoEpochSet = true;
                        // Publish the epoch the PTS timeline is actually built on,
                        // not the moment this frame happened to be processed. VFR
                        // PTS is `frame timestamp - videoEpochTicks100ns`, and both
                        // WGC SystemRelativeTime and DXGI LastPresentTime are QPC
                        // readings in 100 ns units — the same axis as
                        // session_start_qpc_100ns — so publishing "now" instead put
                        // the A/V alignment out by the capture-to-process latency.
                        // (The CFR path has no such split: it derives PTS from the
                        // same epoch value it publishes.)
                        m_state.video_epoch_qpc_100ns.store(static_cast<uint64_t>(videoEpochTicks100ns));
                        // Which of the two the clamp produced decides what the epoch is
                        // worth to a measurement: the frame's own timestamp is an
                        // instant on the QPC axis, the floor is only a bound below it.
                        const auto epochFields =
                            VideoEpochLogFields(static_cast<uint64_t>(videoEpochTicks100ns), qpcFreq,
                                                VfrVideoEpochSource(videoEpochTicks100ns, latestFrameTicks100ns));
                        logging::log(logging::LogLevel::Info, "video_thread", kVideoEpochLogMessage, epochFields);
                    }

                    int64_t deltaTicks = latestFrameTicks100ns - videoEpochTicks100ns;
                    if (deltaTicks < 0)
                        deltaTicks = 0;
                    uint64_t framePts_ns = static_cast<uint64_t>(deltaTicks) * 100ULL;
                    if (videoFramesCaptured > 0)
                        framePts_ns = VfrPicturePts(framePts_ns, lastVideoPts, vfrMuxProgressFloorNs);
                    lastVideoPts = framePts_ns;

                    // Whole-tick frame-time bracket (VFR): from slot acquire to after
                    // the packet is routed. Emitted only on the emit paths below.
                    const auto tick_t0 = std::chrono::steady_clock::now();

                    if (slot >= 0 && hdrNativeActive) {
                        // Native HDR10 (VFR): composite webcam/cursor in linear scRGB
                        // FP16, then convert straight into the P010 slot.
                        const auto comp_t0 = std::chrono::steady_clock::now();
                        ID3D11Texture2D* nativeSrc = compositeFrameGpu(latestTex.get(), visualFrame);
                        visualFrame = {};
                        const auto comp_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnCompositorSubmit(
                            comp_t1, std::chrono::duration<double, std::milli>(comp_t1 - comp_t0).count(),
                            needsGpuCompositor || hdrPqInputIsPq);
                        if (nativeSrc == nullptr) {
                            encoder->ReleaseSlot(slot);
                            goto end_encode_loop;
                        }
                        if (useOdCapture) {
                            odCapturedTexValid = false;
                        }

                        // Live WYSIWYG preview tap: share the composited (or raw) FP16
                        // scRGB frame; the preview tone-maps it for display (see CFR path).
                        tapPreviewSource(nativeSrc, framePts_ns);

                        const auto conv_t0 = std::chrono::steady_clock::now();
                        if (!encodeNativeHdrSlot(nativeSrc, slot)) {
                            encoder->ReleaseSlot(slot);
                            goto end_encode_loop;
                        }
                        const auto conv_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnVpbltSubmit(
                            conv_t1, std::chrono::duration<double, std::milli>(conv_t1 - conv_t0).count());
                        latestTex = nullptr;

                        d3dContext->CopyResource(vfrCachedPicture.get(), nv12Textures[slot].get());
                        vfrCachedPictureValid = true;
                        lastRealFrameSlot = slot;
                        performSnapshotIfRequested(nv12Textures[static_cast<size_t>(slot)].get());
                        maybeArmSplit(framePts_ns);

                        std::vector<EncodedVideoPacket> pkts;
                        std::string encErr;
                        m_state.diagnostics.OnEncodeSubmitted();
                        const auto enc_t0 = std::chrono::steady_clock::now();
                        bool encOk = encoder->EncodeFrame(slot, framePts_ns, encodeWidth, encodeHeight, pkts, encErr);
                        const auto enc_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnEncodeSubmitCost(
                            enc_t1, std::chrono::duration<double, std::milli>(enc_t1 - enc_t0).count());
                        for (const EncodedVideoPacket& pkt : pkts)
                            reportPacketDiagnostics(pkt, enc_t1);
                        if (encOk) {
                            ++videoFramesCaptured;
                            vfrLastSubmissionNs = framePts_ns;
                        }
                        if (!routeEncoderPackets(encOk, pkts, encErr, "Video encoder encode: "))
                            goto end_encode_loop;
                        const auto tick_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnVideoTickTime(
                            tick_t1, std::chrono::duration<double, std::milli>(tick_t1 - tick_t0).count());
                    } else if (slot >= 0) {

                        const auto comp_t0 = std::chrono::steady_clock::now();
                        ID3D11Texture2D* sdrSourceTex = toneMapIfHdr(latestTex.get());
                        if (sdrSourceTex == nullptr) {
                            encoder->ReleaseSlot(slot);
                            goto end_encode_loop;
                        }
                        ID3D11Texture2D* vpInput = compositeFrameGpu(sdrSourceTex, visualFrame);
                        visualFrame = {};
                        const auto comp_t1 = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnCompositorSubmit(
                            comp_t1, std::chrono::duration<double, std::milli>(comp_t1 - comp_t0).count(),
                            needsGpuCompositor);
                        if (vpInput == nullptr) {
                            encoder->ReleaseSlot(slot);
                            goto end_encode_loop;
                        }
                        if (useOdCapture) {
                            odCapturedTexValid = false;
                        }

                        // Live WYSIWYG preview tap: share the composited pre-encode frame
                        // (works for 4:4:4 too; non-blocking, never stalls the encode below).
                        tapPreviewSource(vpInput, framePts_ns);

                        // RGB -> NV12/P010 via VideoProcessorBlt into the selected slot's
                        // view, reusing the per-tick-cached input view (see acquireInputView).
                        ID3D11VideoProcessorInputView* inputView = acquireInputView(vpInput);

                        if (inputView != nullptr) {
                            D3D11_VIDEO_PROCESSOR_STREAM stream{};
                            stream.Enable = TRUE;
                            stream.pInputSurface = inputView;

                            const auto vp_t0 = std::chrono::steady_clock::now();
                            vpbltGpuTimer.Begin(d3dContext.get());
                            hr = videoContext->VideoProcessorBlt(videoProcessor.get(), videoOutputViews[slot].get(), 0,
                                                                 1, &stream);
                            vpbltGpuTimer.End(d3dContext.get());
                            const auto vp_t1 = std::chrono::steady_clock::now();
                            m_state.diagnostics.OnVpbltSubmit(
                                vp_t1, std::chrono::duration<double, std::milli>(vp_t1 - vp_t0).count());
                            if (const auto vp_gpu_ms = vpbltGpuTimer.Poll(d3dContext.get())) {
                                m_state.diagnostics.OnRgbToYuvGpuTime(vp_t1, *vp_gpu_ms);
                            }

                            latestTex = nullptr;

                            std::string ayuvErr;
                            if (SUCCEEDED(hr) && !finalizeEncodeSurface(slot, ayuvErr)) {
                                m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode, "RGB->AYUV convert: " + ayuvErr);
                                encoder->ReleaseSlot(slot);
                                goto end_encode_loop;
                            }
                            if (SUCCEEDED(hr)) {
                                d3dContext->CopyResource(vfrCachedPicture.get(), nv12Textures[slot].get());
                                vfrCachedPictureValid = true;
                                // Capture frame snapshot on real frames (VFR path).
                                lastRealFrameSlot = slot;
                                performSnapshotIfRequested(nv12Textures[static_cast<size_t>(slot)].get());

                                // Arm a split boundary for this submission (see CFR path).
                                maybeArmSplit(framePts_ns);

                                std::vector<EncodedVideoPacket> pkts;
                                std::string encErr;
                                m_state.diagnostics.OnEncodeSubmitted();
                                const auto enc_t0 = std::chrono::steady_clock::now();
                                bool encOk =
                                    encoder->EncodeFrame(slot, framePts_ns, encodeWidth, encodeHeight, pkts, encErr);
                                const auto enc_t1 = std::chrono::steady_clock::now();
                                m_state.diagnostics.OnEncodeSubmitCost(
                                    enc_t1, std::chrono::duration<double, std::milli>(enc_t1 - enc_t0).count());
                                for (const EncodedVideoPacket& pkt : pkts)
                                    reportPacketDiagnostics(pkt, enc_t1);

                                if (encOk) {
                                    ++videoFramesCaptured;
                                    vfrLastSubmissionNs = framePts_ns;
                                }

                                if (!routeEncoderPackets(encOk, pkts, encErr, "Video encoder encode: "))
                                    goto end_encode_loop;

                                const auto tick_t1 = std::chrono::steady_clock::now();
                                m_state.diagnostics.OnVideoTickTime(
                                    tick_t1, std::chrono::duration<double, std::milli>(tick_t1 - tick_t0).count());
                            } else {
                                // Acquired, never submitted: hand the slot back, or eight
                                // such ticks leave the encoder with no free slot for the
                                // rest of the session (the CFR path does the same, see
                                // ClassifyCfrTickDrop).
                                encoder->ReleaseSlot(slot);
                                ++droppedFrames;
                                m_state.diagnostics.OnFrameDroppedProcessingFailure();
                            }
                        } else {
                            latestTex = nullptr;
                            encoder->ReleaseSlot(slot);
                            ++droppedFrames;
                            m_state.diagnostics.OnFrameDroppedProcessingFailure();
                        }
                    } else {
                        // No free slot — drop the frame and skip
                        latestTex = nullptr;
                        ++slotStallCount;
                        m_state.diagnostics.OnSlotStall();
                        m_state.diagnostics.OnFrameDroppedBackpressure();
                    }

                    visualFrame = {};
                    lastCompositedKey = currentVisualKey;
                    haveLastCompositedKey = true;
                    vfrDesktopPending = false;
                    anyWork = true;
                }
            }

            if (videoEpochSet && !anyWork) {
                const uint64_t now100ns = Qpc100ns(qpcFreq);
                const uint64_t nowNs = now100ns > static_cast<uint64_t>(videoEpochTicks100ns)
                                           ? (now100ns - static_cast<uint64_t>(videoEpochTicks100ns)) * 100
                                           : 0;
                if (NeedsVfrEncoderHeartbeat(encoder->PendingFrames(), vfrCachedPictureValid, nowNs,
                                             vfrLastSubmissionNs)) {
                    const auto acquired = encoder->AcquireInputSlot();
                    if (acquired.status == EncoderInputSlotStatus::Invalid) {
                        m_state.RecordFailure(E_FAIL, ErrorPhase::VideoEncode,
                                              "Video encoder returned an invalid input slot");
                        goto end_encode_loop;
                    }
                    if (acquired.status == EncoderInputSlotStatus::Available) {
                        const int32_t slot = acquired.index;
                        const auto tickStarted = std::chrono::steady_clock::now();
                        // Read from an independent cache, never an input surface
                        // whose ownership is still held by the encoder.
                        d3dContext->CopyResource(nv12Textures[slot].get(), vfrCachedPicture.get());
                        const uint64_t ptsNs = VfrPicturePts(nowNs, lastVideoPts, vfrMuxProgressFloorNs);
                        maybeArmSplit(ptsNs);
                        std::vector<EncodedVideoPacket> packets;
                        std::string error;
                        m_state.diagnostics.OnEncodeSubmitted();
                        const auto started = std::chrono::steady_clock::now();
                        const bool ok = encoder->EncodeFrame(slot, ptsNs, encodeWidth, encodeHeight, packets, error);
                        const auto finished = std::chrono::steady_clock::now();
                        m_state.diagnostics.OnEncodeSubmitCost(
                            finished, std::chrono::duration<double, std::milli>(finished - started).count());
                        for (const auto& packet : packets)
                            reportPacketDiagnostics(packet, finished);
                        if (ok) {
                            ++videoFramesCaptured;
                            m_state.diagnostics.OnVfrEncoderHeartbeat();
                            lastVideoPts = vfrLastSubmissionNs = ptsNs;
                        }
                        if (!routeEncoderPackets(ok, packets, error, "VFR encoder heartbeat: "))
                            goto end_encode_loop;
                        m_state.diagnostics.OnVideoTickTime(
                            finished, std::chrono::duration<double, std::milli>(finished - tickStarted).count());
                        anyWork = true;
                    }
                } else if (videoPacketProduced && encoder->PendingFrames() == 0 && !split_armed &&
                           nowNs >= vfrMuxProgressFloorNs + 250000000ULL) {
                    // With no delayed picture, authorize idle audio progress.
                    // Later capture PTS cannot precede this committed floor.
                    const auto room = m_state.PushMuxItem(MuxItem{VideoProgressSentinel{nowNs}});
                    if (room != MuxQueueWait::Ready) {
                        if (room == MuxQueueWait::TimedOut)
                            m_state.RecordFailure(E_OUTOFMEMORY, ErrorPhase::Mux,
                                                  "Mux queue limit exceeded while publishing idle video progress");
                        goto end_encode_loop;
                    }
                    vfrMuxProgressFloorNs = nowNs;
                }
            }
            if (!anyWork)
                Sleep(1);
        }
    }

end_encode_loop:
    // Drain the luminance ring one last time. Everything still in flight was
    // measured on frames that ARE in the file, and on a recording of a few
    // frames those are most of them -- a session shorter than the ring would
    // otherwise finalise with no measurement at all.
    //
    // This is the one place the measurement may wait: capture has stopped, so
    // there is no frame to stall, and the bound is the only thing that matters.
    // A result that has not landed within it is dropped rather than waited for.
    if (frameLuminance.Initialised()) {
        constexpr auto kLuminanceDrainBudget = std::chrono::milliseconds{50};
        const auto drain_deadline = std::chrono::steady_clock::now() + kLuminanceDrainBudget;
        FrameLuminanceStats stats;
        while (frameLuminance.HasPendingResults() && std::chrono::steady_clock::now() < drain_deadline) {
            if (frameLuminance.TryTakeResult(&stats)) {
                contentLightLevels.Accumulate(stats);
                continue;
            }
            Sleep(1);
        }
        if (contentLightLevels.HasData()) {
            m_state.measured_max_cll_nits.store(ContentLightLevelCode(contentLightLevels.max_cll_nits),
                                                std::memory_order_relaxed);
            m_state.measured_max_fall_nits.store(ContentLightLevelCode(contentLightLevels.max_fall_nits),
                                                 std::memory_order_relaxed);
        }
    }

    // --- Stop capture ---
    if (!runtime || !runtime->HasRawReaders()) {
        if (useOdCapture) {
            native->od_open = false;
            odSrc.Close();
        } else {
            try {
                if (captureSession != nullptr) {
                    captureSession.Close();
                    captureSession = nullptr;
                }
                if (framePool != nullptr) {
                    framePool.Close();
                    framePool = nullptr;
                }
                try {
                    item.Closed(closedToken);
                    closedToken = {};
                } catch (...) {
                    // Teardown, and deliberately silent: the session has already
                    // ended, the file is finalized below, and a revoke/Close that
                    // throws on a source that is already gone has nothing left to
                    // report. Unlike the acquire paths above, nothing downstream can
                    // mistake this for a running recording.
                }
            } catch (...) {
                // Same boundary as above, for Close() on the session or the pool.
            }
        }
    }

    if (visualRuntime) {
        const logging::LogField fields[] = {
            {"samples", std::to_string(visualTrace.samples)},
            {"changes", std::to_string(visualTrace.changes)},
            {"images_updated", std::to_string(visualTrace.images_updated)},
            {"history_busy", std::to_string(visualTrace.history_busy)},
            {"history_missing", std::to_string(visualTrace.history_missing)},
            {"held_recompositions", std::to_string(visualTrace.held_recompositions)},
            {"composites", std::to_string(visualTrace.composites)},
            {"image_gpu_uploads", std::to_string(gpuCompositor.WebcamUploadCount() +
                                                 (reducedCompositor ? reducedCompositor->WebcamUploadCount() : 0))},
            {"atlas_gpu_uploads",
             std::to_string(gpuCompositor.SpriteAtlasUploadCount() +
                            (reducedCompositor ? reducedCompositor->SpriteAtlasUploadCount() : 0))},
            {"quads_drawn", std::to_string(gpuCompositor.SpriteQuadDrawCount() +
                                           (reducedCompositor ? reducedCompositor->SpriteQuadDrawCount() : 0))},
            {"plan_rebuilds", std::to_string(visualConsumer ? visualConsumer->PlanRebuildCount() : 0)},
            {"plan_reuses", std::to_string(visualConsumer ? visualConsumer->PlanReuseCount() : 0)},
            {"pipeline_binds", std::to_string(gpuCompositor.PipelineBindCount() +
                                              (reducedCompositor ? reducedCompositor->PipelineBindCount() : 0))},
            {"pipeline_reuses", std::to_string(gpuCompositor.PipelineReuseCount() +
                                               (reducedCompositor ? reducedCompositor->PipelineReuseCount() : 0))},
            {"backend", useOdCapture ? "od" : "wgc"}};
        logging::log(logging::LogLevel::Info, "video_thread", "visual scene summary",
                     std::span<const logging::LogField>(fields, std::size(fields)));
    }
    if (!useOdCapture && m_state.config.capture_cursor) {
        const logging::LogField fields[] = {
            {"samples", std::to_string(wgcCursorTrace.samples)},
            {"info_failed", std::to_string(wgcCursorTrace.info_failed)},
            {"not_showing", std::to_string(wgcCursorTrace.not_showing)},
            {"null_handle", std::to_string(wgcCursorTrace.null_handle)},
            {"sprite_capture_failed", std::to_string(wgcCursorTrace.bitmap_failed)},
            {"bounds_empty", std::to_string(wgcCursorTrace.bounds_invalid)},
            {"dpi_scope_failed", std::to_string(wgcCursorTrace.dpi_scope_failed)},
            {"shape_changes", std::to_string(wgcCursorTrace.handle_changes)},
            {"position_changes", std::to_string(wgcCursorTrace.position_changes)},
            {"generation_bumps", std::to_string(wgcCursorTrace.generation_bumps)},
            {"recomposited_for_overlay", std::to_string(wgcCursorTrace.recomposited_for_overlay)},
            {"draw_calls", std::to_string(wgcCursorTrace.draw_calls)},
            {"draw_clipped_out", std::to_string(wgcCursorTrace.draw_clipped_out)},
            {"draw_submitted", std::to_string(wgcCursorTrace.draw_submitted)},
            {"invert_submitted", std::to_string(wgcCursorTrace.invert_submitted)},
            {"draw_failed", std::to_string(wgcCursorTrace.draw_failed)},
            {"compositor_ready", gpuCompositorReady ? "true" : "false"},
            {"final_outcome",
             wgcCursorTrace.have_outcome ? WgcCursorSampleOutcomeName(wgcCursorTrace.outcome) : "none"}};
        logging::log(logging::LogLevel::Info, "video_thread", kWgcCursorSummaryLogMessage,
                     std::span<const logging::LogField>(fields, std::size(fields)));
    }

    // --- Flush encoder EOS ---
    {
        std::vector<EncodedVideoPacket> drainPkts;
        std::string flushErr;
        // Not escalated to a failure: every packet that did drain is muxed below
        // and the file is finalised, which is the right outcome for a device that
        // stopped delivering at the very end. But not silent either -- the file
        // ends short of the recording by the frames the encoder still held, and a
        // report that called that a complete success would be lying about the
        // one thing the user cannot see in the file.
        const bool flushComplete = encoder->Flush(drainPkts, flushErr);
        if (!flushComplete) {
            const uint64_t undrained = encoder->PendingFrames();
            {
                std::lock_guard slk(m_state.stats_mutex);
                m_state.stats.video_flush_incomplete = true;
                m_state.stats.video_undrained_frames = undrained;
            }
            const logging::LogField fields[] = {{"reason", flushErr},
                                                {"drained_packets", std::to_string(drainPkts.size())},
                                                {"undrained_frames", std::to_string(undrained)}};
            logging::log(logging::LogLevel::Warn, "video_thread",
                         "video encoder flush was cut short; the file ends before the last submitted frames",
                         std::span<const logging::LogField>(fields, std::size(fields)));
        }

        for (auto& pkt : drainPkts) {
            if (pkt.bytes.empty())
                continue;

            const size_t drain_bytes = pkt.bytes.size();

            captureCodecPrivateFromKeyframe(pkt);

            {
                const auto route = m_state.premux.Route(pkt, m_state.config.video_codec, m_state.audio_track_count);
                if (route == PremuxRoute::Mux) {
                    MuxItem mi;
                    mi.payload = std::move(pkt);
                    // Bounded steady-state queue (same policy as the live loop):
                    // wait for room, then fail cleanly rather than grow unbounded.
                    const MuxQueueWait room = m_state.PushMuxItem(std::move(mi));
                    if (room != MuxQueueWait::Ready) {
                        // Only a genuine timeout is backpressure (see the live loop).
                        if (room == MuxQueueWait::TimedOut) {
                            m_state.RecordFailure(E_OUTOFMEMORY, ErrorPhase::Mux,
                                                  "Mux queue limit exceeded while draining the video encoder");
                        } else if (room == MuxQueueWait::Stopping) {
                            logging::log(logging::LogLevel::Warn, "video_thread",
                                         "mux queue still full at stop; the video encoder drain was cut short", {});
                        }
                        break;
                    }
                }
            }

            {
                std::lock_guard slk(m_state.stats_mutex);
                m_state.stats.encoded_video_packets++;
                m_state.stats.video_bytes += drain_bytes;
            }
        }
    }

    // --- Unregister encoder resources + destroy ---
    encoderInputLifetime.Destroy();
    if (output)
        output->ReleaseEncoder();

    // --- Update final stats ---
    {
        std::lock_guard lk(m_state.stats_mutex);
        m_state.stats.video_frames_captured = videoFramesCaptured;
        m_state.stats.duplicated_video_frames = duplicatedFrames;
        m_state.stats.dropped_or_skipped_video_frames = droppedFrames + slotStallCount;
        m_state.stats.video_duration_ns = lastVideoPts;
    }

    // --- Push video EOS sentinel ---
    m_state.mux_queue.PushSentinel(VideoEosSentinel{});
    if (output) {
        output->VideoDrained();
        runtime->OutputDetached(output);
    }
    if (runtime && runtime->HasRawReaders()) {
        if (!native->held_lease && odCapturedTex)
            native->held = odCapturedTex;
        PumpRawReaders(*native);
    }

    // Cleanup slot views and textures
    for (int32_t i = 0; i < kSlotCount; ++i) {
        videoOutputViews[i] = nullptr;
        nv12Textures[i] = nullptr;
    }
    videoProcessor = nullptr;
    videoEnum = nullptr;
}

} // namespace exosnap::engine
