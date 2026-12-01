#include "transfer.h"

#include <algorithm>
#include <cstring>
#include <random>
#include <vector>

#include "util.h"

namespace rv {

using json = nlohmann::json;
using State = TransferProgress::State;

namespace {

constexpr size_t kChunkBytes = 32 * 1024;
constexpr size_t kHeaderBytes = 36;
constexpr size_t kSendBufferLimit = 2 * 1024 * 1024;  // giữ đường truyền luôn đầy
constexpr size_t kDiskBufferBytes = 4 * 1024 * 1024;

std::string newId() {
    static std::random_device rd;
    static const char* hex = "0123456789abcdef";
    std::string id;
    for (int i = 0; i < 32; ++i) id.push_back(hex[rd() & 15]);
    return id;
}

bool validId(const std::string& id) {
    if (id.size() != 32) return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

}  // namespace

FileTransfer::FileTransfer(std::shared_ptr<ViewerSession> session, Events events)
    : session_(std::move(session)), events_(std::move(events)) {}

FileTransfer::~FileTransfer() {
    std::shared_ptr<std::atomic_bool> flag;
    {
        std::lock_guard lock(mutex_);
        flag = cancelFlag_;
    }
    if (flag) flag->store(true);
    if (worker_.joinable()) worker_.join();
}

TransferProgress FileTransfer::progress() {
    std::lock_guard lock(mutex_);
    TransferProgress p;
    p.state = state_;
    p.upload = upload_;
    p.name = name_;
    p.done = done_.load();
    p.total = total_;
    if (state_ == State::Sending || state_ == State::Receiving || state_ == State::Finishing) {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt_).count();
        if (secs > 0.2) p.bytesPerSec = static_cast<double>(p.done) / secs;
    }
    return p;
}

bool FileTransfer::busy() {
    std::lock_guard lock(mutex_);
    return state_ != State::Idle;
}

void FileTransfer::resetLocked(bool removePartial) {
    if (cancelFlag_) cancelFlag_->store(true);
    if (out_.is_open()) out_.close();
    outBuf_.reset();
    if (removePartial && !upload_ && !path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    state_ = State::Idle;
    id_.clear();
    name_.clear();
    path_.clear();
    total_ = 0;
    done_ = 0;
    sequence_ = 0;
    upload_ = false;
}

void FileTransfer::finish(bool ok, const std::string& message, bool removePartial) {
    {
        std::lock_guard lock(mutex_);
        if (state_ == State::Idle) return;
        resetLocked(removePartial);
    }
    if (events_.onFinished) events_.onFinished(ok, message);
}

void FileTransfer::requestFromHost() {
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Idle) return;
        state_ = State::WaitingOffer;
        upload_ = false;
        name_.clear();
        total_ = 0;
        done_ = 0;
    }
    if (!session_->sendFileText({{"t", "request-file"}})) finish(false, "Kênh truyền file chưa sẵn sàng", false);
}

void FileTransfer::sendFile(const std::filesystem::path& p) {
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(p, ec);
    if (ec) {
        if (events_.onFinished) events_.onFinished(false, "Không đọc được file");
        return;
    }
    if (size > kMaxTransferBytes) {
        if (events_.onFinished) events_.onFinished(false, "File quá lớn (tối đa 64 GiB)");
        return;
    }
    std::string id = newId();
    const std::string name = toUtf8(p.filename().wstring());
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Idle) return;
        state_ = State::WaitingAccept;
        upload_ = true;
        id_ = id;
        name_ = name;
        path_ = p;
        total_ = size;
        done_ = 0;
        sequence_ = 0;
    }
    if (!session_->sendFileText({{"t", "upload-offer"}, {"id", id}, {"name", name}, {"size", size}}))
        finish(false, "Kênh truyền file chưa sẵn sàng", false);
}

void FileTransfer::acceptIncoming(const std::filesystem::path& savePath) {
    std::string id;
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Offered) return;
        outBuf_ = std::make_unique<char[]>(kDiskBufferBytes);
        out_.rdbuf()->pubsetbuf(outBuf_.get(), static_cast<std::streamsize>(kDiskBufferBytes));
        out_.open(savePath, std::ios::binary | std::ios::trunc);
        if (!out_) {
            id = id_;
            resetLocked(false);
            session_->sendFileText({{"t", "file-reject"}, {"id", id}, {"reason", "cannot-open"}});
            if (events_.onFinished) {
                // gọi ngoài khóa
            }
            id.clear();
        } else {
            path_ = savePath;
            state_ = State::Receiving;
            startedAt_ = std::chrono::steady_clock::now();
            sequence_ = 0;
            done_ = 0;
            id = id_;
        }
    }
    if (id.empty()) {
        if (events_.onFinished) events_.onFinished(false, "Không mở được nơi lưu file");
        return;
    }
    session_->sendFileText({{"t", "file-accept"}, {"id", id}});
}

void FileTransfer::rejectIncoming() {
    std::string id;
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Offered) return;
        id = id_;
        resetLocked(false);
    }
    session_->sendFileText({{"t", "file-reject"}, {"id", id}, {"reason", "declined"}});
}

void FileTransfer::cancel() {
    std::string id;
    bool wasActive;
    {
        std::lock_guard lock(mutex_);
        wasActive = state_ != State::Idle;
        id = id_;
    }
    if (!wasActive) return;
    if (!id.empty()) session_->sendFileText({{"t", "file-cancel"}, {"id", id}});
    finish(false, "Đã hủy truyền file", true);
}

void FileTransfer::onText(const std::string& text) {
    json m = json::parse(text, nullptr, false);
    if (m.is_discarded() || !m.is_object()) return;
    const std::string t = m.value("t", "");
    const std::string id = m.contains("id") && m["id"].is_string() ? m["id"].get<std::string>() : "";

    if (t == "file-offer") {
        const std::string name = m.value("name", "file");
        uint64_t size = 0;
        if (m.contains("size") && m["size"].is_number_unsigned()) size = m["size"].get<uint64_t>();
        bool accept;
        {
            std::lock_guard lock(mutex_);
            accept = validId(id) && state_ == State::WaitingOffer && size <= kMaxTransferBytes;
            if (accept) {
                state_ = State::Offered;
                id_ = id;
                name_ = name;
                total_ = size;
                done_ = 0;
                upload_ = false;
            }
        }
        if (!accept) {
            session_->sendFileText({{"t", "file-reject"}, {"id", id}, {"reason", "invalid-or-busy"}});
            return;
        }
        if (events_.onIncomingOffer) events_.onIncomingOffer(name, size);
        return;
    }

    if (t == "file-error" && id.empty()) {
        // Lỗi trả lời request-file (Host hủy chọn file, đang bận...).
        std::string reason = m.value("reason", "");
        bool waiting;
        {
            std::lock_guard lock(mutex_);
            waiting = state_ == State::WaitingOffer;
        }
        if (waiting)
            finish(false, reason == "cancelled" ? "Máy kia không chọn file nào" : "Máy kia từ chối (" + reason + ")",
                   false);
        return;
    }

    std::string current;
    State st;
    {
        std::lock_guard lock(mutex_);
        current = id_;
        st = state_;
    }
    if (id != current) return;

    if (t == "file-accept" && st == State::WaitingAccept) {
        startSending();
    } else if (t == "file-reject") {
        finish(false, "Máy kia từ chối nhận file (" + m.value("reason", "") + ")", false);
    } else if (t == "file-complete" && st == State::Receiving) {
        bool complete;
        {
            std::lock_guard lock(mutex_);
            out_.flush();
            complete = out_.good() && done_ == total_;
            out_.close();
        }
        if (complete) {
            session_->sendFileText({{"t", "file-done"}, {"id", id}});
            finish(true, "Đã nhận xong file", false);
        } else {
            session_->sendFileText({{"t", "file-error"}, {"id", id}, {"reason", "incomplete"}});
            finish(false, "File nhận về không đủ dung lượng", true);
        }
    } else if (t == "file-done" && (st == State::Finishing || st == State::Sending)) {
        finish(true, "Đã gửi xong file", false);
    } else if (t == "file-error" || t == "file-cancel") {
        finish(false, "Truyền file bị dừng (" + m.value("reason", "") + ")", true);
    }
}

void FileTransfer::onData(const std::byte* data, size_t size) {
    std::lock_guard lock(mutex_);
    if (state_ != State::Receiving || size <= kHeaderBytes) return;
    if (std::memcmp(data, id_.data(), 32) != 0) return;
    const auto* h = reinterpret_cast<const uint8_t*>(data + 32);
    const uint32_t seq = static_cast<uint32_t>(h[0]) | (static_cast<uint32_t>(h[1]) << 8) |
                         (static_cast<uint32_t>(h[2]) << 16) | (static_cast<uint32_t>(h[3]) << 24);
    const size_t payload = size - kHeaderBytes;
    if (seq != sequence_ || payload > kChunkBytes || done_ + payload > total_) {
        const std::string id = id_;
        resetLocked(true);
        session_->sendFileText({{"t", "file-error"}, {"id", id}, {"reason", "invalid-chunk"}});
        if (events_.onFinished) events_.onFinished(false, "Dữ liệu file nhận về không hợp lệ");
        return;
    }
    out_.write(reinterpret_cast<const char*>(data + kHeaderBytes), static_cast<std::streamsize>(payload));
    if (!out_) {
        const std::string id = id_;
        resetLocked(true);
        session_->sendFileText({{"t", "file-error"}, {"id", id}, {"reason", "write-failed"}});
        if (events_.onFinished) events_.onFinished(false, "Không ghi được file xuống đĩa (hết dung lượng?)");
        return;
    }
    done_ += payload;
    ++sequence_;
}

void FileTransfer::startSending() {
    std::filesystem::path path;
    std::string id;
    uint64_t total;
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::WaitingAccept) return;
        state_ = State::Sending;
        startedAt_ = std::chrono::steady_clock::now();
        path = path_;
        id = id_;
        total = total_;
        cancelFlag_ = cancelled;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this, path, id, total, cancelled] {
        std::ifstream file(path, std::ios::binary);
        std::vector<char> chunk(kChunkBytes);
        std::vector<std::byte> frame;
        uint64_t sent = 0;
        uint32_t seq = 0;
        bool failed = !file;
        while (!failed && sent < total && !cancelled->load()) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(kChunkBytes, total - sent));
            file.read(chunk.data(), static_cast<std::streamsize>(want));
            if (static_cast<size_t>(file.gcount()) != want) {
                failed = true;
                break;
            }
            frame.resize(kHeaderBytes + want);
            std::memcpy(frame.data(), id.data(), 32);
            frame[32] = static_cast<std::byte>(seq & 0xff);
            frame[33] = static_cast<std::byte>((seq >> 8) & 0xff);
            frame[34] = static_cast<std::byte>((seq >> 16) & 0xff);
            frame[35] = static_cast<std::byte>((seq >> 24) & 0xff);
            std::memcpy(frame.data() + kHeaderBytes, chunk.data(), want);
            while (!cancelled->load() && session_->fileOpen() && session_->fileBuffered() >= kSendBufferLimit)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (cancelled->load()) break;
            if (!session_->sendFileData(frame)) {
                failed = true;
                break;
            }
            sent += want;
            done_ = sent;
            ++seq;
        }
        if (cancelled->load()) return;
        if (failed) {
            session_->sendFileText({{"t", "file-error"}, {"id", id}, {"reason", "read-failed"}});
            finish(false, "Không đọc hoặc gửi được file", false);
            return;
        }
        while (!cancelled->load() && session_->fileOpen() && session_->fileBuffered() > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (cancelled->load()) return;
        {
            std::lock_guard lock(mutex_);
            if (state_ == State::Sending) state_ = State::Finishing;
        }
        if (!session_->sendFileText({{"t", "file-complete"}, {"id", id}})) finish(false, "Mất kết nối khi gửi file", false);
    });
}

}  // namespace rv
