// RemoteDesk Viewer cho Windows: đăng nhập tài khoản, chọn máy, điều khiển từ xa.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <mfapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <timeapi.h>
#include <utility>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api.h"
#include "decoder.h"
#include "renderer.h"
#include "session.h"
#include "transfer.h"
#include "util.h"

using namespace rv;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- hằng số

constexpr UINT WM_APP_API = WM_APP + 10;        // kết quả gọi API (main window)
constexpr UINT WM_SM_ENDED = WM_APP + 20;       // session window: phiên kết thúc (lParam = std::string*)
constexpr UINT WM_SM_CONNECTED = WM_APP + 21;
constexpr UINT WM_SM_STATUS = WM_APP + 22;      // lParam = std::string*
constexpr UINT WM_SM_OFFER = WM_APP + 23;       // lParam = std::pair<std::string,uint64_t>*
constexpr UINT WM_SM_FINISHED = WM_APP + 24;    // wParam = ok, lParam = std::string*
constexpr UINT WM_SM_CLIPBOARD = WM_APP + 25;   // lParam = std::string*  (văn bản từ Host)
constexpr UINT WM_SM_NOTICE = WM_APP + 26;      // lParam = std::string*
constexpr UINT WM_SM_FILESOPEN = WM_APP + 27;

enum Ctl {
    IDC_SERVER = 101, IDC_EMAIL, IDC_PASSWORD, IDC_LOGIN, IDC_REGISTER, IDC_LOGIN_STATUS,
    IDC_LIST, IDC_CONNECT, IDC_REFRESH, IDC_RENAME, IDC_REMOVE, IDC_PAIR, IDC_LOGOUT, IDC_DEV_STATUS,
    IDC_LBL_SERVER, IDC_LBL_EMAIL, IDC_LBL_PASSWORD,
};

enum Cmd {
    ID_FULLSCREEN = 201, ID_SEND_FILE, ID_GET_FILE, ID_CANCEL_FILE, ID_CLIP_SEND, ID_CLIP_GET, ID_CAPTURE_KEYS,
    ID_DISCONNECT, ID_DOWNLOAD_DIR, ID_KEYFRAME, ID_QUALITY,
};

enum class ApiKind { Login, Register, Devices, Rename, Remove, Pair, Logout };

struct ApiResult {
    ApiKind kind;
    HttpResult http;
    std::string email;  // login/register
    std::string extra;
};

struct Device {
    std::string id, name;
    bool online = false;
};

// ---------------------------------------------------------------- trạng thái toàn cục

struct App {
    HINSTANCE inst = nullptr;
    HWND main = nullptr;
    HFONT font = nullptr;
    HFONT fontBig = nullptr;
    Settings settings;
    std::vector<Device> devices;
    bool loggedIn = false;
    bool busy = false;
    HWND sessionWnd = nullptr;
} g;

int dpiOf(HWND h) {
    const UINT d = h ? GetDpiForWindow(h) : 96;
    return d ? static_cast<int>(d) : 96;
}
int S(HWND h, int v) { return MulDiv(v, dpiOf(h), 96); }

void setFont(HWND h, HFONT f) { SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE); }

std::wstring getText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(h, s.data(), n + 1);
    s.resize(static_cast<size_t>(n));
    return s;
}

void setStatus(int id, const std::wstring& text) { SetDlgItemTextW(g.main, id, text.c_str()); }

std::string formatBytes(double b) {
    char buf[32];
    if (b >= 1024.0 * 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.2f GB", b / (1024.0 * 1024 * 1024));
    else if (b >= 1024.0 * 1024) std::snprintf(buf, sizeof(buf), "%.1f MB", b / (1024.0 * 1024));
    else if (b >= 1024.0) std::snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%.0f B", b);
    return buf;
}

bool setClipboardText(HWND owner, const std::string& utf8) {
    const std::wstring w = toWide(utf8);
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (mem) {
        void* p = GlobalLock(mem);
        std::memcpy(p, w.c_str(), bytes);
        GlobalUnlock(mem);
        ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

bool getClipboardText(HWND owner, std::string& out) {
    if (!OpenClipboard(owner)) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out = toUtf8(p);
            GlobalUnlock(h);
            ok = true;
        }
    }
    CloseClipboard();
    return ok;
}

// ---------------------------------------------------------------- cửa sổ phiên điều khiển

struct SessionWindow {
    HWND hwnd = nullptr;
    std::string deviceId, deviceName;
    Renderer renderer;
    H264Decoder decoder;
    std::shared_ptr<ViewerSession> session;
    std::unique_ptr<FileTransfer> transfer;
    std::mutex frameMutex;
    bool alive = true;
    std::atomic<bool> gotFrame{false};
    std::atomic<HCURSOR> cursor{nullptr};
    std::vector<HCURSOR> oldCursors;
    bool fullscreen = false;
    WINDOWPLACEMENT placement{};
    HMENU menu = nullptr;
    HWND qualityWnd = nullptr;
    bool captureKeys = true;
    bool connected = false;
    bool ended = false;
    std::string status = "Đang kết nối…";
    std::string notice;
    std::chrono::steady_clock::time_point noticeUntil{};
    std::deque<fs::path> sendQueue;
    std::atomic<long long> lastKeyframeMs{0};
    int buttonsDown = 0;
    uint64_t statFrames = 0;
};

SessionWindow* gSession = nullptr;  // phiên đang mở (chỉ một)
HHOOK gHook = nullptr;

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void updateTitle(SessionWindow* sw) {
    std::string t = sw->deviceName;
    const auto p = sw->transfer ? sw->transfer->progress() : TransferProgress{};
    if (p.state != TransferProgress::State::Idle) {
        t += p.upload ? " — Gửi: " : " — Nhận: ";
        t += p.name;
        if (p.total > 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), " %.0f%% (%s/%s, %s/s)", 100.0 * static_cast<double>(p.done) / p.total,
                          formatBytes(static_cast<double>(p.done)).c_str(), formatBytes(static_cast<double>(p.total)).c_str(),
                          formatBytes(p.bytesPerSec).c_str());
            t += buf;
        } else {
            t += " …";
        }
    } else if (!sw->notice.empty() && std::chrono::steady_clock::now() < sw->noticeUntil) {
        t += " — " + sw->notice;
    } else if (!sw->connected || !sw->gotFrame) {
        t += " — " + sw->status;
    } else if (!sw->captureKeys) {
        t += " — phím hệ thống: tắt (Ctrl+Alt+F12 để bật)";
    }
    SetWindowTextW(sw->hwnd, toWide(t).c_str());
}

void showNotice(SessionWindow* sw, const std::string& text) {
    sw->notice = text;
    sw->noticeUntil = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    updateTitle(sw);
}

void postString(HWND h, UINT msg, const std::string& s) {
    PostMessageW(h, msg, 0, reinterpret_cast<LPARAM>(new std::string(s)));
}

void startNextQueued(SessionWindow* sw) {
    if (sw->sendQueue.empty() || !sw->transfer || sw->transfer->busy()) return;
    fs::path next = sw->sendQueue.front();
    sw->sendQueue.pop_front();
    sw->transfer->sendFile(next);
}

void enqueueFiles(SessionWindow* sw, const std::vector<fs::path>& files) {
    for (const auto& f : files) {
        std::error_code ec;
        if (fs::is_regular_file(f, ec)) sw->sendQueue.push_back(f);
    }
    startNextQueued(sw);
}

void toggleFullscreen(SessionWindow* sw) {
    const DWORD style = static_cast<DWORD>(GetWindowLongW(sw->hwnd, GWL_STYLE));
    if (!sw->fullscreen) {
        sw->placement.length = sizeof(sw->placement);
        GetWindowPlacement(sw->hwnd, &sw->placement);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(sw->hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetMenu(sw->hwnd, nullptr);
        SetWindowLongW(sw->hwnd, GWL_STYLE, static_cast<LONG>(style & ~WS_OVERLAPPEDWINDOW));
        SetWindowPos(sw->hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        sw->fullscreen = true;
    } else {
        SetWindowLongW(sw->hwnd, GWL_STYLE, static_cast<LONG>(style | WS_OVERLAPPEDWINDOW));
        SetMenu(sw->hwnd, sw->menu);
        SetWindowPlacement(sw->hwnd, &sw->placement);
        SetWindowPos(sw->hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        sw->fullscreen = false;
    }
    if (sw->session) sw->session->requestKeyframe();
}

// Chuột -> tọa độ chuẩn hóa trên vùng video.
bool mapMouse(SessionWindow* sw, LPARAM lp, float& nx, float& ny) {
    const RECT r = sw->renderer.videoRect();
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    const int x = static_cast<short>(LOWORD(lp)), y = static_cast<short>(HIWORD(lp));
    nx = std::clamp(static_cast<float>(x - r.left) / static_cast<float>(w), 0.0f, 1.0f);
    ny = std::clamp(static_cast<float>(y - r.top) / static_cast<float>(h), 0.0f, 1.0f);
    return true;
}

void forwardKey(SessionWindow* sw, uint16_t scan, bool ext, bool down) {
    if (!sw->session || scan == 0) return;
    sw->session->sendKey(static_cast<uint16_t>(ext ? (0xE000 | scan) : scan), down);
}

bool ctrlAlt() {
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000);
}

// Hook bàn phím mức thấp: bắt cả Win, Alt+Tab, Alt+Esc... khi cửa sổ phiên đang được focus.
LRESULT CALLBACK keyboardHook(int code, WPARAM wp, LPARAM lp) {
    SessionWindow* sw = gSession;
    if (code == HC_ACTION && sw && sw->captureKeys && sw->session && sw->connected) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        const bool fg = GetForegroundWindow() == sw->hwnd;
        if (fg && !(k->flags & LLKHF_INJECTED)) {
            const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
            if (ctrlAlt() && (k->vkCode == VK_RETURN || k->vkCode == VK_F12)) {
                if (down) PostMessageW(sw->hwnd, WM_COMMAND, k->vkCode == VK_RETURN ? ID_FULLSCREEN : ID_CAPTURE_KEYS, 0);
                return 1;
            }
            forwardKey(sw, static_cast<uint16_t>(k->scanCode & 0xFF), (k->flags & LLKHF_EXTENDED) != 0, down);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

HCURSOR makeCursor(int w, int h, int hx, int hy, const std::vector<uint8_t>& rgba) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = w;
    bi.bV5Height = -h;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color || !bits) return nullptr;
    auto* dst = static_cast<uint8_t*>(bits);
    for (int i = 0; i < w * h; ++i) {
        dst[i * 4 + 0] = rgba[static_cast<size_t>(i) * 4 + 2];
        dst[i * 4 + 1] = rgba[static_cast<size_t>(i) * 4 + 1];
        dst[i * 4 + 2] = rgba[static_cast<size_t>(i) * 4 + 0];
        dst[i * 4 + 3] = rgba[static_cast<size_t>(i) * 4 + 3];
    }
    HBITMAP mask = CreateBitmap(w, h, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = FALSE;
    ii.xHotspot = static_cast<DWORD>(hx);
    ii.yHotspot = static_cast<DWORD>(hy);
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HCURSOR cur = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return cur;
}

// ---------------------------------------------------------------- thanh kéo mượt / nét

const wchar_t* qualityName(int level) {
    static constexpr const wchar_t* kNames[] = {
        L"Tiết kiệm nhất · 960p, 15 fps", L"Mượt · 1280p, 24 fps", L"Cân bằng · 1600p, 30 fps",
        L"Nét · 1920p, 30 fps", L"Cao nhất · 1920p, 60 fps",
    };
    return kNames[std::clamp(level, 1, 5) - 1];
}

enum { IDC_QUALITY_LABEL = 301, IDC_QUALITY_BAR };

LRESULT CALLBACK qualityProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_HSCROLL: {
            const HWND bar = reinterpret_cast<HWND>(lp);
            const int level = static_cast<int>(SendMessageW(bar, TBM_GETPOS, 0, 0));
            SetDlgItemTextW(hwnd, IDC_QUALITY_LABEL, qualityName(level));
            // Chỉ gửi khi thả tay: mỗi lần đổi mức Host phải khởi tạo lại bộ mã hóa.
            if (LOWORD(wp) == TB_ENDTRACK && level != g.settings.quality) {
                g.settings.quality = level;
                saveSettings(g.settings);
                if (gSession && gSession->session) gSession->session->setQuality(level);
            }
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void showQualityWindow(SessionWindow* sw) {
    if (sw->qualityWnd && IsWindow(sw->qualityWnd)) {
        SetForegroundWindow(sw->qualityWnd);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = qualityProc;
        wc.hInstance = g.inst;
        wc.lpszClassName = L"RemoteDeskQuality";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        RegisterClassExW(&wc);
        registered = true;
    }
    const HWND owner = sw->hwnd;
    RECT r{0, 0, S(owner, 360), S(owner, 92)};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT parent{};
    GetWindowRect(owner, &parent);
    const int w = r.right - r.left, h = r.bottom - r.top;
    sw->qualityWnd = CreateWindowExW(0, L"RemoteDeskQuality", L"Mượt / Nét", style | WS_VISIBLE,
                                     (parent.left + parent.right - w) / 2, parent.top + S(owner, 80), w, h, owner,
                                     nullptr, g.inst, nullptr);
    if (!sw->qualityWnd) return;
    auto child = [&](const wchar_t* cls, const wchar_t* text, DWORD extra, int x, int y, int cw, int ch, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | extra, S(owner, x), S(owner, y), S(owner, cw),
                                 S(owner, ch), sw->qualityWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                 g.inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
        return c;
    };
    child(L"STATIC", qualityName(g.settings.quality), SS_CENTER, 10, 10, 340, 22, IDC_QUALITY_LABEL);
    child(L"STATIC", L"Mượt", SS_LEFT, 10, 50, 44, 22, 0);
    child(L"STATIC", L"Nét", SS_RIGHT, 312, 50, 38, 22, 0);
    HWND bar = child(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | WS_TABSTOP, 58, 42, 250, 36, IDC_QUALITY_BAR);
    SendMessageW(bar, TBM_SETRANGE, TRUE, MAKELPARAM(1, 5));
    SendMessageW(bar, TBM_SETPAGESIZE, 0, 1);
    SendMessageW(bar, TBM_SETPOS, TRUE, g.settings.quality);
    SetFocus(bar);
}

void buildSessionMenu(SessionWindow* sw) {
    HMENU bar = CreateMenu();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_FULLSCREEN, L"Toàn màn hình\tCtrl+Alt+Enter");
    AppendMenuW(m, MF_STRING | MF_CHECKED, ID_CAPTURE_KEYS, L"Gửi phím hệ thống (Win, Alt+Tab)\tCtrl+Alt+F12");
    AppendMenuW(m, MF_STRING, ID_KEYFRAME, L"Làm tươi hình ảnh");
    AppendMenuW(m, MF_STRING, ID_QUALITY, L"Mượt / Nét…");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_DISCONNECT, L"Ngắt kết nối");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"Phiên");
    HMENU f = CreatePopupMenu();
    AppendMenuW(f, MF_STRING, ID_SEND_FILE, L"Gửi file lên máy kia…");
    AppendMenuW(f, MF_STRING, ID_GET_FILE, L"Lấy file từ máy kia…");
    AppendMenuW(f, MF_STRING, ID_CANCEL_FILE, L"Hủy truyền file");
    AppendMenuW(f, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(f, MF_STRING, ID_DOWNLOAD_DIR, L"Thư mục lưu file nhận về…");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(f), L"File");
    HMENU c = CreatePopupMenu();
    AppendMenuW(c, MF_STRING, ID_CLIP_SEND, L"Gửi văn bản clipboard sang máy kia");
    AppendMenuW(c, MF_STRING, ID_CLIP_GET, L"Lấy văn bản clipboard từ máy kia");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(c), L"Clipboard");
    sw->menu = bar;
    SetMenu(sw->hwnd, bar);
}

fs::path chooseSavePath(HWND owner, const std::string& name) {
    wchar_t buf[MAX_PATH * 2] = {};
    std::wstring wname = toWide(name);
    for (auto& ch : wname)
        if (wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    wcsncpy_s(buf, wname.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    ofn.lpstrTitle = L"Lưu file nhận từ máy kia";
    const std::wstring dir = toWide(g.settings.downloadDir);
    if (!dir.empty()) ofn.lpstrInitialDir = dir.c_str();
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return {};
    fs::path p(buf);
    g.settings.downloadDir = toUtf8(p.parent_path().wstring());
    saveSettings(g.settings);
    return p;
}

void sendFilesDialog(SessionWindow* sw) {
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = sw->hwnd;
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"Chọn file gửi lên máy kia";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    std::vector<fs::path> files;
    const wchar_t* first = buf.data();
    const wchar_t* next = first + wcslen(first) + 1;
    if (*next == L'\0') {
        files.emplace_back(first);
    } else {
        fs::path dir(first);
        while (*next) {
            files.push_back(dir / next);
            next += wcslen(next) + 1;
        }
    }
    enqueueFiles(sw, files);
}

void chooseDownloadDir(HWND owner) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"Thư mục lưu file nhận về";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
        wchar_t path[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, path)) {
            g.settings.downloadDir = toUtf8(path);
            saveSettings(g.settings);
        }
        CoTaskMemFree(pidl);
    }
}

void closeSessionWindow(SessionWindow* sw);

LRESULT CALLBACK sessionProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* sw = reinterpret_cast<SessionWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!sw) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            if (!sw->gotFrame) sw->renderer.clear();
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) sw->renderer.resize(LOWORD(lp), HIWORD(lp));
            return 0;
        case WM_EXITSIZEMOVE:
            if (sw->session) sw->session->requestKeyframe();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                HCURSOR c = sw->cursor.load();
                SetCursor(c ? c : LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            float nx, ny;
            if (sw->session && mapMouse(sw, lp, nx, ny)) sw->session->sendMouseAbs(nx, ny);
            return 0;
        }
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: {
            const bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
                              msg == WM_XBUTTONDOWN;
            int button = 0;
            if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) button = 1;
            else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) button = 2;
            else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) button = HIWORD(wp) == XBUTTON1 ? 3 : 4;
            if (sw->session) {
                float nx, ny;
                if (mapMouse(sw, lp, nx, ny)) sw->session->sendMouseAbs(nx, ny);
                sw->session->sendMouseButton(button, down);
            }
            if (down) {
                if (sw->buttonsDown++ == 0) SetCapture(hwnd);
            } else if (sw->buttonsDown > 0 && --sw->buttonsDown == 0) {
                ReleaseCapture();
            }
            if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) return TRUE;
            return 0;
        }
        case WM_CAPTURECHANGED:
            sw->buttonsDown = 0;
            return 0;
        case WM_MOUSEWHEEL:
            if (sw->session) sw->session->sendMouseWheel(0, GET_WHEEL_DELTA_WPARAM(wp));
            return 0;
        case WM_MOUSEHWHEEL:
            if (sw->session) sw->session->sendMouseWheel(GET_WHEEL_DELTA_WPARAM(wp), 0);
            return 0;
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
            // Chỉ tới đây khi hook phím hệ thống đang tắt (hoặc phím không bị hook bắt).
            const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            if (down && ctrlAlt() && wp == VK_RETURN) { PostMessageW(hwnd, WM_COMMAND, ID_FULLSCREEN, 0); return 0; }
            if (down && ctrlAlt() && wp == VK_F12) { PostMessageW(hwnd, WM_COMMAND, ID_CAPTURE_KEYS, 0); return 0; }
            forwardKey(sw, static_cast<uint16_t>((lp >> 16) & 0xFF), (lp & (1 << 24)) != 0, down);
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wp & 0xFFF0) == SC_KEYMENU) return 0;  // Alt không mở menu
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                if (sw->session) sw->session->sendReleaseAll();
            } else {
                SetFocus(hwnd);
            }
            return 0;
        case WM_KILLFOCUS:
            if (sw->session) sw->session->sendReleaseAll();
            return 0;
        case WM_DROPFILES: {
            HDROP drop = reinterpret_cast<HDROP>(wp);
            std::vector<fs::path> files;
            const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                wchar_t path[MAX_PATH * 2];
                if (DragQueryFileW(drop, i, path, static_cast<UINT>(std::size(path)))) files.emplace_back(path);
            }
            DragFinish(drop);
            enqueueFiles(sw, files);
            return 0;
        }
        case WM_TIMER:
            updateTitle(sw);
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_FULLSCREEN: toggleFullscreen(sw); break;
                case ID_CAPTURE_KEYS:
                    sw->captureKeys = !sw->captureKeys;
                    CheckMenuItem(sw->menu, ID_CAPTURE_KEYS, MF_BYCOMMAND | (sw->captureKeys ? MF_CHECKED : MF_UNCHECKED));
                    showNotice(sw, sw->captureKeys ? "Đã bật gửi phím hệ thống" : "Đã tắt gửi phím hệ thống");
                    break;
                case ID_KEYFRAME: if (sw->session) sw->session->requestKeyframe(); break;
                case ID_QUALITY: showQualityWindow(sw); break;
                case ID_DISCONNECT: PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
                case ID_SEND_FILE: sendFilesDialog(sw); break;
                case ID_GET_FILE:
                    if (sw->transfer) {
                        if (sw->transfer->busy()) showNotice(sw, "Đang truyền một file khác");
                        else {
                            sw->transfer->requestFromHost();
                            showNotice(sw, "Đang chờ máy kia chọn file…");
                        }
                    }
                    break;
                case ID_CANCEL_FILE:
                    sw->sendQueue.clear();
                    if (sw->transfer) sw->transfer->cancel();
                    break;
                case ID_DOWNLOAD_DIR: chooseDownloadDir(hwnd); break;
                case ID_CLIP_SEND: {
                    std::string text;
                    if (!getClipboardText(hwnd, text) || text.empty()) { showNotice(sw, "Clipboard không có văn bản"); break; }
                    if (text.size() > 64 * 1024) { showNotice(sw, "Văn bản vượt 64 KiB; hãy gửi bằng file"); break; }
                    if (sw->session && sw->session->sendFileText({{"t", "clipboard-set"}, {"text", text}}))
                        showNotice(sw, "Đang chờ máy kia cho phép cập nhật clipboard…");
                    break;
                }
                case ID_CLIP_GET:
                    if (sw->session && sw->session->sendFileText({{"t", "clipboard-request"}}))
                        showNotice(sw, "Đang chờ máy kia cho phép đọc clipboard…");
                    break;
            }
            return 0;
        case WM_SM_CONNECTED:
            sw->connected = true;
            sw->status = "Đã kết nối, đang chờ hình ảnh…";
            if (sw->session) sw->session->requestKeyframe();
            updateTitle(sw);
            return 0;
        case WM_SM_STATUS: {
            std::unique_ptr<std::string> s(reinterpret_cast<std::string*>(lp));
            sw->status = *s;
            updateTitle(sw);
            return 0;
        }
        case WM_SM_NOTICE: {
            std::unique_ptr<std::string> s(reinterpret_cast<std::string*>(lp));
            showNotice(sw, *s);
            return 0;
        }
        case WM_SM_ENDED: {
            std::unique_ptr<std::string> reason(reinterpret_cast<std::string*>(lp));
            if (!sw->ended) {
                sw->ended = true;
                const std::string text = *reason;
                closeSessionWindow(sw);
                if (g.main) setStatus(IDC_DEV_STATUS, toWide(text));
                PostMessageW(g.main, WM_APP_API, static_cast<WPARAM>(-1), 0);  // báo UI chính bật lại
            }
            return 0;
        }
        case WM_SM_OFFER: {
            std::unique_ptr<std::pair<std::string, uint64_t>> offer(
                reinterpret_cast<std::pair<std::string, uint64_t>*>(lp));
            if (!sw->transfer) return 0;
            const fs::path path = chooseSavePath(hwnd, offer->first);
            if (path.empty()) sw->transfer->rejectIncoming();
            else sw->transfer->acceptIncoming(path);
            return 0;
        }
        case WM_SM_FINISHED: {
            std::unique_ptr<std::string> msgText(reinterpret_cast<std::string*>(lp));
            showNotice(sw, *msgText);
            if (wp == 0) sw->sendQueue.clear();
            else startNextQueued(sw);
            return 0;
        }
        case WM_SM_CLIPBOARD: {
            std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
            showNotice(sw, setClipboardText(hwnd, *text) ? "Đã chép clipboard từ máy kia" : "Không ghi được clipboard");
            return 0;
        }
        case WM_CLOSE:
            closeSessionWindow(sw);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void closeSessionWindow(SessionWindow* sw) {
    if (!sw || !sw->hwnd) return;
    HWND hwnd = sw->hwnd;
    sw->hwnd = nullptr;
    KillTimer(hwnd, 1);
    if (gHook) {
        UnhookWindowsHookEx(gHook);
        gHook = nullptr;
    }
    gSession = nullptr;
    g.sessionWnd = nullptr;
    // Dừng nhận video trước khi hủy decoder/renderer.
    {
        std::lock_guard lock(sw->frameMutex);
        sw->alive = false;
    }
    if (sw->transfer) sw->transfer->cancel();
    if (sw->session) sw->session->close();
    sw->transfer.reset();
    sw->session.reset();
    sw->decoder.shutdown();
    sw->renderer.shutdown();
    for (HCURSOR c : sw->oldCursors) DestroyCursor(c);
    if (HCURSOR c = sw->cursor.exchange(nullptr)) DestroyCursor(c);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    DestroyWindow(hwnd);
    if (g.main) {
        ShowWindow(g.main, SW_SHOW);
        SetForegroundWindow(g.main);
    }
    delete sw;
}

void openSession(const Device& dev) {
    if (gSession) return;
    auto* sw = new SessionWindow();
    sw->deviceId = dev.id;
    sw->deviceName = dev.name.empty() ? dev.id : dev.name;

    WNDCLASSEXW wc{sizeof(wc)};
    static bool registered = false;
    if (!registered) {
        wc.lpfnWndProc = sessionProc;
        wc.hInstance = g.inst;
        wc.lpszClassName = L"RemoteDeskSession";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        RegisterClassExW(&wc);
        registered = true;
    }
    const int w = S(g.main, 1280), h = S(g.main, 760);
    sw->hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"RemoteDeskSession", toWide(sw->deviceName).c_str(),
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, w, h, nullptr, nullptr,
                               g.inst, nullptr);
    if (!sw->hwnd) {
        delete sw;
        setStatus(IDC_DEV_STATUS, L"Không tạo được cửa sổ phiên.");
        return;
    }
    SetWindowLongPtrW(sw->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sw));
    DragAcceptFiles(sw->hwnd, TRUE);
    buildSessionMenu(sw);

    if (!sw->renderer.init(sw->hwnd) || !sw->decoder.init(sw->renderer.device())) {
        MessageBoxW(sw->hwnd,
                    L"Không khởi tạo được giải mã/hiển thị video bằng GPU.\nKiểm tra driver card đồ họa (cần hỗ trợ "
                    L"giải mã H.264 DXVA).",
                    L"RemoteDesk", MB_ICONERROR);
        closeSessionWindow(sw);
        return;
    }
    gSession = sw;
    g.sessionWnd = sw->hwnd;
    ShowWindow(g.main, SW_HIDE);

    HWND hwnd = sw->hwnd;
    ViewerSession::Callbacks cb;
    cb.onStatus = [hwnd](const std::string& t) { postString(hwnd, WM_SM_STATUS, t); };
    cb.onConnected = [hwnd] { PostMessageW(hwnd, WM_SM_CONNECTED, 0, 0); };
    cb.onEnded = [hwnd](const std::string& r) { postString(hwnd, WM_SM_ENDED, r); };
    cb.onVideoFrame = [sw](std::vector<std::byte>&& au) {
        std::lock_guard lock(sw->frameMutex);
        if (!sw->alive) return;
        const bool ok = sw->decoder.decode(au.data(), au.size(), [sw](ID3D11Texture2D* tex, UINT sub, int fw, int fh) {
            sw->renderer.present(tex, sub, fw, fh);
            sw->gotFrame = true;
        });
        if (!ok) {
            static thread_local bool comReady = false;
            if (!comReady) {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                comReady = true;
            }
            log("Giải mã lỗi, khởi tạo lại decoder");
            sw->decoder.init(sw->renderer.device());
            const long long now = nowMs();
            if (now - sw->lastKeyframeMs > 500 && sw->session) {
                sw->lastKeyframeMs = now;
                sw->session->requestKeyframe();
            }
        }
    };
    cb.onDisplay = [](int, int) {};
    cb.onCursorPos = [](float, float, bool) {};
    cb.onCursorShape = [sw](int cw, int ch, int hx, int hy, std::vector<uint8_t>&& rgba) {
        HCURSOR c = makeCursor(cw, ch, hx, hy, rgba);
        if (!c) return;
        HCURSOR old = sw->cursor.exchange(c);
        if (old) {
            std::lock_guard lock(sw->frameMutex);
            if (sw->alive) sw->oldCursors.push_back(old);
            else DestroyCursor(old);
        }
    };
    cb.onFilesOpen = [hwnd] { PostMessageW(hwnd, WM_SM_FILESOPEN, 0, 0); };
    cb.onFileText = [sw, hwnd](const std::string& text) {
        auto m = json::parse(text, nullptr, false);
        const std::string t = m.is_object() ? m.value("t", "") : "";
        if (t == "clipboard-text") {
            postString(hwnd, WM_SM_CLIPBOARD, m.value("text", ""));
        } else if (t == "clipboard-result") {
            postString(hwnd, WM_SM_NOTICE, m.value("ok", false) ? "Đã cập nhật clipboard máy kia" : "Máy kia không cập nhật clipboard");
        } else if (t == "clipboard-denied") {
            postString(hwnd, WM_SM_NOTICE, "Máy kia không cho phép đọc clipboard");
        } else if (t == "clipboard-error") {
            postString(hwnd, WM_SM_NOTICE, "Không đọc được clipboard máy kia (rỗng hoặc quá dài)");
        } else if (sw->transfer) {
            sw->transfer->onText(text);
        }
    };
    cb.onFileData = [sw](const std::byte* data, size_t size) {
        if (sw->transfer) sw->transfer->onData(data, size);
    };
    sw->session = std::make_shared<ViewerSession>(std::move(cb));

    FileTransfer::Events ev;
    ev.onIncomingOffer = [hwnd](const std::string& name, uint64_t size) {
        PostMessageW(hwnd, WM_SM_OFFER, 0, reinterpret_cast<LPARAM>(new std::pair<std::string, uint64_t>(name, size)));
    };
    ev.onFinished = [hwnd](bool ok, const std::string& message) {
        PostMessageW(hwnd, WM_SM_FINISHED, ok ? 1 : 0, reinterpret_cast<LPARAM>(new std::string(message)));
    };
    sw->transfer = std::make_unique<FileTransfer>(sw->session, std::move(ev));

    gHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, g.inst, 0);
    if (!gHook) log("Không cài được hook bàn phím (%lu)", GetLastError());
    SetTimer(hwnd, 1, 250, nullptr);
    updateTitle(sw);
    sw->session->setQuality(g.settings.quality);
    sw->session->start(g.settings.server, g.settings.token, dev.id);
}

// ---------------------------------------------------------------- cửa sổ chính (đăng nhập + danh sách máy)

void layoutMain(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    const int W = rc.right, H = rc.bottom, m = S(hwnd, 16);
    const int fw = std::min(W - 2 * m, S(hwnd, 420));
    const int x = (W - fw) / 2;
    int y = S(hwnd, 40);
    const int lh = S(hwnd, 20), eh = S(hwnd, 26), bh = S(hwnd, 32), gap = S(hwnd, 8);
    auto place = [&](int id, int px, int py, int pw, int ph) {
        SetWindowPos(GetDlgItem(hwnd, id), nullptr, px, py, pw, ph, SWP_NOZORDER);
    };
    place(IDC_LBL_SERVER, x, y, fw, lh); y += lh;
    place(IDC_SERVER, x, y, fw, eh); y += eh + gap;
    place(IDC_LBL_EMAIL, x, y, fw, lh); y += lh;
    place(IDC_EMAIL, x, y, fw, eh); y += eh + gap;
    place(IDC_LBL_PASSWORD, x, y, fw, lh); y += lh;
    place(IDC_PASSWORD, x, y, fw, eh); y += eh + gap * 2;
    place(IDC_LOGIN, x, y, fw / 2 - gap / 2, bh);
    place(IDC_REGISTER, x + fw / 2 + gap / 2, y, fw / 2 - gap / 2, bh); y += bh + gap * 2;
    place(IDC_LOGIN_STATUS, x, y, fw, S(hwnd, 60));

    // màn danh sách
    const int btnH = bh, btnTop = H - m - btnH - lh - gap;
    place(IDC_LIST, m, m, W - 2 * m, std::max(S(hwnd, 80), btnTop - 2 * m));
    const int n = 6;
    const int bw = (W - 2 * m - (n - 1) * gap) / n;
    const int ids[n] = {IDC_CONNECT, IDC_REFRESH, IDC_RENAME, IDC_REMOVE, IDC_PAIR, IDC_LOGOUT};
    for (int i = 0; i < n; ++i) place(ids[i], m + i * (bw + gap), btnTop, bw, btnH);
    place(IDC_DEV_STATUS, m, btnTop + btnH + gap, W - 2 * m, lh);

    // cột list
    HWND list = GetDlgItem(hwnd, IDC_LIST);
    const int lw = std::max(100, static_cast<int>(W - 2 * m - GetSystemMetrics(SM_CXVSCROLL) - 4));
    ListView_SetColumnWidth(list, 0, lw * 45 / 100);
    ListView_SetColumnWidth(list, 1, lw * 25 / 100);
    ListView_SetColumnWidth(list, 2, lw * 30 / 100);
}

void showView(bool loggedIn) {
    g.loggedIn = loggedIn;
    const int login[] = {IDC_LBL_SERVER, IDC_SERVER, IDC_LBL_EMAIL, IDC_EMAIL, IDC_LBL_PASSWORD, IDC_PASSWORD,
                         IDC_LOGIN, IDC_REGISTER, IDC_LOGIN_STATUS};
    const int dev[] = {IDC_LIST, IDC_CONNECT, IDC_REFRESH, IDC_RENAME, IDC_REMOVE, IDC_PAIR, IDC_LOGOUT, IDC_DEV_STATUS};
    for (int id : login) ShowWindow(GetDlgItem(g.main, id), loggedIn ? SW_HIDE : SW_SHOW);
    for (int id : dev) ShowWindow(GetDlgItem(g.main, id), loggedIn ? SW_SHOW : SW_HIDE);
    SetWindowTextW(g.main, loggedIn ? toWide("RemoteDesk — " + g.settings.email).c_str() : L"RemoteDesk — Đăng nhập");
}

void setBusy(bool busy) {
    g.busy = busy;
    for (int id : {IDC_LOGIN, IDC_REGISTER, IDC_CONNECT, IDC_REFRESH, IDC_RENAME, IDC_REMOVE, IDC_PAIR, IDC_LOGOUT})
        EnableWindow(GetDlgItem(g.main, id), !busy);
}

template <typename F>
void runAsync(ApiKind kind, F fn) {
    setBusy(true);
    std::thread([kind, fn] {
        auto* r = new ApiResult{kind, fn(), "", ""};
        PostMessageW(g.main, WM_APP_API, static_cast<WPARAM>(kind), reinterpret_cast<LPARAM>(r));
    }).detach();
}

void refreshList() {
    HWND list = GetDlgItem(g.main, IDC_LIST);
    ListView_DeleteAllItems(list);
    int i = 0;
    for (const auto& d : g.devices) {
        LVITEMW it{};
        it.mask = LVIF_TEXT;
        it.iItem = i;
        const std::wstring name = toWide(d.name.empty() ? d.id : d.name);
        it.pszText = const_cast<wchar_t*>(name.c_str());
        ListView_InsertItem(list, &it);
        const std::wstring st = d.online ? L"Trực tuyến" : L"Ngoại tuyến";
        ListView_SetItemText(list, i, 1, const_cast<wchar_t*>(st.c_str()));
        const std::wstring id = toWide(d.id);
        ListView_SetItemText(list, i, 2, const_cast<wchar_t*>(id.c_str()));
        ++i;
    }
    setStatus(IDC_DEV_STATUS, g.devices.empty()
                                  ? L"Chưa có máy nào. Cài RemoteDesk Host trên máy cần điều khiển rồi đăng nhập cùng tài khoản."
                                  : L"Chọn một máy trực tuyến rồi bấm Kết nối (hoặc nhấp đúp).");
}

int selectedIndex() {
    return ListView_GetNextItem(GetDlgItem(g.main, IDC_LIST), -1, LVNI_SELECTED);
}

void loadDevices() {
    const std::string server = g.settings.server, token = g.settings.token;
    runAsync(ApiKind::Devices, [server, token] { return httpRequest(server, "GET", "/api/devices", nullptr, token); });
}

void doLogin(bool registerAccount) {
    const std::string email = toUtf8(getText(GetDlgItem(g.main, IDC_EMAIL)));
    const std::string password = toUtf8(getText(GetDlgItem(g.main, IDC_PASSWORD)));
    std::string server = toUtf8(getText(GetDlgItem(g.main, IDC_SERVER)));
    while (!server.empty() && (server.back() == ' ' || server.back() == '/')) server.pop_back();
    if (email.empty() || password.size() < 12) {
        setStatus(IDC_LOGIN_STATUS, L"Nhập email và mật khẩu tối thiểu 12 ký tự.");
        return;
    }
    g.settings.server = server;
    setStatus(IDC_LOGIN_STATUS, registerAccount ? L"Đang tạo tài khoản…" : L"Đang đăng nhập…");
    const ApiKind kind = registerAccount ? ApiKind::Register : ApiKind::Login;
    setBusy(true);
    std::thread([kind, server, email, password, registerAccount] {
        json body{{"email", email}, {"password", password}};
        auto* r = new ApiResult{kind, httpRequest(server, "POST", registerAccount ? "/api/auth/register" : "/api/auth/login", &body, ""),
                                email, ""};
        PostMessageW(g.main, WM_APP_API, static_cast<WPARAM>(kind), reinterpret_cast<LPARAM>(r));
    }).detach();
}

std::wstring apiError(const HttpResult& h, const std::wstring& fallback) {
    if (h.status == 0) return toWide(h.error.empty() ? "Không kết nối được máy chủ" : h.error);
    const std::string e = h.body.value("error", "");
    if (e == "account-exists") return L"Email này đã có tài khoản. Hãy đăng nhập.";
    if (e == "invalid-credentials") return L"Email hoặc mật khẩu không hợp lệ.";
    if (e == "https-required") return L"Đăng nhập cần kết nối HTTPS/WSS.";
    if (e == "rate-limited") return L"Thử quá nhiều lần; vui lòng đợi rồi thử lại.";
    if (e == "unauthorized") return L"Phiên đăng nhập hết hạn. Đăng nhập lại.";
    return fallback + L" (" + toWide(e.empty() ? std::to_string(h.status) : e) + L")";
}

void onApiResult(ApiKind kind, std::unique_ptr<ApiResult> r) {
    setBusy(false);
    const HttpResult& h = r->http;
    auto toLogin = [&](const std::wstring& msg) {
        g.settings.token.clear();
        saveSettings(g.settings);
        g.devices.clear();
        showView(false);
        setStatus(IDC_LOGIN_STATUS, msg);
    };
    switch (kind) {
        case ApiKind::Login:
        case ApiKind::Register:
            if (h.status == 200 || h.status == 201) {
                g.settings.token = h.body.value("token", "");
                g.settings.email = r->email;
                saveSettings(g.settings);
                SetDlgItemTextW(g.main, IDC_PASSWORD, L"");
                showView(true);
                loadDevices();
            } else {
                setStatus(IDC_LOGIN_STATUS, apiError(h, L"Không thể đăng nhập"));
            }
            break;
        case ApiKind::Devices:
            if (h.status == 401) { toLogin(L"Phiên đăng nhập hết hạn. Đăng nhập lại."); break; }
            if (h.status != 200) { setStatus(IDC_DEV_STATUS, apiError(h, L"Không tải được danh sách máy")); break; }
            g.devices.clear();
            if (h.body.contains("devices") && h.body["devices"].is_array()) {
                for (const auto& d : h.body["devices"]) {
                    Device dev;
                    dev.id = d.value("id", "");
                    dev.name = d.value("name", "");
                    dev.online = d.value("online", false);
                    g.devices.push_back(dev);
                }
            }
            showView(true);
            refreshList();
            break;
        case ApiKind::Rename:
        case ApiKind::Remove:
            if (h.status == 200 || h.status == 204) loadDevices();
            else setStatus(IDC_DEV_STATUS, apiError(h, L"Thao tác thất bại"));
            break;
        case ApiKind::Pair:
            if (h.status == 200 || h.status == 201) {
                const std::string code = h.body.value("code", "");
                const std::string cmd = "remotedesk-host.exe --server \"" + g.settings.server + "\" --pair-code " + code;
                setClipboardText(g.main, cmd);
                MessageBoxW(g.main,
                            toWide("Mã ghép máy (hết hạn sau 10 phút):  " + code +
                                   "\n\nLệnh ghép đã được chép vào clipboard. Dán và chạy trên máy Windows cần điều khiển:\n\n" + cmd)
                                .c_str(),
                            L"Ghép máy mới", MB_ICONINFORMATION);
            } else {
                setStatus(IDC_DEV_STATUS, apiError(h, L"Không tạo được mã ghép"));
            }
            break;
        case ApiKind::Logout:
            toLogin(L"Đã đăng xuất.");
            break;
    }
}

void connectSelected() {
    const int i = selectedIndex();
    if (i < 0 || i >= static_cast<int>(g.devices.size())) {
        setStatus(IDC_DEV_STATUS, L"Hãy chọn một máy trong danh sách.");
        return;
    }
    if (!g.devices[static_cast<size_t>(i)].online) {
        setStatus(IDC_DEV_STATUS, L"Máy này đang ngoại tuyến.");
        return;
    }
    openSession(g.devices[static_cast<size_t>(i)]);
}

LRESULT CALLBACK mainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g.main = hwnd;
            auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
                HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | style, 0, 0, 10, 10, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g.inst, nullptr);
                setFont(c, g.font);
                return c;
            };
            mk(L"STATIC", L"Máy chủ", SS_LEFT, IDC_LBL_SERVER);
            mk(L"EDIT", toWide(g.settings.server).c_str(), WS_TABSTOP | ES_AUTOHSCROLL, IDC_SERVER, WS_EX_CLIENTEDGE);
            mk(L"STATIC", L"Email", SS_LEFT, IDC_LBL_EMAIL);
            mk(L"EDIT", toWide(g.settings.email).c_str(), WS_TABSTOP | ES_AUTOHSCROLL, IDC_EMAIL, WS_EX_CLIENTEDGE);
            mk(L"STATIC", L"Mật khẩu (tối thiểu 12 ký tự)", SS_LEFT, IDC_LBL_PASSWORD);
            mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, IDC_PASSWORD, WS_EX_CLIENTEDGE);
            mk(L"BUTTON", L"Đăng nhập", WS_TABSTOP | BS_DEFPUSHBUTTON, IDC_LOGIN);
            mk(L"BUTTON", L"Tạo tài khoản", WS_TABSTOP | BS_PUSHBUTTON, IDC_REGISTER);
            mk(L"STATIC", L"", SS_LEFT, IDC_LOGIN_STATUS);
            HWND list = mk(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_EDITLABELS,
                           IDC_LIST, WS_EX_CLIENTEDGE);
            ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            const wchar_t* cols[] = {L"Tên máy", L"Trạng thái", L"ID"};
            for (int i = 0; i < 3; ++i) {
                LVCOLUMNW c{};
                c.mask = LVCF_TEXT | LVCF_WIDTH;
                c.pszText = const_cast<wchar_t*>(cols[i]);
                c.cx = 120;
                ListView_InsertColumn(list, i, &c);
            }
            mk(L"BUTTON", L"Kết nối", WS_TABSTOP | BS_DEFPUSHBUTTON, IDC_CONNECT);
            mk(L"BUTTON", L"Làm mới", WS_TABSTOP | BS_PUSHBUTTON, IDC_REFRESH);
            mk(L"BUTTON", L"Đổi tên", WS_TABSTOP | BS_PUSHBUTTON, IDC_RENAME);
            mk(L"BUTTON", L"Gỡ máy", WS_TABSTOP | BS_PUSHBUTTON, IDC_REMOVE);
            mk(L"BUTTON", L"Ghép máy mới", WS_TABSTOP | BS_PUSHBUTTON, IDC_PAIR);
            mk(L"BUTTON", L"Đăng xuất", WS_TABSTOP | BS_PUSHBUTTON, IDC_LOGOUT);
            mk(L"STATIC", L"", SS_LEFT, IDC_DEV_STATUS);
            showView(false);
            layoutMain(hwnd);
            return 0;
        }
        case WM_SIZE:
            layoutMain(hwnd);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = S(hwnd, 560);
            mmi->ptMinTrackSize.y = S(hwnd, 420);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (HIWORD(wp) == BN_CLICKED || id == IDOK) {
                switch (id) {
                    case IDC_LOGIN: case IDOK:
                        if (!g.loggedIn) doLogin(false);
                        else connectSelected();
                        break;
                    case IDC_REGISTER: doLogin(true); break;
                    case IDC_CONNECT: connectSelected(); break;
                    case IDC_REFRESH: loadDevices(); break;
                    case IDC_RENAME: {
                        const int i = selectedIndex();
                        if (i >= 0) {
                            SetFocus(GetDlgItem(hwnd, IDC_LIST));
                            ListView_EditLabel(GetDlgItem(hwnd, IDC_LIST), i);
                        }
                        break;
                    }
                    case IDC_REMOVE: {
                        const int i = selectedIndex();
                        if (i < 0) break;
                        const Device d = g.devices[static_cast<size_t>(i)];
                        if (MessageBoxW(hwnd, toWide("Gỡ máy \"" + (d.name.empty() ? d.id : d.name) + "\" khỏi tài khoản?").c_str(),
                                        L"RemoteDesk", MB_YESNO | MB_ICONQUESTION) != IDYES)
                            break;
                        const std::string server = g.settings.server, token = g.settings.token;
                        runAsync(ApiKind::Remove, [server, token, d] {
                            return httpRequest(server, "DELETE", "/api/devices/" + d.id, nullptr, token);
                        });
                        break;
                    }
                    case IDC_PAIR: {
                        const std::string server = g.settings.server, token = g.settings.token;
                        runAsync(ApiKind::Pair, [server, token] {
                            return httpRequest(server, "POST", "/api/devices/pair-code", nullptr, token);
                        });
                        break;
                    }
                    case IDC_LOGOUT: {
                        const std::string server = g.settings.server, token = g.settings.token;
                        runAsync(ApiKind::Logout, [server, token] {
                            return httpRequest(server, "POST", "/api/auth/logout", nullptr, token);
                        });
                        break;
                    }
                }
            }
            return 0;
        }
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->idFrom == IDC_LIST) {
                if (nm->code == NM_DBLCLK) {
                    connectSelected();
                } else if (nm->code == LVN_ENDLABELEDITW) {
                    auto* di = reinterpret_cast<NMLVDISPINFOW*>(lp);
                    if (di->item.pszText && di->item.iItem >= 0 && di->item.iItem < static_cast<int>(g.devices.size())) {
                        const std::string name = toUtf8(di->item.pszText);
                        if (!name.empty()) {
                            const Device d = g.devices[static_cast<size_t>(di->item.iItem)];
                            const std::string server = g.settings.server, token = g.settings.token;
                            runAsync(ApiKind::Rename, [server, token, d, name] {
                                json body{{"name", name}};
                                return httpRequest(server, "PATCH", "/api/devices/" + d.id, &body, token);
                            });
                            return TRUE;
                        }
                    }
                    return FALSE;
                }
            }
            return 0;
        }
        case WM_APP_API: {
            if (wp == static_cast<WPARAM>(-1)) {  // phiên vừa đóng: làm mới trạng thái máy
                if (g.loggedIn && !g.busy) loadDevices();
                return 0;
            }
            onApiResult(static_cast<ApiKind>(wp), std::unique_ptr<ApiResult>(reinterpret_cast<ApiResult*>(lp)));
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    g.inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    timeBeginPeriod(1);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    g.settings = loadSettings();
    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = mainProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"RemoteDeskMain";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, L"RemoteDeskMain", L"RemoteDesk", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                800, 560, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    const int dpi = dpiOf(hwnd);
    SetWindowPos(hwnd, nullptr, 0, 0, MulDiv(800, dpi, 96), MulDiv(560, dpi, 96), SWP_NOMOVE | SWP_NOZORDER);
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    if (!g.settings.token.empty()) {
        showView(true);
        setStatus(IDC_DEV_STATUS, L"Đang tải danh sách máy…");
        loadDevices();
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (gSession) closeSessionWindow(gSession);
    timeEndPeriod(1);
    MFShutdown();
    CoUninitialize();
    return 0;
}
