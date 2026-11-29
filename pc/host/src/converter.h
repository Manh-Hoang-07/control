#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <unordered_map>

namespace rd {

using Microsoft::WRL::ComPtr;

// Chuyển BGRA -> NV12 (và thu nhỏ nếu cần) bằng D3D11 Video Processor, hoàn toàn trên GPU.
class VideoConverter {
public:
    bool init(ID3D11Device* device, ID3D11DeviceContext* context, int inW, int inH, int outW, int outH, int fps);
    bool convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12);
    ComPtr<ID3D11Texture2D> createOutputTexture();

private:
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorInputView>> inputViews_;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorOutputView>> outputViews_;
    int outW_ = 0;
    int outH_ = 0;
};

}  // namespace rd
