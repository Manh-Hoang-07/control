#include "session.h"

#include <algorithm>
#include <cstring>

#include "protocol.h"
#include "util.h"

namespace rv {

using json = nlohmann::json;
namespace proto = rd::proto;

namespace {

uint16_t toU16(float v) {
    return static_cast<uint16_t>(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f);
}

std::vector<rtc::IceServer> parseIceServers(const json& list) {
    std::vector<rtc::IceServer> result;
    if (!list.is_array()) return result;
    for (const auto& entry : list) {
        if (!entry.is_object() || !entry.contains("urls")) continue;
        std::vector<std::string> urls;
        if (entry["urls"].is_string()) {
            urls.push_back(entry["urls"].get<std::string>());
        } else if (entry["urls"].is_array()) {
            for (const auto& url : entry["urls"])
                if (url.is_string()) urls.push_back(url.get<std::string>());
        }
        for (const auto& url : urls) {
            try {
                rtc::IceServer server(url);
                if (entry.contains("username") && entry["username"].is_string())
                    server.username = entry["username"].get<std::string>();
                if (entry.contains("credential") && entry["credential"].is_string())
                    server.password = entry["credential"].get<std::string>();
                result.push_back(server);
            } catch (...) {
                log("Bỏ qua ICE server không hợp lệ: %s", url.c_str());
            }
        }
    }
    return result;
}

std::string reasonText(const std::string& reason) {
    if (reason == "offline") return "Máy tính không online hoặc sai ID";
    if (reason == "bad-password") return "Sai mật khẩu";
    if (reason == "busy") return "Máy tính đang có phiên điều khiển khác";
    if (reason == "rate-limited") return "Thử quá nhiều lần, vui lòng đợi 1 phút";
    if (reason == "unauthorized") return "Tài khoản không có quyền truy cập máy này";
    if (reason == "not-paired") return "Máy này chưa được ghép với tài khoản";
    return "Bị từ chối (" + reason + ")";
}

}  // namespace

ViewerSession::ViewerSession(Callbacks cb) : cb_(std::move(cb)) {}

ViewerSession::~ViewerSession() {
    close();
}

void ViewerSession::start(const std::string& server, const std::string& token, const std::string& deviceId) {
    token_ = token;
    deviceId_ = deviceId;
    std::weak_ptr<ViewerSession> weak = weak_from_this();
    auto ws = std::make_shared<rtc::WebSocket>();
    {
        std::lock_guard lock(mutex_);
        ws_ = ws;
    }
    ws->onOpen([weak] {
        if (auto s = weak.lock()) {
            if (s->cb_.onStatus) s->cb_.onStatus("Đang xác thực tài khoản…");
            s->wsSend({{"type", "authenticate"}, {"token", s->token_}});
        }
    });
    ws->onMessage([weak](rtc::message_variant msg) {
        auto s = weak.lock();
        if (!s) return;
        if (auto* text = std::get_if<std::string>(&msg)) {
            auto m = json::parse(*text, nullptr, false);
            if (!m.is_discarded() && m.is_object()) s->onSignaling(m);
        }
    });
    ws->onError([weak](std::string err) {
        if (auto s = weak.lock()) {
            if (!s->connected_) s->finish("Không kết nối được máy chủ: " + err);
        }
    });
    ws->onClosed([weak] {
        if (auto s = weak.lock()) {
            if (!s->connected_) s->finish("Kết nối signaling đã đóng trước khi phiên bắt đầu");
        }
    });
    try {
        ws->open(server);
    } catch (const std::exception& e) {
        finish(std::string("Địa chỉ máy chủ không hợp lệ: ") + e.what());
    }
}

void ViewerSession::wsSend(const json& m) {
    std::shared_ptr<rtc::WebSocket> ws;
    {
        std::lock_guard lock(mutex_);
        ws = ws_;
    }
    if (!ws || !ws->isOpen()) return;
    try {
        ws->send(m.dump());
    } catch (...) {
    }
}

void ViewerSession::onSignaling(const json& m) {
    const std::string type = m.value("type", "");
    if (type == "authenticated") {
        if (cb_.onStatus) cb_.onStatus("Đang yêu cầu máy tính xác nhận…");
        wsSend({{"type", "connect"}, {"id", deviceId_}});
    } else if (type == "auth-error") {
        finish(m.value("reason", "") == "unauthorized" ? "Phiên đăng nhập hết hạn. Đăng nhập lại."
                                                       : "Lỗi xác thực: " + m.value("reason", ""));
    } else if (type == "accepted") {
        if (cb_.onStatus) cb_.onStatus("Đang thiết lập kết nối trực tiếp…");
        createPeer(m.value("iceServers", json::array()));
    } else if (type == "rejected") {
        finish(reasonText(m.value("reason", "")));
    } else if (type == "signal") {
        std::shared_ptr<rtc::PeerConnection> pc;
        {
            std::lock_guard lock(mutex_);
            pc = pc_;
        }
        if (!pc) return;
        const json data = m.value("data", json::object());
        try {
            if (data.contains("sdp")) {
                pc->setRemoteDescription(rtc::Description(data["sdp"].get<std::string>(), data.value("sdpType", "offer")));
            } else if (data.contains("candidate")) {
                std::string mid = "0";
                if (data.contains("mid") && data["mid"].is_string()) mid = data["mid"].get<std::string>();
                pc->addRemoteCandidate(rtc::Candidate(data["candidate"].get<std::string>(), mid));
            }
        } catch (const std::exception& e) {
            log("Signal không hợp lệ: %s", e.what());
        }
    } else if (type == "peer-left") {
        finish("Máy tính đã ngắt kết nối");
    } else if (type == "error") {
        finish("Lỗi máy chủ: " + m.value("reason", ""));
    }
}

void ViewerSession::createPeer(const json& iceServers) {
    std::weak_ptr<ViewerSession> weak = weak_from_this();
    rtc::Configuration config;
    config.iceServers = parseIceServers(iceServers);
    auto pc = std::make_shared<rtc::PeerConnection>(config);
    {
        std::lock_guard lock(mutex_);
        pc_ = pc;
    }

    pc->onLocalDescription([weak](rtc::Description desc) {
        if (auto s = weak.lock())
            s->wsSend({{"type", "signal"}, {"data", {{"sdp", std::string(desc)}, {"sdpType", desc.typeString()}}}});
    });
    pc->onLocalCandidate([weak](rtc::Candidate cand) {
        if (auto s = weak.lock())
            s->wsSend({{"type", "signal"}, {"data", {{"candidate", cand.candidate()}, {"mid", cand.mid()}}}});
    });
    pc->onStateChange([weak](rtc::PeerConnection::State state) {
        auto s = weak.lock();
        if (!s || s->closed_) return;
        if (state == rtc::PeerConnection::State::Connected) {
            s->connected_ = true;
            if (s->cb_.onConnected) s->cb_.onConnected();
        } else if (state == rtc::PeerConnection::State::Failed) {
            s->finish("Kết nối thất bại (mạng chặn kết nối trực tiếp, cần TURN)");
        } else if (state == rtc::PeerConnection::State::Closed || state == rtc::PeerConnection::State::Disconnected) {
            s->finish("Đã ngắt kết nối");
        }
    });
    pc->onTrack([weak](std::shared_ptr<rtc::Track> track) {
        auto s = weak.lock();
        if (!s || track->description().type() != "video") return;
        auto depacketizer = std::make_shared<rtc::H264RtpDepacketizer>(rtc::NalUnit::Separator::LongStartSequence);
        depacketizer->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        track->setMediaHandler(depacketizer);
        track->onFrame([weak](rtc::binary data, rtc::FrameInfo) {
            auto self = weak.lock();
            if (self && !self->closed_ && self->cb_.onVideoFrame) self->cb_.onVideoFrame(std::move(data));
        });
        {
            std::lock_guard lock(s->mutex_);
            s->video_ = track;
        }
    });
    pc->onDataChannel([weak](std::shared_ptr<rtc::DataChannel> ch) {
        if (auto s = weak.lock()) s->setupChannel(ch);
    });
}

void ViewerSession::setupChannel(const std::shared_ptr<rtc::DataChannel>& ch) {
    std::weak_ptr<ViewerSession> weak = weak_from_this();
    const std::string label = ch->label();
    {
        std::lock_guard lock(mutex_);
        if (label == "motion") motion_ = ch;
        else if (label == "events") events_ = ch;
        else if (label == "control") control_ = ch;
        else if (label == "files") files_ = ch;
    }
    ch->onMessage([weak, label](rtc::message_variant msg) {
        auto s = weak.lock();
        if (!s || s->closed_) return;
        if (label == "control") s->onControlMessage(msg);
        else if (label == "motion") s->onMotionMessage(msg);
        else if (label == "files") {
            if (auto* text = std::get_if<std::string>(&msg)) {
                if (s->cb_.onFileText) s->cb_.onFileText(*text);
            } else if (auto* bin = std::get_if<rtc::binary>(&msg)) {
                if (s->cb_.onFileData) s->cb_.onFileData(bin->data(), bin->size());
            }
        }
    });
    ch->onOpen([weak, label] {
        auto s = weak.lock();
        if (!s) return;
        if (label == "control") {
            s->setQuality(s->quality_);
            s->requestKeyframe();
        }
        if (label == "files" && s->cb_.onFilesOpen) s->cb_.onFilesOpen();
    });
    if (ch->isOpen() && label == "files" && cb_.onFilesOpen) cb_.onFilesOpen();
}

void ViewerSession::onControlMessage(const rtc::message_variant& msg) {
    if (auto* text = std::get_if<std::string>(&msg)) {
        auto m = json::parse(*text, nullptr, false);
        if (m.is_discarded() || !m.is_object()) return;
        if (m.value("t", "") == "display" && cb_.onDisplay) cb_.onDisplay(m.value("w", 0), m.value("h", 0));
        return;
    }
    const auto* bin = std::get_if<rtc::binary>(&msg);
    if (!bin || bin->size() < proto::kHeaderSize) return;
    const std::byte* p = bin->data();
    if (static_cast<uint8_t>(p[0]) == proto::CursorShape && bin->size() >= proto::kHeaderSize + 8) {
        const int w = proto::readU16(p + 4), h = proto::readU16(p + 6);
        const int hx = proto::readU16(p + 8), hy = proto::readU16(p + 10);
        const size_t bytes = static_cast<size_t>(w) * h * 4;
        if (w <= 0 || h <= 0 || w > 256 || h > 256 || bin->size() < proto::kHeaderSize + 8 + bytes) return;
        std::vector<uint8_t> rgba(bytes);
        std::memcpy(rgba.data(), p + 12, bytes);
        if (cb_.onCursorShape) cb_.onCursorShape(w, h, hx, hy, std::move(rgba));
    }
}

void ViewerSession::onMotionMessage(const rtc::message_variant& msg) {
    const auto* bin = std::get_if<rtc::binary>(&msg);
    if (!bin || bin->size() < proto::kHeaderSize + 5) return;
    const std::byte* p = bin->data();
    if (static_cast<uint8_t>(p[0]) != proto::CursorPos) return;
    const uint16_t seq = proto::readU16(p + 2);
    if (haveCursorSeq_ && !proto::seqNewer(seq, lastCursorSeq_)) return;
    haveCursorSeq_ = true;
    lastCursorSeq_ = seq;
    const float x = proto::readU16(p + 4) / 65535.0f, y = proto::readU16(p + 6) / 65535.0f;
    const bool visible = static_cast<uint8_t>(p[8]) != 0;
    if (cb_.onCursorPos) cb_.onCursorPos(x, y, visible);
}

void ViewerSession::finish(const std::string& reason) {
    if (finished_.exchange(true)) return;
    if (cb_.onEnded) cb_.onEnded(reason);
}

void ViewerSession::close() {
    if (closed_.exchange(true)) return;
    std::shared_ptr<rtc::WebSocket> ws;
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard lock(mutex_);
        ws = std::move(ws_);
        pc = std::move(pc_);
        video_.reset();
        motion_.reset();
        events_.reset();
        control_.reset();
        files_.reset();
    }
    if (ws && ws->isOpen()) {
        try {
            ws->send(json{{"type", "bye"}}.dump());
        } catch (...) {
        }
    }
    if (pc) {
        pc->resetCallbacks();
        pc->close();
    }
    if (ws) {
        ws->resetCallbacks();
        ws->close();
    }
}

void ViewerSession::sendBinary(const std::shared_ptr<rtc::DataChannel>& ch, std::vector<std::byte>&& msg) {
    if (!ch || closed_) return;
    try {
        if (ch->isOpen()) ch->send(std::move(msg));
    } catch (...) {
    }
}

void ViewerSession::sendMouseAbs(float nx, float ny) {
    auto msg = proto::header(proto::MouseAbs, ++motionSeq_, 4);
    proto::writeU16(msg, toU16(nx));
    proto::writeU16(msg, toU16(ny));
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = motion_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::sendMouseButton(int button, bool down) {
    auto msg = proto::header(proto::MouseButton, ++eventSeq_, 2);
    msg.push_back(static_cast<std::byte>(button));
    msg.push_back(static_cast<std::byte>(down ? 1 : 0));
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = events_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::sendMouseWheel(int dx, int dy) {
    auto msg = proto::header(proto::MouseWheel, ++eventSeq_, 4);
    proto::writeU16(msg, static_cast<uint16_t>(static_cast<int16_t>(std::clamp(dx, -32768, 32767))));
    proto::writeU16(msg, static_cast<uint16_t>(static_cast<int16_t>(std::clamp(dy, -32768, 32767))));
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = events_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::sendKey(uint16_t scancode, bool down) {
    auto msg = proto::header(proto::Key, ++eventSeq_, 3);
    proto::writeU16(msg, scancode);
    msg.push_back(static_cast<std::byte>(down ? 1 : 0));
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = events_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::sendText(const std::string& utf8) {
    auto msg = proto::header(proto::Text, ++eventSeq_, utf8.size());
    const auto* p = reinterpret_cast<const std::byte*>(utf8.data());
    msg.insert(msg.end(), p, p + utf8.size());
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = events_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::sendReleaseAll() {
    auto msg = proto::header(proto::ReleaseAll, ++eventSeq_, 0);
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = events_;
    }
    sendBinary(ch, std::move(msg));
}

void ViewerSession::setQuality(int level) {
    quality_ = level;
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = control_;
    }
    try {
        if (ch && ch->isOpen()) ch->send(json{{"t", "quality"}, {"level", level}}.dump());
    } catch (...) {
    }
}

void ViewerSession::requestKeyframe() {
    std::shared_ptr<rtc::DataChannel> ch;
    std::shared_ptr<rtc::Track> video;
    {
        std::lock_guard lock(mutex_);
        ch = control_;
        video = video_;
    }
    try {
        if (ch && ch->isOpen()) ch->send(json{{"t", "keyframe"}}.dump());
        if (video && video->isOpen()) video->requestKeyframe();
    } catch (...) {
    }
}

bool ViewerSession::sendFileText(const json& message) {
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = files_;
    }
    if (closed_ || !ch || !ch->isOpen()) return false;
    try {
        ch->send(message.dump());
        return true;
    } catch (const std::exception& e) {
        log("Gửi thông điệp file lỗi: %s", e.what());
        return false;
    }
}

bool ViewerSession::sendFileData(const std::vector<std::byte>& data) {
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard lock(mutex_);
        ch = files_;
    }
    if (closed_ || !ch || !ch->isOpen()) return false;
    try {
        ch->send(rtc::binary(data.begin(), data.end()));
        return true;
    } catch (const std::exception& e) {
        log("Gửi dữ liệu file lỗi: %s", e.what());
        return false;
    }
}

size_t ViewerSession::fileBuffered() const {
    std::shared_ptr<rtc::DataChannel> ch;
    {
        auto* self = const_cast<ViewerSession*>(this);
        std::lock_guard lock(self->mutex_);
        ch = files_;
    }
    return ch ? ch->bufferedAmount() : 0;
}

bool ViewerSession::fileOpen() const {
    std::shared_ptr<rtc::DataChannel> ch;
    {
        auto* self = const_cast<ViewerSession*>(this);
        std::lock_guard lock(self->mutex_);
        ch = files_;
    }
    return !closed_ && ch && ch->isOpen();
}

}  // namespace rv
