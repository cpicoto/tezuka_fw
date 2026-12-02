#pragma once
// Native OS desktop window wrapper (no external browser needed):
//  - Linux:   GTK3 + WebKit2GTK (loaded dynamically via dlopen — zero -dev headers needed)
//  - Windows: Native Win32 HWND + Microsoft Edge WebView2 (statically linked or runtime loader)
// Returns true if a native window was created and ran until closed; false if caller should fall back.

#include <atomic>
#include <string>

bool run_native_window(const std::string& url, const std::string& title,
                       int width, int height, std::atomic<bool>& stop_flag);
