#include "link_gui.h"

#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <memory>
#include <thread>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace rd {

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

enum { IDC_TITLE = 301, IDC_SUB, IDC_LBL_EMAIL, IDC_EMAIL, IDC_LBL_PW, IDC_PW, IDC_SHOWPW, IDC_STATUS, IDC_LINK, IDC_CLOSE };
constexpr UINT WM_LINK_DONE = WM_APP + 1;

struct Dialog {
    std::string email, serverLabel;
    std::function<LinkAttemptResult(const std::string&, const std::string&)> attempt;
    HFONT font = nullptr, fontTitle = nullptr;
    HBRUSH bg = nullptr;
    bool working = false;
    bool linked = false;
    std::thread worker;
};

int dpiOf(HWND h) {
    const UINT d = GetDpiForWindow(h);
    return d ? static_cast<int>(d) : 96;
}
int S(HWND h, int v) { return MulDiv(v, dpiOf(h), 96); }

std::wstring getText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(h, s.data(), n + 1);
    s.resize(static_cast<size_t>(n));
    return s;
}

void setWorking(HWND hwnd, Dialog* d, bool working) {
    d->working = working;
    EnableWindow(GetDlgItem(hwnd, IDC_EMAIL), !working);
    EnableWindow(GetDlgItem(hwnd, IDC_PW), !working);
    EnableWindow(GetDlgItem(hwnd, IDC_LINK), !working);
}

COLORREF gStatusColor = RGB(90, 90, 90);

LRESULT CALLBACK dialogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* d = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            d = static_cast<Dialog*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(d));
            const int dpi = dpiOf(hwnd);
            NONCLIENTMETRICSW ncm{sizeof(ncm)};
            SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, static_cast<UINT>(dpi));
            d->font = CreateFontIndirectW(&ncm.lfMessageFont);
            LOGFONTW big = ncm.lfMessageFont;
            big.lfHeight = MulDiv(big.lfHeight, 14, 9);
            big.lfWeight = FW_SEMIBOLD;
            d->fontTitle = CreateFontIndirectW(&big);
            d->bg = CreateSolidBrush(RGB(255, 255, 255));

            auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex, HFONT f) {
                HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
                return c;
            };
            mk(L"STATIC", L"Liên kết máy này với tài khoản", SS_LEFT, IDC_TITLE, 0, d->fontTitle);
            mk(L"STATIC", widen("Máy chủ: " + d->serverLabel + "\nĐăng nhập bằng tài khoản RemoteDesk để điều khiển máy này từ xa.").c_str(),
               SS_LEFT, IDC_SUB, 0, d->font);
            mk(L"STATIC", L"Email", SS_LEFT, IDC_LBL_EMAIL, 0, d->font);
            mk(L"EDIT", widen(d->email).c_str(), WS_TABSTOP | ES_AUTOHSCROLL, IDC_EMAIL, WS_EX_CLIENTEDGE, d->font);
            mk(L"STATIC", L"Mật khẩu", SS_LEFT, IDC_LBL_PW, 0, d->font);
            mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, IDC_PW, WS_EX_CLIENTEDGE, d->font);
            mk(L"BUTTON", L"Hiện mật khẩu", WS_TABSTOP | BS_AUTOCHECKBOX, IDC_SHOWPW, 0, d->font);
            mk(L"STATIC", L"", SS_LEFT, IDC_STATUS, 0, d->font);
            mk(L"BUTTON", L"Liên kết", WS_TABSTOP | BS_DEFPUSHBUTTON, IDC_LINK, 0, d->font);
            mk(L"BUTTON", L"Đóng", WS_TABSTOP | BS_PUSHBUTTON, IDC_CLOSE, 0, d->font);

            SetFocus(GetDlgItem(hwnd, d->email.empty() ? IDC_EMAIL : IDC_PW));
            return 0;
        }
        case WM_SIZE: {
            RECT rc;
            GetClientRect(hwnd, &rc);
            const int W = rc.right, m = S(hwnd, 24), fw = W - 2 * m;
            int y = S(hwnd, 22);
            auto place = [&](int id, int h) {
                SetWindowPos(GetDlgItem(hwnd, id), nullptr, m, y, fw, h, SWP_NOZORDER);
                y += h;
            };
            place(IDC_TITLE, S(hwnd, 30));
            y += S(hwnd, 4);
            place(IDC_SUB, S(hwnd, 44));
            y += S(hwnd, 10);
            place(IDC_LBL_EMAIL, S(hwnd, 20));
            place(IDC_EMAIL, S(hwnd, 28));
            y += S(hwnd, 10);
            place(IDC_LBL_PW, S(hwnd, 20));
            place(IDC_PW, S(hwnd, 28));
            y += S(hwnd, 6);
            place(IDC_SHOWPW, S(hwnd, 22));
            y += S(hwnd, 8);
            place(IDC_STATUS, S(hwnd, 40));
            y += S(hwnd, 6);
            const int bw = S(hwnd, 110), bh = S(hwnd, 34);
            SetWindowPos(GetDlgItem(hwnd, IDC_LINK), nullptr, W - m - 2 * bw - S(hwnd, 10), y, bw, bh, SWP_NOZORDER);
            SetWindowPos(GetDlgItem(hwnd, IDC_CLOSE), nullptr, W - m - bw, y, bw, bh, SWP_NOZORDER);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetBkColor(dc, RGB(255, 255, 255));
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
            SetTextColor(dc, id == IDC_STATUS ? gStatusColor : (id == IDC_SUB ? RGB(90, 90, 90) : RGB(20, 20, 20)));
            return reinterpret_cast<LRESULT>(d->bg);
        }
        case WM_CTLCOLORBTN:
            return reinterpret_cast<LRESULT>(d->bg);
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDC_SHOWPW: {
                    const bool show = SendMessageW(GetDlgItem(hwnd, IDC_SHOWPW), BM_GETCHECK, 0, 0) == BST_CHECKED;
                    SendMessageW(GetDlgItem(hwnd, IDC_PW), EM_SETPASSWORDCHAR, show ? 0 : L'●', 0);
                    InvalidateRect(GetDlgItem(hwnd, IDC_PW), nullptr, TRUE);
                    return 0;
                }
                case IDC_LINK:
                case IDOK: {
                    if (d->working) return 0;
                    const std::string email = narrow(getText(GetDlgItem(hwnd, IDC_EMAIL)));
                    const std::string pw = narrow(getText(GetDlgItem(hwnd, IDC_PW)));
                    if (email.empty() || pw.empty()) {
                        gStatusColor = RGB(200, 40, 40);
                        SetDlgItemTextW(hwnd, IDC_STATUS, L"Nhập đầy đủ email và mật khẩu.");
                        return 0;
                    }
                    gStatusColor = RGB(90, 90, 90);
                    SetDlgItemTextW(hwnd, IDC_STATUS, L"Đang kết nối máy chủ và liên kết…");
                    setWorking(hwnd, d, true);
                    if (d->worker.joinable()) d->worker.join();
                    d->worker = std::thread([hwnd, d, email, pw] {
                        auto* r = new LinkAttemptResult(d->attempt(email, pw));
                        PostMessageW(hwnd, WM_LINK_DONE, 0, reinterpret_cast<LPARAM>(r));
                    });
                    return 0;
                }
                case IDC_CLOSE:
                case IDCANCEL:
                    if (!d->working) DestroyWindow(hwnd);
                    return 0;
            }
            return 0;
        case WM_LINK_DONE: {
            std::unique_ptr<LinkAttemptResult> r(reinterpret_cast<LinkAttemptResult*>(lp));
            setWorking(hwnd, d, false);
            if (r->ok) {
                d->linked = true;
                gStatusColor = RGB(20, 130, 60);
                EnableWindow(GetDlgItem(hwnd, IDC_LINK), FALSE);
                SetDlgItemTextW(hwnd, IDC_STATUS, widen(r->message).c_str());
                SetDlgItemTextW(hwnd, IDC_CLOSE, L"Xong");
                SetFocus(GetDlgItem(hwnd, IDC_CLOSE));
            } else {
                gStatusColor = RGB(200, 40, 40);
                SetDlgItemTextW(hwnd, IDC_STATUS, widen(r->message).c_str());
                SetFocus(GetDlgItem(hwnd, IDC_PW));
            }
            InvalidateRect(GetDlgItem(hwnd, IDC_STATUS), nullptr, TRUE);
            return 0;
        }
        case WM_CLOSE:
            if (!d->working) DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

bool runLinkWindow(const std::string& defaultEmail, const std::string& serverLabel,
                   const std::function<LinkAttemptResult(const std::string&, const std::string&)>& attempt) {
    Dialog dlg;
    dlg.email = defaultEmail;
    dlg.serverLabel = serverLabel;
    dlg.attempt = attempt;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = dialogProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RemoteDeskLinkDialog";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(255, 255, 255));
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"RemoteDesk Host — Liên kết tài khoản",
                                WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100,
                                nullptr, nullptr, wc.hInstance, &dlg);
    if (!hwnd) return false;
    // Kích thước client 460x360 (theo DPI), căn giữa màn hình.
    RECT r{0, 0, S(hwnd, 460), S(hwnd, 372)};
    AdjustWindowRectExForDpi(&r, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, WS_EX_APPWINDOW,
                             static_cast<UINT>(dpiOf(hwnd)));
    const int w = r.right - r.left, h = r.bottom - r.top;
    const int sx = GetSystemMetrics(SM_CXSCREEN), sy = GetSystemMetrics(SM_CYSCREEN);
    SetWindowPos(hwnd, HWND_TOP, (sx - w) / 2, (sy - h) / 2, w, h, SWP_SHOWWINDOW);
    // Tạo lại bố cục theo kích thước thật.
    SendMessageW(hwnd, WM_SIZE, 0, 0);
    SetForegroundWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (dlg.worker.joinable()) dlg.worker.join();
    if (dlg.font) DeleteObject(dlg.font);
    if (dlg.fontTitle) DeleteObject(dlg.fontTitle);
    if (dlg.bg) DeleteObject(dlg.bg);
    return dlg.linked;
}

bool isElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD sz = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &sz) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

bool relaunchElevated(int argc, wchar_t** argv) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring params;
    for (int i = 1; i < argc; ++i) {
        if (!params.empty()) params += L' ';
        params += L'"' + std::wstring(argv[i]) + L'"';
    }
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

bool setHostServiceRunning(bool run) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return true;
    SC_HANDLE svc = OpenServiceW(scm, L"RemoteDeskHost", SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return true;  // chưa cài service
    }
    bool ok = true;
    SERVICE_STATUS st{};
    if (run) {
        if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) ok = false;
    } else {
        QueryServiceStatus(svc, &st);
        if (st.dwCurrentState != SERVICE_STOPPED) {
            ControlService(svc, SERVICE_CONTROL_STOP, &st);
            for (int i = 0; i < 100 && st.dwCurrentState != SERVICE_STOPPED; ++i) {
                Sleep(150);
                if (!QueryServiceStatus(svc, &st)) break;
            }
            ok = st.dwCurrentState == SERVICE_STOPPED;
        }
        Sleep(800);  // để server kịp ghi nhận Host cũ đã ngắt
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

}  // namespace rd
