#pragma once
// Hiển thị frame NV12 (texture D3D11) lên cửa sổ bằng D3D11 Video Processor, giữ tỉ lệ khung hình.
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <windows.h>
#include <wrl/client.h>

#include <mutex>

namespace rv {

class Renderer {
public:
    bool init(HWND hwnd);
    void shutdown();

    ID3D11Device* device() const { return device_.Get(); }

    // Vẽ frame (gọi từ luồng giải mã). width/height là kích thước hiển thị của video.
    void present(ID3D11Texture2D* nv12, UINT subresource, int width, int height);
    void clear();                    // tô đen
    void resize(int width, int height);

    // Vùng chứa video trong client area (đã letterbox), dùng để quy đổi tọa độ chuột.
    RECT videoRect() const;
    int videoWidth() const { return videoW_; }
    int videoHeight() const { return videoH_; }

private:
    bool createProcessor(int srcW, int srcH);
    RECT computeRect(int clientW, int clientH) const;

    mutable std::mutex mutex_;
    HWND hwnd_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> videoDevice_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> videoContext_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
    int bufW_ = 0, bufH_ = 0;
    int videoW_ = 0, videoH_ = 0;
    int procSrcW_ = 0, procSrcH_ = 0, procDstW_ = 0, procDstH_ = 0;
    bool tearing_ = false;
};

}  // namespace rv
