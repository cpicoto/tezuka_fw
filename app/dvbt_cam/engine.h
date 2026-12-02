#pragma once
// FFmpeg capture/encode engine, hardware encoder probe, device detection, and optical overlay.

#include "cam_ctrl.h"
#include "json_lite.h"
#include "platform.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct VideoDev {
    std::string id;
    std::string label;
    bool mjpeg = false;
};

struct AudioDev {
    std::string id;
    std::string label;
};

struct DeviceList {
    std::string os_name;
    std::string backend;
    std::vector<VideoDev> videos;
    std::vector<AudioDev> audios;
    Json to_json() const;
};

struct AppConfig {
    std::string sdr_ip;
    std::string sdr_token;
    std::string sdr_user;
    std::string video_dev;
    std::string audio_dev;
    int width = 1920;
    int height = 1080;
    std::string fps = "30";
    std::string profile = "high_quality";
    std::string encoder = "auto";
    std::string channel = "2m_23";
    double bw_mhz = 2.0;
    std::string fec_rate = "2/3";
    int gi_sel = 0;
    std::string modulation = "QPSK";
    double tx_freq_mhz = 435.25;
    int tx_rf_port = 1;
    int rx_rf_port = 1;
    std::string transport = "udp";
    int vbitrate_kbps = 1350;
    int abitrate_kbps = 192;
    bool audio_denoise = false;
    bool audio_dynrange = false;
    bool arm_sdr_tx = true;
    int preview_pct = 0;
    bool latency_overlay = false;
    bool rx_low_latency = false;
    bool debug_log = false;
    std::string debug_log_dir;
    ViscaCfg visca;

    void normalize();
    void merge_from(const Json& j, bool allow_auth = false);
    Json to_json(bool include_token = false) const;
};

double normalize_bw_mhz(double bw);
std::string normalize_fec_rate(const std::string& fec);
int normalize_gi_sel(int gi);
std::string normalize_modulation(const std::string& mod);
int dvbt_muxrate_bps(double bw_mhz, const std::string& fec, int gi_sel, const std::string& mod);
bool is_safe_host(const std::string& h);

AppConfig load_saved_config();
void save_config(const AppConfig& cfg);
DeviceList detect_devices();

class CamEngine {
public:
    explicit CamEngine(const AppConfig& initial_cfg, const std::string& logs_dir);
    ~CamEngine();

    DeviceList refresh_devices();
    bool start_preview(const Json* override_cfg = nullptr);
    bool start_stream(const Json* override_cfg = nullptr, bool force_sw = false);
    void stop();

    int64_t trigger_ping();
    void add_ping_result(const Json& body);
    void log_event(const std::string& cat, const std::string& msg);
    void sync_log_config(bool enabled, const std::string& dir);
    void clear_live_log();
    Json save_debug_log(const Json& client_info, const Json& sdr_tx, const Json& sdr_rx,
                        const std::string& save_dir = "");

    Json status_json();
    void touch_client();
    void notify_overlay() { overlay_cv_.notify_all(); }
    std::shared_ptr<const std::vector<uint8_t>> get_latest_jpeg(uint64_t& seq, uint64_t wait_after_seq, int timeout_ms);

    std::mutex mu;
    AppConfig cfg;
    DeviceList devices;
    std::string boot_id;
    std::string last_error;
    std::string mode = "idle"; // "idle" | "preview" | "streaming"

private:
    void reconcile_devices_locked();
    std::shared_ptr<plat::ChildProc> detach_proc_locked();
    bool spawn_locked(const std::vector<std::string>& cmd, const std::string& new_mode);
    std::pair<std::vector<std::string>, std::string> build_capture_inputs_locked(bool with_audio);
    void read_mjpeg_loop(std::shared_ptr<plat::ChildProc> proc);
    void read_stderr_loop(std::shared_ptr<plat::ChildProc> proc);
    void overlay_clock_loop();
    void atomic_write(const std::string& path, const std::string& text, size_t fixed_bytes = 0);

    std::string logs_dir_;
    bool log_to_disk_ = false;
    std::string clock_file_, bar_file_, ping_file_;

    bool ffmpeg_ok_ = false;
    bool input_tqs_ok_ = false;
    bool nvenc_ok_ = false;
    bool vt_ok_ = false;
    std::string gpu_name_;
    std::string nvenc_probe_err_;
    std::vector<std::string> nvenc_extra_;
    std::string active_encoder_;

    std::shared_ptr<plat::ChildProc> proc_;
    std::chrono::steady_clock::time_point started_at_{};
    std::chrono::steady_clock::time_point last_client_seen_{};
    std::string stats_line_;
    std::string cmd_str_;
    std::deque<std::string> stderr_log_;
    std::deque<std::string> live_log_;
    std::mutex log_mu_;
    std::chrono::steady_clock::time_point last_stats_log_{};
    bool stream_used_nvenc_ = false;
    bool stream_fallback_tried_ = false;
    int stream_got_frames_ = 0;

    std::mutex frame_mu_;
    std::condition_variable frame_cv_;
    std::shared_ptr<const std::vector<uint8_t>> latest_jpeg_;
    uint64_t frame_seq_ = 0;

    std::atomic<bool> stop_bg_{false};
    std::condition_variable overlay_cv_;
    std::chrono::steady_clock::time_point ping_until_{};
    int64_t last_ping_sent_ms_ = 0;
    std::deque<Json> ping_history_;
    std::thread overlay_thread_;
};
