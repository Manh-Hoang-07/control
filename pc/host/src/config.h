#pragma once

#include <string>

namespace rd {

struct Config {
    std::string server = "ws://localhost:8080/ws";
    std::string id;
    std::string password;  // để trống = tạo ngẫu nhiên mỗi lần chạy
    std::string pairCode;
    std::string accountEmail;
    std::string accountPassword;
    bool loginOnly = false;
    bool linkGui = false;  // --link: cửa sổ đăng nhập đồ họa
    std::string registrationKey;
    bool accountPaired = false;
    int output = 0;        // chỉ số màn hình (0 = màn hình đầu tiên)
    int fps = 60;
    int bitrateKbps = 12000;
    int maxWidth = 1920;   // thu nhỏ khi màn hình rộng hơn (0 = giữ nguyên)
    bool insecureTls = false;
    bool listOutputs = false;
};

// Trả về false nếu chỉ in hướng dẫn (--help) hoặc tham số sai.
bool parseArgs(int argc, wchar_t** argv, Config& cfg);
bool loadOrCreateHostIdentity(std::string& id, std::string& key, std::string& error);
bool saveHostIdentity(const std::string& id, const std::string& key, std::string& error);
std::string randomPassword();
std::string toUtf8(const std::wstring& s);
std::wstring toWide(const std::string& s);
bool constantTimeEquals(const std::string& a, const std::string& b);

}  // namespace rd
