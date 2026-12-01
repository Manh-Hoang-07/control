// RemoteDesk Windows Host (Giai đoạn 0)
//
// Luồng chính: kết nối signaling -> chờ yêu cầu điều khiển -> kiểm tra mật khẩu ->
// mở phiên WebRTC (video H.264 + DataChannel) -> chụp/mã hóa màn hình và nhận điều khiển.
// Mọi thay đổi trạng thái chạy trên một thread duy nhất (hàng đợi task) để tránh tranh chấp.

#include <windows.h>
#include <commdlg.h>
#include <mfapi.h>
#include <timeapi.h>

#include <rtc/rtc.hpp>

#include <share.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "capture.h"
#include "config.h"
#include "input.h"
#include "link_gui.h"
#include "log.h"
#include "pipeline.h"
#include "session.h"
#include "service.h"

namespace rd {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr uint64_t kMaxTransferBytes = 64ull * 1024 * 1024 * 1024;  // 64 GiB; client native ghi thẳng ra đĩa
constexpr size_t kTransferChunkBytes = 32 * 1024;
constexpr size_t kTransferHeaderBytes = 36;
constexpr size_t kMaxClipboardBytes = 64 * 1024;
constexpr size_t kBufferedSendLimit = 512 * 1024;
constexpr auto kLinkTimeout = std::chrono::seconds(25);

// Kết quả của lần liên kết tài khoản (--login / --link): 0 = đang chạy, 1 = thành công, 2 = lỗi.
std::atomic<int> g_linkResult{0};
std::mutex g_linkMutex;
std::string g_linkMessage;

void setLinkResult(bool ok, const std::string& message) {
    std::lock_guard lock(g_linkMutex);
    g_linkMessage = message;
    g_linkResult = ok ? 1 : 2;
}

enum class TransferMode { None, Sending, Receiving };

bool validTransferId(const std::string& id) {
    if (id.size() != 32) return false;
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::string newTransferId() {
    static const char digits[] = "0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<unsigned int> byte(0, 255);
    std::string id;
    id.reserve(32);
    for (int i = 0; i < 16; ++i) {
        const auto value = byte(random);
        id.push_back(digits[value >> 4]);
        id.push_back(digits[value & 0x0f]);
    }
    return id;
}

std::optional<std::filesystem::path> chooseFile(bool save, const std::wstring& suggestedName = {}) {
    std::vector<wchar_t> filename(32768);
    if (!suggestedName.empty()) {
        wcsncpy_s(filename.data(), filename.size(), suggestedName.c_str(), _TRUNCATE);
    }
    static constexpr wchar_t filter[] = L"Tất cả tệp\0*.*\0\0";
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = filename.data();
    dialog.nMaxFile = static_cast<DWORD>(filename.size());
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
                   (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
    if (!chosen) return std::nullopt;
    return std::filesystem::path(filename.data());
}

std::wstring safeFileName(const std::string& utf8) {
    std::wstring name = toWide(utf8);
    for (wchar_t& ch : name) {
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' || ch == L'/' ||
            ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            ch = L'_';
        }
    }
    while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
    if (name.empty() || name == L"." || name == L"..") return L"remote-file";
    return name;
}

std::string computerNameUtf8() {
    wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(buf, &size) && size > 0) {
        return toUtf8(std::wstring(buf, size));
    }
    return {};
}

std::string readConsoleLine(bool hideInput) {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD oldMode = 0;
    const bool hasConsole = (hIn != INVALID_HANDLE_VALUE) && GetConsoleMode(hIn, &oldMode);
    if (hasConsole && hideInput) {
        SetConsoleMode(hIn, oldMode & ~ENABLE_ECHO_INPUT);
    }
    char buffer[1024] = {};
    if (std::fgets(buffer, sizeof(buffer), stdin) == nullptr) {
        buffer[0] = '\0';
    }
    if (hasConsole && hideInput) {
        SetConsoleMode(hIn, oldMode);
        std::printf("\n");
    }
    std::string line(buffer);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    return line;
}

bool setClipboardText(const std::string& utf8) {
    if (utf8.size() > kMaxClipboardBytes) return false;
    const std::wstring text = toWide(utf8);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (!memory) return false;
    auto* buffer = static_cast<wchar_t*>(GlobalLock(memory));
    if (!buffer) {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(buffer, text.data(), text.size() * sizeof(wchar_t));
    buffer[text.size()] = L'\0';
    GlobalUnlock(memory);
    if (!OpenClipboard(nullptr)) {
        GlobalFree(memory);
        return false;
    }
    const bool emptied = EmptyClipboard() != FALSE;
    const bool stored = emptied && SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
    CloseClipboard();
    if (!stored) GlobalFree(memory);
    return stored;
}

std::optional<std::string> getClipboardText() {
    if (!OpenClipboard(nullptr)) return std::nullopt;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) {
        CloseClipboard();
        return std::string{};
    }
    const auto* text = static_cast<const wchar_t*>(GlobalLock(data));
    if (!text) {
        CloseClipboard();
        return std::nullopt;
    }
    const SIZE_T capacity = GlobalSize(data) / sizeof(wchar_t);
    size_t length = 0;
    while (length < capacity && text[length] != L'\0') ++length;
    std::optional<std::string> result;
    if (length < capacity) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
        if (bytes >= 0 && static_cast<size_t>(bytes) <= kMaxClipboardBytes) {
            std::string utf8(static_cast<size_t>(bytes), '\0');
            if (bytes == 0 || WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), utf8.data(), bytes,
                                                  nullptr, nullptr) == bytes) {
                result = std::move(utf8);
            }
        }
    }
    GlobalUnlock(data);
    CloseClipboard();
    return result;
}

}  // namespace

std::vector<rtc::IceServer> parseIceServers(const json& list) {
    std::vector<rtc::IceServer> result;
    if (!list.is_array()) return result;
    for (const auto& entry : list) {
        if (!entry.is_object() || !entry.contains("urls")) continue;
        std::vector<std::string> urls;
        if (entry["urls"].is_string()) {
            urls.push_back(entry["urls"].get<std::string>());
        } else if (entry["urls"].is_array()) {
            for (const auto& url : entry["urls"]) {
                if (url.is_string()) urls.push_back(url.get<std::string>());
            }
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
                log("Bỏ qua ICE server không hợp lệ: {}", url);
            }
        }
    }
    return result;
}

class Host {
public:
    explicit Host(Config cfg) : cfg_(std::move(cfg)) {}

    int run();
    void requestStop() {
        post([this] { stop_ = true; });
    }

private:
    void post(std::function<void()> task);
    void connectSignaling();
    void scheduleReconnect();
    void wsSend(const json& m);
    void onSignaling(const json& m);
    void handleConnect(const json& m);
    void handleTransferText(const std::string& sid, const std::string& text);
    void handleTransferData(const std::string& sid, const std::vector<std::byte>& data);
    void startOutgoingFile();
    void resetTransfer(bool removePartialFile);
    void startSession(const std::string& sid, const std::string& ip, std::vector<rtc::IceServer> iceServers);
    void endSession(const std::string& sid, const std::string& reason, bool notifyServer);
    void printBanner();

    Config cfg_;
    bool stop_ = false;

    std::mutex taskMutex_;
    std::condition_variable taskCv_;
    std::deque<std::function<void()>> tasks_;

    std::mutex wsMutex_;
    std::shared_ptr<rtc::WebSocket> ws_;
    bool reconnectPending_ = false;
    Clock::time_point reconnectAt_{};

    std::vector<rtc::IceServer> ice_;
    std::shared_ptr<Session> session_;
    Pipeline pipeline_;
    InputInjector input_;
    std::deque<Clock::time_point> failures_;
    std::string sessionPeerIp_;

    TransferMode transferMode_ = TransferMode::None;
    std::string transferSession_;
    std::string transferId_;
    std::string transferName_;
    std::filesystem::path transferPath_;
    std::ofstream incomingFile_;
    uint64_t transferSize_ = 0;
    uint64_t transferReceived_ = 0;
    uint32_t transferSequence_ = 0;
    std::shared_ptr<std::atomic_bool> transferCancel_;
    bool transferWorkerRunning_ = false;
    bool transferSendStarted_ = false;
    std::thread transferWorker_;
};

void Host::post(std::function<void()> task) {
    {
        std::lock_guard lock(taskMutex_);
        tasks_.push_back(std::move(task));
    }
    taskCv_.notify_one();
}

int Host::run() {
    const auto startedAt = Clock::now();
    connectSignaling();
    while (!stop_) {
        if (cfg_.loginOnly && g_linkResult == 0 && Clock::now() - startedAt > kLinkTimeout) {
            setLinkResult(false, "Không kết nối được máy chủ. Kiểm tra mạng và địa chỉ máy chủ.");
            stop_ = true;
        }
        std::function<void()> task;
        {
            std::unique_lock lock(taskMutex_);
            taskCv_.wait_for(lock, std::chrono::milliseconds(250), [this] { return !tasks_.empty(); });
            if (!tasks_.empty()) {
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
        }
        if (task) task();
        if (reconnectPending_ && Clock::now() >= reconnectAt_ && !stop_) {
            reconnectPending_ = false;
            connectSignaling();
        }
    }

    if (session_) endSession(session_->id(), "Host dừng", true);
    if (transferWorker_.joinable()) transferWorker_.join();
    std::shared_ptr<rtc::WebSocket> ws;
    {
        std::lock_guard lock(wsMutex_);
        ws.swap(ws_);
    }
    if (ws) {
        ws->resetCallbacks();
        ws->close();
    }
    return 0;
}

void Host::connectSignaling() {
    rtc::WebSocket::Configuration wc;
    wc.disableTlsVerification = cfg_.insecureTls;
    auto ws = std::make_shared<rtc::WebSocket>(wc);
    std::weak_ptr<rtc::WebSocket> weak = ws;

    auto isCurrent = [this, weak] {
        std::lock_guard lock(wsMutex_);
        return weak.lock() == ws_;
    };

    ws->onOpen([this, isCurrent] {
        post([this, isCurrent] {
            if (!isCurrent()) return;
            log("Đã kết nối signaling server, đăng ký Host");
            json registration{{"type", "register"}, {"key", cfg_.registrationKey}};
            const std::string hostName = computerNameUtf8();
            if (!hostName.empty()) registration["name"] = hostName;
            if (!cfg_.pairCode.empty()) registration["pairCode"] = cfg_.pairCode;
            if (!cfg_.accountEmail.empty() && !cfg_.accountPassword.empty()) {
                registration["accountEmail"] = cfg_.accountEmail;
                registration["accountPassword"] = cfg_.accountPassword;
            }
            wsSend(registration);
        });
    });
    ws->onClosed([this, isCurrent] {
        post([this, isCurrent] {
            if (isCurrent()) scheduleReconnect();
        });
    });
    ws->onError([this, isCurrent](std::string error) {
        post([this, isCurrent, error] {
            if (!isCurrent()) return;
            log("Signaling lỗi: {}", error);
            scheduleReconnect();
        });
    });
    ws->onMessage([this](rtc::message_variant msg) {
        if (auto* text = std::get_if<std::string>(&msg)) {
            try {
                json m = json::parse(*text);
                post([this, m = std::move(m)] { onSignaling(m); });
            } catch (...) {
            }
        }
    });

    {
        std::lock_guard lock(wsMutex_);
        ws_ = ws;
    }
    try {
        ws->open(cfg_.server);
    } catch (const std::exception& e) {
        log("Không mở được {}: {}", cfg_.server, e.what());
        scheduleReconnect();
    }
}

void Host::scheduleReconnect() {
    if (stop_ || reconnectPending_) return;
    log("Mất kết nối signaling, thử lại sau 3 giây (phiên P2P đang chạy không bị ảnh hưởng)");
    reconnectPending_ = true;
    reconnectAt_ = Clock::now() + std::chrono::seconds(3);
}

void Host::wsSend(const json& m) {
    std::shared_ptr<rtc::WebSocket> ws;
    {
        std::lock_guard lock(wsMutex_);
        ws = ws_;
    }
    if (!ws || !ws->isOpen()) return;
    try {
        ws->send(m.dump());
    } catch (...) {
    }
}

void Host::onSignaling(const json& m) {
    const std::string type = m.value("type", "");
    if (type == "registered") {
        const std::string id = m.value("id", "");
        std::string identityError;
        if (!rd::saveHostIdentity(id, cfg_.registrationKey, identityError)) {
            log("Không lưu được ID Host từ server: {}", identityError);
            stop_ = true;
            return;
        }
        cfg_.id = id;
        cfg_.accountPaired = m.value("accountPaired", false);
        cfg_.pairCode.clear();
        cfg_.accountPassword.clear();
        rd::signalServiceRegistrationComplete();
        ice_ = parseIceServers(m.value("iceServers", json::array()));
        if (cfg_.loginOnly) {
            std::printf("Da lien ket may tinh (ID: %s) voi tai khoan thanh cong!\n", cfg_.id.c_str());
            setLinkResult(true, "Đã liên kết máy này (ID " + cfg_.id + ") với tài khoản. Máy sẽ xuất hiện trong danh sách của viewer.");
            stop_ = true;
            return;
        }
        printBanner();
    } else if (type == "error") {
        const std::string reason = m.value("reason", "");
        log("Server báo lỗi: {}", reason);
        if (cfg_.loginOnly) {
            std::string text = "Máy chủ báo lỗi: " + reason;
            if (reason == "account-invalid-credentials") text = "Email hoặc mật khẩu tài khoản RemoteDesk không đúng.";
            else if (reason == "id-in-use") text = "Máy này đang được một Host khác sử dụng. Hãy thử lại sau vài giây.";
            else if (reason == "already-paired") text = "Máy này đã được ghép với một tài khoản.";
            else if (reason == "rate-limited") text = "Thử quá nhiều lần, vui lòng đợi rồi thử lại.";
            else if (reason == "pair-code-https-required") text = "Cần dùng địa chỉ wss:// (HTTPS).";
            setLinkResult(false, text);
        }
        if (reason == "id-in-use") {
            log("ID {} đang được một Host khác sử dụng. Dừng.", cfg_.id);
        } else if (reason == "unauthorized-host") {
            log("Khóa Host không hợp lệ; kiểm tra identity trên máy này.");
        } else if (reason == "pair-code-invalid") {
            log("Mã ghép máy không hợp lệ hoặc đã hết hạn; tạo mã mới trong tài khoản.");
        } else if (reason == "pair-code-https-required") {
            log("Ghép máy cần WSS; hãy dùng URL wss:// của máy chủ.");
        } else if (reason == "already-paired") {
            log("Host này đã được ghép với một tài khoản.");
        } else if (reason == "account-invalid-credentials") {
            log("Email hoặc mật khẩu tài khoản RemoteDesk không đúng.");
        } else if (reason == "registry-error") {
            log("Server không lưu được đăng ký Host; kiểm tra quyền ghi registry.");
        }
        stop_ = true;
    } else if (type == "connect") {
        handleConnect(m);
    } else if (type == "signal") {
        if (session_ && session_->id() == m.value("session", "")) session_->onSignal(m.value("data", json::object()));
    } else if (type == "peer-left") {
        endSession(m.value("session", ""), "Người điều khiển đã ngắt", false);
    }
}

void Host::handleTransferText(const std::string& sid, const std::string& text) {
    if (!session_ || session_->id() != sid) return;
    json message;
    try {
        message = json::parse(text);
    } catch (const json::exception&) {
        log("Bỏ qua thông điệp truyền file không hợp lệ");
        return;
    }
    if (!message.is_object() || !message.contains("t") || !message["t"].is_string()) return;

    const std::string type = message.value("t", "");
    const std::string id = message.contains("id") && message["id"].is_string()
                               ? message["id"].get<std::string>()
                               : "";
    auto send = [this](const json& response) {
        if (session_) session_->sendFileText(response);
    };

    if (type == "request-file") {
        if (transferMode_ != TransferMode::None || transferWorkerRunning_) {
            send({{"t", "file-error"}, {"reason", "busy"}});
            return;
        }
        const auto path = chooseFile(false);
        if (!path) {
            send({{"t", "file-error"}, {"reason", "cancelled"}});
            return;
        }
        std::error_code ec;
        const uint64_t size = std::filesystem::file_size(*path, ec);
        if (ec || size > kMaxTransferBytes) {
            send({{"t", "file-error"}, {"reason", "too-large"}});
            return;
        }
        transferMode_ = TransferMode::Sending;
        transferSession_ = sid;
        transferId_ = newTransferId();
        transferName_ = toUtf8(path->filename().wstring());
        transferPath_ = *path;
        transferSize_ = size;
        transferReceived_ = 0;
        transferSequence_ = 0;
        send({{"t", "file-offer"}, {"id", transferId_}, {"name", transferName_}, {"size", transferSize_}});
        log("Đang chờ người điều khiển xác nhận nhận file {}", transferName_);
        return;
    }

    if (type == "upload-offer") {
        if (!validTransferId(id) || !message.contains("name") || !message["name"].is_string() ||
            !message.contains("size") || transferMode_ != TransferMode::None || transferWorkerRunning_) {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "invalid-or-busy"}});
            return;
        }
        uint64_t size = 0;
        if (message["size"].is_number_unsigned()) {
            size = message["size"].get<uint64_t>();
        } else if (message["size"].is_number_integer()) {
            const int64_t signedSize = message["size"].get<int64_t>();
            if (signedSize < 0) {
                send({{"t", "file-reject"}, {"id", id}, {"reason", "invalid-size"}});
                return;
            }
            size = static_cast<uint64_t>(signedSize);
        } else {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "invalid-size"}});
            return;
        }
        if (size > kMaxTransferBytes) {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "too-large"}});
            return;
        }

        const std::string name = message["name"].get<std::string>();
        const std::wstring displayName = safeFileName(name);
        std::wstring prompt = L"Người điều khiển " + toWide(sessionPeerIp_) + L" muốn gửi file:\n\n" + displayName +
                              L"\nDung lượng: " + std::to_wstring(size / (1024 * 1024)) +
                              L" MiB\n\nCho phép chọn nơi lưu file này?";
        if (MessageBoxW(nullptr, prompt.c_str(), L"RemoteDesk - Nhận file",
                        MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES) {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "declined"}});
            return;
        }
        const auto path = chooseFile(true, displayName);
        if (!path) {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "cancelled"}});
            return;
        }
        incomingFile_.open(*path, std::ios::binary | std::ios::trunc);
        if (!incomingFile_) {
            send({{"t", "file-reject"}, {"id", id}, {"reason", "cannot-open"}});
            return;
        }
        transferMode_ = TransferMode::Receiving;
        transferSession_ = sid;
        transferId_ = id;
        transferName_ = displayName.empty() ? "remote-file" : toUtf8(displayName);
        transferPath_ = *path;
        transferSize_ = size;
        transferReceived_ = 0;
        transferSequence_ = 0;
        send({{"t", "file-accept"}, {"id", transferId_}});
        log("Đang nhận file {} từ {}", transferName_, sessionPeerIp_);
        return;
    }

    if (id != transferId_ || transferSession_ != sid) {
        if (type == "clipboard-request" || type == "clipboard-set") {
            // Clipboard messages do not participate in a file transfer.
        } else {
            return;
        }
    }

    if (type == "file-accept" && transferMode_ == TransferMode::Sending) {
        startOutgoingFile();
    } else if (type == "file-reject" && transferMode_ == TransferMode::Sending) {
        log("Người điều khiển từ chối nhận file {}", transferName_);
        resetTransfer(false);
    } else if (type == "file-complete" && transferMode_ == TransferMode::Receiving) {
        incomingFile_.flush();
        const bool complete = incomingFile_.good() && transferReceived_ == transferSize_;
        incomingFile_.close();
        if (complete) {
            send({{"t", "file-done"}, {"id", transferId_}});
            log("Đã nhận xong file {} tại {}", transferName_, toUtf8(transferPath_.wstring()));
            resetTransfer(false);
        } else {
            send({{"t", "file-error"}, {"id", transferId_}, {"reason", "incomplete"}});
            resetTransfer(true);
        }
    } else if (type == "file-done" && transferMode_ == TransferMode::Sending) {
        log("Đã gửi xong file {}", transferName_);
        resetTransfer(false);
    } else if ((type == "file-error" || type == "file-cancel") && transferMode_ != TransferMode::None) {
        log("Truyền file {} đã dừng", transferName_);
        resetTransfer(true);
    } else if (type == "clipboard-request") {
        if (MessageBoxW(nullptr, L"Người điều khiển muốn đọc nội dung văn bản trong clipboard của máy này. Cho phép?",
                        L"RemoteDesk - Clipboard", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES) {
            send({{"t", "clipboard-denied"}});
            return;
        }
        const auto clipboard = getClipboardText();
        if (!clipboard) {
            send({{"t", "clipboard-error"}, {"reason", "unavailable-or-too-large"}});
        } else {
            send({{"t", "clipboard-text"}, {"text", *clipboard}});
        }
    } else if (type == "clipboard-set") {
        if (!message.contains("text") || !message["text"].is_string()) {
            send({{"t", "clipboard-result"}, {"ok", false}});
            return;
        }
        const std::string clipboard = message["text"].get<std::string>();
        if (clipboard.size() > kMaxClipboardBytes) {
            send({{"t", "clipboard-result"}, {"ok", false}});
            return;
        }
        const std::wstring prompt = L"Người điều khiển muốn thay nội dung clipboard của máy này bằng văn bản đã gửi. Cho phép?";
        if (MessageBoxW(nullptr, prompt.c_str(), L"RemoteDesk - Clipboard",
                        MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES) {
            send({{"t", "clipboard-result"}, {"ok", false}});
            return;
        }
        send({{"t", "clipboard-result"}, {"ok", setClipboardText(clipboard)}});
    }
}

void Host::handleTransferData(const std::string& sid, const std::vector<std::byte>& data) {
    if (!session_ || session_->id() != sid || transferMode_ != TransferMode::Receiving ||
        transferSession_ != sid || data.size() <= kTransferHeaderBytes) {
        return;
    }
    if (!std::equal(transferId_.begin(), transferId_.end(), reinterpret_cast<const char*>(data.data()))) {
        return;
    }
    const auto* header = reinterpret_cast<const uint8_t*>(data.data() + 32);
    const uint32_t sequence = static_cast<uint32_t>(header[0]) |
                              (static_cast<uint32_t>(header[1]) << 8) |
                              (static_cast<uint32_t>(header[2]) << 16) |
                              (static_cast<uint32_t>(header[3]) << 24);
    const size_t payloadSize = data.size() - kTransferHeaderBytes;
    if (sequence != transferSequence_ || payloadSize > kTransferChunkBytes ||
        transferReceived_ + payloadSize > transferSize_) {
        if (session_) session_->sendFileText({{"t", "file-error"}, {"id", transferId_}, {"reason", "invalid-chunk"}});
        resetTransfer(true);
        return;
    }

    incomingFile_.write(reinterpret_cast<const char*>(data.data() + kTransferHeaderBytes),
                        static_cast<std::streamsize>(payloadSize));
    if (!incomingFile_) {
        if (session_) session_->sendFileText({{"t", "file-error"}, {"id", transferId_}, {"reason", "write-failed"}});
        resetTransfer(true);
        return;
    }
    transferReceived_ += payloadSize;
    ++transferSequence_;
}

void Host::startOutgoingFile() {
    if (!session_ || transferMode_ != TransferMode::Sending || transferWorkerRunning_ || transferSendStarted_) return;
    if (transferWorker_.joinable()) transferWorker_.join();
    transferSendStarted_ = true;
    transferWorkerRunning_ = true;
    std::weak_ptr<Session> weak = session_;
    const auto path = transferPath_;
    const auto id = transferId_;
    const auto sid = transferSession_;
    const uint64_t size = transferSize_;
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    transferCancel_ = cancelled;
    transferWorker_ = std::thread([this, weak, path, id, sid, size, cancelled] {
        bool failed = false;
        bool completed = false;
        auto reportFailure = [&] {
            failed = true;
            if (auto session = weak.lock()) {
                session->sendFileText({{"t", "file-error"}, {"id", id}, {"reason", "read-failed"}});
            }
        };
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            reportFailure();
        } else {
            std::vector<char> chunk(kTransferChunkBytes);
            uint64_t sent = 0;
            uint32_t sequence = 0;
            while (sent < size && !cancelled->load()) {
                const size_t wanted = static_cast<size_t>(std::min<uint64_t>(chunk.size(), size - sent));
                file.read(chunk.data(), static_cast<std::streamsize>(wanted));
                if (file.gcount() != static_cast<std::streamsize>(wanted)) {
                    reportFailure();
                    break;
                }
                std::vector<std::byte> frame(kTransferHeaderBytes + wanted);
                std::memcpy(frame.data(), id.data(), 32);
                frame[32] = static_cast<std::byte>(sequence & 0xff);
                frame[33] = static_cast<std::byte>((sequence >> 8) & 0xff);
                frame[34] = static_cast<std::byte>((sequence >> 16) & 0xff);
                frame[35] = static_cast<std::byte>((sequence >> 24) & 0xff);
                std::memcpy(frame.data() + kTransferHeaderBytes, chunk.data(), wanted);

                bool sentChunk = false;
                while (!cancelled->load()) {
                    auto session = weak.lock();
                    if (!session || !session->fileChannelOpen()) break;
                    if (session->fileBufferedAmount() < kBufferedSendLimit) {
                        // Gửi đúng một lần: false = lỗi thật (kênh đóng / exception), không gửi lại chunk.
                        sentChunk = session->sendFileData(frame);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (!sentChunk) {
                    if (!cancelled->load()) reportFailure();
                    break;
                }
                sent += wanted;
                ++sequence;
            }
            if (sent == size && !cancelled->load()) {
                while (!cancelled->load()) {
                    auto session = weak.lock();
                    if (!session || !session->fileChannelOpen()) break;
                    if (session->fileBufferedAmount() < kBufferedSendLimit) {
                        completed = session->sendFileText({{"t", "file-complete"}, {"id", id}});
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (!completed && !cancelled->load()) reportFailure();
            }
        }
        post([this, sid, id, cancelled, failed, completed] {
            if (transferCancel_ == cancelled) {
                transferCancel_.reset();
                transferWorkerRunning_ = false;
            }
            if (session_ && session_->id() == sid && transferSession_ == sid && transferId_ == id &&
                (failed || !completed)) {
                resetTransfer(false);
            }
        });
    });
}

void Host::resetTransfer(bool removePartialFile) {
    if (transferCancel_) transferCancel_->store(true);
    if (incomingFile_.is_open()) incomingFile_.close();
    if (removePartialFile && transferMode_ == TransferMode::Receiving && !transferPath_.empty()) {
        std::error_code ec;
        std::filesystem::remove(transferPath_, ec);
    }
    transferMode_ = TransferMode::None;
    transferSession_.clear();
    transferId_.clear();
    transferName_.clear();
    transferPath_.clear();
    transferSize_ = 0;
    transferReceived_ = 0;
    transferSequence_ = 0;
    transferSendStarted_ = false;
}

void Host::handleConnect(const json& m) {
    const std::string sid = m.value("session", "");
    const std::string ip = m.value("ip", "?");
    const auto now = Clock::now();
    while (!failures_.empty() && now - failures_.front() > std::chrono::minutes(1)) failures_.pop_front();

    auto reject = [&](const char* reason) { wsSend({{"type", "reject"}, {"session", sid}, {"reason", reason}}); };

    const bool accountAuthorized = m.value("accountAuthorized", false);
    if (!accountAuthorized && failures_.size() >= 5) {
        log("Từ chối {}: sai mật khẩu quá nhiều lần", ip);
        return reject("rate-limited");
    }
    if (session_) {
        if (accountAuthorized) {
            log("Phiên mới từ {} (chủ tài khoản) thay thế phiên cũ {}", ip, session_->id());
            endSession(session_->id(), "Thay thế bởi phiên mới", false);
        } else {
            log("Từ chối {}: đang có phiên khác", ip);
            return reject("busy");
        }
    }
    if (!accountAuthorized && !constantTimeEquals(m.value("password", ""), cfg_.password)) {
        failures_.push_back(now);
        log("Từ chối {}: sai mật khẩu", ip);
        return reject("bad-password");
    }
    wsSend({{"type", "accept"}, {"session", sid}});
    auto iceServers = parseIceServers(m.value("iceServers", json::array()));
    if (iceServers.empty()) iceServers = ice_;
    startSession(sid, ip, std::move(iceServers));
}

void Host::startSession(const std::string& sid, const std::string& ip, std::vector<rtc::IceServer> iceServers) {
    sessionPeerIp_ = ip;
    Session::Callbacks cb;
    cb.sendSignal = [this, sid](json data) {
        wsSend({{"type", "signal"}, {"session", sid}, {"data", std::move(data)}});
    };
    cb.onInput = [this](const std::byte* data, size_t size) { input_.handleMessage(data, size); };
    cb.onFileText = [this, sid](std::string message) {
        post([this, sid, message = std::move(message)] { handleTransferText(sid, message); });
    };
    cb.onFileData = [this, sid](std::vector<std::byte> data) {
        post([this, sid, data = std::move(data)] { handleTransferData(sid, data); });
    };
    cb.onKeyframeRequest = [this] { pipeline_.requestKeyframe(); };
    cb.onState = [this, sid, ip](bool connected) {
        post([this, sid, ip, connected] {
            if (!session_ || session_->id() != sid) return;
            if (connected) {
                log("Đã kết nối WebRTC với {}", ip);
            } else {
                endSession(sid, "Kết nối WebRTC đã đóng", true);
            }
        });
    };

    input_.resetSequence();
    session_ = std::make_shared<Session>(sid, std::move(iceServers), std::move(cb));
    session_->start();

    // Khởi động chụp/mã hóa song song với thiết lập ICE để rút ngắn thời gian thấy hình.
    std::weak_ptr<Session> weak = session_;
    PipelineCallbacks pcb;
    pcb.onVideo = [weak](const EncodedFrame& f) {
        if (auto s = weak.lock()) s->sendVideo(f);
    };
    pcb.onCursorPos = [weak](float x, float y, bool visible) {
        if (auto s = weak.lock()) s->sendCursorPos(x, y, visible);
    };
    pcb.onCursorShape = [weak](const PointerShape& shape) {
        if (auto s = weak.lock()) s->sendCursorShape(shape);
    };
    pcb.onDisplay = [this, weak](int w, int h, RECT rect) {
        input_.setTarget(rect);
        if (auto s = weak.lock()) s->setDisplay(w, h);
    };
    pipeline_.start({cfg_.output, cfg_.fps, cfg_.bitrateKbps, cfg_.maxWidth}, std::move(pcb));

    log(">>> Máy tính ĐANG ĐƯỢC ĐIỀU KHIỂN từ {} (Ctrl+C để dừng Host)", ip);
    SetConsoleTitleW(L"RemoteDesk Host - DANG BI DIEU KHIEN");
}

void Host::endSession(const std::string& sid, const std::string& reason, bool notifyServer) {
    if (!session_ || (!sid.empty() && session_->id() != sid)) return;
    resetTransfer(true);
    pipeline_.stop();
    input_.releaseAll();
    auto session = std::move(session_);
    session->close();
    if (notifyServer) wsSend({{"type", "bye"}, {"session", session->id()}});
    log("Kết thúc phiên: {}", reason);
    SetConsoleTitleW(L"RemoteDesk Host");
    sessionPeerIp_.clear();
}

void Host::printBanner() {
    std::string id = cfg_.id;
    for (size_t i = id.size(); i > 3; i -= 3) id.insert(i - 3, " ");
    std::lock_guard lock(logMutex());
    if (cfg_.accountPaired) {
        std::printf(
            "\n  ==========================================\n"
            "    RemoteDesk Host đã sẵn sàng\n"
            "    ID máy:    %s\n"
            "    Đăng nhập bằng tài khoản RemoteDesk\n"
            "    Server:    %s\n"
            "  ==========================================\n\n",
            id.c_str(), cfg_.server.c_str());
    } else {
        std::printf(
            "\n  ==========================================\n"
            "    RemoteDesk Host đã sẵn sàng\n"
            "    ID máy:    %s\n"
            "    Mật khẩu:  %s\n"
            "    Server:    %s\n"
            "  ==========================================\n\n",
            id.c_str(), cfg_.password.c_str(), cfg_.server.c_str());
    }
    std::fflush(stdout);
}

}  // namespace rd

namespace {

rd::Host* g_host = nullptr;

BOOL WINAPI onConsoleCtrl(DWORD) {
    if (g_host) g_host->requestStop();
    Sleep(2000);
    return TRUE;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleTitleW(L"RemoteDesk Host");

    rd::Config cfg;
    if (!rd::parseArgs(argc, argv, cfg)) return 1;

    if (argc > 1 && std::wstring(argv[1]) == L"--diag") {
        wchar_t buf[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {
            std::wstring path = std::wstring(buf) + L"\\RemoteDesk\\diag.log";
            rd::logFile() = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
        }
        rd::diagnoseCapture();
        return 0;
    }
    if (argc > 1 && std::wstring(argv[1]) == L"--diag-lock-screen") {
        wchar_t windowsDir[MAX_PATH] = {};
        const UINT length = GetWindowsDirectoryW(windowsDir, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) {
            std::fprintf(stderr, "Khong lay duoc thu muc Windows de ghi log kiem tra.\n");
            return 1;
        }
        std::wstring path = std::wstring(windowsDir) + L"\\Temp\\RemoteDesk-lockscreen-diag.log";
        rd::logFile() = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
        if (!rd::logFile()) {
            std::fprintf(stderr, "Khong mo duoc log kiem tra: %s\n", rd::toUtf8(path).c_str());
            return 1;
        }
        rd::log("Log phép thử: {}", rd::toUtf8(path));
        rd::log("Chỉ chụp frame cục bộ; không kết nối signaling và không gửi input.");
        rd::log("Khóa màn hình bằng Win+L trong lúc phép thử đang chạy.");
        return rd::diagnoseGdiLockScreen(std::chrono::seconds(60)) ? 0 : 1;
    }
    if (cfg.listOutputs) {
        for (const auto& o : rd::listOutputs()) {
            std::printf("  [%d] %s  %ldx%ld tai (%ld,%ld)  -  %s\n", o.index, o.name.c_str(), o.rect.right - o.rect.left,
                        o.rect.bottom - o.rect.top, o.rect.left, o.rect.top, o.adapter.c_str());
        }
        return 0;
    }
    if (cfg.linkGui) {
        // Chế độ đồ họa: không dùng cửa sổ console, tự xin quyền Administrator để dừng/bật lại service.
        FreeConsole();
        if (!rd::isElevated()) {
            if (rd::relaunchElevated(argc, argv)) return 0;
            MessageBoxW(nullptr, L"Cần quyền Administrator để liên kết tài khoản.", L"RemoteDesk Host", MB_ICONWARNING);
            return 1;
        }
        std::string linkIdentityError;
        if (!rd::loadOrCreateHostIdentity(cfg.id, cfg.registrationKey, linkIdentityError)) {
            const std::wstring text = L"Không thể tạo/đọc identity Host: " + std::wstring(linkIdentityError.begin(), linkIdentityError.end());
            MessageBoxW(nullptr, text.c_str(), L"RemoteDesk Host", MB_ICONERROR);
            return 1;
        }
        if (cfg.password.empty()) cfg.password = rd::randomPassword();
        timeBeginPeriod(1);
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
        rtc::InitLogger(rtc::LogLevel::Warning);

        // Service đang giữ ID này online; phải dừng để Host liên kết không bị "id-in-use".
        rd::setHostServiceRunning(false);
        const bool linked = rd::runLinkWindow(
            cfg.accountEmail, cfg.server,
            [&cfg](const std::string& email, const std::string& password) {
                rd::Config attempt = cfg;
                attempt.accountEmail = email;
                attempt.accountPassword = password;
                attempt.loginOnly = true;
                rd::g_linkResult = 0;
                {
                    rd::Host host(attempt);
                    host.run();
                }
                std::lock_guard lock(rd::g_linkMutex);
                return rd::LinkAttemptResult{rd::g_linkResult == 1, rd::g_linkMessage};
            });
        rd::setHostServiceRunning(true);
        MFShutdown();
        CoUninitialize();
        timeEndPeriod(1);
        return linked ? 0 : 1;
    }
    if (cfg.loginOnly) {
        if (cfg.accountEmail.empty()) {
            std::printf("Email tai khoan RemoteDesk: ");
            std::fflush(stdout);
            cfg.accountEmail = rd::readConsoleLine(false);
        }
        if (cfg.accountPassword.empty()) {
            std::printf("Mat khau tai khoan RemoteDesk: ");
            std::fflush(stdout);
            cfg.accountPassword = rd::readConsoleLine(true);
        }
        if (cfg.accountEmail.empty() || cfg.accountPassword.empty()) {
            std::fprintf(stderr, "Can nhap day du email va mat khau de lien ket tai khoan.\n");
            return 1;
        }
    }
    std::string identityError;
    if (!rd::loadOrCreateHostIdentity(cfg.id, cfg.registrationKey, identityError)) {
        std::fprintf(stderr, "Khong the tao/doc identity Host: %s\n", identityError.c_str());
        return 1;
    }
    if (cfg.password.empty()) cfg.password = rd::randomPassword();
    {
        wchar_t buf[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {
            std::wstring path = std::wstring(buf) + L"\\RemoteDesk\\host.log";
            rd::logFile() = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
        }
    }

    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    rtc::InitLogger(rtc::LogLevel::Warning);

    int rc = 0;
    {
        rd::Host host(cfg);
        g_host = &host;
        SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
        rc = host.run();
        g_host = nullptr;
    }

    MFShutdown();
    CoUninitialize();
    timeEndPeriod(1);
    return rc;
}
