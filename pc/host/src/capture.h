#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rd {

using Microsoft::WRL::ComPtr;

struct PointerShape {
    int width = 0;
    int height = 0;
    int hotX = 0;
    int hotY = 0;
    std::vector<uint8_t> rgba;
};

struct OutputInfo {
    int index;
    std::string adapter;
    std::string name;
    RECT rect;
};

std::vector<OutputInfo> listOutputs();
void diagnoseCapture();
bool diagnoseGdiLockScreen(std::chrono::seconds duration);

// Lớp chung cho các cách chụp màn hình. Frame luôn nằm trên GPU (ID3D11Texture2D, BGRA).
class ScreenCapture {
public:
    enum class Status { NewFrame, PointerOnly, Timeout, Lost, Error };

    virtual ~ScreenCapture() = default;
    virtual bool init(int outputIndex) = 0;

    // Chờ frame mới tối đa timeoutMs. Khi có frame mới, gọi onFrame(texture) trong lúc frame
    // còn được giữ; onFrame phải sao chép (CopyResource) ngay.
    virtual Status next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) = 0;
    virtual const char* backend() const = 0;

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    LUID adapterLuid() const { return adapterLuid_; }
    const std::string& adapterName() const { return adapterName_; }
    int width() const { return width_; }
    int height() const { return height_; }
    RECT desktopRect() const { return desktopRect_; }

    // Trạng thái con trỏ sau lần gọi next() gần nhất (tọa độ tương đối với màn hình đang chụp).
    bool pointerChanged() const { return pointerChanged_; }
    bool pointerVisible() const { return pointerVisible_; }
    POINT pointerPos() const { return pointerPos_; }
    bool takePointerShape(PointerShape& out);

protected:
    // Tìm màn hình theo chỉ số và tạo D3D11 device trên GPU đang xuất hình ra màn hình đó.
    bool openOutput(int outputIndex, ComPtr<IDXGIOutput>& output, HMONITOR& monitor);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    LUID adapterLuid_{};
    std::string adapterName_;
    int width_ = 0;
    int height_ = 0;
    RECT desktopRect_{};

    bool pointerChanged_ = false;
    bool pointerVisible_ = false;
    POINT pointerPos_{};
    bool shapeDirty_ = false;
    PointerShape shape_;
};

// DXGI Desktop Duplication: độ trễ thấp nhất, có sẵn hình con trỏ.
class DxgiCapture final : public ScreenCapture {
public:
    bool init(int outputIndex) override;
    Status next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) override;
    const char* backend() const override { return "DXGI Desktop Duplication"; }
    HRESULT lastError() const { return lastError_; }

private:
    void readPointerShape(UINT bufferSize);

    ComPtr<IDXGIOutputDuplication> dupl_;
    bool firstFrame_ = true;
    HRESULT lastError_ = S_OK;
    std::vector<uint8_t> shapeBuffer_;
};

// Windows Graphics Capture: dự phòng khi Desktop Duplication không khả dụng
// (một số laptop lai Intel + NVIDIA, driver hoặc cấu hình hiển thị đặc biệt).
class WgcCapture final : public ScreenCapture {
public:
    WgcCapture();
    ~WgcCapture() override;
    bool init(int outputIndex) override;
    Status next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) override;
    const char* backend() const override { return "Windows Graphics Capture"; }

private:
    struct Impl;
    void pollCursor();
    std::unique_ptr<Impl> impl_;
};

// GDI BitBlt: fallback khi DXGI/WGC không truy cập được; phép đo có thêm đường D3D trực tiếp.
class GdiCapture final : public ScreenCapture {
public:
    ~GdiCapture() override;
    bool init(int outputIndex) override;
    Status next(UINT timeoutMs, const std::function<void(ID3D11Texture2D*)>& onFrame) override;
    const char* backend() const override { return "GDI BitBlt"; }
    void enableDiagnosticPixelStats() { diagnosticPixelStats_ = true; }
    void preferDirectGdiForDiagnostics() { preferDirectGdi_ = true; }
    bool directGdiEnabled() const { return directGdi_; }

private:
    bool switchToInputDesktop(bool force = false);
    void releaseBitmap();
    bool createBitmap();
    bool switchToDibFallback(const char* reason);
    bool createDiagnosticStaging();
    void sampleDiagnosticPixels();
    void logDesktopSummary() const;

    HDESK inputDesktop_ = nullptr;
    std::wstring inputDesktopName_;
    std::chrono::steady_clock::time_point lastDesktopCheck_{};
    std::chrono::steady_clock::time_point desktopStartedAt_{};
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<IDXGISurface1> gdiSurface_;
    ComPtr<ID3D11Texture2D> diagnosticStaging_;
    HDC screenDc_ = nullptr;
    HDC memoryDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ previousBitmap_ = nullptr;
    void* pixels_ = nullptr;
    std::vector<uint8_t> lastFrame_;  // ảnh đã gửi gần nhất, để bỏ qua khi màn hình đứng yên
    std::chrono::steady_clock::time_point nextFrame_{};
    std::chrono::steady_clock::time_point lastBitBltErrorLog_{};
    std::chrono::steady_clock::time_point lastDiagnosticReadback_{};
    DWORD lastBitBltError_ = ERROR_SUCCESS;
    uint64_t framesOnDesktop_ = 0;
    bool preferDirectGdi_ = false;
    std::vector<double> diagnosticCaptureWorkMs_;
    bool directGdi_ = false;
    bool diagnosticPixelStats_ = false;
    uint64_t nonBlackSamplesOnDesktop_ = 0;
    uint64_t totalSamplesOnDesktop_ = 0;
};

// Tạo bộ chụp: ưu tiên DXGI, WGC, rồi GDI BitBlt. secureDesktop: đang ở màn hình khóa/UAC,
// nơi WGC không chụp được.
std::unique_ptr<ScreenCapture> createCapture(int outputIndex, bool secureDesktop);
// Không dùng WGC nữa trong tiến trình này (phiên WGC mở được nhưng không trả về frame nào).
void disableWgc();

}  // namespace rd
