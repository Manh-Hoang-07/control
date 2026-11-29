#pragma once

#include <chrono>
#include <cstdio>
#include <format>
#include <mutex>
#include <string>

namespace rd {

inline std::mutex& logMutex() {
    static std::mutex m;
    return m;
}

// File log phụ (ngoài console), đặt bởi main. Dùng để hỗ trợ khi Host chạy nền.
inline std::FILE*& logFile() {
    static std::FILE* f = nullptr;
    return f;
}

template <class... Args>
void log(std::format_string<Args...> fmt, Args&&... args) {
    std::string line = std::format(fmt, std::forward<Args>(args)...);
    std::string ts;
    try {
        auto now = std::chrono::zoned_time{std::chrono::current_zone(),
                                           std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now())};
        ts = std::format("{:%H:%M:%S}", now);
    } catch (...) {
        ts = "--:--:--";
    }
    std::lock_guard lock(logMutex());
    std::fprintf(stdout, "[%s] %s\n", ts.c_str(), line.c_str());
    std::fflush(stdout);
    if (std::FILE* f = logFile()) {
        std::fprintf(f, "[%s] %s\n", ts.c_str(), line.c_str());
        std::fflush(f);
    }
}

inline std::string hr(long value) {
    return std::format("0x{:08X}", static_cast<unsigned long>(value));
}

}  // namespace rd
