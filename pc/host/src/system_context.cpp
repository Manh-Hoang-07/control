#include "system_context.h"

#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <cstdlib>

#include "log.h"

namespace rd {

bool runningAsSystem() {
    static const bool system = [] {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE] = {};
        DWORD size = 0;
        const bool ok = GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size) &&
                        IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, WinLocalSystemSid);
        CloseHandle(token);
        return ok;
    }();
    return system;
}

HANDLE consoleUserToken() {
    if (!runningAsSystem()) return nullptr;
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return nullptr;
    HANDLE token = nullptr;
    return WTSQueryUserToken(session, &token) ? token : nullptr;
}

UserImpersonation::UserImpersonation() {
    if (!runningAsSystem()) {
        ok_ = true;
        return;
    }
    HANDLE token = consoleUserToken();
    if (!token) return;
    impersonating_ = ImpersonateLoggedOnUser(token) != FALSE;
    ok_ = impersonating_;
    CloseHandle(token);
}

UserImpersonation::~UserImpersonation() {
    // Không trả lại được quyền cũ thì không thể chạy tiếp một cách an toàn.
    if (impersonating_ && !RevertToSelf()) std::abort();
}

namespace {

std::wstring desktopName(HDESK desktop) {
    wchar_t name[256] = {};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &needed)) return {};
    return name;
}

}  // namespace

std::wstring inputDesktopName() {
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return {};
    std::wstring name = desktopName(desktop);
    CloseDesktop(desktop);
    return name;
}

bool onSecureDesktop() {
    return _wcsicmp(inputDesktopName().c_str(), L"Default") != 0;
}

ThreadInputDesktop::ThreadInputDesktop() {
    previous_ = GetThreadDesktop(GetCurrentThreadId());
    desktop_ = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desktop_) return;
    if (!SetThreadDesktop(desktop_)) {
        log("SetThreadDesktop lỗi {}", GetLastError());
        CloseDesktop(desktop_);
        desktop_ = nullptr;
        return;
    }
    name_ = desktopName(desktop_);
}

ThreadInputDesktop::~ThreadInputDesktop() {
    if (!desktop_) return;
    if (previous_) SetThreadDesktop(previous_);
    CloseDesktop(desktop_);
}

std::filesystem::path machineDataDir() {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &path)) || !path) return {};
    const std::filesystem::path directory = std::filesystem::path(path) / L"RemoteDesk";
    CoTaskMemFree(path);
    return directory;
}

bool protectPath(const std::filesystem::path& path, const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor, nullptr)) {
        return false;
    }
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    bool ok = GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted) && present;
    if (ok) {
        std::wstring target = path.wstring();
        ok = SetNamedSecurityInfoW(target.data(), SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                   dacl, nullptr) == ERROR_SUCCESS;
    }
    LocalFree(descriptor);
    return ok;
}

}  // namespace rd
