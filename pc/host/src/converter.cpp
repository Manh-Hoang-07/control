#include "converter.h"

#include <d3d11_1.h>

#include "log.h"

namespace rd {

bool VideoConverter::init(ID3D11Device* device, ID3D11DeviceContext* context, int inW, int inH, int outW, int outH,
                          int fps) {
    device_ = device;
    outW_ = outW;
    outH_ = outH;
    inputViews_.clear();
    outputViews_.clear();

    HRESULT hr = device_.As(&videoDevice_);
    if (SUCCEEDED(hr)) {
        ComPtr<ID3D11DeviceContext> ctx(context);
        hr = ctx.As(&videoContext_);
    }
    if (FAILED(hr)) {
        log("GPU không hỗ trợ D3D11 Video API: {}", rd::hr(hr));
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = static_cast<UINT>(inW);
    cd.InputHeight = static_cast<UINT>(inH);
    cd.OutputWidth = static_cast<UINT>(outW);
    cd.OutputHeight = static_cast<UINT>(outH);
    cd.InputFrameRate = {static_cast<UINT>(fps), 1};
    cd.OutputFrameRate = {static_cast<UINT>(fps), 1};
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    hr = videoDevice_->CreateVideoProcessorEnumerator(&cd, enumerator_.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) hr = videoDevice_->CreateVideoProcessor(enumerator_.Get(), 0, processor_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        log("Tạo Video Processor lỗi {}", rd::hr(hr));
        return false;
    }

    // RGB full range (màn hình) -> YCbCr BT.709 studio range (chuẩn video HD).
    ComPtr<ID3D11VideoContext1> vc1;
    if (SUCCEEDED(videoContext_.As(&vc1))) {
        vc1->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
        in.RGB_Range = 0;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
        out.YCbCr_Matrix = 1;
        out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &in);
        videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &out);
    }

    videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    const RECT src{0, 0, inW, inH};
    const RECT dst{0, 0, outW, outH};
    videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &src);
    videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &dst);
    videoContext_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &dst);
    return true;
}

ComPtr<ID3D11Texture2D> VideoConverter::createOutputTexture() {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(outW_);
    td.Height = static_cast<UINT>(outH_);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) log("Tạo texture NV12 lỗi {}", rd::hr(hr));
    return tex;
}

bool VideoConverter::convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12) {
    auto& in = inputViews_[bgra];
    if (!in) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        HRESULT hr = videoDevice_->CreateVideoProcessorInputView(bgra, enumerator_.Get(), &d, &in);
        if (FAILED(hr)) {
            log("CreateVideoProcessorInputView lỗi {}", rd::hr(hr));
            inputViews_.erase(bgra);
            return false;
        }
    }
    auto& out = outputViews_[nv12];
    if (!out) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        HRESULT hr = videoDevice_->CreateVideoProcessorOutputView(nv12, enumerator_.Get(), &d, &out);
        if (FAILED(hr)) {
            log("CreateVideoProcessorOutputView lỗi {}", rd::hr(hr));
            outputViews_.erase(nv12);
            return false;
        }
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in.Get();
    HRESULT hr = videoContext_->VideoProcessorBlt(processor_.Get(), out.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        log("VideoProcessorBlt lỗi {}", rd::hr(hr));
        return false;
    }
    return true;
}

}  // namespace rd
