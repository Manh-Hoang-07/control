#include "config.h"

#include <windows.h>
#include <shlobj.h>
#include <wincrypt.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

#include "log.h"
#include "system_context.h"

namespace rd {

namespace {

void printUsage() {
    std::printf(
        "RemoteDesk Host\n\n"
        "  --server URL      signaling server (mac dinh ws://localhost:8080/ws)\n"
        "  --password PW     mat khau legacy cho Host chua ghep tai khoan\n"
        "  --pair-code CODE  ghep Host voi tai khoan RemoteDesk (ma dung mot lan, can WSS)\n"
        "  --login           dang nhap tai khoan RemoteDesk de lien ket may nay (can WSS)\n"
        "  --account-email E email tai khoan RemoteDesk (dung voi --login)\n"
        "  --account-password P mat khau tai khoan RemoteDesk (dung voi --login)\n"
        "  Server tu cap ID; identity rieng duoc bao ve bang Windows DPAPI\n"
        "  --output N        man hinh can chia se (xem --list)\n"
        "  --fps N           khung hinh/giay (mac dinh 60)\n"
        "  --bitrate KBPS    bitrate video (mac dinh 12000)\n"
        "  --max-width N     thu nho neu man hinh rong hon (mac dinh 1920, 0 = giu nguyen)\n"
        "  --insecure        bo kiem tra chung chi TLS (server tu ky)\n"
        "  --list            liet ke man hinh roi thoat\n");
    std::printf(
        "  --diag            kiem tra cac backend chup man hinh tren desktop hien tai\n"
        "  --diag-lock-screen kiem tra GDI trong 60 giay (chi chup, khong dieu khien)\n");
}

std::filesystem::path dataDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::filesystem::path base = (n > 0 && n < MAX_PATH) ? std::filesystem::path(buf) : std::filesystem::temp_directory_path();
    return base / L"RemoteDesk";
}

int toInt(const std::wstring& s, int fallback) {
    try {
        return std::stoi(s);
    } catch (...) {
        return fallback;
    }
}

bool validHostId(const std::string& id) {
    return id.size() >= 6 && id.size() <= 12 &&
           id.find_first_not_of("0123456789") == std::string::npos;
}

bool validHostKey(const std::string& key) {
    if (key.size() != 64) return false;
    for (char c : key) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::string createHostKey() {
    static const char digits[] = "0123456789abcdef";
    std::random_device rd;
    std::uniform_int_distribution<unsigned int> byte(0, 255);
    std::string key;
    key.reserve(64);
    for (int i = 0; i < 32; ++i) {
        const auto value = byte(rd);
        key.push_back(digits[value >> 4]);
        key.push_back(digits[value & 0x0f]);
    }
    return key;
}

constexpr wchar_t kIdentityFile[] = L"host_identity.dat";
// Kho chung của máy: chỉ SYSTEM và Administrators. Bắt buộc vì DPAPI phạm vi máy cho phép mọi
// tài khoản trên máy giải mã nếu đọc được file.
constexpr wchar_t kSecureSddl[] = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";

// Service chạy Host bằng SYSTEM, cửa sổ liên kết chạy bằng Administrator: cả hai dùng kho của máy.
// Host chạy tay không nâng quyền vẫn dùng kho theo người dùng như trước.
bool useMachineStore() {
    static const bool elevated = [] {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        TOKEN_ELEVATION elevation{};
        DWORD size = 0;
        const bool ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
                        elevation.TokenIsElevated != 0;
        CloseHandle(token);
        return ok;
    }();
    return elevated;
}

std::filesystem::path identityDir() {
    return useMachineStore() ? machineDataDir() / L"secure" : dataDir();
}

bool protectIdentity(const std::string& plaintext, std::vector<unsigned char>& encrypted) {
    DATA_BLOB input{};
    input.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    input.cbData = static_cast<DWORD>(plaintext.size());
    DATA_BLOB output{};
    const DWORD flags = CRYPTPROTECT_UI_FORBIDDEN | (useMachineStore() ? CRYPTPROTECT_LOCAL_MACHINE : 0);
    if (!CryptProtectData(&input, L"RemoteDesk Host identity", nullptr, nullptr, nullptr, flags, &output)) {
        return false;
    }
    encrypted.assign(output.pbData, output.pbData + output.cbData);
    LocalFree(output.pbData);
    return true;
}

bool unprotectIdentity(const std::vector<unsigned char>& encrypted, std::string& plaintext) {
    if (encrypted.empty() || encrypted.size() > 4096) return false;
    DATA_BLOB input{};
    input.pbData = const_cast<BYTE*>(encrypted.data());
    input.cbData = static_cast<DWORD>(encrypted.size());
    DATA_BLOB output{};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) {
        return false;
    }
    plaintext.assign(reinterpret_cast<const char*>(output.pbData), output.cbData);
    LocalFree(output.pbData);
    return true;
}

bool writeHostIdentity(const std::string& id, const std::string& key, std::string& error) {
    if ((!id.empty() && !validHostId(id)) || !validHostKey(key)) {
        error = "The Host identity is invalid.";
        return false;
    }

    const auto dir = identityDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = "Cannot create the RemoteDesk data directory.";
        return false;
    }
    if (useMachineStore() && !protectPath(dir, kSecureSddl)) {
        error = "Cannot restrict access to the RemoteDesk identity directory.";
        return false;
    }
    std::vector<unsigned char> encrypted;
    if (!protectIdentity(id + "\n" + key + "\n", encrypted)) {
        error = "Windows could not protect the Host identity with DPAPI.";
        return false;
    }
    const auto identityFile = dir / kIdentityFile;
    const auto tempFile = identityFile.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId());
    std::ofstream out(tempFile, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "Cannot create the Host identity file.";
        return false;
    }
    out.write(reinterpret_cast<const char*>(encrypted.data()), static_cast<std::streamsize>(encrypted.size()));
    out.flush();
    if (!out) {
        error = "Cannot write the Host identity file.";
        out.close();
        std::filesystem::remove(tempFile, ec);
        return false;
    }
    out.close();
    if (!MoveFileExW(tempFile.c_str(), identityFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tempFile, ec);
        error = "Cannot save the Host identity file.";
        return false;
    }
    return true;
}

bool readIdentity(const std::filesystem::path& identityFile, std::string& id, std::string& key, std::string& error) {
    std::ifstream in(identityFile, std::ios::binary);
    if (!in) {
        error = "Cannot read the stored Host identity.";
        return false;
    }
    std::vector<unsigned char> encrypted((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string plaintext;
    if (!unprotectIdentity(encrypted, plaintext)) {
        error = "Cannot decrypt the stored Host identity with this Windows account.";
        return false;
    }
    const auto separator = plaintext.find('\n');
    const auto end = plaintext.find('\n', separator == std::string::npos ? separator : separator + 1);
    const std::string storedId = separator == std::string::npos ? "" : plaintext.substr(0, separator);
    const std::string storedKey = separator == std::string::npos || end == std::string::npos
                                      ? ""
                                      : plaintext.substr(separator + 1, end - separator - 1);
    if ((!storedId.empty() && !validHostId(storedId)) || !validHostKey(storedKey)) {
        error = "The stored Host identity is invalid.";
        return false;
    }
    id = storedId;
    key = storedKey;
    return true;
}

// Có identity cũ của người dùng nào đó trên máy không (chỉ kiểm tra file tồn tại).
bool anyLegacyIdentity() {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_UserProfiles, KF_FLAG_DEFAULT, nullptr, &path)) || !path) return false;
    const std::filesystem::path profiles(path);
    CoTaskMemFree(path);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(profiles, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code exists;
        if (std::filesystem::exists(it->path() / L"AppData" / L"Local" / L"RemoteDesk" / kIdentityFile, exists)) {
            return true;
        }
    }
    return false;
}

// Đọc identity kiểu cũ (theo người dùng). found = false và trả về true: không có, được phép tạo mới.
bool readLegacyIdentity(bool& found, std::string& id, std::string& key, std::string& error) {
    found = false;
    std::error_code ec;
    if (!runningAsSystem()) {
        const auto file = dataDir() / kIdentityFile;
        if (!std::filesystem::exists(file, ec)) return true;
        found = true;
        return readIdentity(file, id, key, error);
    }

    HANDLE token = consoleUserToken();
    if (!token) {
        // Chưa ai đăng nhập: không giải mã được identity cũ, đợi thay vì tạo ID mới làm mất liên kết.
        if (!anyLegacyIdentity()) return true;
        error = "Waiting for a Windows sign-in to migrate the existing Host identity.";
        return false;
    }
    PWSTR localAppData = nullptr;
    const bool haveFolder =
        SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, token, &localAppData)) && localAppData;
    CloseHandle(token);
    if (!haveFolder) {
        error = "Cannot locate the signed-in user's data folder.";
        return false;
    }
    const auto file = std::filesystem::path(localAppData) / L"RemoteDesk" / kIdentityFile;
    CoTaskMemFree(localAppData);

    // DPAPI theo người dùng chỉ giải mã được khi đang mang quyền của chính người đó.
    UserImpersonation user;
    if (!user.ok()) {
        error = "Cannot act as the signed-in user to migrate the Host identity.";
        return false;
    }
    if (!std::filesystem::exists(file, ec)) return true;
    found = true;
    return readIdentity(file, id, key, error);
}

}  // namespace

std::string toUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring toWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool parseArgs(int argc, wchar_t** argv, Config& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return (i + 1 < argc) ? argv[++i] : L""; };
        if (a == L"--server") cfg.server = toUtf8(next());
        else if (a == L"--password") cfg.password = toUtf8(next());
        else if (a == L"--pair-code") cfg.pairCode = toUtf8(next());
        else if (a == L"--account-email") cfg.accountEmail = toUtf8(next());
        else if (a == L"--account-password") cfg.accountPassword = toUtf8(next());
        else if (a == L"--login") cfg.loginOnly = true;
        else if (a == L"--link") { cfg.loginOnly = true; cfg.linkGui = true; }
        else if (a == L"--output") cfg.output = toInt(next(), 0);
        else if (a == L"--fps") cfg.fps = toInt(next(), 60);
        else if (a == L"--bitrate") cfg.bitrateKbps = toInt(next(), 12000);
        else if (a == L"--max-width") cfg.maxWidth = toInt(next(), 1920);
        else if (a == L"--insecure") cfg.insecureTls = true;
        else if (a == L"--list") cfg.listOutputs = true;
        else if (a == L"--diag" || a == L"--diag-lock-screen") continue;  // xử lý trong main
        else {
            printUsage();
            return false;
        }
    }
    if (cfg.fps < 1 || cfg.fps > 240) cfg.fps = 60;
    if (cfg.bitrateKbps < 500) cfg.bitrateKbps = 500;
    if (cfg.bitrateKbps > 100000) cfg.bitrateKbps = 100000;
    return true;
}

bool loadOrCreateHostIdentity(std::string& id, std::string& key, std::string& error) {
    const auto identityFile = identityDir() / kIdentityFile;
    std::error_code ec;
    const bool identityExists = std::filesystem::exists(identityFile, ec);
    if (ec) {
        error = "Cannot inspect the stored Host identity.";
        return false;
    }
    if (identityExists) return readIdentity(identityFile, id, key, error);

    if (useMachineStore()) {
        // Lần đầu sau khi nâng cấp: chuyển identity cũ sang kho của máy để giữ nguyên ID.
        bool found = false;
        if (!readLegacyIdentity(found, id, key, error)) return false;
        if (found) return writeHostIdentity(id, key, error);
    }

    id.clear();
    key = createHostKey();
    if (!writeHostIdentity(id, key, error)) return false;
    if (!useMachineStore()) std::filesystem::remove(dataDir() / L"host_id.txt", ec);
    return true;
}

bool saveHostIdentity(const std::string& id, const std::string& key, std::string& error) {
    return writeHostIdentity(id, key, error);
}

std::string randomPassword() {
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    std::random_device rd;  // MSVC: dùng nguồn ngẫu nhiên an toàn của hệ điều hành
    std::uniform_int_distribution<size_t> pick(0, sizeof(alphabet) - 2);
    std::string pw;
    for (int i = 0; i < 8; ++i) pw.push_back(alphabet[pick(rd)]);
    return pw;
}

bool constantTimeEquals(const std::string& a, const std::string& b) {
    unsigned char diff = static_cast<unsigned char>(a.size() != b.size());
    const size_t n = a.size() > b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

}  // namespace rd
