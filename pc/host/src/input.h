#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace rd {

// Nhận message điều khiển từ DataChannel và giả lập chuột/bàn phím bằng SendInput.
class InputInjector {
public:
    InputInjector();
    ~InputInjector();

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
    void inputLoop();

    std::mutex mutex_;
    RECT target_{0, 0, 1920, 1080};
    bool haveMotionSeq_ = false;
    uint16_t motionSeq_ = 0;
    std::set<uint16_t> keysDown_;
    uint8_t buttonsDown_ = 0;

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<std::vector<INPUT>> inputQueue_;
    bool stopping_ = false;
    std::thread inputThread_;
};

}  // namespace rd
