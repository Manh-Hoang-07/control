#pragma once
// Gọi REST API của signaling server qua WinHTTP, và lưu cấu hình đăng nhập.
#include <nlohmann/json.hpp>
#include <string>

namespace rv {

struct HttpResult {
    int status = 0;            // 0 = lỗi mạng
    nlohmann::json body;       // JSON trả về (object rỗng nếu không có)
    std::string error;         // mô tả lỗi mạng
};

// serverWsUrl dạng wss://host[:port]/ws; path dạng /api/devices.
HttpResult httpRequest(const std::string& serverWsUrl, const std::string& method, const std::string& path,
                       const nlohmann::json* body, const std::string& token);

struct Settings {
    std::string server = "wss://remote.monmon.io.vn/ws";
    std::string email;
    std::string token;         // lưu mã hóa bằng DPAPI
    std::string downloadDir;   // thư mục lưu file nhận về
    int quality = 3;           // 1 (mượt) .. 5 (nét)
};

Settings loadSettings();
void saveSettings(const Settings& s);

}  // namespace rv
