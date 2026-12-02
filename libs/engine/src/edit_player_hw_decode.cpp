#include "edit_player_hw_decode.h"
#include <exosnap/engine/gpu_surface_inventory.h>
#include <exosnap/engine/performance_measurements.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3d11_4.h>
#include <memory>
#include <utility>
#include <winrt/base.h>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

namespace exosnap::engine {

D3D11FrameTransfer::D3D11FrameTransfer(ID3D11Device* device) {
    if (!device)
        return;
    device->GetImmediateContext(context_.put());
    auto multithread = context_.try_as<ID3D11Multithread>();
    if (!multithread)
        return;
    // FFmpeg and the compositor share this immediate context.
    multithread->SetMultithreadProtected(TRUE);
    device_.copy_from(device);
}

void D3D11FrameTransfer::Clear() {
    slots_ = {};
    unavailable_ = false;
}

std::shared_ptr<D3D11DecodedPlanes> D3D11FrameTransfer::Copy(const AVFrame* frame) {
    if (!device_ || unavailable_ || frame->format != AV_PIX_FMT_D3D11 || !frame->hw_frames_ctx)
        return {};
    const auto format = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data)->sw_format;
    if (!IsSupportedHwReadbackFormat(format))
        return {};
    const auto available =
        std::find_if(slots_.begin(), slots_.end(), [](const auto& slot) { return !slot || slot.use_count() == 1; });
    if (available == slots_.end())
        return {};

    auto* source = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    if (!source)
        return {};
    winrt::com_ptr<ID3D11Device> source_device;
    source->GetDevice(source_device.put());
    if (source_device.get() != device_.get()) {
        unavailable_ = true;
        return {};
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    const auto slice = reinterpret_cast<uintptr_t>(frame->data[1]);
    const bool ten_bit = format == AV_PIX_FMT_P010LE;
    if (slice >= desc.ArraySize || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || frame->width <= 0 ||
        frame->height <= 0 || static_cast<UINT>(frame->width) > desc.Width ||
        static_cast<UINT>(frame->height) > desc.Height ||
        desc.Format != (ten_bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12))
        return {};

    auto& slot = *available;
    if (!slot || slot->desc.Width != desc.Width || slot->desc.Height != desc.Height ||
        slot->desc.Format != desc.Format) {
        desc.ArraySize = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        auto planes = std::make_shared<D3D11DecodedPlanes>();
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        view.Format = ten_bit ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R8_UINT;
        const auto created =
            CreateTrackedTexture2D(device_.get(), &desc, nullptr, planes->texture.put(), GpuSurfaceOwner::Editor);
        if (FAILED(created) ||
            FAILED(device_->CreateShaderResourceView(planes->texture.get(), &view, planes->y.put()))) {
            unavailable_ = true;
            return {};
        }
        view.Format = ten_bit ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R8G8_UINT;
        if (FAILED(device_->CreateShaderResourceView(planes->texture.get(), &view, planes->uv.put()))) {
            unavailable_ = true;
            return {};
        }
        planes->desc = desc;
        slot = std::move(planes);
    }

    // Decoder-bound arrays cannot be used for shader views. Both the copy and later draws use this context.
    ScopedPerformanceMeasurement measurement(PerformanceStage::DecodeGpuCopy);
    context_->CopySubresourceRegion(slot->texture.get(), 0, 0, 0, 0, source, static_cast<UINT>(slice), nullptr);
    return slot;
}

AVPixelFormat SelectSupportedDecodeFormat(AVPixelFormat software_format, const AVPixelFormat* offered,
                                          bool enable_hardware) noexcept {
    const bool supported = software_format == AV_PIX_FMT_YUV420P || software_format == AV_PIX_FMT_YUVJ420P ||
                           software_format == AV_PIX_FMT_YUV420P10LE || IsSupportedHwReadbackFormat(software_format);
    AVPixelFormat fallback = AV_PIX_FMT_NONE;
    for (const AVPixelFormat* p = offered; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11 && enable_hardware && supported)
            return *p;
        const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(*p);
        if (fallback == AV_PIX_FMT_NONE && descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL))
            fallback = *p;
    }
    return fallback;
}

bool IsSupportedHwReadbackFormat(int av_pix_fmt) noexcept {
    return av_pix_fmt == AV_PIX_FMT_NV12 || av_pix_fmt == AV_PIX_FMT_P010LE;
}

namespace {

// Splits one semi-planar 8-bit UV row (U0 V0 U1 V1 ...) into separate U/V
// rows. No rescale: NV12 samples are already plain 8-bit codes.
void DeinterleaveChromaRow8(const uint8_t* uv, uint8_t* u, uint8_t* v, int chroma_width) {
    for (int x = 0; x < chroma_width; ++x) {
        u[x] = uv[2 * x];
        v[x] = uv[2 * x + 1];
    }
}

// Splits one semi-planar P010 UV row into separate U/V rows, rescaling each
// 16-bit code from its <<6 left-justified range back to a plain 10-bit code.
void DeinterleaveChromaRow10(const uint8_t* uv_bytes, uint8_t* u_bytes, uint8_t* v_bytes, int chroma_width) {
    const auto* uv = reinterpret_cast<const uint16_t*>(uv_bytes);
    auto* u = reinterpret_cast<uint16_t*>(u_bytes);
    auto* v = reinterpret_cast<uint16_t*>(v_bytes);
    for (int x = 0; x < chroma_width; ++x) {
        u[x] = static_cast<uint16_t>(uv[2 * x] >> 6);
        v[x] = static_cast<uint16_t>(uv[2 * x + 1] >> 6);
    }
}

} // namespace

AVFrame* DeinterleaveHwReadbackFrame(const AVFrame* src) {
    ScopedPerformanceMeasurement measurement(PerformanceStage::DecodeNormalize);
    if (src == nullptr || !IsSupportedHwReadbackFormat(src->format) || src->width <= 0 || src->height <= 0)
        return nullptr;

    const bool ten_bit = src->format == AV_PIX_FMT_P010LE;

    AVFrame* dst = av_frame_alloc();
    if (dst == nullptr)
        return nullptr;
    dst->format = ten_bit ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
    dst->width = src->width;
    dst->height = src->height;
    if (av_frame_get_buffer(dst, 0) < 0 || av_frame_copy_props(dst, src) < 0) {
        av_frame_free(&dst);
        return nullptr;
    }

    const int chroma_width = (src->width + 1) / 2;
    const int chroma_height = (src->height + 1) / 2;

    if (ten_bit) {
        // Luma is P010-left-justified too, not just chroma -- both need the
        // same >>6 rescale (see edit_player_hw_decode.h).
        for (int y = 0; y < src->height; ++y) {
            const auto* srow =
                reinterpret_cast<const uint16_t*>(src->data[0] + static_cast<size_t>(y) * src->linesize[0]);
            auto* drow = reinterpret_cast<uint16_t*>(dst->data[0] + static_cast<size_t>(y) * dst->linesize[0]);
            for (int x = 0; x < src->width; ++x)
                drow[x] = static_cast<uint16_t>(srow[x] >> 6);
        }
    } else {
        for (int y = 0; y < src->height; ++y)
            std::memcpy(dst->data[0] + static_cast<size_t>(y) * dst->linesize[0],
                        src->data[0] + static_cast<size_t>(y) * src->linesize[0], static_cast<size_t>(src->width));
    }

    for (int y = 0; y < chroma_height; ++y) {
        const uint8_t* uv_row = src->data[1] + static_cast<size_t>(y) * src->linesize[1];
        uint8_t* u_row = dst->data[1] + static_cast<size_t>(y) * dst->linesize[1];
        uint8_t* v_row = dst->data[2] + static_cast<size_t>(y) * dst->linesize[2];
        if (ten_bit)
            DeinterleaveChromaRow10(uv_row, u_row, v_row, chroma_width);
        else
            DeinterleaveChromaRow8(uv_row, u_row, v_row, chroma_width);
    }

    return dst;
}

} // namespace exosnap::engine
