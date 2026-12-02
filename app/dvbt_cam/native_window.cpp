#include "native_window.h"
#include "platform.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

// ============================================================================
// LINUX: Native GTK3 + WebKit2GTK Window via dlopen (works on 4.1 & 4.0)
// ============================================================================
#ifdef __linux__

#include <dlfcn.h>

namespace {

using GCallback = void (*)();
using GSourceFunc = int (*)(void*);

struct GtkApi {
    void* h_gtk = nullptr;
    void* h_wk  = nullptr;

    int   (*gtk_init_check)(int*, char***) = nullptr;
    void* (*gtk_window_new)(int) = nullptr;
    void  (*gtk_window_set_title)(void*, const char*) = nullptr;
    void  (*gtk_window_set_default_size)(void*, int, int) = nullptr;
    void  (*gtk_window_set_position)(void*, int) = nullptr;
    void  (*gtk_widget_set_size_request)(void*, int, int) = nullptr;
    void  (*gtk_container_add)(void*, void*) = nullptr;
    void  (*gtk_widget_show_all)(void*) = nullptr;
    void  (*gtk_widget_destroy)(void*) = nullptr;
    void  (*gtk_main)(void) = nullptr;
    void  (*gtk_main_quit)(void) = nullptr;
    void* (*gtk_settings_get_default)(void) = nullptr;

    unsigned long (*g_signal_connect_data)(void*, const char*, GCallback, void*, void*, int) = nullptr;
    unsigned int  (*g_timeout_add)(unsigned int, GSourceFunc, void*) = nullptr;
    void          (*g_object_set)(void*, const char*, ...) = nullptr;
    void*         (*g_object_new)(unsigned long, const char*, ...) = nullptr;
    void          (*g_object_unref)(void*) = nullptr;

    void*         (*webkit_web_view_new)(void) = nullptr;
    void*         (*webkit_web_view_new_with_related_view)(void*) = nullptr;
    unsigned long (*webkit_web_view_get_type)(void) = nullptr;
    void*         (*webkit_website_policies_new_with_policies)(const char*, ...) = nullptr;
    void          (*webkit_web_view_load_uri)(void*, const char*) = nullptr;
    void*         (*webkit_web_view_get_settings)(void*) = nullptr;
    void          (*webkit_web_view_set_background_color)(void*, const double*) = nullptr;

    bool load() {
        h_gtk = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!h_gtk) return false;
        h_wk = dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!h_wk) h_wk = dlopen("libwebkit2gtk-4.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!h_wk) return false;

        auto sym = [](void* h, const char* name, auto& fn) -> bool {
            void* p = dlsym(h, name);
            if (!p) return false;
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p);
            return true;
        };
        sym(h_gtk, "gtk_settings_get_default", gtk_settings_get_default);
        sym(h_gtk, "g_object_new", g_object_new);
        sym(h_gtk, "g_object_unref", g_object_unref);
        sym(h_wk,  "webkit_web_view_new_with_related_view", webkit_web_view_new_with_related_view);
        sym(h_wk,  "webkit_web_view_get_type", webkit_web_view_get_type);
        sym(h_wk,  "webkit_website_policies_new_with_policies", webkit_website_policies_new_with_policies);
        sym(h_wk,  "webkit_web_view_set_background_color", webkit_web_view_set_background_color);
        return sym(h_gtk, "gtk_init_check", gtk_init_check) &&
               sym(h_gtk, "gtk_window_new", gtk_window_new) &&
               sym(h_gtk, "gtk_window_set_title", gtk_window_set_title) &&
               sym(h_gtk, "gtk_window_set_default_size", gtk_window_set_default_size) &&
               sym(h_gtk, "gtk_window_set_position", gtk_window_set_position) &&
               sym(h_gtk, "gtk_widget_set_size_request", gtk_widget_set_size_request) &&
               sym(h_gtk, "gtk_container_add", gtk_container_add) &&
               sym(h_gtk, "gtk_widget_show_all", gtk_widget_show_all) &&
               sym(h_gtk, "gtk_widget_destroy", gtk_widget_destroy) &&
               sym(h_gtk, "gtk_main", gtk_main) &&
               sym(h_gtk, "gtk_main_quit", gtk_main_quit) &&
               sym(h_gtk, "g_signal_connect_data", g_signal_connect_data) &&
               sym(h_gtk, "g_timeout_add", g_timeout_add) &&
               sym(h_gtk, "g_object_set", g_object_set) &&
               sym(h_wk,  "webkit_web_view_new", webkit_web_view_new) &&
               sym(h_wk,  "webkit_web_view_load_uri", webkit_web_view_load_uri) &&
               sym(h_wk,  "webkit_web_view_get_settings", webkit_web_view_get_settings);
    }
};

struct LinuxWinCtx {
    GtkApi* api = nullptr;
    void* win = nullptr;
    std::atomic<bool>* stop_flag = nullptr;
};

int linux_poll_stop(void* ud) {
    auto* ctx = static_cast<LinuxWinCtx*>(ud);
    if (ctx->stop_flag->load()) {
        ctx->api->gtk_widget_destroy(ctx->win);
        ctx->api->gtk_main_quit();
        return 0; // remove timer
    }
    return 1; // continue
}

void linux_on_destroy(void*, void* ud) {
    auto* ctx = static_cast<LinuxWinCtx*>(ud);
    ctx->stop_flag->store(true);
    ctx->api->gtk_main_quit();
}

void* linux_create_webview(GtkApi& api, void* related_view) {
    if (api.webkit_website_policies_new_with_policies && api.webkit_web_view_get_type && api.g_object_new) {
        void* policies = api.webkit_website_policies_new_with_policies(
            "autoplay", 0 /* WEBKIT_AUTOPLAY_ALLOW (with sound!) */,
            static_cast<const char*>(nullptr));
        if (policies) {
            void* wv = related_view
                ? api.g_object_new(api.webkit_web_view_get_type(),
                                   "related-view", related_view,
                                   "website-policies", policies,
                                   static_cast<const char*>(nullptr))
                : api.g_object_new(api.webkit_web_view_get_type(),
                                   "website-policies", policies,
                                   static_cast<const char*>(nullptr));
            if (api.g_object_unref) api.g_object_unref(policies);
            if (wv) return wv;
        }
    }
    if (related_view) {
        return api.webkit_web_view_new_with_related_view ? api.webkit_web_view_new_with_related_view(related_view) : nullptr;
    }
    return api.webkit_web_view_new();
}

void linux_configure_webview(GtkApi& api, void* wv) {
    if (api.webkit_web_view_set_background_color) {
        const double dark_bg[4] = { 0.086, 0.088, 0.094, 1.0 };
        api.webkit_web_view_set_background_color(wv, dark_bg);
    }
    void* settings = api.webkit_web_view_get_settings(wv);
    if (settings) {
        const char* hw = std::getenv("DVBT_CAM_HW_ACCEL");
        int hw_pol = (hw && hw[0] == '1') ? 1 : 2;
        api.g_object_set(settings,
            "media-playback-requires-user-gesture", 0,
            "enable-mediasource", 1,
            "enable-media-stream", 1,
            "enable-webaudio", 1,
            "enable-webgl", 0,
            "enable-fullscreen", 1,
            "hardware-acceleration-policy", hw_pol,
            "javascript-can-open-windows-automatically", 1,
            "enable-developer-extras", 1,
            static_cast<const char*>(nullptr));
    }
}

struct LinuxPopupCtx {
    GtkApi* api = nullptr;
    void* win = nullptr;
};

void linux_popup_ready_to_show(void*, void* ud) {
    auto* pctx = static_cast<LinuxPopupCtx*>(ud);
    if (pctx && pctx->win) pctx->api->gtk_widget_show_all(pctx->win);
}

void linux_popup_close(void*, void* ud) {
    auto* pctx = static_cast<LinuxPopupCtx*>(ud);
    if (pctx && pctx->win) pctx->api->gtk_widget_destroy(pctx->win);
}

void linux_popup_destroy(void*, void* ud) {
    auto* pctx = static_cast<LinuxPopupCtx*>(ud);
    delete pctx;
}

void* linux_on_create_popup(void* parent_wv, void*, void* ud) {
    auto* ctx = static_cast<LinuxWinCtx*>(ud);
    if (!ctx || !ctx->api || !ctx->api->webkit_web_view_new_with_related_view) return nullptr;
    GtkApi& api = *ctx->api;

    void* popup_win = api.gtk_window_new(0); // GTK_WINDOW_TOPLEVEL
    if (!popup_win) return nullptr;
    api.gtk_window_set_title(popup_win, "Tezuka · SDR RX Monitor");
    api.gtk_window_set_default_size(popup_win, 960, 580);
    api.gtk_widget_set_size_request(popup_win, 480, 300);

    void* popup_wv = linux_create_webview(api, parent_wv);
    if (!popup_wv) {
        api.gtk_widget_destroy(popup_win);
        return nullptr;
    }
    linux_configure_webview(api, popup_wv);
    api.gtk_container_add(popup_win, popup_wv);

    auto* pctx = new LinuxPopupCtx{ &api, popup_win };
    api.g_signal_connect_data(popup_wv, "ready-to-show",
        reinterpret_cast<GCallback>(linux_popup_ready_to_show), pctx, nullptr, 0);
    api.g_signal_connect_data(popup_wv, "close",
        reinterpret_cast<GCallback>(linux_popup_close), pctx, nullptr, 0);
    api.g_signal_connect_data(popup_win, "destroy",
        reinterpret_cast<GCallback>(linux_popup_destroy), pctx, nullptr, 0);
    return popup_wv;
}

} // namespace

bool run_native_window(const std::string& url, const std::string& title,
                       int width, int height, std::atomic<bool>& stop_flag) {
    const char* disp = std::getenv("DISPLAY");
    const char* wdisp = std::getenv("WAYLAND_DISPLAY");
    if ((!disp || !disp[0]) && (!wdisp || !wdisp[0])) return false;

    // Prevent WebKit2GTK 4.1 DMA-BUF / EGL compositor freezes on NVIDIA + X11 (Cinnamon/Ubuntu)
    setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);

    GtkApi api;
    if (!api.load()) return false;

    int argc = 0;
    char** argv = nullptr;
    if (!api.gtk_init_check(&argc, &argv)) return false;

    // Request dark GTK3 theme so native titlebars, scrollbars, and <select> dropdown menus are dark
    if (api.gtk_settings_get_default) {
        if (void* gs = api.gtk_settings_get_default()) {
            api.g_object_set(gs, "gtk-application-prefer-dark-theme", 1, static_cast<const char*>(nullptr));
        }
    }

    void* win = api.gtk_window_new(0); // GTK_WINDOW_TOPLEVEL
    if (!win) return false;

    api.gtk_window_set_title(win, title.c_str());
    api.gtk_window_set_default_size(win, width, height);
    api.gtk_window_set_position(win, 1); // GTK_WIN_POS_CENTER
    api.gtk_widget_set_size_request(win, 900, 600);

    void* wv = linux_create_webview(api, nullptr);
    if (!wv) {
        api.gtk_widget_destroy(win);
        return false;
    }

    // Configure WebKit2GTK for live H.264/AAC MSE autoplay, dark background, pop-out windows,
    // and reliable X11/NVIDIA rendering (hardware-acceleration-policy = 2 avoids EGL deadlocks).
    linux_configure_webview(api, wv);

    api.gtk_container_add(win, wv);

    LinuxWinCtx ctx{ &api, win, &stop_flag };
    api.g_signal_connect_data(win, "destroy", reinterpret_cast<GCallback>(linux_on_destroy), &ctx, nullptr, 0);
    api.g_signal_connect_data(wv, "create", reinterpret_cast<GCallback>(linux_on_create_popup), &ctx, nullptr, 0);
    api.g_timeout_add(150, linux_poll_stop, &ctx);

    api.webkit_web_view_load_uri(wv, url.c_str());
    api.gtk_widget_show_all(win);
    api.gtk_main();
    return true;
}

// ============================================================================
// WINDOWS: Native Dark-Mode Win32 HWND + Microsoft Edge WebView2
//   - With HAVE_WEBVIEW2_STATIC (MSVC + WebView2LoaderStatic.lib): 100% official
//     statically linked Microsoft WebView2 inside the single .exe!
//   - Without WebView2LoaderStatic.lib (MinGW): loads WebView2Loader.dll if
//     present, or system EdgeWebView EmbeddedBrowserWebView.dll, or Edge --app.
// ============================================================================
#elif defined(_WIN32)

#include <objbase.h>
#include <shlobj.h>

#ifdef HAVE_WEBVIEW2_STATIC
  #include <WebView2.h>
#endif

namespace {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::wstring webview2_user_data_dir() {
    wchar_t base[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::filesystem::path p = (n > 0 && n < MAX_PATH) ? std::filesystem::path(base) : std::filesystem::temp_directory_path();
    p /= L"dvbt-cam";
    p /= L"webview2";
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p.wstring();
}

void enable_win_dark_titlebar(HWND hwnd) {
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    using DwmSetAttrFn = HRESULT (WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto fn = reinterpret_cast<DwmSetAttrFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (fn) {
        BOOL dark = TRUE;
        // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win10 2004+ & Win11), 19 = older Win10
        if (FAILED(fn(hwnd, 20, &dark, sizeof(dark)))) {
            fn(hwnd, 19, &dark, sizeof(dark));
        }
    }
    FreeLibrary(dwm);
}

#ifndef HAVE_WEBVIEW2_STATIC
// Minimal ABI-exact COM interface definitions for WebView2 (allows MinGW build with zero SDK headers)
struct ICoreWebView2 : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_Settings(void** settings) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Source(LPWSTR* uri) = 0;
    virtual HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR uri) = 0;
};

struct ICoreWebView2Controller : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL* isVisible) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL isVisible) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Bounds(RECT* bounds) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Bounds(RECT bounds) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ZoomFactor(double* zoomFactor) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ZoomFactor(double zoomFactor) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveFocus(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GotFocus(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GotFocus(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LostFocus(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LostFocus(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND) = 0;
    virtual HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CoreWebView2(ICoreWebView2** coreWebView2) = 0;
};

struct ICoreWebView2CreateCoreWebView2ControllerCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Controller* createdController) = 0;
};

struct ICoreWebView2Environment : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
        HWND parentWindow, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* handler) = 0;
};

struct ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Environment* createdEnvironment) = 0;
};
#endif

struct WinWebViewCtx {
    HWND hwnd = nullptr;
    std::wstring url;
    std::atomic<bool>* stop_flag = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    bool init_failed = false;

    void resize() {
        if (!controller || !hwnd) return;
        RECT r{};
        GetClientRect(hwnd, &r);
        controller->put_Bounds(r);
    }
};

class ControllerHandler final : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    explicit ControllerHandler(WinWebViewCtx* ctx) : ctx_(ctx) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown
#ifdef HAVE_WEBVIEW2_STATIC
            || riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler
#endif
        ) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Controller* ctrl) override {
        if (FAILED(res) || !ctrl) {
            ctx_->init_failed = true;
            PostMessageW(ctx_->hwnd, WM_CLOSE, 0, 0);
            return S_OK;
        }
        ctx_->controller = ctrl;
        ctrl->AddRef();
        ctrl->get_CoreWebView2(&ctx_->webview);
        ctx_->resize();
        ctrl->put_IsVisible(TRUE);
        if (ctx_->webview) {
            ctx_->webview->Navigate(ctx_->url.c_str());
        }
        return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
    WinWebViewCtx* ctx_;
};

class EnvHandler final : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    explicit EnvHandler(WinWebViewCtx* ctx) : ctx_(ctx) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown
#ifdef HAVE_WEBVIEW2_STATIC
            || riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler
#endif
        ) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Environment* env) override {
        if (FAILED(res) || !env) {
            ctx_->init_failed = true;
            PostMessageW(ctx_->hwnd, WM_CLOSE, 0, 0);
            return S_OK;
        }
        auto* ch = new ControllerHandler(ctx_);
        HRESULT hr = env->CreateCoreWebView2Controller(ctx_->hwnd, ch);
        ch->Release();
        if (FAILED(hr)) {
            ctx_->init_failed = true;
            PostMessageW(ctx_->hwnd, WM_CLOSE, 0, 0);
        }
        return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
    WinWebViewCtx* ctx_;
};

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<WinWebViewCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_SIZE:
            if (ctx) ctx->resize();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = 900;
            mmi->ptMinTrackSize.y = 600;
            return 0;
        }
        case WM_TIMER:
            if (ctx && ctx->stop_flag && ctx->stop_flag->load()) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (ctx) {
                if (ctx->webview)    { ctx->webview->Release(); ctx->webview = nullptr; }
                if (ctx->controller) { ctx->controller->Close(); ctx->controller->Release(); ctx->controller = nullptr; }
                if (!ctx->init_failed && ctx->stop_flag) ctx->stop_flag->store(true);
            }
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#ifndef HAVE_WEBVIEW2_STATIC
std::wstring find_edge_webview2_dll() {
    // 1. Check WebView2Loader.dll next to executable
    auto next = std::filesystem::path(plat::exe_dir()) / "WebView2Loader.dll";
    std::error_code ec;
    if (std::filesystem::is_regular_file(next, ec)) return next.wstring();

    // 2. Locate installed Edge WebView2 Runtime EmbeddedBrowserWebView.dll via registry
    const wchar_t* subkeys[] = {
        L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
    };
    const HKEY roots[] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
    for (HKEY root : roots) {
        for (const wchar_t* sk : subkeys) {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(root, sk, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
                wchar_t loc[MAX_PATH]{};
                DWORD sz = sizeof(loc);
                if (RegQueryValueExW(hk, L"location", nullptr, nullptr, reinterpret_cast<LPBYTE>(loc), &sz) == ERROR_SUCCESS) {
                    auto cand = std::filesystem::path(loc) / L"EBWebView" / L"x64" / L"EmbeddedBrowserWebView.dll";
                    if (std::filesystem::is_regular_file(cand, ec)) { RegCloseKey(hk); return cand.wstring(); }
                }
                wchar_t pv[128]{};
                sz = sizeof(pv);
                if (RegQueryValueExW(hk, L"pv", nullptr, nullptr, reinterpret_cast<LPBYTE>(pv), &sz) == ERROR_SUCCESS) {
                    wchar_t pf[MAX_PATH]{};
                    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", pf, MAX_PATH) > 0) {
                        auto cand = std::filesystem::path(pf) / L"Microsoft" / L"EdgeWebView" / L"Application" / pv / L"EBWebView" / L"x64" / L"EmbeddedBrowserWebView.dll";
                        if (std::filesystem::is_regular_file(cand, ec)) { RegCloseKey(hk); return cand.wstring(); }
                    }
                }
                RegCloseKey(hk);
            }
        }
    }
    return {};
}
#endif

bool run_edge_app_fallback(const std::string& url, int width, int height, std::atomic<bool>& stop_flag) {
    // Fallback standalone chromeless Edge/Chrome app window (still no browser tabs!)
    std::vector<std::wstring> cands;
    wchar_t pf86[MAX_PATH]{}, pf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH) > 0) {
        cands.push_back(std::wstring(pf86) + L"\\Microsoft\\Edge\\Application\\msedge.exe");
    }
    if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH) > 0) {
        cands.push_back(std::wstring(pf) + L"\\Microsoft\\Edge\\Application\\msedge.exe");
        cands.push_back(std::wstring(pf) + L"\\Google\\Chrome\\Application\\chrome.exe");
    }
    std::wstring exe;
    std::error_code ec;
    for (const auto& c : cands) {
        if (std::filesystem::is_regular_file(c, ec)) { exe = c; break; }
    }
    if (exe.empty()) return false;

    std::wstring udir = webview2_user_data_dir() + L"_app";
    std::wstring cmd = L"\"" + exe + L"\" --app=" + utf8_to_wide(url) +
                       L" --user-data-dir=\"" + udir + L"\"" +
                       L" --window-size=" + std::to_wstring(width) + L"," + std::to_wstring(height) +
                       L" --autoplay-policy=no-user-gesture-required";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    while (!stop_flag.load()) {
        if (WaitForSingleObject(pi.hProcess, 150) == WAIT_OBJECT_0) break;
    }
    if (stop_flag.load()) TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hProcess);
    stop_flag.store(true);
    return true;
}

} // namespace

bool run_native_window(const std::string& url, const std::string& title,
                       int width, int height, std::atomic<bool>& stop_flag) {
    // Allow autoplay of live RX video inside WebView2 without requiring an initial click
    SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS",
                            L"--autoplay-policy=no-user-gesture-required");

    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool need_uninit = (hr_com == S_OK || hr_com == S_FALSE);

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const wchar_t* cls_name = L"DvbtCamNativeWindow";
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hinst;
    wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hbrBackground = CreateSolidBrush(RGB(26, 26, 25)); // dark bg — zero white flash
    wc.lpszClassName = cls_name;
    RegisterClassExW(&wc);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int w  = (width  > sw - 40) ? (sw - 40) : width;
    int h  = (height > sh - 60) ? (sh - 60) : height;
    int x  = (sw - w) / 2;
    int y  = (sh - h) / 2;

    std::wstring wtitle = utf8_to_wide(title);
    HWND hwnd = CreateWindowExW(
        0, cls_name, wtitle.c_str(), WS_OVERLAPPEDWINDOW,
        x, y, w, h, nullptr, nullptr, hinst, nullptr);
    if (!hwnd) {
        if (need_uninit) CoUninitialize();
        return run_edge_app_fallback(url, width, height, stop_flag);
    }

    enable_win_dark_titlebar(hwnd);

    WinWebViewCtx ctx;
    ctx.hwnd = hwnd;
    ctx.url = utf8_to_wide(url);
    ctx.stop_flag = &stop_flag;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));
    SetTimer(hwnd, 1, 150, nullptr);

    std::wstring udir = webview2_user_data_dir();
    auto* eh = new EnvHandler(&ctx);
    HRESULT hr = E_FAIL;
    HMODULE h_wv_dll = nullptr;

#ifdef HAVE_WEBVIEW2_STATIC
    hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, udir.c_str(), nullptr, eh);
#else
    std::wstring dll_path = find_edge_webview2_dll();
    if (!dll_path.empty()) {
        h_wv_dll = LoadLibraryW(dll_path.c_str());
        if (h_wv_dll) {
            using CreateEnvFn = HRESULT (STDAPICALLTYPE*)(LPCWSTR, LPCWSTR, void*, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
            if (auto fn = reinterpret_cast<CreateEnvFn>(GetProcAddress(h_wv_dll, "CreateCoreWebView2EnvironmentWithOptions"))) {
                hr = fn(nullptr, udir.c_str(), nullptr, eh);
            } else {
                using CreateIntFn = HRESULT (STDAPICALLTYPE*)(BOOL, int, LPCWSTR, void*, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
                if (auto fn2 = reinterpret_cast<CreateIntFn>(GetProcAddress(h_wv_dll, "CreateWebViewEnvironmentWithOptionsInternal"))) {
                    hr = fn2(TRUE, 1, udir.c_str(), nullptr, eh);
                }
            }
        }
    }
#endif
    eh->Release();

    if (FAILED(hr)) {
        DestroyWindow(hwnd);
        if (h_wv_dll) FreeLibrary(h_wv_dll);
        if (need_uninit) CoUninitialize();
        return run_edge_app_fallback(url, width, height, stop_flag);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (h_wv_dll) FreeLibrary(h_wv_dll);
    if (need_uninit) CoUninitialize();

    if (ctx.init_failed && !stop_flag.load()) {
        return run_edge_app_fallback(url, width, height, stop_flag);
    }
    return true;
}

#else

bool run_native_window(const std::string&, const std::string&, int, int, std::atomic<bool>&) {
    return false;
}

#endif
