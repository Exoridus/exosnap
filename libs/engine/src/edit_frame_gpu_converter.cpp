#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstdint>
#include <exosnap/engine/edit_frame_gpu_converter.h>
#include <exosnap/engine/gpu_surface_inventory.h>
#include <exosnap/engine/performance_measurements.h>
#include <exosnap/engine/sdr_transfer.h>

#include "exosnap/engine/color_metadata.h"
#include "exosnap/engine/edit_player_engine.h"
#include "gpu_yuv_constants.h"
#include "measured_shader_compile.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <winrt/base.h>

namespace exosnap::engine {
namespace {

// Full-screen triangle. Verbatim copy of gpu_hdr_tonemap.cpp's vertex shader --
// it carries no tone-map knowledge at all, so both passes share it.
const char* kVertexShaderSrc = R"(
struct VS_OUTPUT {
    float4 position : SV_POSITION;
    float2 texcoord : TEXCOORD0;
};

VS_OUTPUT main(uint id : SV_VertexID) {
    VS_OUTPUT output;
    output.texcoord = float2((id << 1) & 2, id & 2);
    output.position = float4(output.texcoord * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}
)";

// Integer loads preserve the sample codes used by both color conversions.
const char* kYuvPlaneLoadHlsl = R"(
Texture2D<uint> YPlane : register(t0);
Texture2D<uint2> ChromaPlane : register(t1);
Texture2D<uint> VPlane : register(t2);

uint3 LoadYuv(int2 px, int2 cpx, uint interleaved, uint sample_shift) {
    uint2 chroma = ChromaPlane.Load(int3(cpx, 0));
    uint v = interleaved ? chroma.y : VPlane.Load(int3(cpx, 0));
    return uint3(YPlane.Load(int3(px, 0)), chroma.x, v) >> sample_shift;
}
)";

const char* kYuvPixelShaderSrc = R"(
cbuffer YuvToBgraConstants : register(b0) {
    float c_rv, c_gu, c_gv, c_bu;
    float y_scale;
    float y_off, c_off, linear_output;
    uint interleaved, sample_shift, subsampled, pad;
};

float4 main(float4 position : SV_POSITION, float2 texcoord : TEXCOORD0) : SV_TARGET {
    int2 px = int2(position.xy);
    float3 yuv = float3(LoadYuv(px, subsampled ? px / 2 : px, interleaved, sample_shift));

    // c_rv/c_gu/c_gv/c_bu already carry the chroma scale AND the /255 that puts
    // the result in [0, 1] -- exactly like ComputeCoefs folds c_scale in once.
    // Applying a separate chroma scale here would apply it twice.
    float yn = (yuv.x - y_off) * y_scale;
    float un = yuv.y - c_off;
    float vn = yuv.z - c_off;
    float r = yn + c_rv * vn;
    float g = yn - c_gu * un - c_gv * vn;
    float b = yn + c_bu * un;
    if (linear_output > 0.5f)
        return float4(Bt709ToLinear(r), Bt709ToLinear(g), Bt709ToLinear(b), 1.0f);
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}
)";

// HDR10 (PQ / BT.2020, 10-bit limited range) -> tone-mapped SDR BT.709. A
// verbatim port of the CPU monitoring chain in hdr_preview.h /
// P010PqPixelToMonitorBgr (DequantY10Limited/DequantC10Limited -> YcbcrToPqRgb
// -> PqEotf -> Bt2020ToBt709 -> HdrToneMapChannel -> SrgbOetf). The CPU
// version is the unit-tested source of truth; keep the two in sync.
const char* kPqPixelShaderSrc = R"(
cbuffer PqTonemapConstants : register(b0) {
    float peak_scale; // HdrPeakScale(), >= 1.0
    uint interleaved, sample_shift, pad;
};

static const float kKr2020 = 0.2627f;
static const float kKb2020 = 0.0593f;
static const float kKg2020 = 0.6780f;
static const float kPqM1 = 0.1593017578125f;
static const float kPqM2 = 78.84375f;
static const float kPqC1 = 0.8359375f;
static const float kPqC2 = 18.8515625f;
static const float kPqC3 = 18.6875f;
static const float kPqLinearToScrgb = 125.0f; // 10000.0 / 80.0
static const float3x3 kBt2020ToBt709 = float3x3(
     1.6604910023f, -0.5876411389f, -0.0728498633f,
    -0.1245504746f,  1.1328998971f, -0.0083494226f,
    -0.0181507634f, -0.1005788980f,  1.1187296614f
);

float PqEotf(float signal) {
    float n = saturate(signal);
    float np = pow(n, 1.0f / kPqM2);
    float num = np - kPqC1;
    float den = kPqC2 - kPqC3 * np;
    float base = (num > 0.0f && den > 0.0f) ? (num / den) : 0.0f;
    return pow(base, 1.0f / kPqM1);
}

float HdrToneMapChannel(float x, float peak) {
    const float knee = 0.80f;
    x = max(x, 0.0f);
    if (x <= knee || peak <= knee) {
        return min(x, 1.0f);
    }
    float head = 1.0f - knee;
    float maxExcess = peak - knee;
    float e = x - knee;
    float s = e * (1.0f + e / (maxExcess * maxExcess)) / (1.0f + e);
    return min(knee + head * s, 1.0f);
}

float SrgbOetf(float l) {
    l = saturate(l);
    return l <= 0.0031308f ? 12.92f * l : 1.055f * pow(l, 1.0f / 2.4f) - 0.055f;
}

float4 main(float4 position : SV_POSITION, float2 texcoord : TEXCOORD0) : SV_TARGET {
    int2 px = int2(position.xy);
    float3 yuv = float3(LoadYuv(px, px / 2, interleaved, sample_shift));
    float yv = (yuv.x - 64.0f) / 876.0f;
    float cbv = (yuv.y - 512.0f) / 896.0f;
    float crv = (yuv.z - 512.0f) / 896.0f;

    float rp = yv + crv * (2.0f * (1.0f - kKr2020));
    float bp = yv + cbv * (2.0f * (1.0f - kKb2020));
    float gp = (yv - kKr2020 * rp - kKb2020 * bp) / kKg2020;

    float3 lin2020 = float3(PqEotf(rp), PqEotf(gp), PqEotf(bp));
    float3 lin709 = mul(kBt2020ToBt709, lin2020);

    float3 sdrLinear = float3(
        HdrToneMapChannel(lin709.r * kPqLinearToScrgb, peak_scale),
        HdrToneMapChannel(lin709.g * kPqLinearToScrgb, peak_scale),
        HdrToneMapChannel(lin709.b * kPqLinearToScrgb, peak_scale));

    float3 outRgb = float3(SrgbOetf(sdrLinear.r), SrgbOetf(sdrLinear.g), SrgbOetf(sdrLinear.b));
    return float4(outRgb, 1.0f);
}
)";

struct GpuEditYuvConstants {
    GpuYuvConstants conversion;
    uint32_t interleaved;
    uint32_t sample_shift;
    uint32_t subsampled;
    uint32_t pad;
};
static_assert(sizeof(GpuEditYuvConstants) == 48);

struct GpuPqConstants {
    float peak_scale;
    uint32_t interleaved;
    uint32_t sample_shift;
    uint32_t pad;
};
static_assert(sizeof(GpuPqConstants) == 16);

void SetHResultError(std::string& err, const char* what, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed 0x%08lX", what, static_cast<unsigned long>(hr));
    err = buf;
}

bool CompilePixelShader(ID3D11Device* device, const char* src, const char* name, winrt::com_ptr<ID3D11PixelShader>& out,
                        std::string& err) {
    winrt::com_ptr<ID3DBlob> blob;
    winrt::com_ptr<ID3DBlob> error_blob;
    HRESULT hr = MeasuredD3DCompile(src, std::strlen(src), name, nullptr, nullptr, "main", "ps_5_0",
                                    D3DCOMPILE_ENABLE_STRICTNESS, 0, blob.put(), error_blob.put());
    if (FAILED(hr)) {
        SetHResultError(err, name, hr);
        if (error_blob) {
            err += ": ";
            err += static_cast<const char*>(error_blob->GetBufferPointer());
        }
        return false;
    }
    hr = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out.put());
    if (FAILED(hr)) {
        SetHResultError(err, "CreatePixelShader(edit frame)", hr);
        return false;
    }
    return true;
}

} // namespace

bool EditFrameGpuConverter::Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& err) {
    if (device == nullptr || context == nullptr) {
        err = "EditFrameGpuConverter::Init invalid arguments";
        return false;
    }
    device_ = device;
    context_ = context;

    winrt::com_ptr<ID3DBlob> vs_blob;
    winrt::com_ptr<ID3DBlob> error_blob;
    HRESULT hr = MeasuredD3DCompile(kVertexShaderSrc, std::strlen(kVertexShaderSrc), "edit_frame_vs", nullptr, nullptr,
                                    "main", "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, vs_blob.put(), error_blob.put());
    if (FAILED(hr)) {
        SetHResultError(err, "D3DCompile(edit frame vertex shader)", hr);
        return false;
    }
    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr,
                                     vertex_shader_.put());
    if (FAILED(hr)) {
        SetHResultError(err, "CreateVertexShader(edit frame)", hr);
        return false;
    }

    // Both pixel shaders are compiled up front: which one a clip needs is known
    // only per frame, and a first-frame compile hitch is exactly the stutter
    // this render path exists to remove.
    const std::string yuv_source = std::string(kBt709TransferHlsl) + kYuvPlaneLoadHlsl + kYuvPixelShaderSrc;
    if (!CompilePixelShader(device_, yuv_source.c_str(), "D3DCompile(edit frame yuv pixel shader)", yuv_shader_, err)) {
        return false;
    }
    const std::string pq_source = std::string(kYuvPlaneLoadHlsl) + kPqPixelShaderSrc;
    if (!CompilePixelShader(device_, pq_source.c_str(), "D3DCompile(edit frame pq pixel shader)", pq_shader_, err)) {
        return false;
    }

    D3D11_BUFFER_DESC const_desc{};
    const_desc.Usage = D3D11_USAGE_DEFAULT;
    const_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    const_desc.ByteWidth = sizeof(GpuEditYuvConstants);
    hr = device_->CreateBuffer(&const_desc, nullptr, yuv_constants_.put());
    if (FAILED(hr)) {
        SetHResultError(err, "CreateBuffer(edit frame yuv constants)", hr);
        return false;
    }
    const_desc.ByteWidth = sizeof(GpuPqConstants);
    hr = device_->CreateBuffer(&const_desc, nullptr, pq_constants_.put());
    if (FAILED(hr)) {
        SetHResultError(err, "CreateBuffer(edit frame pq constants)", hr);
        return false;
    }

    // Plane textures are owned by this object but created FROM the device, so
    // a re-Init against a different device must drop them alongside the cached
    // constants -- otherwise UploadPlane's size/format cache would happily
    // reuse a texture belonging to the previous device. No caller re-Inits
    // today; this keeps the method correct on re-entry rather than relying on
    // that staying true.
    for (auto& plane : planes_)
        plane = PlaneTexture{};

    constants_valid_ = false;
    return true;
}

bool EditFrameGpuConverter::UploadPlane(int index, const uint8_t* src, UINT src_stride_bytes, UINT width, UINT height,
                                        DXGI_FORMAT format, std::string& err) {
    PlaneTexture& plane = planes_[index];
    if (plane.texture == nullptr || plane.width != width || plane.height != height || plane.format != format) {
        plane.texture = nullptr;
        plane.srv = nullptr;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT; // written with UpdateSubresource, which honours the source row pitch
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = exosnap::engine::CreateTrackedTexture2D(device_, &desc, nullptr, plane.texture.put(),
                                                             exosnap::engine::GpuSurfaceOwner::Editor);
        if (FAILED(hr)) {
            SetHResultError(err, "CreateTexture2D(edit frame plane)", hr);
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = format;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;
        hr = device_->CreateShaderResourceView(plane.texture.get(), &srv_desc, plane.srv.put());
        if (FAILED(hr)) {
            SetHResultError(err, "CreateShaderResourceView(edit frame plane)", hr);
            plane.texture = nullptr;
            return false;
        }

        plane.width = width;
        plane.height = height;
        plane.format = format;
    }

    ScopedPerformanceMeasurement measurement(PerformanceStage::GpuUpload);
    context_->UpdateSubresource(plane.texture.get(), 0, nullptr, src, src_stride_bytes, 0);
    return true;
}

bool EditFrameGpuConverter::Convert(const RawDecodedVideoFrame& frame, ID3D11Texture2D* dst, float hdr_peak_scale,
                                    std::string& err, bool linear_bt709, ID3D11RenderTargetView* destination_view) {
    const bool interleaved = frame.format == DecodedPixelFormat::Nv12 || frame.format == DecodedPixelFormat::P010;
    const bool valid_planes = frame.gpu_planes ? interleaved && frame.gpu_planes->y && frame.gpu_planes->uv
                                               : frame.y_plane && frame.u_plane && (interleaved || frame.v_plane);
    if (context_ == nullptr || device_ == nullptr || vertex_shader_ == nullptr || dst == nullptr || frame.width == 0 ||
        frame.height == 0 || !valid_planes) {
        err = "EditFrameGpuConverter::Convert called before Init or with invalid arguments";
        return false;
    }

    const bool ten_bit = frame.format == DecodedPixelFormat::Yuv420P10 || frame.format == DecodedPixelFormat::P010;
    const bool sdr420p8 = frame.format == DecodedPixelFormat::Yuv420P8 || frame.format == DecodedPixelFormat::Nv12;
    if (linear_bt709 && (frame.is_pq_source || !sdr420p8 || frame.matrix != MatrixCoefficients::Bt709 ||
                         frame.primaries != ColorPrimaries::Bt709 || frame.transfer != TransferCharacteristics::Bt709 ||
                         frame.range == ColorRange::Unspecified)) {
        err = "Timeline rendering supports only SDR 8-bit BT.709 sources.";
        return false;
    }
    // is_pq_source is only meaningful for the 10-bit 4:2:0 layout HDR10 clips
    // decode to (see RawDecodedVideoFrame); anything else takes the SDR path
    // rather than reading its planes as codes they are not.
    const bool pq = frame.is_pq_source && ten_bit;
    const bool subsampled = frame.format != DecodedPixelFormat::Yuv444P8;

    ID3D11ShaderResourceView* srvs[3]{};
    if (frame.gpu_planes) {
        winrt::com_ptr<ID3D11Device> owner;
        frame.gpu_planes->y->GetDevice(owner.put());
        if (owner.get() != device_) {
            err = "Edit frame belongs to a different D3D11 device";
            return false;
        }
        srvs[0] = frame.gpu_planes->y;
        srvs[1] = frame.gpu_planes->uv;
    } else {
        const DXGI_FORMAT plane_format = ten_bit ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R8_UINT;
        const DXGI_FORMAT chroma_format =
            interleaved ? (ten_bit ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R8G8_UINT) : plane_format;
        const UINT chroma_w = subsampled ? ((frame.width + 1u) / 2u) : frame.width;
        const UINT chroma_h = subsampled ? ((frame.height + 1u) / 2u) : frame.height;
        if (!UploadPlane(0, frame.y_plane, frame.y_stride_bytes, frame.width, frame.height, plane_format, err) ||
            !UploadPlane(1, frame.u_plane, frame.u_stride_bytes, chroma_w, chroma_h, chroma_format, err) ||
            (!interleaved &&
             !UploadPlane(2, frame.v_plane, frame.v_stride_bytes, chroma_w, chroma_h, plane_format, err)))
            return false;
        srvs[0] = planes_[0].srv.get();
        srvs[1] = planes_[1].srv.get();
        srvs[2] = interleaved ? nullptr : planes_[2].srv.get();
    }

    if (!constants_valid_ || frame.matrix != last_matrix_ || frame.range != last_range_ ||
        frame.format != last_format_ || hdr_peak_scale != last_peak_scale_ || linear_bt709 != last_linear_) {
        const uint32_t sample_shift = frame.format == DecodedPixelFormat::P010 ? 6u : 0u;
        GpuEditYuvConstants yc{GpuYuvConstantsFor(frame.matrix, frame.range, ten_bit), interleaved, sample_shift,
                               subsampled, 0u};
        yc.conversion.pad0 = linear_bt709 ? 1.0f : 0.0f;
        context_->UpdateSubresource(yuv_constants_.get(), 0, nullptr, &yc, 0, 0);
        const GpuPqConstants pc{hdr_peak_scale, interleaved, sample_shift, 0u};
        context_->UpdateSubresource(pq_constants_.get(), 0, nullptr, &pc, 0, 0);
        last_matrix_ = frame.matrix;
        last_range_ = frame.range;
        last_format_ = frame.format;
        last_peak_scale_ = hdr_peak_scale;
        last_linear_ = linear_bt709;
        constants_valid_ = true;
    }

    // Created per call rather than cached by texture pointer (HdrToneMapper's
    // rtv_cache_ pattern): dst is typically a swap-chain back buffer, and a
    // retained view would make ResizeBuffers fail. This interface has no
    // invalidation hook, and one CreateRenderTargetView per frame is noise next
    // to the draw it sets up.
    winrt::com_ptr<ID3D11RenderTargetView> rtv;
    const HRESULT hr = destination_view ? S_OK : device_->CreateRenderTargetView(dst, nullptr, rtv.put());
    if (FAILED(hr)) {
        SetHResultError(err, "CreateRenderTargetView(edit frame dst)", hr);
        return false;
    }

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(frame.width);
    viewport.Height = static_cast<float>(frame.height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv_raw = destination_view ? destination_view : rtv.get();
    ID3D11Buffer* constants = pq ? pq_constants_.get() : yuv_constants_.get();

    context_->OMSetRenderTargets(1, &rtv_raw, nullptr);
    context_->RSSetViewports(1, &viewport);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_shader_.get(), nullptr, 0);
    context_->PSSetShader(pq ? pq_shader_.get() : yuv_shader_.get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &constants);
    context_->PSSetShaderResources(0, 3, srvs);
    context_->Draw(3, 0);

    // Unbind so the plane textures can be re-uploaded and dst can immediately be
    // presented / copied without a read/write hazard.
    ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
    ID3D11RenderTargetView* null_rtv = nullptr;
    context_->PSSetShaderResources(0, 3, null_srvs);
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    return true;
}

} // namespace exosnap::engine
