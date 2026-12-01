#include "service.h"

#include <windows.h>
#include <sddl.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace rd {
namespace {

constexpr wchar_t kServiceName[] = L"RemoteDeskHost";
constexpr wchar_t kRegisteredEventName[] = L"Global\\RemoteDeskHostRegistrationComplete";
constexpr DWORD kNoSession = 0xFFFFFFFF;

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;

std::filesystem::path programDataDir() {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &path)) || !path) {
        return {};
    }
    const std::filesystem::path directory = std::filesystem::path(path) / L"RemoteDesk";
    CoTaskMemFree(path);
    return directory;
}

void logService(const std::wstring& message) {
    OutputDebugStringW((L"RemoteDesk Service: " + message + L"\n").c_str());
    const auto directory = programDataDir();
    if (directory.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) return;

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, message.data(), static_cast<int>(message.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return;
    std::string utf8(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, message.data(), static_cast<int>(message.size()),
                            utf8.data(), bytes, nullptr, nullptr) != bytes) {
        return;
    }
    std::ofstream out(directory / L"service.log", std::ios::binary | std::ios::app);
    if (out) out << utf8 << "\r\n";
}

std::wstring readConfigValue(const std::filesystem::path& configPath, const wchar_t* key) {
    std::array<wchar_t, 2048> value{};
    const DWORD length = GetPrivateProfileStringW(L"Host", key, L"", value.data(),
                                                   static_cast<DWORD>(value.size()), configPath.c_str());
    return std::wstring(value.data(), length);
}

bool enablePrivilege(HANDLE token, const wchar_t* name) {
    TOKEN_PRIVILEGES privileges{};
    privileges.PrivilegeCount = 1;
    if (!LookupPrivilegeValueW(nullptr, name, &privileges.Privileges[0].Luid)) return false;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    if (!AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), nullptr, nullptr)) return false;
    return GetLastError() != ERROR_NOT_ALL_ASSIGNED;
}

std::wstring quoteArgument(const std::wstring& argument) {
    std::wstring result = L"\"";
    size_t backslashes = 0;
    for (wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
        } else if (character == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(character);
            backslashes = 0;
        } else {
            result.append(backslashes, L'\\');
            result.push_back(character);
            backslashes = 0;
        }
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

bool launchAgent(DWORD sessionId, const std::wstring& server, const std::wstring& pairCode,
                 PROCESS_INFORMATION& processInfo, DWORD& failureCode) {
    HANDLE serviceToken = nullptr;
    HANDLE sessionToken = nullptr;
    HANDLE primaryToken = nullptr;
    LPVOID environment = nullptr;

    failureCode = ERROR_SUCCESS;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &serviceToken)) {
        failureCode = GetLastError();
        return false;
    }

    const bool privilegesEnabled =
        enablePrivilege(serviceToken, SE_TCB_NAME) &&
        enablePrivilege(serviceToken, SE_ASSIGNPRIMARYTOKEN_NAME) &&
        enablePrivilege(serviceToken, SE_INCREASE_QUOTA_NAME);
    if (!privilegesEnabled) failureCode = GetLastError();
    CloseHandle(serviceToken);
    if (!privilegesEnabled) return false;
    if (!WTSQueryUserToken(sessionId, &sessionToken)) {
        failureCode = GetLastError();
        return false;
    }
    if (!DuplicateTokenEx(sessionToken, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                          TokenPrimary, &primaryToken)) {
        failureCode = GetLastError();
        if (sessionToken) CloseHandle(sessionToken);
        if (primaryToken) CloseHandle(primaryToken);
        return false;
    }
    CloseHandle(sessionToken);

    DWORD uiAccess = 1;
    if (!SetTokenInformation(primaryToken, TokenUIAccess, &uiAccess, sizeof(uiAccess))) {
        logService(L"Warning: could not set TokenUIAccess for Host agent (error " +
                   std::to_wstring(GetLastError()) + L").");
    }

    if (!CreateEnvironmentBlock(&environment, primaryToken, FALSE)) {
        failureCode = GetLastError();
        CloseHandle(primaryToken);
        return false;
    }

    std::array<wchar_t, 32768> modulePath{};
    const DWORD moduleLength = GetModuleFileNameW(nullptr, modulePath.data(),
                                                   static_cast<DWORD>(modulePath.size()));
    if (moduleLength == 0 || moduleLength >= modulePath.size()) {
        failureCode = moduleLength == 0 ? GetLastError() : ERROR_INSUFFICIENT_BUFFER;
        DestroyEnvironmentBlock(environment);
        CloseHandle(primaryToken);
        return false;
    }
    std::filesystem::path agentPath = std::filesystem::path(modulePath.data()).parent_path() /
                                     L"remotedesk-host.exe";
    if (!std::filesystem::exists(agentPath)) {
        failureCode = ERROR_FILE_NOT_FOUND;
        DestroyEnvironmentBlock(environment);
        CloseHandle(primaryToken);
        return false;
    }

    std::wstring commandLine = quoteArgument(agentPath.wstring()) +
                               L" --server " + quoteArgument(server);
    if (!pairCode.empty()) commandLine += L" --pair-code " + quoteArgument(pairCode);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    const auto workingDirectory = agentPath.parent_path().wstring();
    const BOOL created = CreateProcessAsUserW(
        primaryToken, agentPath.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, environment,
        workingDirectory.c_str(), &startup, &processInfo);
    if (!created) failureCode = GetLastError();
    DestroyEnvironmentBlock(environment);
    CloseHandle(primaryToken);
    return created != FALSE;
}

void stopExistingHostAgents(DWORD sessionId) {
    std::array<wchar_t, 32768> servicePath{};
    const DWORD servicePathLength = GetModuleFileNameW(nullptr, servicePath.data(),
                                                        static_cast<DWORD>(servicePath.size()));
    const std::wstring serviceDirectory =
        servicePathLength > 0 && servicePathLength < servicePath.size()
            ? std::filesystem::path(servicePath.data()).parent_path().wstring()
            : L"";
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == GetCurrentProcessId() ||
                _wcsicmp(entry.szExeFile, L"remotedesk-host.exe") != 0) {
                continue;
            }
            DWORD processSession = kNoSession;
            if (!ProcessIdToSessionId(entry.th32ProcessID, &processSession) ||
                processSession != sessionId) {
                continue;
            }
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE |
                                             SYNCHRONIZE,
                                         FALSE, entry.th32ProcessID);
            if (!process) continue;

            std::array<wchar_t, 32768> imagePath{};
            DWORD imagePathLength = static_cast<DWORD>(imagePath.size());
            bool isHost = false;
            if (QueryFullProcessImageNameW(process, 0, imagePath.data(), &imagePathLength)) {
                const std::filesystem::path executable(imagePath.data());
                const std::wstring directory = executable.parent_path().wstring();
                const std::wstring directoryName = executable.parent_path().filename().wstring();
                isHost = _wcsicmp(executable.filename().c_str(), L"remotedesk-host.exe") == 0 &&
                         (_wcsicmp(directory.c_str(), serviceDirectory.c_str()) == 0 ||
                          _wcsicmp(directoryName.c_str(), L"RemoteDesk") == 0);
            }
            if (isHost && TerminateProcess(process, ERROR_PROCESS_ABORTED)) {
                logService(L"Stopped a previous Host process before starting the service-managed Host.");
                WaitForSingleObject(process, 5000);
            }
            CloseHandle(process);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}

void clearPairCode(const std::filesystem::path& configPath) {
    WritePrivateProfileStringW(L"Host", L"PairCode", nullptr, configPath.c_str());
}

void terminateAgent(HANDLE process) {
    if (!process) return;
    if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT) {
        TerminateProcess(process, ERROR_PROCESS_ABORTED);
        WaitForSingleObject(process, 3000);
    }
}

void setServiceStatus(DWORD state, DWORD win32ExitCode, DWORD waitHint) {
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = win32ExitCode;
    g_status.dwWaitHint = waitHint;
    g_status.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    if (g_statusHandle) SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI serviceControlHandler(DWORD control, DWORD, LPVOID, LPVOID) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        setServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 10000);
        if (g_stopEvent) SetEvent(g_stopEvent);
    } else if (control == SERVICE_CONTROL_INTERROGATE) {
        if (g_statusHandle) SetServiceStatus(g_statusHandle, &g_status);
    }
    return NO_ERROR;
}

void WINAPI serviceMain(DWORD, LPWSTR*) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, serviceControlHandler, nullptr);
    if (!g_statusHandle) return;

    setServiceStatus(SERVICE_START_PENDING, NO_ERROR, 10000);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_ATTRIBUTES eventSecurity{};
    eventSecurity.nLength = sizeof(eventSecurity);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)", SDDL_REVISION_1,
            &descriptor, nullptr)) {
        setServiceStatus(SERVICE_STOPPED, GetLastError(), 0);
        if (g_stopEvent) CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        return;
    }
    eventSecurity.lpSecurityDescriptor = descriptor;
    HANDLE registeredEvent = CreateEventW(&eventSecurity, TRUE, FALSE, kRegisteredEventName);
    LocalFree(descriptor);
    if (!g_stopEvent || !registeredEvent) {
        setServiceStatus(SERVICE_STOPPED, GetLastError(), 0);
        if (g_stopEvent) CloseHandle(g_stopEvent);
        if (registeredEvent) CloseHandle(registeredEvent);
        return;
    }

    const auto dataDir = programDataDir();
    if (dataDir.empty()) {
        logService(L"Cannot resolve the Windows ProgramData folder.");
        setServiceStatus(SERVICE_STOPPED, ERROR_PATH_NOT_FOUND, 0);
        CloseHandle(registeredEvent);
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        return;
    }
    const auto configPath = dataDir / L"service.ini";
    std::error_code configError;
    if (!std::filesystem::exists(configPath, configError) || configError) {
        logService(L"Cannot find service.ini in the RemoteDesk ProgramData folder.");
        setServiceStatus(SERVICE_STOPPED, ERROR_FILE_NOT_FOUND, 0);
        CloseHandle(registeredEvent);
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        return;
    }
    const std::wstring server = readConfigValue(configPath, L"Server");
    std::wstring pairCode = readConfigValue(configPath, L"PairCode");
    if (server.size() < 6 || _wcsnicmp(server.c_str(), L"wss://", 6) != 0) {
        logService(L"service.ini is missing a valid WSS URL in [Host] Server.");
        setServiceStatus(SERVICE_STOPPED, ERROR_INVALID_DATA, 0);
        CloseHandle(registeredEvent);
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        return;
    }

    setServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);
    logService(L"Service started.");
    DWORD lastLaunchError = MAXDWORD;
    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        const DWORD sessionId = WTSGetActiveConsoleSessionId();
        if (sessionId == kNoSession) {
            WaitForSingleObject(g_stopEvent, 1500);
            continue;
        }

        stopExistingHostAgents(sessionId);
        PROCESS_INFORMATION processInfo{};
        DWORD launchError = ERROR_SUCCESS;
        if (!launchAgent(sessionId, server, pairCode, processInfo, launchError)) {
            if (launchError != lastLaunchError) {
                logService(L"Could not start Host Agent; Windows error " +
                           std::to_wstring(launchError) + L".");
                lastLaunchError = launchError;
            }
            WaitForSingleObject(g_stopEvent, 3000);
            continue;
        }
        lastLaunchError = MAXDWORD;
        logService(L"Host Agent started in the active console session.");
        HANDLE handles[] = {g_stopEvent, registeredEvent, processInfo.hProcess};
        bool restartAgent = false;
        while (!restartAgent) {
            const DWORD waitResult = WaitForMultipleObjects(3, handles, FALSE, 1000);
            if (waitResult == WAIT_OBJECT_0) {
                terminateAgent(processInfo.hProcess);
                break;
            }
            if (waitResult == WAIT_OBJECT_0 + 1) {
                if (!pairCode.empty()) {
                    pairCode.clear();
                    clearPairCode(configPath);
                    logService(L"Host account pairing completed; one-time code cleared.");
                }
                ResetEvent(registeredEvent);
            } else if (waitResult == WAIT_OBJECT_0 + 2) {
                logService(L"Host Agent exited; restarting it.");
                restartAgent = true;
            } else if (waitResult == WAIT_TIMEOUT &&
                       WTSGetActiveConsoleSessionId() != sessionId) {
                logService(L"Active console session changed; restarting Host Agent.");
                terminateAgent(processInfo.hProcess);
                restartAgent = true;
            } else if (waitResult == WAIT_FAILED) {
                logService(L"WaitForMultipleObjects failed; restarting Host Agent.");
                terminateAgent(processInfo.hProcess);
                restartAgent = true;
            }
        }
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        if (WaitForSingleObject(g_stopEvent, 2000) == WAIT_OBJECT_0) break;
    }

    logService(L"Service stopped.");
    setServiceStatus(SERVICE_STOPPED, NO_ERROR, 0);
    CloseHandle(registeredEvent);
    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
}

}  // namespace

int runWindowsService() {
    SERVICE_TABLE_ENTRYW services[] = {
        {const_cast<LPWSTR>(kServiceName), serviceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(services)) {
        return static_cast<int>(GetLastError());
    }
    return 0;
}

void signalServiceRegistrationComplete() {
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, kRegisteredEventName);
    if (!event) return;
    SetEvent(event);
    CloseHandle(event);
}

}  // namespace rd
