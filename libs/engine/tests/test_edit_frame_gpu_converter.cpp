// WARP-backed GPU tests for the editor-playback colour conversion pass
// (edit_frame_gpu_converter.*). The CPU converters are the source of truth:
//
//   - SDR (all three DecodedPixelFormat values) is pinned against
//     ConvertFullPlanarYuv420ToBgraScalar / ConvertFullPlanar444ToBgraScalar,
//     so the shader's constant buffer cannot drift from ComputeCoefs' matrix /
//     range / bit-depth math.
//   - HDR10 (is_pq_source) is pinned against P010PqPixelToMonitorBgr, the exact
//     (non-tabulated) monitoring chain in hdr_preview.h. The shipping
//     P010PqMonitorConverter samples that same chain into 1024-entry tables, so
//     it is cross-checked separately against a bound derived from the table's
//     own error rather than a fixed tolerance (see the last PQ test).
//
// Tolerance is +-2 codes per channel, matching test_gpu_hdr_tonemap.cpp: the CPU
// reference rounds 16.16 fixed-point where the GPU rounds a float UNORM write.

#include <algorithm>
#include <array>
#include <exosnap/engine/gpu_surface_inventory.h>
#include <gtest/gtest.h>
#include <iostream>
#include <utility>

#include "exosnap/engine/color_metadata.h"
#include "exosnap/engine/edit_player_engine.h"
#include "hdr_preview.h"
#include "yuv_to_bgra.h"

#include <exosnap/engine/edit_frame_gpu_converter.h>
#include <exosnap/engine/edit_timeline.h>
#include <exosnap/engine/edit_timeline_compositor.h>
#include <exosnap/engine/edit_types.h>
#include <exosnap/engine/sdr_transfer.h>

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

using exosnap::engine::ColorRange;
using exosnap::engine::DecodedPixelFormat;
using exosnap::engine::EditFrameGpuConverter;
using exosnap::engine::MatrixCoefficients;
using exosnap::engine::RawDecodedVideoFrame;

constexpr uint32_t kWidth = 16;
constexpr uint32_t kHeight = 16;
constexpr uint32_t kChromaW = kWidth / 2;
constexpr uint32_t kChromaH = kHeight / 2;

// Deliberately padded row pitches: a decoder's planes are padded, and the upload
// path has to honour the stride rather than assume a tight plane.
constexpr uint32_t kLumaPad = 8;
constexpr uint32_t kChromaPad = 4;

struct D3DTestDevice {
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
};

// Same WARP-device construction as test_gpu_hdr_tonemap.cpp -- no real GPU
// needed, deterministic in CI.
D3DTestDevice CreateWarpDevice() {
    D3DTestDevice out;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL selected{};
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                         levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                         out.device.put(), &selected, out.context.put());
    EXPECT_TRUE(SUCCEEDED(hr));
    return out;
}

winrt::com_ptr<ID3D11Texture2D> CreateBgraTarget(ID3D11Device* device, uint32_t width, uint32_t height) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> tex;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, tex.put())));
    return tex;
}

// Tightly-packed BGRA readback of a render target.
std::vector<uint8_t> ReadBgra(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    winrt::com_ptr<ID3D11Texture2D> staging;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.put())));
    context->CopyResource(staging.get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    EXPECT_TRUE(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)));
    std::vector<uint8_t> out(static_cast<size_t>(desc.Width) * desc.Height * 4u);
    for (UINT row = 0; row < desc.Height; ++row) {
        std::memcpy(out.data() + static_cast<size_t>(row) * desc.Width * 4u,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch,
                    static_cast<size_t>(desc.Width) * 4u);
    }
    context->Unmap(staging.get(), 0);
    return out;
}

// --- synthetic source planes ------------------------------------------------
//
// Seeded the way probe_edit_playback's StepC/StepC2 seed theirs (a linear index
// times a small odd stride), sized so the 8-bit luma plane walks all 256 codes
// and the 10-bit luma plane walks the whole [0, 1020] range.

struct Planes8 {
    std::vector<uint8_t> y, u, v;
    uint32_t y_stride = 0;
    uint32_t c_stride = 0;
};

Planes8 MakePlanes8(uint32_t chroma_w, uint32_t chroma_h) {
    Planes8 p;
    p.y_stride = kWidth + kLumaPad;
    p.c_stride = chroma_w + kChromaPad;
    p.y.assign(static_cast<size_t>(p.y_stride) * kHeight, 0u);
    p.u.assign(static_cast<size_t>(p.c_stride) * chroma_h, 0u);
    p.v.assign(static_cast<size_t>(p.c_stride) * chroma_h, 0u);
    for (uint32_t r = 0; r < kHeight; ++r) {
        for (uint32_t c = 0; c < kWidth; ++c) {
            p.y[static_cast<size_t>(r) * p.y_stride + c] = static_cast<uint8_t>((r * kWidth + c) & 0xFFu);
        }
    }
    for (uint32_t r = 0; r < chroma_h; ++r) {
        for (uint32_t c = 0; c < chroma_w; ++c) {
            const uint32_t i = r * chroma_w + c;
            p.u[static_cast<size_t>(r) * p.c_stride + c] = static_cast<uint8_t>((i * 3u) & 0xFFu);
            p.v[static_cast<size_t>(r) * p.c_stride + c] = static_cast<uint8_t>((i * 7u + 5u) & 0xFFu);
        }
    }
    return p;
}

struct Planes10 {
    std::vector<uint16_t> y, u, v;
    uint32_t y_stride_bytes = 0;
    uint32_t c_stride_bytes = 0;
};

// `pq` picks codes that make sense as HDR10 limited-range codes (luma spanning
// 64..940, chroma inside 64..960); otherwise the planes walk the raw [0, 1023]
// range the SDR 10-bit path has to handle.
Planes10 MakePlanes10(bool pq) {
    Planes10 p;
    const uint32_t y_stride_samples = kWidth + kLumaPad;
    const uint32_t c_stride_samples = kChromaW + kChromaPad;
    p.y_stride_bytes = y_stride_samples * 2u;
    p.c_stride_bytes = c_stride_samples * 2u;
    p.y.assign(static_cast<size_t>(y_stride_samples) * kHeight, 0u);
    p.u.assign(static_cast<size_t>(c_stride_samples) * kChromaH, 0u);
    p.v.assign(static_cast<size_t>(c_stride_samples) * kChromaH, 0u);
    for (uint32_t r = 0; r < kHeight; ++r) {
        for (uint32_t c = 0; c < kWidth; ++c) {
            const uint32_t i = r * kWidth + c; // 0..255
            const uint32_t code = pq ? (64u + (i * 876u) / 255u) : ((i * 4u) & 1023u);
            p.y[static_cast<size_t>(r) * y_stride_samples + c] = static_cast<uint16_t>(code);
        }
    }
    for (uint32_t r = 0; r < kChromaH; ++r) {
        for (uint32_t c = 0; c < kChromaW; ++c) {
            const uint32_t i = r * kChromaW + c; // 0..63
            const uint32_t u_code = pq ? (128u + i * 12u) : ((i * 16u + 3u) & 1023u);
            const uint32_t v_code = pq ? (940u - i * 12u) : ((i * 16u + 11u) & 1023u);
            p.u[static_cast<size_t>(r) * c_stride_samples + c] = static_cast<uint16_t>(u_code);
            p.v[static_cast<size_t>(r) * c_stride_samples + c] = static_cast<uint16_t>(v_code);
        }
    }
    return p;
}

// Runs one frame through the converter and returns the tightly-packed BGRA.
std::vector<uint8_t> ConvertOnGpu(D3DTestDevice& d3d, EditFrameGpuConverter& converter, const RawDecodedVideoFrame& f,
                                  float peak_scale = 1.0f, bool linear_bt709 = false) {
    auto dst = CreateBgraTarget(d3d.device.get(), f.width, f.height);
    std::string err;
    EXPECT_TRUE(converter.Convert(f, dst.get(), peak_scale, err, linear_bt709)) << err;
    return ReadBgra(d3d.device.get(), d3d.context.get(), dst.get());
}

std::vector<uint8_t> ConvertOnGpu(D3DTestDevice& d3d, const RawDecodedVideoFrame& f, float peak_scale = 1.0f) {
    EditFrameGpuConverter converter;
    std::string err;
    EXPECT_TRUE(converter.Init(d3d.device.get(), d3d.context.get(), err)) << err;
    return ConvertOnGpu(d3d, converter, f, peak_scale);
}

void ExpectBgraNear(const std::vector<uint8_t>& gpu, const std::vector<uint8_t>& cpu, int tolerance, const char* what) {
    ASSERT_EQ(gpu.size(), cpu.size());
    for (uint32_t row = 0; row < kHeight; ++row) {
        for (uint32_t col = 0; col < kWidth; ++col) {
            const size_t i = (static_cast<size_t>(row) * kWidth + col) * 4u;
            for (int ch = 0; ch < 3; ++ch) { // B, G, R -- alpha is a constant 255
                EXPECT_NEAR(static_cast<int>(gpu[i + static_cast<size_t>(ch)]),
                            static_cast<int>(cpu[i + static_cast<size_t>(ch)]), tolerance)
                    << what << " at (" << col << "," << row << ") channel " << ch;
            }
            EXPECT_EQ(gpu[i + 3], 255u) << what << " alpha at (" << col << "," << row << ")";
        }
    }
}

// --- SDR: 4:2:0 8-bit -------------------------------------------------------

std::vector<uint8_t> Cpu420(const Planes8& p, MatrixCoefficients matrix, ColorRange range) {
    exosnap::engine::FullPlanarYuv420Frame src;
    src.y_plane = p.y.data();
    src.y_stride_bytes = p.y_stride;
    src.u_plane = p.u.data();
    src.u_stride_bytes = p.c_stride;
    src.v_plane = p.v.data();
    src.v_stride_bytes = p.c_stride;
    src.width = kWidth;
    src.height = kHeight;
    src.bits_per_sample = 8;
    exosnap::engine::YuvToBgraParams params{matrix, range};
    std::vector<uint8_t> out(static_cast<size_t>(kWidth) * kHeight * 4u);
    exosnap::engine::ConvertFullPlanarYuv420ToBgraScalar(src, params, out.data(), kWidth * 4u);
    return out;
}

RawDecodedVideoFrame Frame420P8(const Planes8& p, MatrixCoefficients matrix, ColorRange range) {
    RawDecodedVideoFrame f;
    f.width = kWidth;
    f.height = kHeight;
    f.format = DecodedPixelFormat::Yuv420P8;
    f.primaries = exosnap::engine::ColorPrimaries::Bt709;
    f.transfer = exosnap::engine::TransferCharacteristics::Bt709;
    f.y_stride_bytes = p.y_stride;
    f.u_stride_bytes = p.c_stride;
    f.v_stride_bytes = p.c_stride;
    f.y_plane = p.y.data();
    f.u_plane = p.u.data();
    f.v_plane = p.v.data();
    f.matrix = matrix;
    f.range = range;
    return f;
}

TEST(EditFrameGpuConverterTest, InitSucceedsAgainstRealDevice) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);
    ASSERT_NE(warp.context, nullptr);

    EditFrameGpuConverter converter;
    std::string err;
    EXPECT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;
}

TEST(EditFrameGpuConverterTest, Yuv420P8MatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kChromaW, kChromaH);
    const auto gpu = ConvertOnGpu(warp, Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited));
    ExpectBgraNear(gpu, Cpu420(p, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "420p8 bt709 limited");
}

TEST(EditFrameGpuConverterTest, Yuv420P8FullRangeMatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kChromaW, kChromaH);
    const auto gpu = ConvertOnGpu(warp, Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Full));
    ExpectBgraNear(gpu, Cpu420(p, MatrixCoefficients::Bt709, ColorRange::Full), 2, "420p8 bt709 full");
}

// The constant buffer must follow the clip's tagged matrix, not a hard-coded
// BT.709 -- the exact bug yuv_to_bgra.h exists to have fixed on the CPU side.
// One converter instance runs both matrices in a row, so this also proves the
// per-frame constant cache invalidates when the tag changes.
TEST(EditFrameGpuConverterTest, MatrixTagSelectsCoefficients) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kChromaW, kChromaH);
    EditFrameGpuConverter converter;
    std::string err;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;

    const auto gpu709 = ConvertOnGpu(warp, converter, Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited));
    const auto gpu601 = ConvertOnGpu(warp, converter, Frame420P8(p, MatrixCoefficients::Bt601, ColorRange::Limited));
    // ...and back again, to catch a cache that only ever updates once.
    const auto gpu709b = ConvertOnGpu(warp, converter, Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited));

    ExpectBgraNear(gpu709, Cpu420(p, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "420p8 bt709");
    ExpectBgraNear(gpu601, Cpu420(p, MatrixCoefficients::Bt601, ColorRange::Limited), 2, "420p8 bt601");
    ExpectBgraNear(gpu709b, Cpu420(p, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "420p8 bt709 again");
    EXPECT_NE(gpu709, gpu601) << "BT.601 and BT.709 must not render identically";
}

// --- SDR: 4:2:0 10-bit ------------------------------------------------------

std::vector<uint8_t> Cpu420_10(const Planes10& p, MatrixCoefficients matrix, ColorRange range) {
    exosnap::engine::FullPlanarYuv420Frame src;
    src.y_plane = reinterpret_cast<const uint8_t*>(p.y.data());
    src.y_stride_bytes = p.y_stride_bytes;
    src.u_plane = reinterpret_cast<const uint8_t*>(p.u.data());
    src.u_stride_bytes = p.c_stride_bytes;
    src.v_plane = reinterpret_cast<const uint8_t*>(p.v.data());
    src.v_stride_bytes = p.c_stride_bytes;
    src.width = kWidth;
    src.height = kHeight;
    src.bits_per_sample = 10;
    exosnap::engine::YuvToBgraParams params{matrix, range};
    std::vector<uint8_t> out(static_cast<size_t>(kWidth) * kHeight * 4u);
    exosnap::engine::ConvertFullPlanarYuv420ToBgraScalar(src, params, out.data(), kWidth * 4u);
    return out;
}

RawDecodedVideoFrame Frame420P10(const Planes10& p, MatrixCoefficients matrix, ColorRange range, bool is_pq) {
    RawDecodedVideoFrame f;
    f.width = kWidth;
    f.height = kHeight;
    f.format = DecodedPixelFormat::Yuv420P10;
    f.y_stride_bytes = p.y_stride_bytes;
    f.u_stride_bytes = p.c_stride_bytes;
    f.v_stride_bytes = p.c_stride_bytes;
    f.y_plane = reinterpret_cast<const uint8_t*>(p.y.data());
    f.u_plane = reinterpret_cast<const uint8_t*>(p.u.data());
    f.v_plane = reinterpret_cast<const uint8_t*>(p.v.data());
    f.is_pq_source = is_pq;
    f.matrix = matrix;
    f.range = range;
    return f;
}

TEST(EditFrameGpuConverterTest, Yuv420P10MatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/false);
    const auto gpu =
        ConvertOnGpu(warp, Frame420P10(p, MatrixCoefficients::Bt709, ColorRange::Limited, /*is_pq=*/false));
    ExpectBgraNear(gpu, Cpu420_10(p, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "420p10 bt709 limited");
}

TEST(EditFrameGpuConverterTest, Yuv420P10Bt601MatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/false);
    const auto gpu =
        ConvertOnGpu(warp, Frame420P10(p, MatrixCoefficients::Bt601, ColorRange::Limited, /*is_pq=*/false));
    ExpectBgraNear(gpu, Cpu420_10(p, MatrixCoefficients::Bt601, ColorRange::Limited), 2, "420p10 bt601 limited");
}

// The only 10-bit branch neither test above reaches: ComputeCoefs' full-range
// 10-bit scales are 255/1023 for BOTH luma and chroma, where limited range uses
// 255/876 and 255/896. A shader that hard-coded either the 8-bit full-range
// scales (1.0) or the limited-range 10-bit ones passes every other SDR test in
// this file and fails only here.
TEST(EditFrameGpuConverterTest, Yuv420P10FullRangeMatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/false);
    const auto gpuFull = ConvertOnGpu(warp, Frame420P10(p, MatrixCoefficients::Bt709, ColorRange::Full,
                                                        /*is_pq=*/false));
    ExpectBgraNear(gpuFull, Cpu420_10(p, MatrixCoefficients::Bt709, ColorRange::Full), 2, "420p10 bt709 full");

    // ...and the two ranges must not collapse to the same output, or the
    // comparison above would hold for a shader that ignored range entirely.
    const auto gpuLimited = ConvertOnGpu(warp, Frame420P10(p, MatrixCoefficients::Bt709, ColorRange::Limited,
                                                           /*is_pq=*/false));
    EXPECT_NE(gpuFull, gpuLimited) << "full and limited range 10-bit must not render identically";
}

// The SDR path's remaining two MatrixCoefficients values. Bt2020Ncl is only
// otherwise exercised on the PQ tone-map path (where the matrix constants are
// not even used the same way), and Unspecified must resolve to BT.709 -- the
// documented fallback in BOTH yuv_to_bgra.cpp and edit_frame_gpu_converter.cpp,
// so a shader table that dropped the fallback would silently render garbage for
// any clip whose container omits the tag.
TEST(EditFrameGpuConverterTest, Bt2020AndUnspecifiedMatricesMatchCpuReferenceOnTheSdrPath) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kChromaW, kChromaH);

    const auto gpu2020 = ConvertOnGpu(warp, Frame420P8(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited));
    ExpectBgraNear(gpu2020, Cpu420(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited), 2,
                   "420p8 bt2020ncl limited");

    const auto gpuUnspec = ConvertOnGpu(warp, Frame420P8(p, MatrixCoefficients::Unspecified, ColorRange::Limited));
    ExpectBgraNear(gpuUnspec, Cpu420(p, MatrixCoefficients::Unspecified, ColorRange::Limited), 2,
                   "420p8 unspecified limited");

    // Unspecified IS BT.709 by both implementations' documented fallback, and
    // BT.2020 must be a genuinely different matrix from it.
    const auto gpu709 = ConvertOnGpu(warp, Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited));
    EXPECT_EQ(gpuUnspec, gpu709) << "Unspecified must fall back to BT.709";
    EXPECT_NE(gpu2020, gpu709) << "BT.2020-NCL and BT.709 must not render identically";
}

// --- SDR: 4:4:4 8-bit -------------------------------------------------------

std::vector<uint8_t> Cpu444(const Planes8& p, MatrixCoefficients matrix, ColorRange range) {
    exosnap::engine::FullPlanar444Frame src;
    src.y_plane = p.y.data();
    src.y_stride_bytes = p.y_stride;
    src.u_plane = p.u.data();
    src.u_stride_bytes = p.c_stride;
    src.v_plane = p.v.data();
    src.v_stride_bytes = p.c_stride;
    src.width = kWidth;
    src.height = kHeight;
    exosnap::engine::YuvToBgraParams params{matrix, range};
    std::vector<uint8_t> out(static_cast<size_t>(kWidth) * kHeight * 4u);
    exosnap::engine::ConvertFullPlanar444ToBgraScalar(src, params, out.data(), kWidth * 4u);
    return out;
}

RawDecodedVideoFrame Frame444P8(const Planes8& p, MatrixCoefficients matrix, ColorRange range) {
    RawDecodedVideoFrame f = Frame420P8(p, matrix, range);
    f.format = DecodedPixelFormat::Yuv444P8;
    return f;
}

TEST(EditFrameGpuConverterTest, Yuv444P8MatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    // Full-resolution chroma planes -- the whole difference from the 4:2:0 case.
    const Planes8 p = MakePlanes8(kWidth, kHeight);
    const auto gpu = ConvertOnGpu(warp, Frame444P8(p, MatrixCoefficients::Bt709, ColorRange::Limited));
    ExpectBgraNear(gpu, Cpu444(p, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "444p8 bt709 limited");
}

TEST(EditFrameGpuConverterTest, Yuv444P8Bt601MatchesCpuReference) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kWidth, kHeight);
    const auto gpu = ConvertOnGpu(warp, Frame444P8(p, MatrixCoefficients::Bt601, ColorRange::Limited));
    ExpectBgraNear(gpu, Cpu444(p, MatrixCoefficients::Bt601, ColorRange::Limited), 2, "444p8 bt601 limited");
}

// A converter instance must survive a format switch (the plane textures change
// size AND element format between 4:2:0 8-bit and 4:4:4 8-bit / 10-bit).
TEST(EditFrameGpuConverterTest, SurvivesFormatSwitchOnOneInstance) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    EditFrameGpuConverter converter;
    std::string err;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;

    const Planes8 p420 = MakePlanes8(kChromaW, kChromaH);
    const Planes8 p444 = MakePlanes8(kWidth, kHeight);
    const Planes10 p10 = MakePlanes10(/*pq=*/false);

    const auto gpu420 = ConvertOnGpu(warp, converter, Frame420P8(p420, MatrixCoefficients::Bt709, ColorRange::Limited));
    const auto gpu444 = ConvertOnGpu(warp, converter, Frame444P8(p444, MatrixCoefficients::Bt709, ColorRange::Limited));
    const auto gpu10 = ConvertOnGpu(warp, converter,
                                    Frame420P10(p10, MatrixCoefficients::Bt709, ColorRange::Limited, /*is_pq=*/false));
    const auto gpu420b =
        ConvertOnGpu(warp, converter, Frame420P8(p420, MatrixCoefficients::Bt709, ColorRange::Limited));

    ExpectBgraNear(gpu420, Cpu420(p420, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "switch 420p8");
    ExpectBgraNear(gpu444, Cpu444(p444, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "switch 444p8");
    ExpectBgraNear(gpu10, Cpu420_10(p10, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "switch 420p10");
    ExpectBgraNear(gpu420b, Cpu420(p420, MatrixCoefficients::Bt709, ColorRange::Limited), 2, "switch back to 420p8");
}

// --- HDR10 PQ ---------------------------------------------------------------

// The exact (non-tabulated) monitoring chain, applied per pixel with the same
// 4:2:0 chroma addressing the shader uses.
std::vector<uint8_t> CpuPqExact(const Planes10& p, float peak_scale) {
    const uint32_t y_stride_samples = p.y_stride_bytes / 2u;
    const uint32_t c_stride_samples = p.c_stride_bytes / 2u;
    std::vector<uint8_t> out(static_cast<size_t>(kWidth) * kHeight * 4u);
    for (uint32_t row = 0; row < kHeight; ++row) {
        for (uint32_t col = 0; col < kWidth; ++col) {
            const uint16_t y10 = p.y[static_cast<size_t>(row) * y_stride_samples + col];
            const uint16_t cb10 = p.u[static_cast<size_t>(row / 2u) * c_stride_samples + col / 2u];
            const uint16_t cr10 = p.v[static_cast<size_t>(row / 2u) * c_stride_samples + col / 2u];
            const exosnap::engine::MonitorBgr bgr =
                exosnap::engine::P010PqPixelToMonitorBgr(y10, cb10, cr10, peak_scale);
            uint8_t* px = out.data() + (static_cast<size_t>(row) * kWidth + col) * 4u;
            px[0] = bgr.b;
            px[1] = bgr.g;
            px[2] = bgr.r;
            px[3] = 255u;
        }
    }
    return out;
}

TEST(EditFrameGpuConverterTest, PqSourceMatchesCpuReferenceAtDisplayPeak) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/true);
    // 12.5 == 1000 cd/m^2 / 80 cd/m^2 reference white.
    constexpr float kPeak1000 = 12.5f;
    const auto gpu = ConvertOnGpu(
        warp, Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/true), kPeak1000);
    ExpectBgraNear(gpu, CpuPqExact(p, kPeak1000), 2, "pq peak 12.5");
}

TEST(EditFrameGpuConverterTest, SemiplanarFramesMatchPlanarAcrossFormatSwitches) {
    auto warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);
    EditFrameGpuConverter converter;
    std::string error;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), error)) << error;

    const auto p8 = MakePlanes8(kChromaW, kChromaH);
    std::vector<uint8_t> nv12_uv(p8.u.size() * 2);
    for (size_t i = 0; i < p8.u.size(); ++i) {
        nv12_uv[2 * i] = p8.u[i];
        nv12_uv[2 * i + 1] = p8.v[i];
    }
    auto planar8 = Frame420P8(p8, MatrixCoefficients::Bt709, ColorRange::Full);
    planar8.primaries = exosnap::engine::ColorPrimaries::Bt709;
    planar8.transfer = exosnap::engine::TransferCharacteristics::Bt709;
    auto nv12 = planar8;
    nv12.format = DecodedPixelFormat::Nv12;
    nv12.u_plane = nv12_uv.data();
    nv12.u_stride_bytes *= 2;
    nv12.v_plane = nullptr;
    nv12.v_stride_bytes = 0;
    const auto expected8 = ConvertOnGpu(warp, converter, planar8);
    EXPECT_EQ(ConvertOnGpu(warp, converter, nv12), expected8);
    const auto expected_linear = ConvertOnGpu(warp, converter, planar8, 1.0f, true);
    EXPECT_NE(expected_linear, expected8);
    EXPECT_EQ(ConvertOnGpu(warp, converter, nv12, 1.0f, true), expected_linear);

    for (const bool pq : {false, true}) {
        const auto p10 = MakePlanes10(pq);
        std::vector<uint16_t> p010_y(p10.y.size());
        std::vector<uint16_t> p010_uv(p10.u.size() * 2);
        for (size_t i = 0; i < p10.y.size(); ++i)
            p010_y[i] = static_cast<uint16_t>((p10.y[i] << 6) | 63);
        for (size_t i = 0; i < p10.u.size(); ++i) {
            p010_uv[2 * i] = static_cast<uint16_t>((p10.u[i] << 6) | 63);
            p010_uv[2 * i + 1] = static_cast<uint16_t>((p10.v[i] << 6) | 63);
        }
        const auto planar10 = Frame420P10(p10, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, pq);
        auto p010 = planar10;
        p010.format = DecodedPixelFormat::P010;
        p010.y_plane = reinterpret_cast<const uint8_t*>(p010_y.data());
        p010.u_plane = reinterpret_cast<const uint8_t*>(p010_uv.data());
        p010.u_stride_bytes *= 2;
        p010.v_plane = nullptr;
        p010.v_stride_bytes = 0;
        const auto expected10 = ConvertOnGpu(warp, converter, planar10, 12.5f);
        EXPECT_EQ(ConvertOnGpu(warp, converter, p010, 12.5f), expected10) << "PQ=" << pq;
    }
    EXPECT_EQ(ConvertOnGpu(warp, converter, planar8), expected8);
}

TEST(EditFrameGpuConverterTest, PqSourceMatchesCpuReferenceAtReferenceWhitePeak) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/true);
    constexpr float kPeak80 = 1.0f;
    const auto gpu =
        ConvertOnGpu(warp, Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/true), kPeak80);
    ExpectBgraNear(gpu, CpuPqExact(p, kPeak80), 2, "pq peak 1.0");
}

// peak_scale must actually reach the shader: at a 1000-nit peak the highlights
// roll off, at reference white they clip, so the two renders cannot be equal.
TEST(EditFrameGpuConverterTest, PqPeakScaleChangesOutput) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/true);
    EditFrameGpuConverter converter;
    std::string err;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;

    const auto f = Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/true);
    const auto gpu1 = ConvertOnGpu(warp, converter, f, 1.0f);
    const auto gpu12 = ConvertOnGpu(warp, converter, f, 12.5f);
    EXPECT_NE(gpu1, gpu12) << "the display peak must change the tone-map result";
}

// The same 10-bit planes rendered with and without is_pq_source must differ:
// the PQ path is a different chain, not a re-parameterised matrix.
TEST(EditFrameGpuConverterTest, PqFlagSelectsToneMapPath) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/true);
    EditFrameGpuConverter converter;
    std::string err;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;

    const auto sdr = ConvertOnGpu(
        warp, converter, Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/false), 12.5f);
    const auto hdr = ConvertOnGpu(
        warp, converter, Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/true), 12.5f);
    EXPECT_NE(sdr, hdr) << "is_pq_source must select the tone-map shader";
}

// Cross-check against the SHIPPING CPU converter (the one the editor used before
// this render path existed), not just the exact reference above.
//
// P010PqMonitorConverter samples the same chain into 1024-entry tables, and
// hdr_preview.h only promises it matches the exact chain "within table
// quantisation". That error is large in places -- the tables are indexed by
// normalised PQ linear luminance, where the bottom few entries span the whole
// identity part of the tone-map curve -- so a fixed tolerance here would either
// be meaninglessly loose or fail on the table, not on the shader.
//
// The bound is therefore self-calibrating: the shader may differ from the
// shipping converter by as much as the exact chain does, plus the same +-2
// rounding allowance used everywhere else. That still catches every error worth
// catching (swapped channels, a wrong matrix, a missing transfer stage all move
// output by tens of codes) without asserting anything about the table.
TEST(EditFrameGpuConverterTest, PqSourceAgreesWithShippingCpuConverterWithinTableError) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes10 p = MakePlanes10(/*pq=*/true);
    constexpr float kPeak1000 = 12.5f;
    const auto gpu = ConvertOnGpu(
        warp, Frame420P10(p, MatrixCoefficients::Bt2020Ncl, ColorRange::Limited, /*is_pq=*/true), kPeak1000);
    const auto exact = CpuPqExact(p, kPeak1000);

    exosnap::engine::FullPlanarYuv420Frame src;
    src.y_plane = reinterpret_cast<const uint8_t*>(p.y.data());
    src.y_stride_bytes = p.y_stride_bytes;
    src.u_plane = reinterpret_cast<const uint8_t*>(p.u.data());
    src.u_stride_bytes = p.c_stride_bytes;
    src.v_plane = reinterpret_cast<const uint8_t*>(p.v.data());
    src.v_stride_bytes = p.c_stride_bytes;
    src.width = kWidth;
    src.height = kHeight;
    src.bits_per_sample = 10;
    std::vector<uint8_t> lut(static_cast<size_t>(kWidth) * kHeight * 4u);
    exosnap::engine::P010PqMonitorConverter(kPeak1000).Convert(src, lut.data(), kWidth * 4u);

    ASSERT_EQ(gpu.size(), lut.size());
    for (uint32_t row = 0; row < kHeight; ++row) {
        for (uint32_t col = 0; col < kWidth; ++col) {
            const size_t i = (static_cast<size_t>(row) * kWidth + col) * 4u;
            for (int ch = 0; ch < 3; ++ch) {
                const size_t k = i + static_cast<size_t>(ch);
                const int table_error = std::abs(static_cast<int>(exact[k]) - static_cast<int>(lut[k]));
                const int gpu_error = std::abs(static_cast<int>(gpu[k]) - static_cast<int>(lut[k]));
                EXPECT_LE(gpu_error, table_error + 2)
                    << "pq vs shipping LUT converter at (" << col << "," << row << ") channel " << ch;
            }
        }
    }
}

// --- guards -----------------------------------------------------------------

TEST(EditFrameGpuConverterTest, ConvertRejectsInvalidArguments) {
    D3DTestDevice warp = CreateWarpDevice();
    ASSERT_NE(warp.device, nullptr);

    const Planes8 p = MakePlanes8(kChromaW, kChromaH);
    auto dst = CreateBgraTarget(warp.device.get(), kWidth, kHeight);

    EditFrameGpuConverter uninitialized;
    std::string err;
    EXPECT_FALSE(
        uninitialized.Convert(Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited), dst.get(), 1.0f, err));
    EXPECT_FALSE(err.empty());

    EditFrameGpuConverter converter;
    ASSERT_TRUE(converter.Init(warp.device.get(), warp.context.get(), err)) << err;
    EXPECT_FALSE(converter.Convert(Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited), nullptr, 1.0f, err));

    RawDecodedVideoFrame no_planes = Frame420P8(p, MatrixCoefficients::Bt709, ColorRange::Limited);
    no_planes.u_plane = nullptr;
    EXPECT_FALSE(converter.Convert(no_planes, dst.get(), 1.0f, err));
}

TEST(EditTimelineCompositor, LinearCrossfadeEndpointsMidpointAndBoundedResources) {
    using namespace exosnap::engine;
    auto warp = CreateWarpDevice();
    auto red = MakePlanes8(kChromaW, kChromaH);
    auto blue = red;
    std::fill(red.y.begin(), red.y.end(), 63);
    std::fill(red.u.begin(), red.u.end(), 102);
    std::fill(red.v.begin(), red.v.end(), 240);
    std::fill(blue.y.begin(), blue.y.end(), 32);
    std::fill(blue.u.begin(), blue.u.end(), 240);
    std::fill(blue.v.begin(), blue.v.end(), 118);
    EditTimelineCompositor compositor;
    std::string error;
    ASSERT_TRUE(compositor.Init(warp.device.get(), warp.context.get(), {32, 16}, error)) << error;
    std::array<TimelineVideoLayer, 2> layers{{{Frame420P8(red, MatrixCoefficients::Bt709, ColorRange::Limited), 1},
                                              {Frame420P8(blue, MatrixCoefficients::Bt709, ColorRange::Limited), 0}}};
    D3D11_BLEND_DESC masked{};
    winrt::com_ptr<ID3D11BlendState> blend;
    ASSERT_TRUE(SUCCEEDED(warp.device->CreateBlendState(&masked, blend.put())));
    warp.context->OMSetBlendState(blend.get(), nullptr, 0xffffffff);
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.ScissorEnable = TRUE;
    winrt::com_ptr<ID3D11RasterizerState> scissor;
    ASSERT_TRUE(SUCCEEDED(warp.device->CreateRasterizerState(&raster, scissor.put())));
    warp.context->RSSetState(scissor.get());
    RECT empty{};
    warp.context->RSSetScissorRects(1, &empty);
    ASSERT_TRUE(compositor.Compose(layers, error)) << error;
    const auto before = ReadBgra(warp.device.get(), warp.context.get(), compositor.Result());
    layers[0].weight = 0;
    layers[1].weight = 1;
    ASSERT_TRUE(compositor.Compose(layers, error)) << error;
    const auto after = ReadBgra(warp.device.get(), warp.context.get(), compositor.Result());
    const size_t center = (8 * 32 + 16) * 4;
    EXPECT_GT(before[center + 2], 250);
    EXPECT_LT(before[center], 3);
    EXPECT_GT(after[center], 250);
    EXPECT_LT(after[center + 2], 3);
    layers[0].weight = layers[1].weight = 0.5;
    const auto creations = compositor.TextureCreations();
    const auto surfaces = ReadGpuSurfaceUsage(GpuSurfaceOwner::Editor);
    for (int i = 0; i < 120; ++i)
        ASSERT_TRUE(compositor.Compose(layers, error)) << error;
    EXPECT_EQ(compositor.TextureCreations(), creations);
    EXPECT_EQ(ReadGpuSurfaceUsage(GpuSurfaceOwner::Editor).surfaces, surfaces.surfaces);
    EXPECT_EQ(ReadGpuSurfaceUsage(GpuSurfaceOwner::Editor).bytes, surfaces.bytes);
    std::cout << "timeline GPU inventory: surfaces=" << surfaces.surfaces << " logical_bytes=" << surfaces.bytes
              << '\n';
    const auto middle = ReadBgra(warp.device.get(), warp.context.get(), compositor.Result());
    for (size_t channel = 0; channel < 3; ++channel) {
        const float expected = LinearToBt709((Bt709ToLinear(before[center + channel] / 255.0f) +
                                              Bt709ToLinear(after[center + channel] / 255.0f)) *
                                             0.5f) *
                               255;
        EXPECT_NEAR(middle[center + channel], expected, 2);
        EXPECT_EQ(middle[channel], 0);
    }
    D3D11_TEXTURE2D_DESC description{};
    compositor.Result()->GetDesc(&description);
    EXPECT_EQ(description.Width, 32u);
    EXPECT_EQ(description.Height, 16u);
    layers[0].frame.transfer = static_cast<TransferCharacteristics>(13);
    EXPECT_FALSE(compositor.Compose(layers, error));
    EXPECT_FALSE(error.empty());
    EditTimelineCompositor failed;
    EXPECT_FALSE(failed.Init(warp.device.get(), warp.context.get(), {65536, 2}, error));
    EXPECT_FALSE(failed.Compose({}, error));
    ASSERT_TRUE(failed.Init(warp.device.get(), warp.context.get(), {32, 16}, error));
    EXPECT_TRUE(failed.Compose({}, error));
}

// Known-pixel fixture for layered composition: every source is a solid colour,
// so each expectation is the source-over equation evaluated in linear light on
// the single-layer reference codes.
class TimelineLayerComposition : public ::testing::Test {
  protected:
    using Layer = exosnap::engine::TimelineVideoLayer;
    static constexpr size_t kCenter = (8 * 16 + 8) * 4;

    void SetUp() override {
        warp_ = CreateWarpDevice();
        red_ = Solid(63, 102, 240);
        blue_ = Solid(32, 240, 118);
        green_ = Solid(173, 42, 26);
        gray_ = Solid(126, 128, 128);
        std::string error;
        ASSERT_TRUE(compositor_.Init(warp_.device.get(), warp_.context.get(), {16, 16}, error)) << error;
    }
    static Planes8 Solid(uint8_t y, uint8_t u, uint8_t v) {
        auto planes = MakePlanes8(kChromaW, kChromaH);
        std::fill(planes.y.begin(), planes.y.end(), y);
        std::fill(planes.u.begin(), planes.u.end(), u);
        std::fill(planes.v.begin(), planes.v.end(), v);
        return planes;
    }
    static Layer Make(const Planes8& planes, double weight, double opacity, uint32_t layer) {
        return {Frame420P8(planes, MatrixCoefficients::Bt709, ColorRange::Limited), weight, opacity, layer};
    }
    std::vector<uint8_t> Compose(std::vector<Layer> layers) {
        std::string error;
        EXPECT_TRUE(compositor_.Compose(layers, error)) << error;
        return ReadBgra(warp_.device.get(), warp_.context.get(), compositor_.Result());
    }
    // Linear light of each BGR channel at the centre pixel.
    std::array<float, 3> Linear(const std::vector<uint8_t>& pixels, size_t at = kCenter) {
        return {exosnap::engine::Bt709ToLinear(pixels[at] / 255.0f),
                exosnap::engine::Bt709ToLinear(pixels[at + 1] / 255.0f),
                exosnap::engine::Bt709ToLinear(pixels[at + 2] / 255.0f)};
    }
    std::array<float, 3> Reference(const Planes8& planes) {
        return Linear(Compose({Make(planes, 1, 1, 0)}));
    }
    static void ExpectLinear(const std::vector<uint8_t>& pixels, const std::array<float, 3>& linear,
                             size_t at = kCenter) {
        for (size_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(pixels[at + channel], exosnap::engine::LinearToBt709(linear[channel]) * 255, 2)
                << "channel " << channel;
    }
    static std::array<float, 3> Over(const std::array<float, 3>& top, float alpha, const std::array<float, 3>& below) {
        return {top[0] * alpha + below[0] * (1 - alpha), top[1] * alpha + below[1] * (1 - alpha),
                top[2] * alpha + below[2] * (1 - alpha)};
    }

    D3DTestDevice warp_;
    Planes8 red_, blue_, green_, gray_;
    exosnap::engine::EditTimelineCompositor compositor_;
};

TEST_F(TimelineLayerComposition, TransformMovesScaledCoverageAndPreservesIdentity) {
    const auto lower = Make(blue_, 1, 1, 0);
    auto upper = Make(red_, 1, 1, 1);
    upper.transform = {0.25, 0, 0.5, 90};
    const auto image = Compose({lower, upper});
    ExpectLinear(image, Reference(red_), (8 * 16 + 12) * 4);
    ExpectLinear(image, Reference(blue_), (8 * 16 + 2) * 4);
    upper.transform.scale = 0;
    std::string error;
    EXPECT_FALSE(compositor_.Compose(std::vector<Layer>{upper}, error));
}
TEST_F(TimelineLayerComposition, OpaqueSingleSourceMatchesTheConverter) {
    const auto composed = Compose({Make(red_, 1, 1, 0)});
    const auto direct = ConvertOnGpu(warp_, Frame420P8(red_, MatrixCoefficients::Bt709, ColorRange::Limited));
    for (size_t channel = 0; channel < 3; ++channel)
        EXPECT_NEAR(composed[kCenter + channel], direct[kCenter + channel], 2);
}

TEST_F(TimelineLayerComposition, OpacityAndFadesComposeOverBlackAndOverALowerTrack) {
    const auto red = Reference(red_);
    const auto blue = Reference(blue_);
    const std::array<float, 3> black{};
    ExpectLinear(Compose({Make(red_, 1, 0.5, 0)}), Over(red, 0.5f, black));
    ExpectLinear(Compose({Make(blue_, 1, 1, 0), Make(red_, 1, 0.5, 1)}), Over(red, 0.5f, blue));
    // A fade-out is an opacity ramp: with no lower track it reaches black, over a
    // lower track it reveals that track instead of adding to it.
    ExpectLinear(Compose({Make(red_, 1, 0.25, 0)}), Over(red, 0.25f, black));
    ExpectLinear(Compose({Make(blue_, 1, 1, 0), Make(red_, 1, 0.25, 1)}), Over(red, 0.25f, blue));
    ExpectLinear(Compose({Make(blue_, 1, 1, 0), Make(red_, 1, 0, 1)}), blue);
}

TEST_F(TimelineLayerComposition, DisabledJunctionEndpointRetainsCoverageOverBlackAndALowerTrack) {
    using namespace exosnap::engine;
    const auto red = Reference(red_);
    const auto blue = Reference(blue_);
    const auto green = Reference(green_);
    for (const bool disable_incoming : {false, true}) {
        for (const bool lower_visible : {false, true}) {
            TimelineSnapshot snapshot;
            snapshot.duration_us = 3'000'000;
            snapshot.tracks = {{1, false}, {2, false}};
            snapshot.clips = {{1, 1, 0, false, 0, 0, 2'000'000},
                              {2, 2, 0, false, 1'000'000, 0, 2'000'000},
                              {3, 3, 0, false, 0, 0, 3'000'000}};
            snapshot.clips[0].track = snapshot.clips[1].track = 1;
            snapshot.clips[2].track = 2;
            snapshot.clips[disable_incoming ? 1 : 0].enabled = false;
            snapshot.clips[2].enabled = lower_visible;
            snapshot.junctions = {{1, 1, 1, 2, JunctionKind::Crossfade, 1'000'000, 2'000'000}};
            const auto evaluation = EvaluateTimeline(snapshot, 1'500'000);
            ASSERT_TRUE(evaluation.error.empty()) << evaluation.error;
            ASSERT_EQ(evaluation.video_layers.size(), lower_visible ? 2u : 1u);
            ASSERT_EQ(evaluation.video_layers.back().contributions.size(), 1u);
            EXPECT_DOUBLE_EQ(evaluation.video_layers.back().contributions.front().weight, 0.5);
            std::vector<Layer> layers;
            for (size_t index = 0; index < evaluation.video_layers.size(); ++index) {
                for (const auto& contribution : evaluation.video_layers[index].contributions) {
                    const auto& planes = contribution.asset == 1 ? red_ : contribution.asset == 2 ? blue_ : green_;
                    layers.push_back(
                        Make(planes, contribution.weight, contribution.opacity, static_cast<uint32_t>(index)));
                }
            }
            const std::array<float, 3> black{};
            ExpectLinear(Compose(std::move(layers)),
                         Over(disable_incoming ? red : blue, 0.5f, lower_visible ? green : black));
        }
    }
}

TEST_F(TimelineLayerComposition, CrossfadeOfIdenticalImagesNeverDarkens) {
    const auto gray = Reference(gray_);
    const auto red = Reference(red_);
    for (const double progress : {0.1, 0.25, 0.5, 0.75, 0.9}) {
        ExpectLinear(Compose({Make(gray_, 1 - progress, 1, 0), Make(gray_, progress, 1, 0)}), gray);
        ExpectLinear(Compose({Make(red_, 1 - progress, 1, 0), Make(red_, progress, 1, 0)}), red);
    }
}

TEST_F(TimelineLayerComposition, CrossfadeUnderAnIndependentlyVisibleTrack) {
    const auto red = Reference(red_);
    const auto blue = Reference(blue_);
    const auto green = Reference(green_);
    const std::array<float, 3> crossfade{(red[0] + blue[0]) / 2, (red[1] + blue[1]) / 2, (red[2] + blue[2]) / 2};
    ExpectLinear(Compose({Make(red_, 0.5, 1, 0), Make(blue_, 0.5, 1, 0), Make(green_, 1, 0.5, 1)}),
                 Over(green, 0.5f, crossfade));
}

TEST_F(TimelineLayerComposition, ThreeTracksCompositeBackToFrontAndFollowReorder) {
    const auto red = Reference(red_);
    const auto blue = Reference(blue_);
    const auto gray = Reference(gray_);
    ExpectLinear(Compose({Make(gray_, 1, 0.5, 2), Make(red_, 1, 1, 0), Make(blue_, 1, 0.5, 1)}),
                 Over(gray, 0.5f, Over(blue, 0.5f, red)));
    // The same sources with blue moved to the front.
    ExpectLinear(Compose({Make(gray_, 1, 0.5, 1), Make(red_, 1, 1, 0), Make(blue_, 1, 0.5, 2)}),
                 Over(blue, 0.5f, Over(gray, 0.5f, red)));
    // An opaque front track hides everything behind it.
    ExpectLinear(Compose({Make(red_, 1, 1, 0), Make(gray_, 1, 1, 1), Make(blue_, 1, 1, 2)}), blue);
}

TEST_F(TimelineLayerComposition, LetterboxBandsOfAnUpperTrackRevealTheLowerTrack) {
    const auto red = Reference(red_);
    auto narrow = Make(blue_, 1, 1, 1);
    narrow.frame.width = kWidth / 2;
    const auto pixels = Compose({Make(red_, 1, 1, 0), narrow});
    ExpectLinear(pixels, red, 0);
    ExpectLinear(pixels, Reference(blue_));
}

TEST_F(TimelineLayerComposition, EmptyCompositionIsBlackAndInvalidLayeringIsRefused) {
    const auto black = Compose({});
    EXPECT_EQ(black[kCenter], 0);
    EXPECT_EQ(black[kCenter + 1], 0);
    EXPECT_EQ(black[kCenter + 2], 0);
    EXPECT_EQ(black[kCenter + 3], 255);
    std::string error;
    const std::vector<Layer> three_in_one{Make(red_, 0.5, 1, 0), Make(blue_, 0.25, 1, 0), Make(gray_, 0.25, 1, 0)};
    EXPECT_FALSE(compositor_.Compose(three_in_one, error));
    const std::vector<Layer> not_complementary{Make(red_, 0.5, 1, 0), Make(blue_, 0.25, 1, 0)};
    EXPECT_FALSE(compositor_.Compose(not_complementary, error));
    const std::vector<Layer> bad_opacity{Make(red_, 1, 1.5, 0)};
    EXPECT_FALSE(compositor_.Compose(bad_opacity, error));
    std::vector<Layer> too_many;
    for (uint32_t layer = 0; layer <= exosnap::engine::kMaxTimelineVideoSources; ++layer)
        too_many.push_back(Make(red_, 1, 1, layer));
    EXPECT_FALSE(compositor_.Compose(too_many, error));
}

TEST_F(TimelineLayerComposition, EightAdmittedLayersReuseBoundedSurfaces) {
    std::vector<Layer> layers;
    for (uint32_t layer = 0; layer < exosnap::engine::kMaxTimelineVideoSources; ++layer)
        layers.push_back(Make(layer % 2 ? red_ : blue_, 1, 0.5, layer));
    Compose(layers);
    const auto creations = compositor_.TextureCreations();
    const auto surfaces = exosnap::engine::ReadGpuSurfaceUsage(exosnap::engine::GpuSurfaceOwner::Editor);
    for (int i = 0; i < 30; ++i)
        Compose(layers);
    EXPECT_EQ(compositor_.TextureCreations(), creations);
    EXPECT_EQ(exosnap::engine::ReadGpuSurfaceUsage(exosnap::engine::GpuSurfaceOwner::Editor).surfaces,
              surfaces.surfaces);
    // Fewer layers on a later frame reuse the same surfaces instead of creating more.
    Compose({Make(red_, 1, 1, 0)});
    EXPECT_EQ(compositor_.TextureCreations(), creations);
}

} // namespace
