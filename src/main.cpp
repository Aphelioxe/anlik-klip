#include "com_ptr.h"
#include "config.h"
#include "recorder_app.h"
#include "tray_ui.h"

#include <mfapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <cstring>
#include <vector>

namespace {

void EnsureDesktopShortcutOnce() {
    wchar_t exePath[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) return;

    HKEY hk = nullptr;
    wchar_t prevExe[MAX_PATH] = {};
    DWORD sz = sizeof(prevExe);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\AnlikKlip", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        if (RegQueryValueExW(hk, L"DesktopShortcutExe", nullptr, nullptr, reinterpret_cast<LPBYTE>(prevExe), &sz) == ERROR_SUCCESS &&
            _wcsicmp(prevExe, exePath) == 0) {
            RegCloseKey(hk);
            return;
        }
        RegCloseKey(hk);
    }

    PWSTR deskDir = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &deskDir)) || !deskDir) return;
    std::wstring lnkPath = std::wstring(deskDir) + L"\\Anlık Klip.lnk";
    CoTaskMemFree(deskDir);

    std::wstring exeDir = exePath;
    size_t sl = exeDir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) exeDir.resize(sl);

    ComPtr<IShellLinkW> psl;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, psl.PutVoid())) && psl) {
        psl->SetPath(exePath);
        psl->SetWorkingDirectory(exeDir.c_str());
        psl->SetIconLocation(exePath, 0);
        psl->SetDescription(L"Anlık Klip - Oyun Klip Kaydedici");

        ComPtr<IPersistFile> ppf;
        if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, ppf.PutVoid())) && ppf) {
            if (SUCCEEDED(ppf->Save(lnkPath.c_str(), TRUE))) {
                HKEY hkW = nullptr;
                if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\AnlikKlip", 0, nullptr, 0, KEY_WRITE, nullptr, &hkW, nullptr) == ERROR_SUCCESS) {
                    RegSetValueExW(hkW, L"DesktopShortcutExe", 0, REG_SZ,
                                   reinterpret_cast<const BYTE*>(exePath),
                                   static_cast<DWORD>((wcslen(exePath) + 1) * sizeof(wchar_t)));
                    RegCloseKey(hkW);
                }
            }
        }
    }
}

int RunSelfUpdateIfRequested(PWSTR cmdLine) {
    if (!cmdLine) return -1;
    const wchar_t* tag = wcsstr(cmdLine, L"--apply-update");
    if (!tag) return -1;
    const wchar_t* p = tag + wcslen(L"--apply-update");
    while (*p == L' ' || *p == L'\t') ++p;
    DWORD waitPid = 0;
    while (*p >= L'0' && *p <= L'9') {
        waitPid = waitPid * 10 + static_cast<DWORD>(*p - L'0');
        ++p;
    }
    while (*p == L' ' || *p == L'\t') ++p;
    std::wstring targetExe;
    if (*p == L'"') {
        ++p;
        while (*p && *p != L'"') targetExe.push_back(*p++);
    } else {
        while (*p && *p != L' ' && *p != L'\t') targetExe.push_back(*p++);
    }
    if (targetExe.empty()) return 1;

    if (waitPid != 0) {
        HANDLE hOld = OpenProcess(SYNCHRONIZE, FALSE, waitPid);
        if (hOld) {
            WaitForSingleObject(hOld, 15000);
            CloseHandle(hOld);
        }
    }

    wchar_t selfPath[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, selfPath, MAX_PATH)) return 1;

    bool copied = false;
    for (int i = 0; i < 40; ++i) {
        if (CopyFileW(selfPath, targetExe.c_str(), FALSE)) {
            copied = true;
            break;
        }
        Sleep(150);
    }
    if (!copied) return 1;

    // Refresh desktop shortcut cleanly via COM (no PowerShell)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    PWSTR deskDir = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &deskDir)) && deskDir) {
        std::wstring lnkPath = std::wstring(deskDir) + L"\\Anlık Klip.lnk";
        CoTaskMemFree(deskDir);
        if (GetFileAttributesW(lnkPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::wstring exeDir = targetExe;
            size_t sl = exeDir.find_last_of(L"\\/");
            if (sl != std::wstring::npos) exeDir.resize(sl);
            ComPtr<IShellLinkW> psl;
            if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, psl.PutVoid())) && psl) {
                psl->SetPath(targetExe.c_str());
                psl->SetWorkingDirectory(exeDir.c_str());
                psl->SetIconLocation(targetExe.c_str(), 0);
                psl->SetDescription(L"Anlık Klip - Oyun Klip Kaydedici");
                ComPtr<IPersistFile> ppf;
                if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, ppf.PutVoid())) && ppf) {
                    ppf->Save(lnkPath.c_str(), TRUE);
                }
            }
        }
    }
    CoUninitialize();

    std::wstring exeDir = targetExe;
    size_t sl = exeDir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) exeDir.resize(sl);
    std::wstring launchCmd = L"\"" + targetExe + L"\" --restarted";
    std::vector<wchar_t> cmdBuf(launchCmd.begin(), launchCmd.end());
    cmdBuf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(targetExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, exeDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    int updRc = RunSelfUpdateIfRequested(cmdLine);
    if (updRc >= 0) return updRc;

    const bool isRestarted = (cmdLine && wcsstr(cmdLine, L"--restarted") != nullptr);
    if (isRestarted) {
        wchar_t selfPath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH)) {
            std::wstring leftover = std::wstring(selfPath) + L".update";
            for (int i = 0; i < 10; ++i) {
                if (GetFileAttributesW(leftover.c_str()) == INVALID_FILE_ATTRIBUTES) break;
                if (DeleteFileW(leftover.c_str())) break;
                Sleep(120);
            }
        }
    }
    HANDLE mutex = nullptr;
    for (int attempt = 0; attempt < (isRestarted ? 25 : 1); ++attempt) {
        mutex = CreateMutexW(nullptr, FALSE, L"Local\\AnlikKlipSingleInstanceMutex");
        if (mutex && GetLastError() != ERROR_ALREADY_EXISTS) break;
        if (isRestarted && attempt < 24) {
            if (mutex) { CloseHandle(mutex); mutex = nullptr; }
            Sleep(100);
            continue;
        }
        HWND existing = FindWindowW(L"AnlikKlipMainWnd", nullptr);
        if (existing) {
            PostMessageW(existing, WM_APP_SHOW_UI, 0, 0);
        }
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    EnsureDesktopShortcutOnce();
    MFStartup(MF_VERSION, MFSTARTUP_FULL);

    const std::wstring exeDir = GetExeDirectory();
    Logger::Init(exeDir + L"\\diag.log");
    Logger::Log("AnlikKlip starting");

    const bool startMinimized = (cmdLine && wcsstr(cmdLine, L"--minimized") != nullptr);

    RecorderApp app(exeDir + L"\\settings.ini");
    TrayUI ui(hInst, app);

    if (!ui.Create(!startMinimized)) {
        Logger::Log("TrayUI::Create failed");
        MFShutdown();
        CoUninitialize();
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    app.StartBuffering();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (ui.HandlePreTranslateMessage(msg)) {
            continue;
        }
        if (ui.MainHwnd() && IsWindowVisible(ui.MainHwnd()) && IsDialogMessageW(ui.MainHwnd(), &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ui.Destroy();
    app.StopBuffering();

    Logger::Log("AnlikKlip exiting cleanly");
    MFShutdown();
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
