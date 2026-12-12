#include "session.h"

#include <algorithm>
#include <chrono>

#include "log.h"
#include "protocol.h"

namespace rd {

using json = nlohmann::json;

namespace {

constexpr rtc::SSRC kVideoSsrc = 0x52440001;
constexpr int kPayloadType = 96;
constexpr int kPlayoutDelayExtId = 6;
const char* kPlayoutDelayUri = "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay";

uint16_t toU16(float v) {
    return static_cast<uint16_t>(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f);
}

}  // namespace

Session::Session(std::string id, std::vector<rtc::IceServer> iceServers, Callbacks callbacks)
    : id_(std::move(id)), iceServers_(std::move(iceServers)), cb_(std::move(callbacks)) {}

Session::~Session() {
    close();
}

void Session::start() {
    std::weak_ptr<Session> weak = weak_from_this();

    rtc::Configuration config;
    config.iceServers = iceServers_;
    config.disableAutoNegotiation = true;  // tự tạo offer sau khi đã thêm track và channel
    pc_ = std::make_shared<rtc::PeerConnection>(config);

    pc_->onLocalDescription([weak](rtc::Description desc) {
        if (auto s = weak.lock()) s->cb_.sendSignal({{"sdp", std::string(desc)}, {"sdpType", desc.typeString()}});
    });
    pc_->onLocalCandidate([weak](rtc::Candidate cand) {
        if (auto s = weak.lock()) s->cb_.sendSignal({{"candidate", cand.candidate()}, {"mid", cand.mid()}});
    });
    pc_->onStateChange([weak](rtc::PeerConnection::State state) {
        auto s = weak.lock();
        if (!s || s->closed_) return;
        if (state == rtc::PeerConnection::State::Connected) s->cb_.onState(true);
        else if (state == rtc::PeerConnection::State::Failed || state == rtc::PeerConnection::State::Closed) s->cb_.onState(false);
    });

    // ----- video track H.264 -----
    rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
    media.addH264Codec(kPayloadType, "profile-level-id=42e032;packetization-mode=1;level-asymmetry-allowed=1");
    media.addSSRC(kVideoSsrc, "remotedesk-video", "remotedesk", "screen");
    media.addExtMap(rtc::Description::Entry::ExtMap(kPlayoutDelayExtId, kPlayoutDelayUri));
    video_ = pc_->addTrack(media);

    auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(kVideoSsrc, "remotedesk-video", kPayloadType,
                                                                   rtc::H264RtpPacketizer::ClockRate);
    // playout-delay = 0: bên nhận hiển thị frame ngay khi giải mã xong, không đệm thêm.
    rtpConfig->playoutDelayId = kPlayoutDelayExtId;
    rtpConfig->playoutDelayMin = 0;
    rtpConfig->playoutDelayMax = 0;

    auto packetizer = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, rtpConfig);
    packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtpConfig));
    packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>(2048));
    packetizer->addToChain(std::make_shared<rtc::PliHandler>([weak] {
        if (auto s = weak.lock()) s->cb_.onKeyframeRequest();
    }));
    video_->setMediaHandler(packetizer);
    video_->onOpen([weak] {
        if (auto s = weak.lock()) s->cb_.onKeyframeRequest();
    });

    // ----- data channels -----
    rtc::DataChannelInit motionInit;
    motionInit.reliability.unordered = true;
    motionInit.reliability.maxRetransmits = 0;
    motion_ = pc_->createDataChannel("motion", motionInit);
    events_ = pc_->createDataChannel("events");
    control_ = pc_->createDataChannel("control");
    files_ = pc_->createDataChannel("files");
    setupChannel(motion_);
    setupChannel(events_);
    setupChannel(control_);
    setupChannel(files_);

    pc_->setLocalDescription(rtc::Description::Type::Offer);
}

void Session::setupChannel(const std::shared_ptr<rtc::DataChannel>& channel) {
    std::weak_ptr<Session> weak = weak_from_this();
    const bool isControl = channel == control_;
    const bool isFiles = channel == files_;
    channel->onMessage([weak, isControl, isFiles](rtc::message_variant msg) {
        auto s = weak.lock();
        if (!s || s->closed_) return;
        if (auto* bin = std::get_if<rtc::binary>(&msg)) {
            if (isFiles) {
                s->cb_.onFileData(std::vector<std::byte>(bin->begin(), bin->end()));
            } else if (!isControl) {
                s->cb_.onInput(bin->data(), bin->size());
            }
        } else if (auto* text = std::get_if<std::string>(&msg)) {
            if (isControl) s->onControlText(*text);
            else if (isFiles) s->cb_.onFileText(*text);
        }
    });
    if (isControl) {
        channel->onOpen([weak] {
            if (auto s = weak.lock()) {
                s->sendDisplayInfo();
                s->sendShape();
            }
        });
    }
}

void Session::onControlText(const std::string& text) {
    try {
        const json m = json::parse(text);
        const std::string t = m.value("t", "");
        if (t == "ping") {
            if (control_ && control_->isOpen()) control_->send(json{{"t", "pong"}, {"ts", m.value("ts", 0.0)}}.dump());
        } else if (t == "quality") {
            const int level = m.value("level", 0);
            if (level >= 1 && level <= 5) cb_.onQuality(level);
        } else if (t == "keyframe") {
            cb_.onKeyframeRequest();
        }
    } catch (...) {
    }
}

void Session::onSignal(const json& data) {
    if (!pc_) return;
    try {
        if (data.contains("sdp")) {
            pc_->setRemoteDescription(rtc::Description(data["sdp"].get<std::string>(), data.value("sdpType", "answer")));
        } else if (data.contains("candidate")) {
            std::string mid = "0";
            if (data.contains("mid") && data["mid"].is_string()) mid = data["mid"].get<std::string>();
            pc_->addRemoteCandidate(rtc::Candidate(data["candidate"].get<std::string>(), mid));
        }
    } catch (const std::exception& e) {
        log("Signal không hợp lệ: {}", e.what());
    }
}

void Session::close() {
    if (closed_.exchange(true)) return;
    if (pc_) {
        pc_->resetCallbacks();
        pc_->close();
    }
}

void Session::sendVideo(const EncodedFrame& frame) {
    if (closed_ || !video_ || !video_->isOpen()) return;
    try {
        video_->sendFrame(frame.data.data(), frame.data.size(),
                          rtc::FrameInfo(std::chrono::duration<double>(static_cast<double>(frame.timestamp) / 1e7)));
    } catch (const std::exception& e) {
        log("Gửi video lỗi: {}", e.what());
    }
}

void Session::sendCursorPos(float x, float y, bool visible) {
    if (closed_ || !motion_ || !motion_->isOpen()) return;
    auto msg = proto::header(proto::CursorPos, ++cursorSeq_, 5);
    proto::writeU16(msg, toU16(x));
    proto::writeU16(msg, toU16(y));
    msg.push_back(std::byte{static_cast<uint8_t>(visible ? 1 : 0)});
    try {
        motion_->send(msg);
    } catch (...) {
    }
}

void Session::sendCursorShape(const PointerShape& shape) {
    {
        std::lock_guard lock(mutex_);
        shape_ = shape;
        haveShape_ = true;
    }
    sendShape();
}

void Session::sendShape() {
    if (closed_ || !control_ || !control_->isOpen()) return;
    std::vector<std::byte> msg;
    {
        std::lock_guard lock(mutex_);
        if (!haveShape_) return;
        msg = proto::header(proto::CursorShape, ++shapeSeq_, 8 + shape_.rgba.size());
        proto::writeU16(msg, static_cast<uint16_t>(shape_.width));
        proto::writeU16(msg, static_cast<uint16_t>(shape_.height));
        proto::writeU16(msg, static_cast<uint16_t>(shape_.hotX));
        proto::writeU16(msg, static_cast<uint16_t>(shape_.hotY));
        const auto* p = reinterpret_cast<const std::byte*>(shape_.rgba.data());
        msg.insert(msg.end(), p, p + shape_.rgba.size());
    }
    try {
        control_->send(msg);
    } catch (...) {
    }
}

void Session::setDisplay(int width, int height) {
    {
        std::lock_guard lock(mutex_);
        displayW_ = width;
        displayH_ = height;
    }
    sendDisplayInfo();
}

// Lưu ý: rtc::Channel::send() trả false khi message được đưa vào hàng đợi (buffered) chứ không
// phải lỗi; lỗi thật được báo bằng exception. Vì vậy chỉ coi là thất bại khi kênh đóng hoặc ném lỗi.
bool Session::sendFileText(const json& message) {
    if (closed_ || !files_ || !files_->isOpen()) return false;
    try {
        files_->send(message.dump());
        return true;
    } catch (const std::exception& e) {
        log("Gửi thông điệp file lỗi: {}", e.what());
        return false;
    }
}

bool Session::sendFileData(const std::vector<std::byte>& data) {
    if (closed_ || !files_ || !files_->isOpen()) return false;
    try {
        files_->send(rtc::binary(data.begin(), data.end()));
        return true;
    } catch (const std::exception& e) {
        log("Gửi dữ liệu file lỗi: {}", e.what());
        return false;
    }
}

size_t Session::fileBufferedAmount() const {
    return files_ ? files_->bufferedAmount() : 0;
}

bool Session::fileChannelOpen() const {
    return !closed_ && files_ && files_->isOpen();
}

void Session::sendDisplayInfo() {
    if (closed_ || !control_ || !control_->isOpen()) return;
    int w, h;
    {
        std::lock_guard lock(mutex_);
        w = displayW_;
        h = displayH_;
    }
    if (w <= 0 || h <= 0) return;
    try {
        control_->send(json{{"t", "display"}, {"w", w}, {"h", h}}.dump());
    } catch (...) {
    }
}

}  // namespace rd
