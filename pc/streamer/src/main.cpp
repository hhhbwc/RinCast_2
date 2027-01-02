// RinCast Streamer entry point: single-instance Win32 shell with a tray icon
// and a WebView2-hosted UI (pc/streamer/ui).
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl.h>

#include <atomic>
#include <exception>
#include <memory>
#include <string>
#include <thread>

#include "WebView2.h"
#include "app.h"
#include "audio/audio.h"
#include "https_url.h"
#include "input/input_injector.h"
#include "rc/platform.h"
#include "resource.h"
#include "service_protocol.h"
#include "settings.h"
#include "util.h"

#pragma comment(lib, "dwmapi.lib")

using namespace rcs;
using Microsoft::WRL::Callback;

namespace {

constexpr UINT WM_APP_UI = WM_APP + 1;
constexpr UINT WM_APP_TRAY = WM_APP + 2;
constexpr UINT WM_APP_SHOW = WM_APP + 3;
constexpr UINT kTrayId = 1;
constexpr UINT kCmdOpen = 100, kCmdDisconnect = 101, kCmdQuit = 102, kCmdServiceStop = 103;
const wchar_t* kWindowClass = L"RinCastStreamerWindow";

std::atomic<HWND> g_hwnd{nullptr};
HINSTANCE g_instance = nullptr;
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
bool g_quitting = false;
bool g_userQuit = false;
bool g_trayHintShown = false;
UINT g_taskbarCreated = 0;

void ApplyWindowStyle(HWND hwnd) {
    // Aero Paper light chrome: disable dark mode and blend the native title bar with the rail.
    // Attributes 33-36 are Windows 11 (build 22000+); older Windows builds safely ignore them.
    BOOL dark = FALSE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    COLORREF caption = RGB(0xEB, 0xF1, 0xF8);  // #EBF1F8 (--rail-bg)
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &caption, sizeof(caption));
    COLORREF text = RGB(0x13, 0x20, 0x30);  // #132030 (--text)
    DwmSetWindowAttribute(hwnd, 36 /*DWMWA_TEXT_COLOR*/, &text, sizeof(text));
    COLORREF border = RGB(0xDC, 0xE5, 0xF0);  // #DCE5F0 (--line)
    DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));
    int corner = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
}

// The native folder dialog, opened at `start` when that folder exists. "" = cancelled.
std::string PickFolderDialog(HWND owner, const std::string& start) {
    std::string picked;
    IFileDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return picked;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const std::filesystem::path begin = Widen(start);
    if (!start.empty() && std::filesystem::exists(begin)) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(begin.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
            dialog->SetFolder(item);
            item->Release();
        }
    }
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                picked = Narrow(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    return picked;
}

void AddTrayIcon(HWND hwnd) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_APP));
    wcscpy_s(nid.szTip, L"RinCast Streamer");
    Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

// Shell strings follow the Windows UI language (en / zh-CN / zh-TW / ja); the WebUI
// keeps its own per-user language. Shells localize to the machine, like installers.
namespace {
enum class ShellLang { En, ZhCn, ZhTw, Ja };
ShellLang ShellUiLang() {
    const LANGID lang = GetUserDefaultUILanguage();
    const auto primary = PRIMARYLANGID(lang);
    const auto sub = SUBLANGID(lang);
    if (primary == LANG_CHINESE)
        return (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
                sub == 0x05 /* SUBLANG_CHINESE_MACAO, missing in older SDKs */)
                   ? ShellLang::ZhTw
                   : ShellLang::ZhCn;
    if (primary == LANG_JAPANESE) return ShellLang::Ja;
    return ShellLang::En;
}
struct ShellText {
    const wchar_t* open;
    const wchar_t* disconnect;
    const wchar_t* quit;
    const wchar_t* balloonTitle;
    const wchar_t* balloonBody;
    const wchar_t* webview2Body;
    const wchar_t* netFail;
};
ShellText ShellStrings() {
    switch (ShellUiLang()) {
        case ShellLang::ZhCn:
            return {L"打开 RinCast", L"断开头显连接", L"退出",
                    L"RinCast 仍在运行", L"头显可随时连接；从托盘图标退出。",
                    L"RinCast 需要 Microsoft Edge WebView2 运行时。\n请从 https://go.microsoft.com/fwlink/p/?LinkId=2124703 安装。",
                    L"RinCast 无法启动网络服务。是否有另一个实例正在运行？"};
        case ShellLang::ZhTw:
            return {L"開啟 RinCast", L"中斷頭顯連線", L"結束",
                    L"RinCast 仍在執行", L"頭顯可隨時連線；從系統匣圖示結束。",
                    L"RinCast 需要 Microsoft Edge WebView2 執行階段。\n請從 https://go.microsoft.com/fwlink/p/?LinkId=2124703 安裝。",
                    L"RinCast 無法啟動網路服務。是否有另一個執行個體正在執行？"};
        case ShellLang::Ja:
            return {L"RinCast を開く", L"ヘッドセットを切断", L"終了",
                    L"RinCast は実行中です", L"ヘッドセットはいつでも接続できます。終了はタスクトレイのアイコンから。",
                    L"RinCast には Microsoft Edge WebView2 Runtime が必要です。\nhttps://go.microsoft.com/fwlink/p/?LinkId=2124703 からインストールしてください。",
                    L"RinCast はネットワーク サービスを開始できませんでした。別のコピーが実行されていませんか？"};
        default:
            return {L"Open RinCast", L"Disconnect headset", L"Quit",
                    L"RinCast is still running", L"Your headset can connect at any time. Quit from the tray icon.",
                    L"RinCast needs the Microsoft Edge WebView2 Runtime.\n"
                    L"Install it from https://go.microsoft.com/fwlink/p/?LinkId=2124703",
                    L"RinCast Streamer could not start its network service. Is another copy running?"};
    }
}
}  // namespace

void TrayBalloon(const wchar_t* title, const wchar_t* text) {
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    nid.hBalloonIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_APP));
    wcscpy_s(nid.szInfoTitle, title);
    wcscpy_s(nid.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void ShowMainWindow() {
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;
    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd);
    if (g_controller) g_controller->put_IsVisible(TRUE);
}

void ResizeWebView() {
    if (!g_controller) return;
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    g_controller->put_Bounds(rc);
}

void InitWebView(HWND hwnd) {
    const auto userData = DataDir() / L"WebView2";
    CreateCoreWebView2EnvironmentWithOptions(
        nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
                if (g_quitting || !IsWindow(hwnd)) return S_OK;
                if (FAILED(hr) || !env) {
                    MessageBoxW(hwnd, ShellStrings().webview2Body, L"RinCast Streamer", MB_ICONERROR);
                    return S_OK;
                }
                env->CreateCoreWebView2Controller(
                    hwnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                              [hwnd](HRESULT hr, ICoreWebView2Controller* controller) -> HRESULT {
                                  if (FAILED(hr) || !controller) return S_OK;
                                  if (g_quitting || !IsWindow(hwnd)) {
                                      controller->Close();
                                      return S_OK;
                                  }
                                  g_controller = controller;
                                  if (FAILED(g_controller->get_CoreWebView2(&g_webview)) || !g_webview) {
                                      g_controller->Close();
                                      g_controller.Reset();
                                      return S_OK;
                                  }

                                  ComPtr<ICoreWebView2Controller2> c2;
                                  if (SUCCEEDED(g_controller.As(&c2))) {
                                      // Match Aero Paper canvas (#F2F6FA) before first paint (A, R, G, B).
                                      c2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 0xF2, 0xF6, 0xFA});
                                  }
                                  ComPtr<ICoreWebView2Settings> settings;
                                  if (SUCCEEDED(g_webview->get_Settings(&settings)) && settings) {
                                      settings->put_AreDevToolsEnabled(
#ifdef NDEBUG
                                          FALSE
#else
                                          TRUE
#endif
                                      );
                                      settings->put_AreDefaultContextMenusEnabled(FALSE);
                                      settings->put_IsStatusBarEnabled(FALSE);
                                      settings->put_IsZoomControlEnabled(FALSE);
                                      ComPtr<ICoreWebView2Settings3> s3;
                                      if (SUCCEEDED(settings.As(&s3))) s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                                  }

                                  ComPtr<ICoreWebView2_3> wv3;
                                  if (SUCCEEDED(g_webview.As(&wv3))) {
                                      std::filesystem::path ui = ExeDir() / L"ui";
                                      std::error_code ec;
                                      if (!std::filesystem::exists(ui / L"index.html", ec))
                                          ui = ExeDir() / L".." / L".." / L"ui";  // dev tree
                                      wv3->SetVirtualHostNameToFolderMapping(
                                          L"app.rincast", ui.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
                                  }
                                  g_webview->add_WebMessageReceived(
                                      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                          [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                              LPWSTR source = nullptr;
                                              const bool trusted =
                                                  SUCCEEDED(args->get_Source(&source)) && source &&
                                                  RcIsInternalAppUrl(source);
                                              if (source) CoTaskMemFree(source);
                                              if (!trusted) return S_OK;
                                              LPWSTR message = nullptr;
                                              if (SUCCEEDED(args->TryGetWebMessageAsString(&message)) && message) {
                                                  App::Get().HandleUiMessage(Narrow(message));
                                                  CoTaskMemFree(message);
                                              }
                                              return S_OK;
                                          })
                                          .Get(),
                                      nullptr);
                                  // Only allow internal app.rincast navigations (top-level and iframes).
                                  g_webview->add_NavigationStarting(
                                      Callback<ICoreWebView2NavigationStartingEventHandler>(
                                          [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                              LPWSTR uri = nullptr;
                                              args->get_Uri(&uri);
                                              const bool allowed = uri && RcIsInternalAppUrl(uri);
                                              if (uri) CoTaskMemFree(uri);
                                              if (!allowed) args->put_Cancel(TRUE);
                                              return S_OK;
                                          })
                                          .Get(),
                                      nullptr);
                                  g_webview->add_FrameNavigationStarting(
                                      Callback<ICoreWebView2NavigationStartingEventHandler>(
                                          [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                              LPWSTR uri = nullptr;
                                              args->get_Uri(&uri);
                                              const bool allowed = uri && RcIsInternalAppUrl(uri);
                                              if (uri) CoTaskMemFree(uri);
                                              if (!allowed) args->put_Cancel(TRUE);
                                              return S_OK;
                                          })
                                          .Get(),
                                      nullptr);
                                  // Keep navigation inside the app; open http(s) links externally.
                                  g_webview->add_NewWindowRequested(
                                      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                                          [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                              LPWSTR uri = nullptr;
                                              args->get_Uri(&uri);
                                              if (uri) {
                                                  // R11 A11-02: https only out of the webview.
                                                  if (RcIsHttpsUrlWithHost(uri)) {
                                                      ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr,
                                                                    SW_SHOWNORMAL);
                                                  }
                                                  CoTaskMemFree(uri);
                                              }
                                              args->put_Handled(TRUE);
                                              return S_OK;
                                          })
                                          .Get(),
                                      nullptr);
                                  ResizeWebView();
                                  g_webview->Navigate(L"https://app.rincast/index.html");
                                  return S_OK;
                              })
                              .Get());
                return S_OK;
            })
            .Get());
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && g_taskbarCreated) {
        AddTrayIcon(hwnd);  // Explorer restarted
        return 0;
    }
    switch (msg) {
        case WM_CREATE:
            ApplyWindowStyle(hwnd);
            AddTrayIcon(hwnd);
            SetTimer(hwnd, 1, 1000, nullptr);
            return 0;
        case WM_SIZE:
            ResizeWebView();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            const UINT dpi = GetDpiForWindow(hwnd);
            mmi->ptMinTrackSize.x = MulDiv(760, dpi, 96);
            mmi->ptMinTrackSize.y = MulDiv(560, dpi, 96);
            return 0;
        }
        case WM_DPICHANGED: {
            auto* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_TIMER:
            App::Get().Tick();
            return 0;
        case WM_APP_UI: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
            if (g_webview) g_webview->PostWebMessageAsJson(text->c_str());
            return 0;
        }
        case WM_APP_SHOW:
            ShowMainWindow();
            return 0;
        case WM_APP_TRAY:
            switch (LOWORD(lp)) {
                case WM_LBUTTONUP:
                case NIN_SELECT:
                    ShowMainWindow();
                    break;
                case WM_CONTEXTMENU:
                case WM_RBUTTONUP: {
                    HMENU menu = CreatePopupMenu();
                    const ShellText sh = ShellStrings();
                    AppendMenuW(menu, MF_STRING, kCmdOpen, sh.open);
                    if (App::Get().Server().ActiveSession()) AppendMenuW(menu, MF_STRING, kCmdDisconnect, sh.disconnect);
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kCmdQuit, sh.quit);
                    POINT pt;
                    GetCursorPos(&pt);
                    SetForegroundWindow(hwnd);
                    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
                    DestroyMenu(menu);
                    break;
                }
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case kCmdOpen: ShowMainWindow(); break;
                case kCmdDisconnect: App::Get().HandleUiMessage(R"({"type":"disconnect"})"); break;
                case kCmdQuit:
                    g_userQuit = true;
                    g_quitting = true;
                    DestroyWindow(hwnd);
                    break;
                case kCmdServiceStop:
                    g_quitting = true;
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        case WM_CLOSE:
            if (!g_quitting) {
                // Keep streaming in the background, like a service.
                ShowWindow(hwnd, SW_HIDE);
                if (g_controller) g_controller->put_IsVisible(FALSE);
                if (!g_trayHintShown) {
                    g_trayHintShown = true;
                    const ShellText sh = ShellStrings();
                    TrayBalloon(sh.balloonTitle, sh.balloonBody);
                }
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_ENDSESSION:
            g_quitting = true;
            // Windows ends the process right after this returns, before App::Shutdown runs:
            // put back the default audio devices a connected headset switched.
            if (wp) audio::RestoreDefaults();
            return 0;
        case WM_DESTROY: {
            KillTimer(hwnd, 1);
            NOTIFYICONDATAW nid{sizeof(nid)};
            nid.hWnd = hwnd;
            nid.uID = kTrayId;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            App::Get().SetUiSink(nullptr);
            g_controller.Reset();
            g_webview.Reset();
            g_hwnd.store(nullptr, std::memory_order_release);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

// ROUND20 L16: the streamer died with 0xE06D7363 (an uncaught C++ exception, which
// MSVC STL uses for std::errc::resource_deadlock_would_occur - a same-thread re-lock
// of a non-recursive mutex). This vectored handler fires on the exception's first
// chance and logs the throwing stack, so the two lock sites are named directly.
namespace {
LONG CALLBACK DeadlockStackHandler(PEXCEPTION_POINTERS info) {
    if (info->ExceptionRecord->ExceptionCode != 0xE06D7363) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG inHandler = 0;
    if (InterlockedExchange(&inHandler, 1)) return EXCEPTION_CONTINUE_SEARCH;
    void* frames[32];
    const USHORT n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
    RC_LOGE("THROW STACK (%u frames, innermost first):", unsigned(n));
    for (USHORT i = 0; i < n; i++) {
        char name[128] = "?";
        DWORD64 displacement = 0;
        char buffer[sizeof(SYMBOL_INFO) + 128] {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buffer);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 127;
        DWORD64 address = reinterpret_cast<DWORD64>(frames[i]);
        if (SymFromAddr(GetCurrentProcess(), address, &displacement, sym)) {
            IMAGEHLP_MODULE64 mod{};
            mod.SizeOfStruct = sizeof(mod);
            SymGetModuleInfo64(GetCurrentProcess(), address, &mod);
            _snprintf_s(name, sizeof(name), _TRUNCATE, "%s!%s+0x%llx", mod.ModuleName, sym->Name,
                        (unsigned long long)displacement);
        } else {
            _snprintf_s(name, sizeof(name), _TRUNCATE, "0x%llx", (unsigned long long)address);
        }
        RC_LOGE("  #%u %s", unsigned(i), name);
    }
    InterlockedExchange(&inHandler, 0);
    return EXCEPTION_CONTINUE_SEARCH;  // observe only: the normal unwind continues
}

}  // namespace

static int RunStreamer(HINSTANCE instance, PWSTR cmdLine) {
    g_instance = instance;
    // ROUND20 L16 diagnostic: the streamer died with exit 0xE06D7363 (an uncaught C++
    // exception) and no log, no WER event. Surface what was thrown before the fix lands.
    // Opt-in only: a first-chance handler sees every C++ exception, including the ones
    // WebView2 and the STL throw and catch internally, so leaving it on costs a symbolized
    // stack walk per throw and spams the release log. Set RINCAST_DIAG_THROW_STACK=1 to
    // turn it back on while chasing a throw.
    if (GetEnvironmentVariableW(L"RINCAST_DIAG_THROW_STACK", nullptr, 0) > 0) {
        AddVectoredExceptionHandler(1, DeadlockStackHandler);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    }
    std::set_terminate([] {
        if (std::exception_ptr held = std::current_exception()) {
            try {
                std::rethrow_exception(held);
            } catch (const std::exception& ex) {
                RC_LOGE("UNCAUGHT EXCEPTION: %s", ex.what());
            } catch (...) {
                RC_LOGE("UNCAUGHT EXCEPTION: not derived from std::exception");
            }
        } else {
            RC_LOGE("TERMINATE called with no active exception");
        }
        std::abort();
    });
    // The uninstaller: put back the default audio devices a killed streamer had switched.
    if (cmdLine && wcsstr(cmdLine, L"--restore-audio-defaults")) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        audio::RestoreDefaults();
        return 0;
    }
    std::wstring capturePipeName;
    std::wstring captureNonceHex;
    bool minimized = false;
    bool supervisedByService = false;
    {
        int argc = 0;
        if (wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
            for (int i = 1; i < argc; ++i) {
                if (_wcsicmp(argv[i], L"--minimized") == 0) minimized = true;
                else if (_wcsicmp(argv[i], L"--service-supervised") == 0) supervisedByService = true;
                else if (_wcsicmp(argv[i], L"--capture-pipe") == 0 && i + 1 < argc) capturePipeName = argv[++i];
                else if (_wcsicmp(argv[i], L"--capture-nonce") == 0 && i + 1 < argc) captureNonceHex = argv[++i];
            }
            LocalFree(argv);
        }
    }
    // Discover CaptureHost pipe info from capture-pipe.json both when service-supervised and
    // when manually launched while RinCastService is already running (configured below).
    HANDLE singleton = CreateMutexW(nullptr, TRUE, L"Local\\RinCast.Streamer.Singleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (singleton) CloseHandle(singleton);
        if (!minimized) {
            if (HWND existing = FindWindowW(kWindowClass, nullptr)) PostMessageW(existing, WM_APP_SHOW, 0, 0);
        }
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // Streaming is real-time work.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    if (!capturePipeName.empty() && !captureNonceHex.empty()) {
        input::ConfigureCaptureHost(capturePipeName, captureNonceHex);
    } else {
        input::TryConfigureCaptureHostFromDisk(supervisedByService);
    }
    App::Get().SetSupervised(supervisedByService);

    if (!App::Get().Init()) {
        input::ShutdownCaptureHost();
        if (!supervisedByService) MessageBoxW(nullptr, ShellStrings().netFail, L"RinCast Streamer", MB_ICONERROR);
        CoUninitialize();
        if (singleton) CloseHandle(singleton);
        return 1;
    }

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0xF2, 0xF6, 0xFA));  // #F2F6FA (--bg) prevents black flash on startup/resize
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    const UINT dpi = GetDpiForSystem();
    // The size of what's inside the window: Streaming fits without scrolling, status bar included.
    RECT size{0, 0, MulDiv(1120, dpi, 96), MulDiv(740, dpi, 96)};
    AdjustWindowRectExForDpi(&size, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int rawW = size.right - size.left, rawH = size.bottom - size.top;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int workW = work.right - work.left;
    const int workH = work.bottom - work.top;
    const int w = rawW > workW ? workW : rawW;
    const int h = rawH > workH ? workH : rawH;
    HWND hwnd = CreateWindowExW(0, kWindowClass, L"RinCast Streamer", WS_OVERLAPPEDWINDOW,
                                work.left + (workW - w) / 2,
                                work.top + (workH - h) / 2, w, h, nullptr, nullptr, instance, nullptr);
    g_hwnd.store(hwnd, std::memory_order_release);
    if (!hwnd) {
        RC_LOGE("CreateWindowExW failed: %lu", GetLastError());
        App::Get().Shutdown();
        input::ShutdownCaptureHost();
        CoUninitialize();
        if (singleton) CloseHandle(singleton);
        return 1;
    }

    App::Get().SetUiSink([](const std::string& json) {
        HWND h = g_hwnd.load(std::memory_order_acquire);
        if (!h) return;
        auto* text = new std::wstring(Widen(json));
        if (!PostMessageW(h, WM_APP_UI, 0, reinterpret_cast<LPARAM>(text))) delete text;
    });
    App::Get().ShowWindowRequest = [] {
        if (HWND h = g_hwnd.load(std::memory_order_acquire)) PostMessageW(h, WM_APP_SHOW, 0, 0);
    };
    App::Get().QuitRequest = [] {
        if (HWND h = g_hwnd.load(std::memory_order_acquire)) PostMessageW(h, WM_COMMAND, kCmdQuit, 0);
    };
    App::Get().FolderPicker = [](const std::string& start) {
        return PickFolderDialog(g_hwnd.load(std::memory_order_acquire), start);
    };

    InitWebView(hwnd);
    if (!minimized) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    } else {
        g_trayHintShown = true;
    }

    HANDLE localExitEvent = nullptr;
    std::thread serviceStopWatcher;
    if (supervisedByService) {
        localExitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE svcStopEvent = OpenEventW(SYNCHRONIZE, FALSE, L"Global\\RinCast.Streamer.Stop");
        if (localExitEvent && svcStopEvent) {
            serviceStopWatcher = std::thread([svcStopEvent, localExitEvent] {
                HANDLE waits[2] = {localExitEvent, svcStopEvent};
                const DWORD res = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (res == WAIT_OBJECT_0 + 1) {
                    if (HWND h = g_hwnd.load(std::memory_order_acquire)) {
                        PostMessageW(h, WM_COMMAND, kCmdServiceStop, 0);
                    }
                }
                CloseHandle(svcStopEvent);
            });
        } else if (svcStopEvent) {
            CloseHandle(svcStopEvent);
        }
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (localExitEvent) SetEvent(localExitEvent);
    if (serviceStopWatcher.joinable()) serviceStopWatcher.join();
    if (localExitEvent) CloseHandle(localExitEvent);
    App::Get().Shutdown();
    input::ShutdownCaptureHost();
    CoUninitialize();
    if (singleton) CloseHandle(singleton);
    return g_userQuit ? int(rc_ipc::kExitUserQuit) : 0;
}

// ROUND20 L16 diagnostic: an uncaught C++ exception escaping here exits the process
// with 0xE06D7363 and no log, no WER (the CRT's __except bypasses set_terminate for
// GUI apps). Catch it at the boundary and surface what was thrown.
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine, int) {
    // r34 RI-08: restrict the process-wide DLL search to System32 before any third-party
    // DLL is loaded; SetDllDirectoryW(L"") drops the current working directory from the
    // legacy search path. Both are best-effort: an unsupported API must not be fatal.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetDllDirectoryW(L"");
    try {
        return RunStreamer(instance, cmdLine);
    } catch (const std::exception& ex) {
        RC_LOGE("UNCAUGHT EXCEPTION escaping main: %s", ex.what());
        return 3;
    } catch (...) {
        RC_LOGE("UNCAUGHT EXCEPTION escaping main: not derived from std::exception");
        return 3;
    }
}
