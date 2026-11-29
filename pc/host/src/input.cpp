#include "input.h"

#include <vector>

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

// Khi Windows chuyển sang desktop khác (màn hình khóa, UAC), thread phải gắn lại
// vào desktop đang nhận input thì SendInput mới có tác dụng (cần quyền phù hợp).
void attachToInputDesktop() {
    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) return;
    if (!SetThreadDesktop(desk)) CloseDesktop(desk);
}

}  // namespace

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
    if (SendInput(count, inputs, sizeof(INPUT)) != count) {
        attachToInputDesktop();
        SendInput(count, inputs, sizeof(INPUT));
    }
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
