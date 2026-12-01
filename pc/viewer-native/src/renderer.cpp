#include "renderer.h"

#include <algorithm>

#include "util.h"

using Microsoft::WRL::ComPtr;

namespace rv {

bool Renderer::init(HWND hwnd) {
    std::lock_guard lock(mutex_);
    hwnd_ = hwnd;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2, D3D11_SDK_VERSION,
                                   &device_, &got, &context_);
    if (FAILED(hr)) {
        log("D3D11CreateDevice thất bại (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);
    if (FAILED(device_.As(&videoDevice_)) || FAILED(context_.As(&videoContext_))) {
        log("GPU không hỗ trợ D3D11 Video Processor");
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    device_.As(&dxgiDevice);
    dxgiDevice->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));

    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5))) {
        BOOL allow = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
            tearing_ = allow != FALSE;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    bufW_ = std::max<LONG>(rc.right - rc.left, 16);
    bufH_ = std::max<LONG>(rc.bottom - rc.top, 16);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = static_cast<UINT>(bufW_);
    sd.Height = static_cast<UINT>(bufH_);
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    hr = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &sd, nullptr, nullptr, &swap_);
    if (FAILED(hr)) {
        log("CreateSwapChainForHwnd thất bại (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    return true;
}

void Renderer::shutdown() {
    std::lock_guard lock(mutex_);
    processor_.Reset();
    enumerator_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    swap_.Reset();
    context_.Reset();
    device_.Reset();
}

void Renderer::resize(int width, int height) {
    std::lock_guard lock(mutex_);
    if (!swap_ || width <= 0 || height <= 0 || (width == bufW_ && height == bufH_)) return;
    HRESULT hr = swap_->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN,
                                      tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    if (FAILED(hr)) {
        log("ResizeBuffers thất bại (0x%08lx)", static_cast<unsigned long>(hr));
        return;
    }
    bufW_ = width;
    bufH_ = height;
}

RECT Renderer::computeRect(int cw, int ch) const {
    RECT r{0, 0, cw, ch};
    if (videoW_ <= 0 || videoH_ <= 0 || cw <= 0 || ch <= 0) return r;
    const double sx = static_cast<double>(cw) / videoW_;
    const double sy = static_cast<double>(ch) / videoH_;
    const double s = std::min(sx, sy);
    const int w = std::max(1, static_cast<int>(videoW_ * s + 0.5));
    const int h = std::max(1, static_cast<int>(videoH_ * s + 0.5));
    r.left = (cw - w) / 2;
    r.top = (ch - h) / 2;
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}

RECT Renderer::videoRect() const {
    std::lock_guard lock(mutex_);
    RECT rc{};
    if (hwnd_) GetClientRect(hwnd_, &rc);
    return computeRect(rc.right - rc.left, rc.bottom - rc.top);
}

bool Renderer::createProcessor(int srcW, int srcH) {
    processor_.Reset();
    enumerator_.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = static_cast<UINT>(srcW);
    desc.InputHeight = static_cast<UINT>(srcH);
    desc.OutputWidth = static_cast<UINT>(bufW_);
    desc.OutputHeight = static_cast<UINT>(bufH_);
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&desc, &enumerator_);
    if (SUCCEEDED(hr)) hr = videoDevice_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_);
    if (FAILED(hr)) {
        log("Không tạo được video processor (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    procSrcW_ = srcW;
    procSrcH_ = srcH;
    procDstW_ = bufW_;
    procDstH_ = bufH_;
    return true;
}

void Renderer::clear() {
    std::lock_guard lock(mutex_);
    if (!swap_) return;
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device_->CreateRenderTargetView(back.Get(), nullptr, &rtv))) return;
    const float black[4] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(rtv.Get(), black);
    swap_->Present(0, 0);
}

void Renderer::present(ID3D11Texture2D* nv12, UINT subresource, int width, int height) {
    std::lock_guard lock(mutex_);
    if (!swap_ || !nv12 || width <= 0 || height <= 0) return;
    videoW_ = width;
    videoH_ = height;
    if (!processor_ || procSrcW_ != width || procSrcH_ != height || procDstW_ != bufW_ || procDstH_ != bufH_) {
        if (!createProcessor(width, height)) return;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.FourCC = 0;
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    iv.Texture2D.MipSlice = 0;
    iv.Texture2D.ArraySlice = subresource;
    ComPtr<ID3D11VideoProcessorInputView> inView;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(nv12, enumerator_.Get(), &iv, &inView))) return;

    ComPtr<ID3D11Texture2D> back;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> outView;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(back.Get(), enumerator_.Get(), &ov, &outView))) return;

    const RECT src{0, 0, width, height};
    const RECT dst = computeRect(bufW_, bufH_);
    const RECT full{0, 0, bufW_, bufH_};
    videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &src);
    videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &dst);
    videoContext_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &full);
    const D3D11_VIDEO_COLOR bg{};  // đen
    videoContext_->VideoProcessorSetOutputBackgroundColor(processor_.Get(), FALSE, &bg);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
    in.YCbCr_Matrix = 1;        // BT.709
    in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &in);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
    outCs.RGB_Range = 0;        // full range
    videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &outCs);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inView.Get();
    if (FAILED(videoContext_->VideoProcessorBlt(processor_.Get(), outView.Get(), 0, 1, &stream))) return;
    swap_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
}

}  // namespace rv
