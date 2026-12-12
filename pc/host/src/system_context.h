// Host do service khởi chạy bằng quyền SYSTEM trong phiên console (để điều khiển được màn hình khóa).
// Gom các việc liên quan: nhận biết SYSTEM, desktop đang nhận input, mượn quyền người dùng và
// thư mục dữ liệu chung của máy.
#pragma once

#include <windows.h>

#include <filesystem>
#include <string>

namespace rd {

bool runningAsSystem();

// Token của người dùng đang đăng nhập ở phiên console; nullptr nếu chưa ai đăng nhập hoặc
// tiến trình không chạy bằng SYSTEM. Người gọi phải CloseHandle.
HANDLE consoleUserToken();

// Chạy tạm thời trên thread hiện tại bằng quyền người dùng, để việc đụng tới đường dẫn do người
// dùng chọn không được hưởng quyền SYSTEM. Không chạy bằng SYSTEM thì không làm gì và ok() = true.
class UserImpersonation {
public:
    UserImpersonation();
    ~UserImpersonation();
    UserImpersonation(const UserImpersonation&) = delete;
    UserImpersonation& operator=(const UserImpersonation&) = delete;
    bool ok() const { return ok_; }

private:
    bool ok_ = false;
    bool impersonating_ = false;
};

// Tên desktop đang nhận input ("Default", "Winlogon"...); rỗng nếu không mở được.
std::wstring inputDesktopName();

// true khi đang ở màn hình khóa/đăng nhập/UAC (hoặc không đủ quyền để biết).
bool onSecureDesktop();

// Gắn thread hiện tại vào desktop đang nhận input. Thread phải chưa tạo cửa sổ hay hook.
class ThreadInputDesktop {
public:
    ThreadInputDesktop();
    ~ThreadInputDesktop();
    ThreadInputDesktop(const ThreadInputDesktop&) = delete;
    ThreadInputDesktop& operator=(const ThreadInputDesktop&) = delete;
    const std::wstring& name() const { return name_; }

private:
    HDESK previous_ = nullptr;
    HDESK desktop_ = nullptr;
    std::wstring name_;
};

// %ProgramData%\RemoteDesk (bộ cài chỉ cho SYSTEM và Administrators ghi).
std::filesystem::path machineDataDir();

// Đặt DACL không kế thừa cho file/thư mục theo chuỗi SDDL.
bool protectPath(const std::filesystem::path& path, const wchar_t* sddl);

}  // namespace rd
