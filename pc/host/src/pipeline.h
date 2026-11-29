#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "capture.h"
#include "encoder.h"

namespace rd {

struct PipelineParams {
    int output = 0;
    int fps = 60;
    int bitrateKbps = 12000;
    int maxWidth = 1920;
};

struct PipelineCallbacks {
    std::function<void(const EncodedFrame&)> onVideo;
    std::function<void(float x, float y, bool visible)> onCursorPos;
    std::function<void(const PointerShape&)> onCursorShape;
    std::function<void(int width, int height, RECT desktop)> onDisplay;
};

// Chụp màn hình -> chuyển màu -> mã hóa, theo nguyên tắc "frame mới nhất luôn thắng":
// thread capture ghi đè một texture duy nhất (mailbox); encoder chỉ lấy frame khi nó sẵn sàng,
// frame cũ chưa kịp mã hóa thì bị bỏ, không bao giờ xếp hàng.
class Pipeline {
public:
    ~Pipeline();
    void start(const PipelineParams& params, PipelineCallbacks callbacks);
    void stop();
    void requestKeyframe() { keyframeRequested_ = true; wake(); }

private:
    void supervisor();
    bool runEpoch();
    void captureLoop(ScreenCapture& capture);
    void wake();

    PipelineParams params_;
    PipelineCallbacks cb_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> keyframeRequested_{false};

    std::mutex mutex_;
    std::condition_variable cv_;
    ComPtr<ID3D11Texture2D> mailbox_;  // frame mới nhất (BGRA), bảo vệ bởi mutex_
    bool lost_ = false;
    bool hasNewFrame_ = false;
    bool encoderWoke_ = false;
};

}  // namespace rd
