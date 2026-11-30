#include "input.h"

#include <chrono>
#include <vector>

#include "config.h"
#include "log.h"
#include "protocol.h"

namespace rd {

namespace {

struct ButtonFlags {
    DWORD down, up, data;
};

constexpr ButtonFlags kButtons[5] = {
    {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0},
    {MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0},
    {MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0},
    {MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1},
    {MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2},
};

bool getDesktopName(HDESK desktop, std::wstring& name) {
    DWORD needed = 0;
    GetUserObjectInformationW(desktop, UOI_NAME, nullptr, 0, &needed);
    if (needed == 0) return false;
    std::vector<wchar_t> buffer(needed / sizeof(wchar_t) + 1);
    if (!GetUserObjectInformationW(desktop, UOI_NAME, buffer.data(),
                                   static_cast<DWORD>(buffer.size() * sizeof(wchar_t)), &needed)) {
        return false;
    }
    name.assign(buffer.data());
    return true;
}

bool isMouseMove(const std::vector<INPUT>& inputs) {
    return inputs.size() == 1 && inputs[0].type == INPUT_MOUSE &&
           (inputs[0].mi.dwFlags & MOUSEEVENTF_MOVE) != 0;
}

}  // namespace

InputInjector::InputInjector() : inputThread_([this] { inputLoop(); }) {}

InputInjector::~InputInjector() {
    releaseAll();
    {
        std::lock_guard lock(queueMutex_);
        stopping_ = true;
    }
    queueCv_.notify_all();
    if (inputThread_.joinable()) inputThread_.join();
}

void InputInjector::setTarget(const RECT& desktopRect) {
    std::lock_guard lock(mutex_);
    target_ = desktopRect;
}

void InputInjector::resetSequence() {
    std::lock_guard lock(mutex_);
    haveMotionSeq_ = false;
}

void InputInjector::handleMessage(const std::byte* data, size_t size) {
    if (size < proto::kHeaderSize) return;
    const auto type = static_cast<proto::Type>(std::to_integer<uint8_t>(data[0]));
    const uint16_t seq = proto::readU16(data + 2);
    const std::byte* p = data + proto::kHeaderSize;
    const size_t n = size - proto::kHeaderSize;

    std::lock_guard lock(mutex_);
    switch (type) {
        case proto::MouseAbs:
            if (n < 4) return;
            // Kênh motion không đảm bảo thứ tự: bỏ gói cũ hơn gói đã xử lý.
            if (haveMotionSeq_ && !proto::seqNewer(seq, motionSeq_)) return;
            haveMotionSeq_ = true;
            motionSeq_ = seq;
            moveAbs(proto::readU16(p), proto::readU16(p + 2));
            break;
        case proto::MouseButton:
            if (n < 2) return;
            button(std::to_integer<uint8_t>(p[0]), std::to_integer<uint8_t>(p[1]) != 0);
            break;
        case proto::MouseWheel:
            if (n < 4) return;
            wheel(proto::readI16(p), proto::readI16(p + 2));
            break;
        case proto::Key:
            if (n < 3) return;
            key(proto::readU16(p), std::to_integer<uint8_t>(p[2]) != 0);
            break;
        case proto::Text:
            text(std::string(reinterpret_cast<const char*>(p), n));
            break;
        case proto::ReleaseAll:
            releaseAllLocked();
            break;
        default:
            break;
    }
}

void InputInjector::send(INPUT* inputs, UINT count) {
    if (!inputs || count == 0) return;

    std::vector<INPUT> batch(inputs, inputs + count);
    const bool mouseMove = isMouseMove(batch);
    std::unique_lock lock(queueMutex_);
    if (stopping_) {
        log("Bỏ input vì worker đã dừng");
        return;
    }
    if (mouseMove && !inputQueue_.empty() && isMouseMove(inputQueue_.back())) {
        inputQueue_.back() = std::move(batch);
    } else {
        constexpr size_t kMaxQueuedBatches = 1024;
        if (inputQueue_.size() >= kMaxQueuedBatches && mouseMove) {
            log("Bỏ input di chuyển chuột: hàng đợi đầy");
            return;
        }
        queueCv_.wait(lock, [this] {
            return stopping_ || inputQueue_.size() < 1024;
        });
        if (stopping_) {
            log("Bỏ input vì worker đã dừng");
            return;
        }
        inputQueue_.push_back(std::move(batch));
    }
    lock.unlock();
    queueCv_.notify_one();
}

void InputInjector::inputLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    HDESK attachedDesktop = nullptr;
    std::wstring attachedName;
    bool attached = false;
    auto lastDesktopCheck = std::chrono::steady_clock::time_point{};
    auto lastDesktopErrorLog = std::chrono::steady_clock::time_point{};
    DWORD lastDesktopError = ERROR_SUCCESS;

    auto switchToInputDesktop = [&](bool force) {
        const auto now = std::chrono::steady_clock::now();
        if (!force && lastDesktopCheck != std::chrono::steady_clock::time_point{} &&
            now - lastDesktopCheck < std::chrono::milliseconds(200)) {
            return attached;
        }
        lastDesktopCheck = now;

        HDESK target = OpenInputDesktop(0, FALSE, GENERIC_ALL);
        DWORD error = target ? ERROR_SUCCESS : GetLastError();
        std::wstring targetName;
        if (target && !getDesktopName(target, targetName)) {
            error = GetLastError();
            CloseDesktop(target);
            target = nullptr;
        }
        if (!target) {
            attached = false;
            if (error != lastDesktopError ||
                now - lastDesktopErrorLog >= std::chrono::seconds(5)) {
                log("Không mở được input desktop cho SendInput ({})", error);
                lastDesktopError = error;
                lastDesktopErrorLog = now;
            }
            return false;
        }

        if (attached && targetName == attachedName) {
            CloseDesktop(target);
            return true;
        }

        std::wstring currentName;
        HDESK current = GetThreadDesktop(GetCurrentThreadId());
        const bool sameDesktop = current && getDesktopName(current, currentName) &&
                                 currentName == targetName;
        if (!sameDesktop && !SetThreadDesktop(target)) {
            error = GetLastError();
            CloseDesktop(target);
            attached = false;
            if (error != lastDesktopError ||
                now - lastDesktopErrorLog >= std::chrono::seconds(5)) {
                log("SetThreadDesktop cho SendInput lỗi {}", error);
                lastDesktopError = error;
                lastDesktopErrorLog = now;
            }
            return false;
        }

        if (attachedDesktop) CloseDesktop(attachedDesktop);
        attachedDesktop = target;
        attachedName = std::move(targetName);
        attached = true;
        lastDesktopError = ERROR_SUCCESS;
        log("SendInput gắn vào input desktop '{}'", toUtf8(attachedName));
        return true;
    };

    for (;;) {
        std::vector<INPUT> batch;
        {
            std::unique_lock lock(queueMutex_);
            queueCv_.wait(lock, [this] { return stopping_ || !inputQueue_.empty(); });
            if (stopping_ && inputQueue_.empty()) break;
            batch = std::move(inputQueue_.front());
            inputQueue_.pop_front();
        }
        queueCv_.notify_all();

        if (!switchToInputDesktop(false)) continue;
        UINT sent = SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
        if (sent == 0) {
            const std::wstring previousDesktop = attachedName;
            if (switchToInputDesktop(true) && attachedName != previousDesktop) {
                sent = SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
            }
        }
        if (sent != batch.size()) {
            log("SendInput chỉ gửi {} trong {} sự kiện (lỗi {})", sent, batch.size(), GetLastError());
        }
    }

    if (attachedDesktop) CloseDesktop(attachedDesktop);
}

void InputInjector::moveAbs(uint16_t nx, uint16_t ny) {
    const LONG w = target_.right - target_.left;
    const LONG h = target_.bottom - target_.top;
    const LONG px = target_.left + MulDiv(nx, w - 1, 65535);
    const LONG py = target_.top + MulDiv(ny, h - 1, 65535);

    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 1 || vh <= 1) return;

    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = MulDiv(px - vx, 65535, vw - 1);
    in.mi.dy = MulDiv(py - vy, 65535, vh - 1);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    send(&in, 1);
}

void InputInjector::button(uint8_t index, bool down) {
    if (index >= 5) return;
    const uint8_t bit = static_cast<uint8_t>(1u << index);
    if (down) buttonsDown_ |= bit;
    else buttonsDown_ &= static_cast<uint8_t>(~bit);

    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = down ? kButtons[index].down : kButtons[index].up;
    in.mi.mouseData = kButtons[index].data;
    send(&in, 1);
}

void InputInjector::wheel(int16_t dx, int16_t dy) {
    INPUT in[2]{};
    UINT n = 0;
    if (dy != 0) {
        in[n].type = INPUT_MOUSE;
        in[n].mi.dwFlags = MOUSEEVENTF_WHEEL;
        in[n].mi.mouseData = static_cast<DWORD>(static_cast<LONG>(dy));
        ++n;
    }
    if (dx != 0) {
        in[n].type = INPUT_MOUSE;
        in[n].mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in[n].mi.mouseData = static_cast<DWORD>(static_cast<LONG>(dx));
        ++n;
    }
    if (n) send(in, n);
}

void InputInjector::key(uint16_t scancode, bool down) {
    if (down) keysDown_.insert(scancode);
    else keysDown_.erase(scancode);

    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = static_cast<WORD>(scancode & 0xFF);
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    if ((scancode & 0xFF00) == 0xE000) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    send(&in, 1);
}

void InputInjector::text(const std::string& utf8) {
    if (utf8.empty() || utf8.size() > 4096) return;
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return;
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);

    std::vector<INPUT> inputs;
    inputs.reserve(w.size() * 2);
    for (wchar_t ch : w) {
        if (ch == L'\r' || ch == L'\n') continue;  // Enter được gửi bằng phím riêng
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wScan = ch;
        in.ki.dwFlags = KEYEVENTF_UNICODE;
        inputs.push_back(in);
        in.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }
    if (!inputs.empty()) send(inputs.data(), static_cast<UINT>(inputs.size()));
}

void InputInjector::releaseAll() {
    std::lock_guard lock(mutex_);
    releaseAllLocked();
}

void InputInjector::releaseAllLocked() {
    for (uint8_t i = 0; i < 5; ++i) {
        if (buttonsDown_ & (1u << i)) button(i, false);
    }
    const std::set<uint16_t> keys = keysDown_;
    for (uint16_t sc : keys) key(sc, false);
    buttonsDown_ = 0;
    keysDown_.clear();
}

}  // namespace rd
