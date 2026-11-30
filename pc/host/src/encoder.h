#pragma once

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace rd {

using Microsoft::WRL::ComPtr;

struct EncodedFrame {
    std::vector<std::byte> data;  // H.264 Annex B
    bool keyframe = false;
    int64_t timestamp = 0;  // đơn vị 100 ns
};

// Encoder H.264 phần cứng qua Media Foundation (NVIDIA / Intel Quick Sync / AMD),
// nhận texture NV12 trực tiếp từ GPU, cấu hình độ trễ thấp.
//
// Encoder phần cứng của MF chạy bất đồng bộ: nó phát sự kiện "cần input" / "có output".
// Sự kiện được nhận trên thread của MF, đưa vào hàng đợi và đánh thức thread pipeline
// (qua hàm wake), để thread pipeline không bao giờ bị chặn khi chờ sự kiện.
class H264Encoder {
public:
    struct Params {
        int width = 1920;
        int height = 1080;
        int fps = 60;
        int bitrateKbps = 12000;
    };

    H264Encoder() = default;
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    bool init(ID3D11Device* device, LUID adapterLuid, const Params& params, std::function<void()> wake);

    // Xử lý mọi sự kiện đang chờ, không chặn. Trả về false nếu encoder lỗi.
    bool processEvents(const std::function<void(EncodedFrame&&)>& onOutput);
    int pendingInputRequests() const { return needInput_; }
    bool submit(ID3D11Texture2D* nv12, int64_t timestamp, bool forceKeyframe);
    void setBitrate(int kbps);
    void shutdown();
    const std::string& name() const { return name_; }

private:
    class EventCallback;

    bool configure(IMFTransform* mft);
    bool drainOutput(const std::function<void(EncodedFrame&&)>& onOutput);
    void onEvent(IMFMediaEvent* event);
    void onEventError(HRESULT hr);

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> eventGen_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    UINT resetToken_ = 0;
    EventCallback* callback_ = nullptr;
    DWORD inputId_ = 0;
    DWORD outputId_ = 0;
    Params params_;
    std::string name_;
    std::vector<std::byte> sequenceHeader_;
    int keyframesLogged_ = 0;

    std::function<void()> wake_;
    std::mutex queueMutex_;
    std::deque<ComPtr<IMFMediaEvent>> queue_;
    bool fatal_ = false;
    std::atomic<bool> shuttingDown_{false};
    int needInput_ = 0;
};

}  // namespace rd
