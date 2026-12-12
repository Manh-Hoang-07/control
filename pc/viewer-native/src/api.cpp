#include "api.h"

#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>

#include "util.h"

namespace rv {

namespace {

struct Handle {
    HINTERNET h = nullptr;
    Handle() = default;
    explicit Handle(HINTERNET v) : h(v) {}
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

std::filesystem::path dataDir() {
    wchar_t* p = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) {
        dir = std::filesystem::path(p) / L"RemoteDesk";
        CoTaskMemFree(p);
    } else {
        dir = std::filesystem::temp_directory_path() / L"RemoteDesk";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string toHex(const BYTE* d, DWORD n) {
    static const char* k = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (DWORD i = 0; i < n; ++i) {
        s.push_back(k[d[i] >> 4]);
        s.push_back(k[d[i] & 15]);
    }
    return s;
}

std::string fromHex(const std::string& h) {
    std::string out;
    auto v = [](char c) { return c >= 'a' ? c - 'a' + 10 : (c >= 'A' ? c - 'A' + 10 : c - '0'); };
    for (size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<char>(v(h[i]) * 16 + v(h[i + 1])));
    return out;
}

std::string protect(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB in{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"RemoteDesk", nullptr, nullptr, nullptr, 0, &out)) return {};
    std::string hex = toHex(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return hex;
}

std::string unprotect(const std::string& hex) {
    if (hex.empty()) return {};
    std::string raw = fromHex(hex);
    DATA_BLOB in{static_cast<DWORD>(raw.size()), reinterpret_cast<BYTE*>(raw.data())};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out)) return {};
    std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
}

}  // namespace

void logLine(const std::string& line) {
    OutputDebugStringA((line + "\n").c_str());
    static std::ofstream file;
    static bool tried = false;
    if (!tried) {
        tried = true;
        file.open(dataDir() / L"viewer.log", std::ios::app);
    }
    if (file) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char ts[32];
        std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        file << ts << line << std::endl;
    }
}

HttpResult httpRequest(const std::string& serverWsUrl, const std::string& method, const std::string& path,
                       const nlohmann::json* body, const std::string& token) {
    HttpResult result;
    std::string httpUrl = serverWsUrl;
    if (httpUrl.rfind("wss://", 0) == 0) httpUrl = "https://" + httpUrl.substr(6);
    else if (httpUrl.rfind("ws://", 0) == 0) httpUrl = "http://" + httpUrl.substr(5);
    else {
        result.error = "Địa chỉ máy chủ phải bắt đầu bằng ws:// hoặc wss://";
        return result;
    }
    const std::wstring wurl = toWide(httpUrl);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        result.error = "Địa chỉ máy chủ không hợp lệ";
        return result;
    }
    const bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    Handle session(WinHttpOpen(L"RemoteDeskViewer/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) {
        result.error = "Không khởi tạo được WinHTTP";
        return result;
    }
    WinHttpSetTimeouts(session.h, 8000, 8000, 15000, 30000);
    Handle conn(WinHttpConnect(session.h, host, uc.nPort, 0));
    if (!conn.h) {
        result.error = "Không kết nối được máy chủ";
        return result;
    }
    Handle req(WinHttpOpenRequest(conn.h, toWide(method).c_str(), toWide(path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0));
    if (!req.h) {
        result.error = "Không tạo được yêu cầu";
        return result;
    }
    std::wstring headers = L"Accept: application/json\r\n";
    std::string payload;
    if (body) {
        payload = body->dump();
        headers += L"Content-Type: application/json\r\n";
    }
    if (!token.empty()) headers += L"Authorization: Bearer " + toWide(token) + L"\r\n";

    if (!WinHttpSendRequest(req.h, headers.c_str(), static_cast<DWORD>(-1L),
                            payload.empty() ? WINHTTP_NO_REQUEST_DATA : payload.data(),
                            static_cast<DWORD>(payload.size()), static_cast<DWORD>(payload.size()), 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        result.error = "Không kết nối được máy chủ (mã " + std::to_string(GetLastError()) + ")";
        return result;
    }
    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sz, WINHTTP_NO_HEADER_INDEX);
    result.status = static_cast<int>(status);

    std::string data;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
        std::string chunk(avail, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(req.h, chunk.data(), avail, &read) || read == 0) break;
        data.append(chunk.data(), read);
        if (data.size() > 4 * 1024 * 1024) break;
    }
    result.body = nlohmann::json::object();
    if (!data.empty()) {
        auto parsed = nlohmann::json::parse(data, nullptr, false);
        if (!parsed.is_discarded()) result.body = std::move(parsed);
    }
    return result;
}

Settings loadSettings() {
    Settings s;
    std::ifstream f(dataDir() / L"viewer.json");
    if (!f) return s;
    auto j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return s;
    s.server = j.value("server", s.server);
    s.email = j.value("email", "");
    s.token = unprotect(j.value("token", ""));
    s.downloadDir = j.value("downloadDir", "");
    if (j.contains("quality") && j["quality"].is_number_integer()) {
        const int q = j["quality"].get<int>();
        if (q >= 1 && q <= 5) s.quality = q;
    }
    return s;
}

void saveSettings(const Settings& s) {
    nlohmann::json j{{"server", s.server}, {"email", s.email}, {"token", protect(s.token)},
                     {"downloadDir", s.downloadDir}, {"quality", s.quality}};
    std::ofstream f(dataDir() / L"viewer.json", std::ios::trunc);
    if (f) f << j.dump(2);
}

}  // namespace rv
