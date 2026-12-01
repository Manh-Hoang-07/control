#pragma once
// Giải mã H.264 bằng Media Foundation (DXVA, đầu ra là texture D3D11 NV12).
#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace rv {

class H264Decoder {
public:
    // texture + subresource là frame NV12 trên GPU; chỉ hợp lệ trong lúc callback chạy.
    using FrameFn = std::function<void(ID3D11Texture2D* tex, UINT subresource, int width, int height)>;

    ~H264Decoder();
    bool init(ID3D11Device* device);
    void shutdown();

    // Giải mã một access unit (Annex-B). Trả false nếu decoder lỗi nặng cần khởi tạo lại.
    bool decode(const std::byte* data, size_t size, const FrameFn& onFrame);

    uint64_t framesDecoded() const { return frames_; }

private:
    bool configureOutput();
    bool drain(const FrameFn& onFrame);

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager_;
    int width_ = 0, height_ = 0;
    int64_t sampleTime_ = 0;
    uint64_t frames_ = 0;
    bool providesSamples_ = false;
    bool started_ = false;
};

}  // namespace rv
