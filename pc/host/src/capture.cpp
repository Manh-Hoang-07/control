#include "capture.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <atomic>

#include "config.h"
#include "log.h"

namespace rd {

namespace {

struct FoundOutput {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    DXGI_OUTPUT_DESC outputDesc{};
};

// Duyệt tất cả màn hình đang gắn vào desktop, theo thứ tự adapter -> output.
std::vector<FoundOutput> enumerate() {
    std::vector<FoundOutput> result;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return result;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (!od.AttachedToDesktop) continue;
            result.push_back({adapter, output, ad, od});
        }
    }
    return result;
}

// Một khi DXGI báo "không hỗ trợ" trên máy này, dùng thẳng WGC cho các lần sau.
std::atomic<bool> g_preferWgc{false};

}  // namespace

std::vector<OutputInfo> listOutputs() {
    std::vector<OutputInfo> list;
    int i = 0;
    for (auto& f : enumerate()) {
        list.push_back({i++, toUtf8(f.adapterDesc.Description), toUtf8(f.outputDesc.DeviceName), f.outputDesc.DesktopCoordinates});
    }
    return list;
}

// ---------- ScreenCapture ----------

bool ScreenCapture::takePointerShape(PointerShape& out) {
    if (!shapeDirty_) return false;
    shapeDirty_ = false;
    out = shape_;
    return true;
}

bool ScreenCapture::openOutput(int outputIndex, ComPtr<IDXGIOutput>& output, HMONITOR& monitor) {
    auto outputs = enumerate();
    if (outputs.empty()) {
        log("Không tìm thấy màn hình nào");
        return false;
    }
    if (outputIndex < 0 || outputIndex >= static_cast<int>(outputs.size())) outputIndex = 0;
    auto& f = outputs[outputIndex];

    adapterLuid_ = f.adapterDesc.AdapterLuid;
    adapterName_ = toUtf8(f.adapterDesc.Description);
    desktopRect_ = f.outputDesc.DesktopCoordinates;
    width_ = desktopRect_.right - desktopRect_.left;
    height_ = desktopRect_.bottom - desktopRect_.top;
    output = f.output;
    monitor = f.outputDesc.Monitor;

    // Device phải nằm trên GPU đang xuất hình ra màn hình này để encoder dùng chung texture.
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(f.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   device_.ReleaseAndGetAddressOf(), nullptr, context_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        log("D3D11CreateDevice lỗi {}", rd::hr(hr));
        return false;
    }
    // Capture, chuyển màu và encoder dùng chung device từ nhiều thread.
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(context_.As(&mt))) mt->SetMultithreadProtected(TRUE);
    return true;
}

// ---------- DxgiCapture ----------

bool DxgiCapture::init(int outputIndex) {
    ComPtr<IDXGIOutput> output;
    HMONITOR monitor = nullptr;
    if (!openOutput(outputIndex, output, monitor)) return false;

    HRESULT hr = E_NOINTERFACE;
    ComPtr<IDXGIOutput5> output5;
    if (SUCCEEDED(output.As(&output5))) {
        // Yêu cầu BGRA 8 bit: Windows tự chuyển nếu màn hình đang ở chế độ HDR.
        const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = output5->DuplicateOutput1(device_.Get(), 0, 1, formats, dupl_.ReleaseAndGetAddressOf());
    }
    if (FAILED(hr) && hr != DXGI_ERROR_UNSUPPORTED) {
        ComPtr<IDXGIOutput1> output1;
        if (SUCCEEDED(output.As(&output1))) hr = output1->DuplicateOutput(device_.Get(), dupl_.ReleaseAndGetAddressOf());
    }
    lastError_ = hr;
    if (FAILED(hr)) return false;

    DXGI_OUTDUPL_DESC dd{};
    dupl_->GetDesc(&dd);
    width_ = static_cast<int>(dd.ModeDesc.Width);
    height_ = static_cast<int>(dd.ModeDesc.Height);
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        log("Cảnh báo: màn hình đang xoay, Giai đoạn 0 chưa xử lý xoay hình");
    }
    firstFrame_ = true;
    return true;
}

DxgiCapture::Status DxgiCapture::next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) {
    pointerChanged_ = false;
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = dupl_->AcquireNextFrame(timeoutMs, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return Status::Timeout;
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_INVALID_CALL) {
        return Status::Lost;
    }
    if (FAILED(hr)) {
        log("AcquireNextFrame lỗi {}", rd::hr(hr));
        return Status::Error;
    }

    if (info.LastMouseUpdateTime.QuadPart != 0) {
        pointerChanged_ = true;
        pointerVisible_ = info.PointerPosition.Visible != FALSE;
        pointerPos_ = info.PointerPosition.Position;
    }
    if (info.PointerShapeBufferSize > 0) readPointerShape(info.PointerShapeBufferSize);

    Status status = Status::PointerOnly;
    if (info.LastPresentTime.QuadPart != 0 || firstFrame_) {
        ComPtr<ID3D11Texture2D> texture;
        if (SUCCEEDED(resource.As(&texture))) {
            onFrame(texture.Get());
            status = Status::NewFrame;
            firstFrame_ = false;
        }
    }
    dupl_->ReleaseFrame();
    return status;
}

// Chuyển hình con trỏ của Windows (màu / đơn sắc / màu có mặt nạ) sang RGBA.
void DxgiCapture::readPointerShape(UINT bufferSize) {
    shapeBuffer_.resize(bufferSize);
    UINT required = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
    if (FAILED(dupl_->GetFramePointerShape(bufferSize, shapeBuffer_.data(), &required, &si))) return;

    const bool mono = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    const int w = static_cast<int>(si.Width);
    const int h = static_cast<int>(mono ? si.Height / 2 : si.Height);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return;

    PointerShape s;
    s.width = w;
    s.height = h;
    s.hotX = static_cast<int>(si.HotSpot.x);
    s.hotY = static_cast<int>(si.HotSpot.y);
    s.rgba.assign(static_cast<size_t>(w) * h * 4, 0);
    const uint8_t* src = shapeBuffer_.data();

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* d = &s.rgba[(static_cast<size_t>(y) * w + x) * 4];
            if (mono) {
                const uint8_t mask = static_cast<uint8_t>(0x80 >> (x % 8));
                const bool andBit = (src[y * si.Pitch + x / 8] & mask) != 0;
                const bool xorBit = (src[(y + h) * si.Pitch + x / 8] & mask) != 0;
                if (!andBit) {  // vẽ đen hoặc trắng
                    const uint8_t c = xorBit ? 255 : 0;
                    d[0] = d[1] = d[2] = c;
                    d[3] = 255;
                } else if (xorBit) {  // đảo màu nền: xấp xỉ bằng màu đen
                    d[3] = 255;
                }
            } else {
                const uint8_t* p = src + y * si.Pitch + x * 4;  // BGRA
                d[0] = p[2];
                d[1] = p[1];
                d[2] = p[0];
                if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                    d[3] = p[3];
                } else {  // MASKED_COLOR: alpha 0 = thay thế, 0xFF = XOR với nền
                    const bool xorPixel = p[3] != 0;
                    const bool black = p[0] == 0 && p[1] == 0 && p[2] == 0;
                    d[3] = (xorPixel && black) ? 0 : 255;
                }
            }
        }
    }
    shape_ = std::move(s);
    shapeDirty_ = true;
}

// ---------- chọn backend ----------

std::unique_ptr<ScreenCapture> createCapture(int outputIndex) {
    if (!g_preferWgc) {
        auto dxgi = std::make_unique<DxgiCapture>();
        if (dxgi->init(outputIndex)) {
            log("Chụp màn hình: {} {}x{} trên {}", dxgi->backend(), dxgi->width(), dxgi->height(), dxgi->adapterName());
            return dxgi;
        }
        if (dxgi->lastError() != DXGI_ERROR_UNSUPPORTED) {
            // Lỗi tạm thời (màn hình khóa, UAC...): để pipeline thử lại sau.
            log("Desktop Duplication tạm thời không dùng được ({})", rd::hr(dxgi->lastError()));
            return nullptr;
        }
        log("Desktop Duplication không được hỗ trợ trên máy này, chuyển sang Windows Graphics Capture");
        g_preferWgc = true;
    }
    auto wgc = std::make_unique<WgcCapture>();
    if (wgc->init(outputIndex)) {
        log("Chụp màn hình: {} {}x{} trên {}", wgc->backend(), wgc->width(), wgc->height(), wgc->adapterName());
        return wgc;
    }
    return nullptr;
}

// ---------- chẩn đoán ----------

void diagnoseCapture() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    DPI_AWARENESS_CONTEXT ctx = GetThreadDpiAwarenessContext();
    log("DPI awareness PMv2: {}", AreDpiAwarenessContextsEqual(ctx, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) ? "có" : "không");

    std::vector<ComPtr<IDXGIAdapter1>> adapters;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i) adapters.push_back(a);

    for (size_t ai = 0; ai < adapters.size(); ++ai) {
        DXGI_ADAPTER_DESC1 ad{};
        adapters[ai]->GetDesc1(&ad);
        log("Adapter {}: {} (flags {})", ai, toUtf8(ad.Description), ad.Flags);
        ComPtr<ID3D11Device> dev;
        HRESULT hr = D3D11CreateDevice(adapters[ai].Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr);
        if (FAILED(hr)) {
            log("  CreateDevice lỗi {}", rd::hr(hr));
            continue;
        }
        for (size_t oi = 0; oi < adapters.size(); ++oi) {
            ComPtr<IDXGIOutput> out;
            for (UINT o = 0; adapters[oi]->EnumOutputs(o, out.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++o) {
                ComPtr<IDXGIOutput5> o5;
                ComPtr<IDXGIOutput1> o1;
                HRESULT h5 = E_NOINTERFACE, h1 = E_NOINTERFACE;
                ComPtr<IDXGIOutputDuplication> d;
                const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
                if (SUCCEEDED(out.As(&o5))) h5 = o5->DuplicateOutput1(dev.Get(), 0, 1, fmts, d.ReleaseAndGetAddressOf());
                if (SUCCEEDED(out.As(&o1))) h1 = o1->DuplicateOutput(dev.Get(), d.ReleaseAndGetAddressOf());
                log("  -> output {}.{}: DuplicateOutput1 {}  DuplicateOutput {}", oi, o, rd::hr(h5), rd::hr(h1));
            }
        }
    }
    WgcCapture wgc;
    log("Windows Graphics Capture: {}", wgc.init(0) ? "OK" : "lỗi");
}

}  // namespace rd
