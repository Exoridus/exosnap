#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <array>
#include <d3d11.h>
#include <memory>
#include <winrt/base.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace exosnap::engine {

struct D3D11DecodedPlanes {
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::com_ptr<ID3D11ShaderResourceView> y;
    winrt::com_ptr<ID3D11ShaderResourceView> uv;
    D3D11_TEXTURE2D_DESC desc{};
};

class D3D11FrameTransfer {
  public:
    explicit D3D11FrameTransfer(ID3D11Device* device);
    [[nodiscard]] ID3D11Device* Device() const noexcept {
        return device_.get();
    }
    [[nodiscard]] std::shared_ptr<D3D11DecodedPlanes> Copy(const AVFrame* frame);
    void Clear();

  private:
    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    // The cursor can retain its current frame and one future frame while a caller holds the previous frame.
    std::array<std::shared_ptr<D3D11DecodedPlanes>, 3> slots_;
    bool unavailable_ = false;
};

// Selects D3D11 only for nominal formats whose hardware readback we can
// normalize. Otherwise selects an offered software format, or NONE if absent.
[[nodiscard]] AVPixelFormat SelectSupportedDecodeFormat(AVPixelFormat software_format, const AVPixelFormat* offered,
                                                        bool enable_hardware) noexcept;

// True for the two hardware readback pixel formats DeinterleaveHwReadbackFrame
// accepts. 4:4:4 hardware readback is deliberately not supported here yet --
// the design doc's "Not yet verified" note requires confirming the exact
// DXGI surface layout on real hardware before this grows a third format.
[[nodiscard]] bool IsSupportedHwReadbackFormat(int av_pix_fmt) noexcept;

// Converts a semi-planar hardware readback frame (`src`, already transferred
// to system memory) into a freshly allocated, fully-planar AVFrame matching
// AV_PIX_FMT_YUV420P (from NV12) or AV_PIX_FMT_YUV420P10LE (from P010LE,
// every sample rescaled from P010's <<6 left-justified range down to a plain
// 10-bit code). Returns nullptr when `src` is null, its format is not one
// IsSupportedHwReadbackFormat accepts, its dimensions are non-positive, or
// allocation fails. The caller owns the result (av_frame_free).
[[nodiscard]] AVFrame* DeinterleaveHwReadbackFrame(const AVFrame* src);

} // namespace exosnap::engine
