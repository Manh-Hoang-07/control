#include "pipeline.h"

#include <chrono>
#include <vector>

#include "converter.h"
#include "log.h"

namespace rd {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kRefreshInterval = std::chrono::milliseconds(1000);  // gửi lại khi màn hình đứng yên
constexpr size_t kMaxPool = 4;  // Giới hạn frame đang bay vào encoder; mailbox vẫn chỉ giữ frame mới nhất.

struct PoolEntry {
    ComPtr<ID3D11Texture2D> texture;
    int64_t timestamp = 0;
    bool busy = false;
};

// Kích thước mã hóa: thu nhỏ theo maxWidth, giữ tỷ lệ, làm tròn số chẵn (yêu cầu của NV12).
void outputSize(int inW, int inH, int maxWidth, int& outW, int& outH) {
    outW = inW;
    outH = inH;
    if (maxWidth > 0 && inW > maxWidth) {
        outW = maxWidth;
        outH = static_cast<int>(static_cast<int64_t>(inH) * maxWidth / inW);
    }
    outW &= ~1;
    outH &= ~1;
}

}  // namespace

Pipeline::~Pipeline() {
    stop();
}

void Pipeline::start(const PipelineParams& params, PipelineCallbacks callbacks) {
    stop();
    params_ = params;
    cb_ = std::move(callbacks);
    stop_ = false;
    keyframeRequested_ = true;
    thread_ = std::thread([this] { supervisor(); });
}

void Pipeline::stop() {
    stop_ = true;
    wake();
    if (thread_.joinable()) thread_.join();
}

void Pipeline::wake() {
    {
        std::lock_guard lock(mutex_);
        encoderWoke_ = true;
    }
    cv_.notify_all();
}

void Pipeline::supervisor() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!stop_) {
        if (!runEpoch() && !stop_) {
            // Lỗi khởi tạo (ví dụ đang ở màn hình UAC/khóa): thử lại sau.
            std::unique_lock lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return stop_.load(); });
        }
    }
}

// Một "epoch" = một lần khởi tạo capture + encoder. Khi màn hình đổi độ phân giải,
// đổi desktop (UAC, khóa máy) hoặc driver reset, epoch kết thúc và được tạo lại.
bool Pipeline::runEpoch() {
    auto capturePtr = createCapture(params_.output);
    if (!capturePtr) return false;
    ScreenCapture& capture = *capturePtr;

    int outW = 0, outH = 0;
    outputSize(capture.width(), capture.height(), params_.maxWidth, outW, outH);

    // Mailbox: texture BGRA chứa frame mới nhất.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(capture.width());
    td.Height = static_cast<UINT>(capture.height());
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> latest;
    if (FAILED(capture.device()->CreateTexture2D(&td, nullptr, &latest))) return false;
    mailbox_ = latest;

    VideoConverter converter;
    if (!converter.init(capture.device(), capture.context(), capture.width(), capture.height(), outW, outH, params_.fps)) {
        return false;
    }

    H264Encoder encoder;
    H264Encoder::Params ep{outW, outH, params_.fps, params_.bitrateKbps};
    if (!encoder.init(capture.device(), capture.adapterLuid(), ep, [this] { wake(); })) return false;

    if (cb_.onDisplay) cb_.onDisplay(capture.width(), capture.height(), capture.desktopRect());

    {
        std::lock_guard lock(mutex_);
        lost_ = false;
        hasNewFrame_ = false;
    }
    keyframeRequested_ = true;

    std::thread captureThread([&] { captureLoop(capture); });

    std::vector<PoolEntry> pool;
    const auto epochStart = Clock::now();
    const auto minGap = std::chrono::microseconds(800'000 / params_.fps);  // không mã hóa nhanh hơn fps
    auto lastSubmit = Clock::now() - kRefreshInterval;
    int framesOut = 0;
    uint64_t poolFullCount = 0;
    auto statsStart = Clock::now();

    auto onOutput = [&](EncodedFrame&& frame) {
        for (auto& e : pool) {
            if (e.busy && e.timestamp <= frame.timestamp) e.busy = false;
        }
        ++framesOut;
        if (cb_.onVideo) cb_.onVideo(frame);
    };

    bool ok = true;
    while (!stop_) {
        bool doSubmit = false;
        bool newFrame = false;
        {
            std::unique_lock lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
                return stop_ || lost_ || encoderWoke_ || (hasNewFrame_ && encoder.pendingInputRequests() > 0);
            });
            encoderWoke_ = false;
            if (lost_) break;
        }

        if (!encoder.processEvents(onOutput)) {
            ok = false;
            break;
        }

        const auto now = Clock::now();
        {
            std::lock_guard lock(mutex_);
            newFrame = hasNewFrame_;
        }
        if (encoder.pendingInputRequests() > 0 && now - lastSubmit >= minGap) {
            doSubmit = newFrame || keyframeRequested_ || (now - lastSubmit >= kRefreshInterval);
        }
        if (!doSubmit) continue;

        PoolEntry* slot = nullptr;
        for (auto& e : pool) {
            if (!e.busy) {
                slot = &e;
                break;
            }
        }
        if (!slot && pool.size() < kMaxPool) {
            auto tex = converter.createOutputTexture();
            if (!tex) {
                ok = false;
                break;
            }
            pool.push_back({tex, 0, false});
            slot = &pool.back();
        }
        if (!slot) {
            ++poolFullCount;
            continue;  // encoder đang giữ hết texture: đợi output
        }

        const int64_t ts = std::chrono::duration_cast<std::chrono::nanoseconds>(now - epochStart).count() / 100;
        {
            // Giữ mutex để thread capture không ghi vào mailbox giữa lúc chuyển màu.
            std::lock_guard lock(mutex_);
            hasNewFrame_ = false;
            if (!converter.convert(latest.Get(), slot->texture.Get())) {
                ok = false;
                break;
            }
        }
        const bool key = keyframeRequested_.exchange(false);
        if (!encoder.submit(slot->texture.Get(), ts, key)) {
            ok = false;
            break;
        }
        slot->busy = true;
        slot->timestamp = ts;
        lastSubmit = now;

        if (now - statsStart >= std::chrono::seconds(10)) {
            const double secs = std::chrono::duration<double>(now - statsStart).count();
            log("Video: {:.1f} fps, encoder pool đầy {} lần", framesOut / secs, poolFullCount);
            framesOut = 0;
            poolFullCount = 0;
            statsStart = now;
        }
    }

    {
        std::lock_guard lock(mutex_);
        lost_ = true;
    }
    cv_.notify_all();
    captureThread.join();
    encoder.shutdown();
    mailbox_.Reset();
    return ok;
}

void Pipeline::captureLoop(ScreenCapture& capture) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    while (!stop_) {
        {
            std::lock_guard lock(mutex_);
            if (lost_) return;
        }
        const auto status = capture.next(100, [&](ID3D11Texture2D* frame) {
            // Ghi đè mailbox bằng frame mới nhất (sao chép trên GPU, rất nhanh).
            std::lock_guard lock(mutex_);
            capture.context()->CopyResource(mailbox_.Get(), frame);
            hasNewFrame_ = true;
        });

        if (status == ScreenCapture::Status::NewFrame) {
            cv_.notify_all();
        } else if (status == ScreenCapture::Status::Lost || status == ScreenCapture::Status::Error) {
            log("Mất luồng chụp màn hình, khởi tạo lại");
            {
                std::lock_guard lock(mutex_);
                lost_ = true;
            }
            cv_.notify_all();
            return;
        }

        if (capture.pointerChanged() && cb_.onCursorPos) {
            const POINT p = capture.pointerPos();
            cb_.onCursorPos(static_cast<float>(p.x) / capture.width(), static_cast<float>(p.y) / capture.height(),
                            capture.pointerVisible());
        }
        PointerShape shape;
        if (capture.takePointerShape(shape) && cb_.onCursorShape) cb_.onCursorShape(shape);
    }
}

}  // namespace rd
