#include "capture.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <numeric>
#include <thread>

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

bool getObjectName(HANDLE object, std::wstring& name) {
    DWORD needed = 0;
    GetUserObjectInformationW(object, UOI_NAME, nullptr, 0, &needed);
    if (needed == 0) return false;
    std::vector<wchar_t> buffer(needed / sizeof(wchar_t) + 1);
    if (!GetUserObjectInformationW(object, UOI_NAME, buffer.data(),
                                   static_cast<DWORD>(buffer.size() * sizeof(wchar_t)), &needed)) {
        return false;
    }
    name.assign(buffer.data());
    return true;
}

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

// ---------- GdiCapture ----------

GdiCapture::~GdiCapture() {
    logDesktopSummary();
    releaseBitmap();
    if (inputDesktop_) CloseDesktop(inputDesktop_);
}

bool GdiCapture::init(int outputIndex) {
    ComPtr<IDXGIOutput> output;
    HMONITOR monitor = nullptr;
    if (!openOutput(outputIndex, output, monitor)) return false;

    const uint64_t pixelCount = static_cast<uint64_t>(width_) * static_cast<uint64_t>(height_);
    if (width_ <= 0 || height_ <= 0 || width_ > 16384 || height_ > 16384 ||
        pixelCount > 33'554'432) {
        log("Kích thước màn hình không hợp lệ cho GDI: {}x{}", width_, height_);
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width_);
    desc.Height = static_cast<UINT>(height_);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    if (preferDirectGdi_) {
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &texture_);
        if (SUCCEEDED(hr)) {
            hr = texture_.As(&gdiSurface_);
            if (SUCCEEDED(hr)) {
                directGdi_ = true;
                log("GDI chụp trực tiếp vào texture D3D");
                return true;
            }
            log("Texture GDI không lấy được IDXGISurface1 ({}), dùng DIB dự phòng", rd::hr(hr));
            texture_.Reset();
        } else {
            log("GPU không hỗ trợ texture GDI trực tiếp ({}), dùng DIB dự phòng", rd::hr(hr));
        }
    }

    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = 0;
    const HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &texture_);
    if (FAILED(hr)) {
        log("Không tạo được texture GDI {}", rd::hr(hr));
        return false;
    }
    return true;
}

bool GdiCapture::switchToInputDesktop(bool force) {
    const auto now = std::chrono::steady_clock::now();
    if (!force && lastDesktopCheck_ != std::chrono::steady_clock::time_point{} &&
        now - lastDesktopCheck_ < std::chrono::milliseconds(200)) {
        return true;
    }
    lastDesktopCheck_ = now;

    HDESK desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desktop) {
        log("OpenInputDesktop cho GDI lỗi {}", GetLastError());
        return false;
    }
    std::wstring desktopName;
    if (!getObjectName(desktop, desktopName)) {
        const DWORD error = GetLastError();
        CloseDesktop(desktop);
        log("Không đọc được tên input desktop cho GDI ({})", error);
        return false;
    }
    if (inputDesktop_ && desktopName == inputDesktopName_) {
        CloseDesktop(desktop);
        return true;
    }

    releaseBitmap();
    if (!SetThreadDesktop(desktop)) {
        const DWORD error = GetLastError();
        CloseDesktop(desktop);
        log("SetThreadDesktop cho GDI lỗi {}", error);
        return false;
    }
    logDesktopSummary();
    if (inputDesktop_) CloseDesktop(inputDesktop_);
    inputDesktop_ = desktop;
    inputDesktopName_ = std::move(desktopName);
    framesOnDesktop_ = 0;
    nonBlackSamplesOnDesktop_ = 0;
    totalSamplesOnDesktop_ = 0;
    diagnosticCaptureWorkMs_.clear();
    lastDiagnosticReadback_ = {};
    desktopStartedAt_ = std::chrono::steady_clock::now();
    nextFrame_ = {};
    log("GDI gắn vào input desktop '{}'", toUtf8(inputDesktopName_));
    return true;
}

void GdiCapture::logDesktopSummary() const {
    if (!inputDesktop_) return;
    if (diagnosticPixelStats_) {
        const double seconds = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - desktopStartedAt_)
                                   .count();
        const double fps = seconds > 0 ? framesOnDesktop_ / seconds : 0;
        log("GDI rời input desktop '{}': {} frame, {:.1f} FPS; pixel mẫu không đen {}/{}",
            toUtf8(inputDesktopName_), framesOnDesktop_, fps, nonBlackSamplesOnDesktop_, totalSamplesOnDesktop_);
        if (!diagnosticCaptureWorkMs_.empty()) {
            std::vector<double> sorted = diagnosticCaptureWorkMs_;
            std::sort(sorted.begin(), sorted.end());
            const double total = std::accumulate(sorted.begin(), sorted.end(), 0.0);
            const size_t p95Index = (sorted.size() * 95 + 99) / 100 - 1;
            log("GDI thời gian xử lý frame: trung bình={:.2f} ms, p95={:.2f} ms, max={:.2f} ms (không gồm đọc mẫu)",
                total / sorted.size(), sorted[p95Index], sorted.back());
        }
    } else {
        log("GDI rời input desktop '{}': {} frame", toUtf8(inputDesktopName_), framesOnDesktop_);
    }
}

void GdiCapture::releaseBitmap() {
    if (memoryDc_ && previousBitmap_) SelectObject(memoryDc_, previousBitmap_);
    if (bitmap_) DeleteObject(bitmap_);
    if (memoryDc_) DeleteDC(memoryDc_);
    if (screenDc_) ReleaseDC(nullptr, screenDc_);
    memoryDc_ = nullptr;
    bitmap_ = nullptr;
    previousBitmap_ = nullptr;
    screenDc_ = nullptr;
    pixels_ = nullptr;
    lastFrame_.clear();
}

bool GdiCapture::createBitmap() {
    if (!screenDc_) screenDc_ = GetDC(nullptr);
    if (!screenDc_) {
        log("GetDC cho GDI lỗi {}", GetLastError());
        return false;
    }
    if (directGdi_) return true;
    memoryDc_ = CreateCompatibleDC(screenDc_);
    if (!memoryDc_) {
        log("CreateCompatibleDC lỗi {}", GetLastError());
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width_;
    info.bmiHeader.biHeight = -height_;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    bitmap_ = CreateDIBSection(screenDc_, &info, DIB_RGB_COLORS, &pixels_, nullptr, 0);
    if (!bitmap_ || !pixels_) {
        log("CreateDIBSection lỗi {}", GetLastError());
        return false;
    }
    previousBitmap_ = SelectObject(memoryDc_, bitmap_);
    if (!previousBitmap_ || previousBitmap_ == HGDI_ERROR) {
        previousBitmap_ = nullptr;
        log("SelectObject cho GDI lỗi {}", GetLastError());
        return false;
    }
    return true;
}

bool GdiCapture::switchToDibFallback(const char* reason) {
    if (!directGdi_) return true;
    log("GDI direct path không dùng được ({}), chuyển sang DIB + upload", reason);
    gdiSurface_.Reset();
    texture_.Reset();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width_);
    desc.Height = static_cast<UINT>(height_);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &texture_);
    if (FAILED(hr)) {
        log("Không tạo được texture GDI dự phòng {}", rd::hr(hr));
        return false;
    }
    directGdi_ = false;
    return true;
}

bool GdiCapture::createDiagnosticStaging() {
    if (diagnosticStaging_) return true;
    D3D11_TEXTURE2D_DESC desc{};
    texture_->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    const HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &diagnosticStaging_);
    if (FAILED(hr)) {
        log("Không tạo được staging texture cho thống kê GDI {}", rd::hr(hr));
        diagnosticPixelStats_ = false;
        return false;
    }
    return true;
}

void GdiCapture::sampleDiagnosticPixels() {
    if (!diagnosticPixelStats_) return;
    if (!directGdi_) {
        const int stepX = std::max(1, width_ / 64);
        const int stepY = std::max(1, height_ / 36);
        const auto* pixels = static_cast<const uint8_t*>(pixels_);
        for (int y = 0; y < height_; y += stepY) {
            for (int x = 0; x < width_; x += stepX) {
                const uint8_t* pixel = pixels + (static_cast<size_t>(y) * width_ + x) * 4;
                ++totalSamplesOnDesktop_;
                if (pixel[0] > 8 || pixel[1] > 8 || pixel[2] > 8) ++nonBlackSamplesOnDesktop_;
            }
        }
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (lastDiagnosticReadback_ != std::chrono::steady_clock::time_point{} &&
        now - lastDiagnosticReadback_ < std::chrono::seconds(1)) {
        return;
    }
    lastDiagnosticReadback_ = now;
    if (!createDiagnosticStaging()) return;
    context_->CopyResource(diagnosticStaging_.Get(), texture_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(diagnosticStaging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        log("Không đọc được staging texture cho thống kê GDI {}", rd::hr(hr));
        diagnosticPixelStats_ = false;
        return;
    }
    const int stepX = std::max(1, width_ / 64);
    const int stepY = std::max(1, height_ / 36);
    const auto* pixels = static_cast<const uint8_t*>(mapped.pData);
    for (int y = 0; y < height_; y += stepY) {
        const auto* row = pixels + static_cast<size_t>(y) * mapped.RowPitch;
        for (int x = 0; x < width_; x += stepX) {
            const uint8_t* pixel = row + static_cast<size_t>(x) * 4;
            ++totalSamplesOnDesktop_;
            if (pixel[0] > 8 || pixel[1] > 8 || pixel[2] > 8) ++nonBlackSamplesOnDesktop_;
        }
    }
    context_->Unmap(diagnosticStaging_.Get(), 0);
}

ScreenCapture::Status GdiCapture::next(
    UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) {
    if (!switchToInputDesktop()) return Status::Timeout;

    constexpr auto frameInterval = std::chrono::milliseconds(33);
    auto now = std::chrono::steady_clock::now();
    if (nextFrame_ != std::chrono::steady_clock::time_point{} && now < nextFrame_) {
        const auto remaining = nextFrame_ - now;
        if (remaining > std::chrono::milliseconds(timeoutMs)) {
            if (timeoutMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
            return Status::Timeout;
        }
        std::this_thread::sleep_until(nextFrame_);
        now = std::chrono::steady_clock::now();
    }
    if (nextFrame_ == std::chrono::steady_clock::time_point{} ||
        now > nextFrame_ + frameInterval) {
        nextFrame_ = now;
    }
    nextFrame_ += frameInterval;

    if ((!screenDc_ || (!directGdi_ && !memoryDc_)) && !createBitmap()) return Status::Error;

    const auto captureWorkStarted = std::chrono::steady_clock::now();
    HDC captureDc = memoryDc_;
    bool directDcAcquired = false;
    if (directGdi_) {
        const HRESULT hr = gdiSurface_->GetDC(TRUE, &captureDc);
        if (FAILED(hr)) {
            if (!switchToDibFallback("IDXGISurface1::GetDC thất bại") || !createBitmap()) {
                return Status::Error;
            }
            captureDc = memoryDc_;
        } else {
            directDcAcquired = true;
        }
    }

    if (!BitBlt(captureDc, 0, 0, width_, height_, screenDc_, desktopRect_.left, desktopRect_.top,
                SRCCOPY | CAPTUREBLT)) {
        const DWORD error = GetLastError();
        const auto errorTime = std::chrono::steady_clock::now();
        GdiFlush();
        if (directDcAcquired) {
            const HRESULT releaseHr = gdiSurface_->ReleaseDC(nullptr);
            if (FAILED(releaseHr)) log("ReleaseDC cho texture GDI lỗi {}", rd::hr(releaseHr));
        }
        if (error != lastBitBltError_ ||
            errorTime - lastBitBltErrorLog_ >= std::chrono::seconds(5)) {
            log("BitBlt màn hình lỗi {}", error);
            lastBitBltError_ = error;
            lastBitBltErrorLog_ = errorTime;
        }
        if (error == ERROR_ACCESS_DENIED) {
            const std::wstring previousDesktopName = inputDesktopName_;
            if (switchToInputDesktop(true) && inputDesktopName_ != previousDesktopName) {
                return Status::Timeout;
            }
        }
        return Status::Lost;
    }
    lastBitBltError_ = ERROR_SUCCESS;

    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) && cursor.hCursor) {
        const int x = cursor.ptScreenPos.x - desktopRect_.left;
        const int y = cursor.ptScreenPos.y - desktopRect_.top;
        if (x >= 0 && y >= 0 && x < width_ && y < height_) {
            DrawIconEx(captureDc, x, y, cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        }
    }
    GdiFlush();
    if (directDcAcquired) {
        const HRESULT hr = gdiSurface_->ReleaseDC(nullptr);
        if (FAILED(hr)) {
            log("ReleaseDC cho texture GDI lỗi {}", rd::hr(hr));
            if (!switchToDibFallback("IDXGISurface1::ReleaseDC thất bại")) return Status::Error;
            return Status::Lost;
        }
    } else {
        // BitBlt luôn trả về ảnh, kể cả khi không có gì đổi (con trỏ đã vẽ vào ảnh nên di chuột vẫn
        // tính là đổi). Ảnh trùng thì không tải lên GPU và không mã hóa; pipeline tự gửi lại mỗi giây.
        // Phép đo chẩn đoán giữ nguyên mọi frame để đo đúng tốc độ.
        if (!diagnosticPixelStats_) {
            const auto* current = static_cast<const uint8_t*>(pixels_);
            const size_t bytes = static_cast<size_t>(width_) * height_ * 4;
            if (lastFrame_.size() == bytes && std::memcmp(lastFrame_.data(), current, bytes) == 0) {
                return Status::Timeout;
            }
            lastFrame_.assign(current, current + bytes);
        }
        context_->UpdateSubresource(texture_.Get(), 0, nullptr, pixels_,
                                    static_cast<UINT>(width_ * 4), 0);
    }
    if (diagnosticPixelStats_) {
        const double workMs = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - captureWorkStarted)
                                  .count();
        diagnosticCaptureWorkMs_.push_back(workMs);
    }
    sampleDiagnosticPixels();
    onFrame(texture_.Get());
    ++framesOnDesktop_;
    return Status::NewFrame;
}

// ---------- chọn backend ----------

namespace {
std::atomic<bool> g_wgcDisabled{false};
}

void disableWgc() {
    g_wgcDisabled = true;
}

std::unique_ptr<ScreenCapture> createCapture(int outputIndex, bool secureDesktop) {
    if (!g_preferWgc) {
        auto dxgi = std::make_unique<DxgiCapture>();
        if (dxgi->init(outputIndex)) {
            log("Chụp màn hình: {} {}x{} trên {}", dxgi->backend(), dxgi->width(), dxgi->height(), dxgi->adapterName());
            return dxgi;
        }
        if (dxgi->lastError() == DXGI_ERROR_UNSUPPORTED) {
            log("Desktop Duplication không được hỗ trợ trên máy này, chuyển sang Windows Graphics Capture");
            g_preferWgc = true;
        } else {
            log("Desktop Duplication tạm thời không dùng được ({}), thử backend dự phòng",
                rd::hr(dxgi->lastError()));
        }
    }
    if (!secureDesktop && !g_wgcDisabled) {
        auto wgc = std::make_unique<WgcCapture>();
        if (wgc->init(outputIndex)) {
            log("Chụp màn hình: {} {}x{} trên {}", wgc->backend(), wgc->width(), wgc->height(), wgc->adapterName());
            return wgc;
        }
    }
    auto gdi = std::make_unique<GdiCapture>();
    if (gdi->init(outputIndex)) {
        log("Chụp màn hình: {} {}x{} trên {}", gdi->backend(), gdi->width(), gdi->height(), gdi->adapterName());
        return gdi;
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

    std::string gdiResult = "lỗi";
    std::thread gdiThread([&] {
        GdiCapture gdi;
        if (!gdi.init(0)) return;
        gdi.enableDiagnosticPixelStats();
        log("GDI A/B: đo đường DIB tham chiếu trong 3 giây");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        bool receivedFrame = false;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto status = gdi.next(100, [&](ID3D11Texture2D* texture) {
                receivedFrame = receivedFrame || texture != nullptr;
            });
            if (status == ScreenCapture::Status::Lost || status == ScreenCapture::Status::Error) break;
        }
        if (receivedFrame) gdiResult = "DIB OK";
    });
    gdiThread.join();
    if (gdiResult == "DIB OK") {
        std::string directResult = "init lỗi";
        std::thread directThread([&] {
            GdiCapture gdi;
            gdi.preferDirectGdiForDiagnostics();
            if (!gdi.init(0)) return;
            if (!gdi.directGdiEnabled()) {
                directResult = "không khả dụng";
                return;
            }
            gdi.enableDiagnosticPixelStats();
            log("GDI A/B: đo đường texture D3D trực tiếp trong 3 giây");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool receivedFrame = false;
            while (std::chrono::steady_clock::now() < deadline) {
                const auto status = gdi.next(100, [&](ID3D11Texture2D* texture) {
                    receivedFrame = receivedFrame || texture != nullptr;
                });
                if (status == ScreenCapture::Status::Lost || status == ScreenCapture::Status::Error) break;
            }
            directResult = receivedFrame ? "OK" : "capture lỗi";
        });
        directThread.join();
        gdiResult = "DIB OK, direct " + directResult;
    }
    log("GDI BitBlt A/B: {}", gdiResult);
}

bool diagnoseGdiLockScreen(std::chrono::seconds duration) {
    std::atomic<uint64_t> frameCount{0};
    std::atomic_bool initialized{false};
    std::thread captureThread([&] {
        GdiCapture gdi;
        if (!gdi.init(0)) {
            log("Không khởi tạo được GDI capture; dừng phép thử");
            return;
        }
        gdi.enableDiagnosticPixelStats();
        initialized = true;
        log("Phép thử capture-only bắt đầu, thời lượng {} giây", duration.count());

        const auto deadline = std::chrono::steady_clock::now() + duration;
        auto nextReport = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto status = gdi.next(500, [&](ID3D11Texture2D* texture) {
                if (texture) ++frameCount;
            });
            if (status == ScreenCapture::Status::Error) {
                log("GDI capture gặp lỗi; dừng phép thử");
                break;
            }
            if (std::chrono::steady_clock::now() >= nextReport) {
                log("Phép thử GDI: {} frame nhận được", frameCount.load());
                nextReport = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            }
        }
    });
    captureThread.join();
    log("Phép thử GDI hoàn tất: khởi tạo={}, tổng frame={}",
        initialized.load() ? "OK" : "lỗi", frameCount.load());
    return initialized && frameCount > 0;
}

}  // namespace rd
