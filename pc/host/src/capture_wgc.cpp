// Windows Graphics Capture (WGC): phương án chụp màn hình dự phòng.
// Con trỏ chuột KHÔNG được vẽ vào video (IsCursorCaptureEnabled = false); vị trí và hình
// con trỏ lấy riêng bằng GetCursorInfo để client tự vẽ, giống luồng DXGI.

#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <inspectable.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <algorithm>

#include "capture.h"
#include "config.h"
#include "log.h"

namespace rd {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;
using winrt::Windows::Foundation::Metadata::ApiInformation;

struct WgcCapture::Impl {
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool pool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    wdx::Direct3D11::IDirect3DDevice device{nullptr};
    wgc::Direct3D11CaptureFramePool::FrameArrived_revoker revoker;
    HANDLE frameEvent = nullptr;
    winrt::Windows::Graphics::SizeInt32 size{};

    HCURSOR lastCursor = nullptr;
    bool lastVisible = false;
    POINT lastPos{-100000, -100000};
};

namespace {

// Vẽ con trỏ lên nền đen và nền trắng, so sánh để suy ra độ trong suốt -> RGBA.
bool extractCursor(HCURSOR cursor, PointerShape& out) {
    ICONINFO ii{};
    if (!GetIconInfo(cursor, &ii)) return false;
    BITMAP bm{};
    GetObjectW(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof(bm), &bm);
    const int w = bm.bmWidth;
    const int h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
    const int hotX = static_cast<int>(ii.xHotspot);
    const int hotY = static_cast<int>(ii.yHotspot);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        return false;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    const size_t bytes = static_cast<size_t>(w) * h * 4;
    std::vector<uint8_t> onBlack(bytes), onWhite(bytes);
    auto render = [&](COLORREF bg, std::vector<uint8_t>& dst) {
        RECT r{0, 0, w, h};
        HBRUSH brush = CreateSolidBrush(bg);
        FillRect(mem, &r, brush);
        DeleteObject(brush);
        DrawIconEx(mem, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL);
        GdiFlush();
        std::memcpy(dst.data(), bits, bytes);
    };
    render(RGB(0, 0, 0), onBlack);
    render(RGB(255, 255, 255), onWhite);
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);

    out.width = w;
    out.height = h;
    out.hotX = hotX;
    out.hotY = hotY;
    out.rgba.assign(bytes, 0);
    for (size_t i = 0; i < bytes; i += 4) {
        const int a = std::clamp(255 - (onWhite[i + 1] - onBlack[i + 1]), 0, 255);
        if (a == 0) continue;
        for (int c = 0; c < 3; ++c) {  // BGR -> RGB, bỏ nhân trước alpha
            out.rgba[i + c] = static_cast<uint8_t>(std::min(255, onBlack[i + 2 - c] * 255 / a));
        }
        out.rgba[i + 3] = static_cast<uint8_t>(a);
    }
    return true;
}

}  // namespace

WgcCapture::WgcCapture() : impl_(std::make_unique<Impl>()) {
    impl_->frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

WgcCapture::~WgcCapture() {
    try {
        impl_->revoker.revoke();
        if (impl_->session) impl_->session.Close();
        if (impl_->pool) impl_->pool.Close();
    } catch (...) {
    }
    if (impl_->frameEvent) CloseHandle(impl_->frameEvent);
}

bool WgcCapture::init(int outputIndex) {
    try {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
            // Thread đã khởi tạo COM: bỏ qua.
        }
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            log("Windows Graphics Capture không được hỗ trợ");
            return false;
        }

        ComPtr<IDXGIOutput> output;
        HMONITOR monitor = nullptr;
        if (!openOutput(outputIndex, output, monitor)) return false;

        ComPtr<IDXGIDevice> dxgiDevice;
        winrt::check_hresult(device_.As(&dxgiDevice));
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put()));
        impl_->device = inspectable.as<wdx::Direct3D11::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForMonitor(monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(),
                                                       winrt::put_abi(impl_->item)));
        impl_->size = impl_->item.Size();
        width_ = impl_->size.Width;
        height_ = impl_->size.Height;

        impl_->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl_->device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, impl_->size);
        HANDLE ev = impl_->frameEvent;
        impl_->revoker = impl_->pool.FrameArrived(winrt::auto_revoke, [ev](auto&&, auto&&) { SetEvent(ev); });
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);

        const wchar_t* sessionClass = L"Windows.Graphics.Capture.GraphicsCaptureSession";
        if (ApiInformation::IsPropertyPresent(sessionClass, L"IsCursorCaptureEnabled")) {
            impl_->session.IsCursorCaptureEnabled(false);
        }
        if (ApiInformation::IsPropertyPresent(sessionClass, L"IsBorderRequired")) {
            try {
                impl_->session.IsBorderRequired(false);  // bỏ viền vàng (Windows 11)
            } catch (...) {
            }
        }
        if (ApiInformation::IsPropertyPresent(sessionClass, L"MinUpdateInterval")) {
            try {
                impl_->session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{10'000});  // 1 ms
            } catch (...) {
            }
        }
        impl_->session.StartCapture();
        impl_->lastCursor = nullptr;
        return true;
    } catch (const winrt::hresult_error& e) {
        log("Windows Graphics Capture lỗi {}: {}", rd::hr(e.code()), toUtf8(std::wstring(e.message())));
        return false;
    }
}

void WgcCapture::pollCursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) return;
    const bool visible = (ci.flags & CURSOR_SHOWING) != 0;
    const POINT p{ci.ptScreenPos.x - desktopRect_.left, ci.ptScreenPos.y - desktopRect_.top};
    auto& s = *impl_;
    if (visible != s.lastVisible || p.x != s.lastPos.x || p.y != s.lastPos.y) {
        s.lastVisible = visible;
        s.lastPos = p;
        pointerChanged_ = true;
        pointerVisible_ = visible;
        pointerPos_ = p;
    }
    if (visible && ci.hCursor && ci.hCursor != s.lastCursor) {
        s.lastCursor = ci.hCursor;
        PointerShape shape;
        if (extractCursor(ci.hCursor, shape)) {
            shape_ = std::move(shape);
            shapeDirty_ = true;
        }
    }
}

ScreenCapture::Status WgcCapture::next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) {
    pointerChanged_ = false;
    constexpr DWORD kSlice = 4;  // kiểm tra con trỏ ~250 lần/giây trong lúc chờ frame
    DWORD waited = 0;
    for (;;) {
        pollCursor();
        if (WaitForSingleObject(impl_->frameEvent, kSlice) == WAIT_OBJECT_0) break;
        if (pointerChanged_ || shapeDirty_) return Status::PointerOnly;
        waited += kSlice;
        if (waited >= timeoutMs) return Status::Timeout;
    }

    try {
        // Lấy frame mới nhất, bỏ các frame cũ hơn.
        wgc::Direct3D11CaptureFrame frame{nullptr};
        for (auto f = impl_->pool.TryGetNextFrame(); f; f = impl_->pool.TryGetNextFrame()) {
            if (frame) frame.Close();
            frame = f;
        }
        if (!frame) return Status::Timeout;

        const auto cs = frame.ContentSize();
        if (cs.Width != impl_->size.Width || cs.Height != impl_->size.Height) {
            frame.Close();
            log("Độ phân giải màn hình thay đổi, khởi tạo lại");
            return Status::Lost;
        }
        auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> texture;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&texture)));
        onFrame(texture.Get());
        frame.Close();
        return Status::NewFrame;
    } catch (const winrt::hresult_error& e) {
        log("WGC lấy frame lỗi {}", rd::hr(e.code()));
        return Status::Lost;
    }
}

}  // namespace rd
