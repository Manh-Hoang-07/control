#pragma once

#include <rtc/rtc.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "capture.h"
#include "encoder.h"

namespace rd {

// Một phiên WebRTC với một viewer: video track H.264 và DataChannel điều khiển/truyền dữ liệu.
class Session : public std::enable_shared_from_this<Session> {
public:
    struct Callbacks {
        std::function<void(nlohmann::json data)> sendSignal;
        std::function<void(const std::byte* data, size_t size)> onInput;
        std::function<void(std::string message)> onFileText;
        std::function<void(std::vector<std::byte> data)> onFileData;
        std::function<void()> onKeyframeRequest;
        std::function<void(int level)> onQuality;
        std::function<void(bool connected)> onState;
    };

    Session(std::string id, std::vector<rtc::IceServer> iceServers, Callbacks callbacks);
    ~Session();

    void start();
    void onSignal(const nlohmann::json& data);
    void close();

    void sendVideo(const EncodedFrame& frame);
    void sendCursorPos(float x, float y, bool visible);
    void sendCursorShape(const PointerShape& shape);
    void setDisplay(int width, int height);
    bool sendFileText(const nlohmann::json& message);
    bool sendFileData(const std::vector<std::byte>& data);
    size_t fileBufferedAmount() const;
    bool fileChannelOpen() const;

    const std::string& id() const { return id_; }

private:
    void setupChannel(const std::shared_ptr<rtc::DataChannel>& channel);
    void onControlText(const std::string& text);
    void sendDisplayInfo();
    void sendShape();

    std::string id_;
    std::vector<rtc::IceServer> iceServers_;
    Callbacks cb_;

    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> video_;
    std::shared_ptr<rtc::DataChannel> motion_;
    std::shared_ptr<rtc::DataChannel> events_;
    std::shared_ptr<rtc::DataChannel> control_;
    std::shared_ptr<rtc::DataChannel> files_;

    std::mutex mutex_;
    PointerShape shape_;
    bool haveShape_ = false;
    int displayW_ = 0;
    int displayH_ = 0;
    std::atomic<uint16_t> cursorSeq_{0};
    std::atomic<uint16_t> shapeSeq_{0};
    std::atomic<bool> closed_{false};
};

}  // namespace rd
