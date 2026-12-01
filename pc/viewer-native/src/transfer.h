#pragma once
// Truyền file qua kênh `files` (xem docs/protocol.md mục 3.4).
// Ghi/đọc trực tiếp từ đĩa theo từng khối nên không giới hạn bởi RAM; hỗ trợ file nhiều GB.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "session.h"

namespace rv {

constexpr uint64_t kMaxTransferBytes = 64ull * 1024 * 1024 * 1024;  // 64 GiB, trùng với Host

struct TransferProgress {
    enum class State { Idle, WaitingOffer, WaitingAccept, Offered, Sending, Receiving, Finishing };
    State state = State::Idle;
    bool upload = false;
    std::string name;
    uint64_t done = 0;
    uint64_t total = 0;
    double bytesPerSec = 0;
};

class FileTransfer {
public:
    struct Events {
        // Host đề nghị gửi file về: UI phải gọi acceptIncoming(path) hoặc rejectIncoming().
        std::function<void(const std::string& name, uint64_t size)> onIncomingOffer;
        // Kết thúc một lần truyền (thành công hay không).
        std::function<void(bool ok, const std::string& message)> onFinished;
    };

    FileTransfer(std::shared_ptr<ViewerSession> session, Events events);
    ~FileTransfer();

    void requestFromHost();                        // lấy file từ Host (Host tự chọn file)
    void sendFile(const std::filesystem::path& p); // gửi file lên Host
    void acceptIncoming(const std::filesystem::path& savePath);
    void rejectIncoming();
    void cancel();

    // Gọi từ kênh files.
    void onText(const std::string& text);
    void onData(const std::byte* data, size_t size);

    TransferProgress progress();
    bool busy();

private:
    void finish(bool ok, const std::string& message, bool removePartial);
    void startSending();
    void resetLocked(bool removePartial);

    std::shared_ptr<ViewerSession> session_;
    Events events_;
    std::mutex mutex_;
    TransferProgress::State state_ = TransferProgress::State::Idle;
    bool upload_ = false;
    std::string id_, name_;
    uint64_t total_ = 0;
    std::atomic<uint64_t> done_{0};
    std::filesystem::path path_;
    std::ofstream out_;
    std::unique_ptr<char[]> outBuf_;
    uint32_t sequence_ = 0;
    std::thread worker_;
    std::shared_ptr<std::atomic_bool> cancelFlag_;
    std::chrono::steady_clock::time_point startedAt_;
};

}  // namespace rv
