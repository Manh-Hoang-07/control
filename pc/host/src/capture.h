#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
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

// Tạo bộ chụp: ưu tiên DXGI, tự chuyển sang WGC nếu DXGI không được hỗ trợ trên máy.
std::unique_ptr<ScreenCapture> createCapture(int outputIndex);

}  // namespace rd
