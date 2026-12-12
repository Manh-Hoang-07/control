#pragma once
// Phiên điều khiển: signaling (WebSocket) + WebRTC (video H.264 + DataChannel).
// Host luôn tạo offer; Viewer trả answer. Xem docs/protocol.md.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>
#include <string>
#include <vector>

namespace rv {

class ViewerSession : public std::enable_shared_from_this<ViewerSession> {
public:
    struct Callbacks {
        std::function<void(const std::string& text)> onStatus;                 // tiến trình kết nối
        std::function<void()> onConnected;                                      // P2P đã thông
        std::function<void(const std::string& reason)> onEnded;               // phiên kết thúc / thất bại (gọi 1 lần)
        std::function<void(std::vector<std::byte>&& au)> onVideoFrame;         // access unit H.264 Annex-B
        std::function<void(int w, int h)> onDisplay;                            // kích thước màn hình Host
        std::function<void(float x, float y, bool visible)> onCursorPos;
        std::function<void(int w, int h, int hotX, int hotY, std::vector<uint8_t>&& rgba)> onCursorShape;
        std::function<void()> onFilesOpen;                                      // kênh files sẵn sàng
        std::function<void(const std::string& text)> onFileText;
        std::function<void(const std::byte* data, size_t size)> onFileData;
    };

    explicit ViewerSession(Callbacks cb);
    ~ViewerSession();

    // server: wss://host/ws, token: bearer token tài khoản, deviceId: ID Host đã ghép.
    void start(const std::string& server, const std::string& token, const std::string& deviceId);
    void close();  // gọi từ luồng UI, không gọi trong callback

    // Điều khiển (an toàn gọi từ nhiều luồng).
    void sendMouseAbs(float nx, float ny);
    void sendMouseButton(int button, bool down);
    void sendMouseWheel(int dx, int dy);
    void sendKey(uint16_t scancode, bool down);
    void sendText(const std::string& utf8);
    void sendReleaseAll();
    void requestKeyframe();
    // Mức 1 (mượt) .. 5 (nét). Gửi ngay nếu kênh đã mở, và gửi lại khi kênh vừa mở.
    void setQuality(int level);

    // Kênh files.
    bool sendFileText(const nlohmann::json& message);
    bool sendFileData(const std::vector<std::byte>& data);
    size_t fileBuffered() const;
    bool fileOpen() const;

private:
    void onSignaling(const nlohmann::json& m);
    void createPeer(const nlohmann::json& iceServers);
    void setupChannel(const std::shared_ptr<rtc::DataChannel>& ch);
    void onControlMessage(const rtc::message_variant& msg);
    void onMotionMessage(const rtc::message_variant& msg);
    void wsSend(const nlohmann::json& m);
    void finish(const std::string& reason);
    void sendBinary(const std::shared_ptr<rtc::DataChannel>& ch, std::vector<std::byte>&& msg);

    Callbacks cb_;
    mutable std::mutex mutex_;
    std::shared_ptr<rtc::WebSocket> ws_;
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> video_;
    std::shared_ptr<rtc::DataChannel> motion_, events_, control_, files_;
    std::string token_, deviceId_;
    std::atomic<bool> closed_{false};
    std::atomic<bool> finished_{false};
    std::atomic<bool> connected_{false};
    std::atomic<int> quality_{3};
    std::atomic<uint16_t> motionSeq_{0};
    std::atomic<uint16_t> eventSeq_{0};
    uint16_t lastCursorSeq_ = 0;
    bool haveCursorSeq_ = false;
};

}  // namespace rv
