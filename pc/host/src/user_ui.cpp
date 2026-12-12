#include "user_ui.h"

#include <windows.h>
#include <commdlg.h>
#include <userenv.h>

#include <cstring>
#include <vector>

#include "config.h"
#include "log.h"
#include "system_context.h"

namespace rd {

namespace {

// ---------- thao tác thực hiện trong tiến trình mang quyền người dùng ----------

std::optional<std::filesystem::path> localPickFile(bool save, const std::wstring& suggestedName) {
    std::vector<wchar_t> filename(32768);
    if (!suggestedName.empty()) {
        wcsncpy_s(filename.data(), filename.size(), suggestedName.c_str(), _TRUNCATE);
    }
    static constexpr wchar_t filter[] = L"Tất cả tệp\0*.*\0\0";
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = filename.data();
    dialog.nMaxFile = static_cast<DWORD>(filename.size());
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
                   (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
    if (!chosen) return std::nullopt;
    return std::filesystem::path(filename.data());
}

bool localConfirm(const std::wstring& title, const std::wstring& text) {
    return MessageBoxW(nullptr, text.c_str(), title.c_str(),
                       MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
}

bool localWriteClipboard(const std::string& utf8) {
    if (utf8.size() > kMaxClipboardBytes) return false;
    const std::wstring text = toWide(utf8);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (!memory) return false;
    auto* buffer = static_cast<wchar_t*>(GlobalLock(memory));
    if (!buffer) {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(buffer, text.data(), text.size() * sizeof(wchar_t));
    buffer[text.size()] = L'\0';
    GlobalUnlock(memory);
    if (!OpenClipboard(nullptr)) {
        GlobalFree(memory);
        return false;
    }
    const bool emptied = EmptyClipboard() != FALSE;
    const bool stored = emptied && SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
    CloseClipboard();
    if (!stored) GlobalFree(memory);
    return stored;
}

std::optional<std::string> localReadClipboard() {
    if (!OpenClipboard(nullptr)) return std::nullopt;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) {
        CloseClipboard();
        return std::string{};
    }
    const auto* text = static_cast<const wchar_t*>(GlobalLock(data));
    if (!text) {
        CloseClipboard();
        return std::nullopt;
    }
    const SIZE_T capacity = GlobalSize(data) / sizeof(wchar_t);
    size_t length = 0;
    while (length < capacity && text[length] != L'\0') ++length;
    std::optional<std::string> result;
    if (length < capacity) {
        const std::string utf8 = toUtf8(std::wstring(text, length));
        if (utf8.size() <= kMaxClipboardBytes) result = utf8;
    }
    GlobalUnlock(data);
    CloseClipboard();
    return result;
}

// ---------- pipe giữa Host (SYSTEM) và tiến trình phụ ----------

struct Handle {
    HANDLE h = nullptr;
    ~Handle() { reset(); }
    void reset() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    }
};

bool writeAll(HANDLE pipe, const std::string& data) {
    size_t done = 0;
    while (done < data.size()) {
        DWORD written = 0;
        if (!WriteFile(pipe, data.data() + done, static_cast<DWORD>(data.size() - done), &written, nullptr) ||
            written == 0) {
            return false;
        }
        done += written;
    }
    return true;
}

std::string readAll(HANDLE pipe) {
    constexpr size_t kMax = 256 * 1024;
    std::string data;
    char buffer[4096];
    DWORD read = 0;
    while (data.size() < kMax && ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        data.append(buffer, read);
    }
    return data;
}

// Chạy `remotedesk-host.exe --ui-helper <operation>` bằng quyền người dùng ở phiên console.
// Trả về nội dung tiến trình phụ ghi ra, hoặc nullopt nếu chưa ai đăng nhập, lỗi hay bị từ chối.
std::optional<std::string> runAsUser(const wchar_t* operation, const std::string& input) {
    Handle token{consoleUserToken()};
    if (!token.h) return std::nullopt;

    wchar_t exe[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (length == 0 || length >= ARRAYSIZE(exe)) return std::nullopt;

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    Handle inRead, inWrite, outRead, outWrite;
    if (!CreatePipe(&inRead.h, &inWrite.h, &inherit, 128 * 1024) ||
        !CreatePipe(&outRead.h, &outWrite.h, &inherit, 0)) {
        return std::nullopt;
    }
    SetHandleInformation(inWrite.h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead.h, HANDLE_FLAG_INHERIT, 0);

    // Chỉ cho kế thừa đúng hai đầu pipe, không để lọt handle nào khác của tiến trình SYSTEM.
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    std::vector<unsigned char> attributeBuffer(attributeSize);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize)) return std::nullopt;
    HANDLE inherited[] = {inRead.h, outWrite.h};
    PROCESS_INFORMATION process{};
    BOOL created = FALSE;
    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited),
                                  nullptr, nullptr)) {
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = inRead.h;
        startup.StartupInfo.hStdOutput = outWrite.h;
        startup.StartupInfo.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
        startup.lpAttributeList = attributes;

        std::wstring command = L"\"" + std::wstring(exe) + L"\" --ui-helper " + operation;
        LPVOID environment = nullptr;
        if (!CreateEnvironmentBlock(&environment, token.h, FALSE)) environment = nullptr;
        created = CreateProcessAsUserW(token.h, exe, command.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                       environment, nullptr, &startup.StartupInfo, &process);
        if (!created) log("Không mở được hộp thoại cho người dùng (lỗi {})", GetLastError());
        if (environment) DestroyEnvironmentBlock(environment);
    }
    DeleteProcThreadAttributeList(attributes);
    if (!created) return std::nullopt;

    inRead.reset();
    outWrite.reset();
    writeAll(inWrite.h, input);
    inWrite.reset();
    std::string output = readAll(outRead.h);

    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (exitCode != 0) return std::nullopt;
    return output;
}

}  // namespace

std::optional<std::filesystem::path> pickFile(bool save, const std::wstring& suggestedName) {
    if (!runningAsSystem()) return localPickFile(save, suggestedName);
    const auto output = runAsUser(save ? L"save" : L"open", toUtf8(suggestedName));
    if (!output || output->empty()) return std::nullopt;
    return std::filesystem::path(toWide(*output));
}

bool confirmDialog(const std::wstring& title, const std::wstring& text) {
    if (!runningAsSystem()) return localConfirm(title, text);
    return runAsUser(L"confirm", toUtf8(title) + "\n" + toUtf8(text)).has_value();
}

std::optional<std::string> readClipboard() {
    if (!runningAsSystem()) return localReadClipboard();
    return runAsUser(L"clip-get", {});
}

bool writeClipboard(const std::string& utf8) {
    if (utf8.size() > kMaxClipboardBytes) return false;
    if (!runningAsSystem()) return localWriteClipboard(utf8);
    return runAsUser(L"clip-set", utf8).has_value();
}

int runUiHelper(const std::wstring& operation) {
    // Tiến trình phụ chỉ có ý nghĩa với quyền người dùng; không bao giờ mở hộp thoại bằng SYSTEM.
    if (runningAsSystem()) return 1;
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    const std::string input = readAll(in);

    if (operation == L"open" || operation == L"save") {
        const auto path = localPickFile(operation == L"save", toWide(input));
        if (!path) return 1;
        return writeAll(out, toUtf8(path->wstring())) ? 0 : 1;
    }
    if (operation == L"confirm") {
        const auto split = input.find('\n');
        if (split == std::string::npos) return 1;
        return localConfirm(toWide(input.substr(0, split)), toWide(input.substr(split + 1))) ? 0 : 1;
    }
    if (operation == L"clip-get") {
        const auto text = localReadClipboard();
        return text && writeAll(out, *text) ? 0 : 1;
    }
    if (operation == L"clip-set") return localWriteClipboard(input) ? 0 : 1;
    return 1;
}

}  // namespace rd
