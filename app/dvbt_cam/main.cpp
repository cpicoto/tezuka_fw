#include "engine.h"
#include "native_window.h"
#include "platform.h"
#include "server.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) {
    g_stop = true;
    wake_http_server();
}

std::string find_repo_subdir(const std::string& sub) {
    namespace fs = std::filesystem;
    std::vector<fs::path> bases = {
        fs::current_path(),
        fs::path(plat::exe_dir()),
        fs::path(plat::exe_dir()).parent_path(),
        fs::path(plat::exe_dir()).parent_path().parent_path(),
    };
    for (const auto& b : bases) {
        std::error_code ec;
        fs::path cand = b / sub;
        if (fs::is_directory(cand, ec)) return cand.string();
    }
    return "";
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // When built as a GUI subsystem app (no black console window on double-click),
    // re-attach parent console if launched from PowerShell/cmd so CLI output still prints.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
#ifdef _MSC_VER
        FILE* f_out = nullptr;
        FILE* f_err = nullptr;
        freopen_s(&f_out, "CONOUT$", "w", stdout);
        freopen_s(&f_err, "CONOUT$", "w", stderr);
#else
        std::freopen("CONOUT$", "w", stdout);
        std::freopen("CONOUT$", "w", stderr);
#endif
    }
#endif
    plat::init_network();
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    std::string cli_sdr_ip;
    int port = 8090;
    bool no_browser = false;
    bool use_browser = false;
    bool self_test = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::cout << "LibreSDR DVB-T Native Webcam App (C++20, self-contained)\n"
                      << "Usage: dvbt-cam [sdr-ip] [--port 8090] [--browser] [--no-browser] [--self-test]\n"
                      << "  (default: opens a standalone native desktop window — no browser needed)\n";
            return 0;
        } else if (a == "--no-browser" || a == "--headless") {
            no_browser = true;
        } else if (a == "--browser" || a == "--no-window") {
            use_browser = true;
        } else if (a == "--self-test") {
            self_test = true;
        } else if (a == "--port" && i + 1 < argc) {
            port = std::atoi(argv[++i]);
            if (port < 1024 || port > 65535) port = 8090;
        } else if (!a.empty() && a[0] != '-') {
            cli_sdr_ip = a;
        }
    }

    // Single-instance handoff: replace any existing instance on this port cleanly
    if (!self_test) {
        auto st = sdr_http_request("127.0.0.1", port, "/api/status", "GET", "", 400);
        if (st.status == 200) {
            std::cout << "[dvbt-cam] Replacing existing instance on 127.0.0.1:" << port << "...\n";
            sdr_http_request("127.0.0.1", port, "/api/shutdown", "POST",
                             "{\"mute_sdr\":false,\"sleep_cam\":false,\"reason\":\"replace\"}", 1200);
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
        }
    }

    AppConfig cfg = load_saved_config();
    if (!cli_sdr_ip.empty() && is_safe_host(cli_sdr_ip)) {
        cfg.sdr_ip = cli_sdr_ip;
        save_config(cfg);
    }

    std::string web_dir = find_repo_subdir("web");
    CamEngine engine(cfg, "");

    if (self_test) {
        Json s = engine.status_json();
        std::cout << "[dvbt-cam] self-test OK | os=" << engine.devices.os_name
                  << " | videos=" << engine.devices.videos.size()
                  << " | audios=" << (engine.devices.audios.size() > 0 ? engine.devices.audios.size() - 1 : 0)
                  << " | nvenc=" << (s.get("nvenc_ok").as_bool() ? "yes" : "no")
                  << " | ffmpeg=" << (s.get("ffmpeg_ok").as_bool() ? "yes" : "no") << "\n";
        if (!engine.devices.videos.empty()) {
            Json cs = camctrl::get_camera_state(engine.devices.videos[0].id, engine.cfg.visca);
            std::cout << "[dvbt-cam] cam0=" << engine.devices.videos[0].label
                      << " | ctrl_tag=" << cs.get("ctrl_tag").as_str()
                      << " | is_obsbot=" << (cs.get("is_obsbot").as_bool() ? "yes" : "no")
                      << " | has_ptz=" << (cs.get("has_ptz").as_bool() ? "yes" : "no") << "\n";
        }
        return 0;
    }

    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    std::cout << "[dvbt-cam] Native C++20 DVB-T Webcam running at " << url << "\n"
              << "[dvbt-cam] Detected " << engine.devices.videos.size() << " camera(s) and "
              << (engine.devices.audios.size() > 0 ? engine.devices.audios.size() - 1 : 0) << " audio input(s)\n"
              << std::flush;

    // Run HTTP server in a background thread so the main thread can host the native OS GUI loop
    std::atomic<int> srv_rc{0};
    std::atomic<bool> srv_ready{false};
    std::thread srv_thread([&]() {
        srv_rc = run_http_server(engine, port, web_dir, g_stop, &srv_ready);
        if (srv_rc.load() != 0) g_stop = true;
    });

    // Wait briefly for HTTP listener to bind before launching native window / browser
    for (int i = 0; i < 200 && !srv_ready.load(std::memory_order_acquire) && !g_stop.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    bool ran_window = false;
    if (!no_browser && !use_browser && !g_stop.load()) {
        ran_window = run_native_window(url, "Tezuka · DVB-T Webcam", 1440, 920, g_stop);
    }

    if (ran_window) {
        // Window closed by user (X button or Exit App) -> clean shutdown
        g_stop = true;
        wake_http_server();
    } else if (!g_stop.load()) {
        if (!no_browser) plat::open_browser(url);
        // Zero-wakeup wait: srv_thread blocks in poll() until signal or /api/shutdown
    }

    if (srv_thread.joinable()) srv_thread.join();

    // Clean hardware teardown on exit: stop ffmpeg, mute SDR TX if armed/streaming, stow OBSBOT
    bool was_streaming = false;
    bool arm_tx = false;
    std::string sdr_ip, sdr_tok, vdev;
    {
        std::lock_guard<std::mutex> lk(engine.mu);
        was_streaming = (engine.mode == "streaming");
        arm_tx = engine.cfg.arm_sdr_tx;
        sdr_ip = engine.cfg.sdr_ip;
        sdr_tok = engine.cfg.sdr_token;
        vdev = engine.cfg.video_dev;
    }
    engine.stop();
    if ((was_streaming || arm_tx) && !sdr_ip.empty() && is_safe_host(sdr_ip)) {
        sdr_http_request(sdr_ip, 8089, "/api/tx/stop", "POST", "{}", 1500, sdr_tok);
    }
    if (ran_window) {
        camctrl::sleep_if_obsbot(vdev);
    }

    if (srv_rc.load() != 0) {
        std::cerr << "[dvbt-cam] Could not bind 127.0.0.1:" << port << " (rc=" << srv_rc.load() << ")\n";
        return srv_rc.load();
    }
    std::cout << "[dvbt-cam] Stopped cleanly.\n";
    return 0;
}
