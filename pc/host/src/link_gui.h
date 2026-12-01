#pragma once
// Cửa sổ đồ họa "Liên kết máy này với tài khoản RemoteDesk" (thay cho nhập email/mật khẩu trong console).
#include <functional>
#include <string>

namespace rd {

struct LinkAttemptResult {
    bool ok = false;
    std::string message;  // thông báo hiển thị cho người dùng
};

// Hiện cửa sổ đăng nhập. Mỗi lần bấm "Liên kết", attempt(email, password) được gọi trên luồng nền.
// Trả về khi người dùng đóng cửa sổ; true nếu đã liên kết thành công.
bool runLinkWindow(const std::string& defaultEmail, const std::string& serverLabel,
                   const std::function<LinkAttemptResult(const std::string&, const std::string&)>& attempt);

bool isElevated();
// Chạy lại chính exe này với quyền Administrator (hiện UAC) và cùng tham số. true nếu đã chạy.
bool relaunchElevated(int argc, wchar_t** argv);
// Dừng/bật Windows Service RemoteDeskHost (bỏ qua nếu service chưa cài). Trả về false nếu không dừng được.
bool setHostServiceRunning(bool run);

}  // namespace rd
