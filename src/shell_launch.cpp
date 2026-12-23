#include "shell_launch.h"
#include "com_ptr.h"
#include "config.h"
#include "hotkey_engine.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shlguid.h>
#include <shldisp.h>
#include <exdisp.h>

namespace {

// Asks the running (unelevated) Explorer desktop to perform the launch.
bool ShellExecuteFromDesktop(const std::wstring& file, const std::wstring& params) {
    ComScope com(COINIT_APARTMENTTHREADED);

    ComPtr<IShellWindows> windows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(windows.Put())))) return false;

    VARIANT empty{};
    long hwnd = 0;
    ComPtr<IDispatch> desktop;
    if (windows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, desktop.Put()) != S_OK || !desktop) return false;

    ComPtr<IServiceProvider> provider;
    if (FAILED(desktop->QueryInterface(IID_PPV_ARGS(provider.Put())))) return false;
    ComPtr<IShellBrowser> browser;
    if (FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.Put())))) return false;
    ComPtr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(view.Put())) || !view) return false;
    ComPtr<IDispatch> background;
    if (FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(background.Put())))) return false;
    ComPtr<IShellFolderViewDual> folderView;
    if (FAILED(background->QueryInterface(IID_PPV_ARGS(folderView.Put())))) return false;
    ComPtr<IDispatch> app;
    if (FAILED(folderView->get_Application(app.Put())) || !app) return false;
    ComPtr<IShellDispatch2> shell;
    if (FAILED(app->QueryInterface(IID_PPV_ARGS(shell.Put())))) return false;

    BSTR bFile = SysAllocString(file.c_str());
    VARIANT args{}, dir{}, verb{}, show{};
    if (!params.empty()) {
        args.vt = VT_BSTR;
        args.bstrVal = SysAllocString(params.c_str());
    }
    show.vt = VT_I4;
    show.lVal = SW_SHOWNORMAL;
    const HRESULT hr = shell->ShellExecute(bFile, args, dir, verb, show);
    VariantClear(&args);
    SysFreeString(bFile);
    return SUCCEEDED(hr);
}

} // namespace

bool LaunchForUser(const std::wstring& file, const std::wstring& params) {
    if (file.empty()) return false;
    if (!HotkeyEngine::IsProcessElevated()) {
        const HINSTANCE r = ShellExecuteW(nullptr, L"open", file.c_str(),
            params.empty() ? nullptr : params.c_str(), nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(r) > 32;
    }
    // Elevated: fail closed rather than launch with the administrator token.
    const bool ok = ShellExecuteFromDesktop(file, params);
    if (!ok) Logger::Log("LaunchForUser: desktop shell launch failed for %ls", file.c_str());
    return ok;
}

std::wstring ExplorerExePath() {
    wchar_t dir[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"C:\\Windows\\explorer.exe";
    return std::wstring(dir) + L"\\explorer.exe";
}
