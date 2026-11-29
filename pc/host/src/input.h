#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>

namespace rd {

// Nhận message điều khiển từ DataChannel và giả lập chuột/bàn phím bằng SendInput.
class InputInjector {
public:
    // Vùng màn hình đang chia sẻ, theo tọa độ desktop (pixel vật lý).
    void setTarget(const RECT& desktopRect);
    void handleMessage(const std::byte* data, size_t size);
    void releaseAll();
    void resetSequence();

private:
    void moveAbs(uint16_t nx, uint16_t ny);
    void button(uint8_t index, bool down);
    void wheel(int16_t dx, int16_t dy);
    void key(uint16_t scancode, bool down);
    void text(const std::string& utf8);
    void send(INPUT* inputs, UINT count);
    void releaseAllLocked();

    std::mutex mutex_;
    RECT target_{0, 0, 1920, 1080};
    bool haveMotionSeq_ = false;
    uint16_t motionSeq_ = 0;
    std::set<uint16_t> keysDown_;
    uint8_t buttonsDown_ = 0;
};

}  // namespace rd
