#include "engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#ifdef __linux__
  #include <fcntl.h>
  #include <linux/videodev2.h>
  #include <sys/ioctl.h>
  #include <unistd.h>
#endif

namespace {

constexpr double kValidBWs[] = { 1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0 };

std::string now_hms() {
    auto t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}

std::string now_ymd_hms_ms() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t t = system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms.count()));
    return buf;
}

std::string encode_optical_bar() {
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    uint32_t t10 = static_cast<uint32_t>(ms / 10) & 0x3FFF;
    uint32_t chk = ((t10 ^ (t10 >> 4) ^ (t10 >> 8) ^ (t10 >> 12)) ^ 0x5) & 0xF;
    uint32_t bits18 = (t10 << 4) | chk;
    std::string out;
    out.reserve(54);
    for (int i = 0; i < 18; ++i) {
        if ((bits18 >> (17 - i)) & 1) out += "\xE2\x96\x88"; // UTF-8 U+2588 FULL BLOCK
        else out.push_back(' ');
    }
    return out;
}

std::string ff_filter_path(std::string p) {
    for (char& c : p) if (c == '\\') c = '/';
    std::string out;
    out.reserve(p.size() + 4);
    for (char c : p) {
        if (c == ':') out += "\\:";
        else out.push_back(c);
    }
    return out;
}

std::string trim_str(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string lower_str(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> res;
    size_t start = 0;
    while (start <= s.size()) {
        size_t nl = s.find('\n', start);
        std::string line = (nl == std::string::npos) ? s.substr(start) : s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        res.push_back(std::move(line));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return res;
}

} // namespace

bool is_safe_host(const std::string& h) {
    if (h.empty() || h.size() > 128) return false;
    for (char c : h) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '-' || c == ':';
        if (!ok) return false;
    }
    return true;
}

double normalize_bw_mhz(double bw) {
    if (!std::isfinite(bw) || bw <= 0.0) return 2.0;
    double best = kValidBWs[0];
    double dist = std::fabs(bw - best);
    for (double c : kValidBWs) {
        double d = std::fabs(bw - c);
        if (d < dist) { best = c; dist = d; }
    }
    return best;
}

std::string normalize_fec_rate(const std::string& fec) {
    std::string s = trim_str(fec);
    if (s == "1/2" || s == "2/3" || s == "3/4" || s == "5/6" || s == "7/8") return s;
    return "2/3";
}

int normalize_gi_sel(int gi) {
    return (gi >= 0 && gi <= 3) ? gi : 0;
}

std::string normalize_modulation(const std::string& mod) {
    std::string s;
    for (char c : mod) {
        if (c != '-' && c != ' ' && c != '\t') s.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (s == "16QAM" || s == "1") return "16QAM";
    if (s == "64QAM" || s == "2") return "64QAM";
    return "QPSK";
}

int dvbt_muxrate_bps(double bw_mhz, const std::string& fec, int gi_sel, const std::string& mod) {
    double bw = normalize_bw_mhz(bw_mhz);
    std::string fr = normalize_fec_rate(fec);
    int num = 2, den = 3;
    if (fr == "1/2")      { num = 1; den = 2; }
    else if (fr == "2/3") { num = 2; den = 3; }
    else if (fr == "3/4") { num = 3; den = 4; }
    else if (fr == "5/6") { num = 5; den = 6; }
    else if (fr == "7/8") { num = 7; den = 8; }
    const int gi_dens[4] = { 32, 16, 8, 4 };
    int gden = gi_dens[normalize_gi_sel(gi_sel)];
    std::string m = normalize_modulation(mod);
    int bits = (m == "64QAM") ? 6 : (m == "16QAM" ? 4 : 2);
    double fs_nom = bw * (8000000.0 / 7.0);
    double sym_s  = (2048.0 + 2048.0 / static_cast<double>(gden)) / fs_nom;
    return static_cast<int>(std::llround((1512.0 * bits / sym_s) * (static_cast<double>(num) / den) * (188.0 / 204.0)));
}

Json DeviceList::to_json() const {
    Json j = Json::object();
    j["os"] = os_name;
    j["backend"] = backend;
    Json vs = Json::array();
    for (const auto& v : videos) {
        Json o = Json::object();
        o["id"] = v.id; o["label"] = v.label; o["mjpeg"] = v.mjpeg;
        vs.push(std::move(o));
    }
    Json as = Json::array();
    for (const auto& a : audios) {
        Json o = Json::object();
        o["id"] = a.id; o["label"] = a.label;
        as.push(std::move(o));
    }
    j["videos"] = std::move(vs);
    j["audios"] = std::move(as);
    return j;
}

void AppConfig::normalize() {
    bw_mhz     = normalize_bw_mhz(bw_mhz);
    fec_rate   = normalize_fec_rate(fec_rate);
    gi_sel     = normalize_gi_sel(gi_sel);
    modulation = normalize_modulation(modulation);
    if (width < 160 || width > 3840) width = 1920;
    if (height < 120 || height > 2160) height = 1080;
    if (fps.empty()) fps = "30";
    if (profile != "low_latency") profile = "high_quality";
    if (encoder.empty()) encoder = "auto";
    if (transport != "tcp") transport = "udp";
    if (tx_freq_mhz < 70.0 || tx_freq_mhz > 6000.0) tx_freq_mhz = 435.25;
    if (tx_rf_port != 2) tx_rf_port = 1;
    if (rx_rf_port != 2) rx_rf_port = 1;
    if (vbitrate_kbps < 250 || vbitrate_kbps > 24000) vbitrate_kbps = 1350;
    if (abitrate_kbps < 32 || abitrate_kbps > 320) abitrate_kbps = 192;
    if (preview_pct != 0 && (preview_pct < 15 || preview_pct > 72)) preview_pct = 0;
    if (visca.proto != "tcp") visca.proto = "udp";
    if (visca.port <= 0 || visca.port > 65535) visca.port = (visca.proto == "tcp" ? 5678 : 52381);
}

void AppConfig::merge_from(const Json& j, bool allow_auth) {
    if (!j.is_obj()) return;
    if (j.has("sdr_ip"))          sdr_ip          = trim_str(j.get("sdr_ip").as_str());
    if (allow_auth && j.has("sdr_token")) sdr_token = j.get("sdr_token").as_str();
    if (allow_auth && j.has("sdr_user"))  sdr_user  = j.get("sdr_user").as_str();
    if (j.has("video_dev"))       video_dev       = j.get("video_dev").as_str();
    if (j.has("audio_dev"))       audio_dev       = j.get("audio_dev").as_str();
    if (j.has("width"))           width           = j.get("width").as_int(width);
    if (j.has("height"))          height          = j.get("height").as_int(height);
    if (j.has("fps"))             fps             = j.get("fps").as_str(fps);
    if (j.has("profile"))         profile         = j.get("profile").as_str(profile);
    if (j.has("encoder"))         encoder         = j.get("encoder").as_str(encoder);
    if (j.has("bw_mhz"))          bw_mhz          = j.get("bw_mhz").as_num(bw_mhz);
    if (j.has("fec_rate"))        fec_rate        = j.get("fec_rate").as_str(fec_rate);
    if (j.has("gi_sel"))          gi_sel          = j.get("gi_sel").as_int(gi_sel);
    if (j.has("modulation"))      modulation      = j.get("modulation").as_str(modulation);
    if (j.has("tx_freq_mhz"))     tx_freq_mhz     = j.get("tx_freq_mhz").as_num(tx_freq_mhz);
    if (j.has("tx_rf_port"))      tx_rf_port      = j.get("tx_rf_port").as_int(tx_rf_port);
    if (j.has("rx_rf_port"))      rx_rf_port      = j.get("rx_rf_port").as_int(rx_rf_port);
    if (j.has("transport"))       transport       = j.get("transport").as_str(transport);
    if (j.has("vbitrate_kbps"))   vbitrate_kbps   = j.get("vbitrate_kbps").as_int(vbitrate_kbps);
    if (j.has("abitrate_kbps"))   abitrate_kbps   = j.get("abitrate_kbps").as_int(abitrate_kbps);
    if (j.has("audio_denoise"))   audio_denoise   = j.get("audio_denoise").as_bool(audio_denoise);
    if (j.has("audio_dynrange"))  audio_dynrange  = j.get("audio_dynrange").as_bool(audio_dynrange);
    if (j.has("arm_sdr_tx"))      arm_sdr_tx      = j.get("arm_sdr_tx").as_bool(arm_sdr_tx);
    if (j.has("preview_pct"))     preview_pct     = j.get("preview_pct").as_int(preview_pct);
    if (j.has("latency_overlay")) latency_overlay = j.get("latency_overlay").as_bool(latency_overlay);
    if (j.has("rx_low_latency"))  rx_low_latency  = j.get("rx_low_latency").as_bool(rx_low_latency);
    if (j.has("debug_log"))       debug_log       = j.get("debug_log").as_bool(debug_log);
    if (j.has("debug_log_dir"))   debug_log_dir   = trim_str(j.get("debug_log_dir").as_str());
    if (j.has("visca") && j.get("visca").is_obj()) {
        const Json& vj = j.get("visca");
        if (vj.has("enabled")) visca.enabled = vj.get("enabled").as_bool(visca.enabled);
        if (vj.has("host"))    visca.host    = trim_str(vj.get("host").as_str());
        if (vj.has("port"))    visca.port    = vj.get("port").as_int(visca.port);
        if (vj.has("proto"))   visca.proto   = vj.get("proto").as_str(visca.proto);
    }
    normalize();
}

Json AppConfig::to_json(bool include_token) const {
    Json j = Json::object();
    j["sdr_ip"]          = sdr_ip;
    if (include_token) j["sdr_token"] = sdr_token;
    j["has_sdr_token"]   = !sdr_token.empty();
    j["sdr_user"]        = sdr_user;
    j["video_dev"]       = video_dev;
    j["audio_dev"]       = audio_dev;
    j["width"]           = width;
    j["height"]          = height;
    j["fps"]             = fps;
    j["profile"]         = profile;
    j["encoder"]         = encoder;
    j["channel"]         = channel;
    j["bw_mhz"]          = bw_mhz;
    j["fec_rate"]        = fec_rate;
    j["gi_sel"]          = gi_sel;
    j["modulation"]      = modulation;
    j["tx_freq_mhz"]     = tx_freq_mhz;
    j["tx_rf_port"]      = tx_rf_port;
    j["rx_rf_port"]      = rx_rf_port;
    j["transport"]       = transport;
    j["vbitrate_kbps"]   = vbitrate_kbps;
    j["abitrate_kbps"]   = abitrate_kbps;
    j["audio_denoise"]   = audio_denoise;
    j["audio_dynrange"]  = audio_dynrange;
    j["arm_sdr_tx"]      = arm_sdr_tx;
    j["preview_pct"]     = preview_pct;
    j["latency_overlay"] = latency_overlay;
    j["rx_low_latency"]  = rx_low_latency;
    j["debug_log"]       = debug_log;
    j["debug_log_dir"]   = debug_log_dir;
    Json vj = Json::object();
    vj["enabled"] = visca.enabled;
    vj["host"]    = visca.host;
    vj["port"]    = visca.port;
    vj["proto"]   = visca.proto;
    j["visca"] = std::move(vj);
    return j;
}

AppConfig load_saved_config() {
    AppConfig cfg;
    std::ifstream ifs(plat::config_path());
    if (ifs) {
        std::stringstream ss;
        ss << ifs.rdbuf();
        Json j;
        if (Json::parse(ss.str(), j)) cfg.merge_from(j, true);
    }
    cfg.normalize();
    return cfg;
}

void save_config(const AppConfig& cfg) {
    std::filesystem::path p(plat::config_path());
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::filesystem::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << cfg.to_json(true).dump(2) << "\n";
        ofs.flush();
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (ofs) ofs << cfg.to_json(true).dump(2) << "\n";
        std::filesystem::remove(tmp, ec);
    }
}

DeviceList detect_devices() {
    DeviceList dl;
    dl.audios.push_back({ "none", "No Audio (Silent AAC Track)" });

#ifdef __linux__
    dl.os_name = "Linux";
    dl.backend = "Linux V4L2 + Pulse/ALSA";
    // Direct V4L2 video detection via ioctl (zero subprocess overhead!)
    for (int i = 0; i < 16; ++i) {
        std::string dev = "/dev/video" + std::to_string(i);
        int fd = open(dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        v4l2_capability cap{};
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            uint32_t dc = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            if (dc & V4L2_CAP_VIDEO_CAPTURE) {
                bool has_mjpg = false;
                v4l2_fmtdesc fdsc{};
                fdsc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                for (fdsc.index = 0; ioctl(fd, VIDIOC_ENUM_FMT, &fdsc) == 0; ++fdsc.index) {
                    if (fdsc.pixelformat == V4L2_PIX_FMT_MJPEG) { has_mjpg = true; break; }
                }
                std::string card(reinterpret_cast<const char*>(cap.card));
                if (card.empty()) card = "Camera " + dev;
                dl.videos.push_back({ dev, card + " (" + dev + ")", has_mjpg });
            }
        }
        close(fd);
    }
    // PulseAudio / PipeWire sources with human-readable descriptions
    if (!plat::which_exe("pactl").empty()) {
        auto r = plat::run_cmd_capture({ "pactl", "list", "sources" }, 2000);
        if (r.rc == 0 && !trim_str(r.out).empty()) {
            dl.audios.push_back({ "pulse:default", "System Default Microphone (Pulse/PipeWire)" });
            std::string cur_name, cur_desc;
            auto flush = [&]() {
                if (!cur_name.empty() && cur_name.find(".monitor") == std::string::npos) {
                    dl.audios.push_back({ "pulse:" + cur_name, "Mic: " + (cur_desc.empty() ? cur_name : cur_desc) });
                }
            };
            for (const auto& raw : split_lines(r.out)) {
                std::string s = trim_str(raw);
                if (s.rfind("Source #", 0) == 0)      { flush(); cur_name.clear(); cur_desc.clear(); }
                else if (s.rfind("Name:", 0) == 0)    { cur_name = trim_str(s.substr(5)); }
                else if (s.rfind("Description:", 0) == 0) { cur_desc = trim_str(s.substr(12)); }
            }
            flush();
        }
    }
    // ALSA hardware capture cards (zero-regex parser)
    if (!plat::which_exe("arecord").empty()) {
        auto r = plat::run_cmd_capture({ "arecord", "-l" }, 2000);
        if (r.rc == 0) {
            for (const auto& line : split_lines(r.out)) {
                if (line.rfind("card ", 0) != 0) continue;
                size_t col1 = line.find(':', 5);
                if (col1 == std::string::npos) continue;
                size_t lb1 = line.find('[', col1), rb1 = (lb1 != std::string::npos) ? line.find(']', lb1) : std::string::npos;
                size_t devp = (rb1 != std::string::npos) ? line.find("device ", rb1) : std::string::npos;
                size_t col2 = (devp != std::string::npos) ? line.find(':', devp + 7) : std::string::npos;
                size_t lb2 = (col2 != std::string::npos) ? line.find('[', col2) : std::string::npos;
                size_t rb2 = (lb2 != std::string::npos) ? line.find(']', lb2) : std::string::npos;
                if (rb2 == std::string::npos) continue;
                std::string cnum = trim_str(line.substr(5, col1 - 5));
                std::string cname = trim_str(line.substr(lb1 + 1, rb1 - lb1 - 1));
                std::string dnum = trim_str(line.substr(devp + 7, col2 - (devp + 7)));
                std::string dname = trim_str(line.substr(lb2 + 1, rb2 - lb2 - 1));
                dl.audios.push_back({
                    "alsa:plughw:" + cnum + "," + dnum,
                    "ALSA: " + cname + " — " + dname + " (hw:" + cnum + "," + dnum + ")"
                });
            }
        }
    }
#elif defined(_WIN32)
    dl.os_name = "Windows";
    dl.backend = "Windows DirectShow";
    if (!plat::which_exe("ffmpeg").empty()) {
        auto r = plat::run_cmd_capture({ "ffmpeg", "-hide_banner", "-list_devices", "true", "-f", "dshow", "-i", "dummy" }, 8000);
        std::string section;
        std::set<std::string> seen_v, seen_a;
        for (const auto& line : split_lines(r.err)) {
            if (line.find("Alternative name") != std::string::npos) continue;
            if (line.find("DirectShow video devices") != std::string::npos) { section = "video"; continue; }
            if (line.find("DirectShow audio devices") != std::string::npos) { section = "audio"; continue; }
            size_t q1 = line.find('"');
            if (q1 == std::string::npos) continue;
            size_t q2 = line.find('"', q1 + 1);
            if (q2 == std::string::npos || q2 == q1 + 1) continue;
            std::string name = line.substr(q1 + 1, q2 - q1 - 1);
            std::vector<std::string> kinds;
            size_t lp = line.find('(', q2 + 1);
            size_t rp = (lp != std::string::npos) ? line.find(')', lp + 1) : std::string::npos;
            if (rp != std::string::npos) {
                std::string tags = lower_str(line.substr(lp + 1, rp - lp - 1));
                if (tags.find("video") != std::string::npos) kinds.push_back("video");
                if (tags.find("audio") != std::string::npos) kinds.push_back("audio");
            } else if (section == "video" || section == "audio") {
                kinds.push_back(section);
            }
            for (const auto& k : kinds) {
                if (k == "video" && seen_v.insert(name).second) {
                    auto po = plat::run_cmd_capture({ "ffmpeg", "-hide_banner", "-list_options", "true", "-f", "dshow", "-i", "video=" + name }, 4000);
                    bool mjpg = (lower_str(po.err).find("vcodec=mjpeg") != std::string::npos);
                    dl.videos.push_back({ name, name, mjpg });
                } else if (k == "audio" && seen_a.insert(name).second) {
                    dl.audios.push_back({ "dshow:" + name, name });
                }
            }
        }
        auto is_virt = [](const std::string& s) {
            std::string sl = lower_str(s);
            for (const char* k : { "droidcam", "virtual", "snap camera", "manycam", "ndi ", "screen" }) {
                if (sl.find(k) != std::string::npos) return true;
            }
            return false;
        };
        std::stable_sort(dl.videos.begin(), dl.videos.end(), [&](const VideoDev& a, const VideoDev& b) {
            bool va = is_virt(a.label), vb = is_virt(b.label);
            if (va != vb) return !va;
            bool oa = lower_str(a.label).find("obsbot") != std::string::npos;
            bool ob = lower_str(b.label).find("obsbot") != std::string::npos;
            return oa && !ob;
        });
    }
#elif defined(__APPLE__)
    dl.os_name = "Darwin";
    dl.backend = "macOS AVFoundation";
    if (!plat::which_exe("ffmpeg").empty()) {
        auto r = plat::run_cmd_capture({ "ffmpeg", "-hide_banner", "-list_devices", "true", "-f", "avfoundation", "-i", "" }, 6000);
        std::string mode;
        for (const auto& line : split_lines(r.err)) {
            if (line.find("AVFoundation video devices") != std::string::npos) { mode = "video"; continue; }
            if (line.find("AVFoundation audio devices") != std::string::npos) { mode = "audio"; continue; }
            // Match last "[<digits>] <label>"
            size_t rb = line.rfind(']');
            if (rb == std::string::npos || rb == 0) continue;
            size_t lb = line.rfind('[', rb);
            if (lb == std::string::npos || lb + 1 >= rb) continue;
            std::string idx = line.substr(lb + 1, rb - lb - 1);
            bool all_digits = true;
            for (char c : idx) if (c < '0' || c > '9') { all_digits = false; break; }
            if (!all_digits) continue;
            std::string lbl = trim_str(line.substr(rb + 1));
            if (lbl.empty()) continue;
            if (mode == "video" && lower_str(lbl).find("capture screen") == std::string::npos)
                dl.videos.push_back({ idx, lbl, false });
            else if (mode == "audio")
                dl.audios.push_back({ "avf:" + idx, lbl });
        }
    }
#endif
    return dl;
}

// =========================================================================
// CamEngine
// =========================================================================
CamEngine::CamEngine(const AppConfig& initial_cfg, const std::string& logs_dir)
    : cfg(initial_cfg), logs_dir_(initial_cfg.debug_log_dir.empty() ? logs_dir : initial_cfg.debug_log_dir),
      log_to_disk_(initial_cfg.debug_log) {
    std::string td = plat::temp_dir();
    clock_file_ = (std::filesystem::path(td) / "dvbt_cam_clock.txt").string();
    bar_file_   = (std::filesystem::path(td) / "dvbt_cam_bar.txt").string();
    ping_file_  = (std::filesystem::path(td) / "dvbt_cam_ping.txt").string();

    auto ms_now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    boot_id = std::to_string(ms_now);

    ffmpeg_ok_ = !plat::which_exe("ffmpeg").empty();

    // Run independent startup probes concurrently (cuts cold-start time ~2x)
    std::thread t_dev([&]() { devices = detect_devices(); });
    std::thread t_tqs([&]() {
        if (!ffmpeg_ok_) return;
        auto r = plat::run_cmd_capture({
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-thread_queue_size", "64", "-f", "lavfi", "-i", "color=c=black:s=64x64:d=0.01",
            "-f", "null", "-"
        }, 4000);
        input_tqs_ok_ = (r.rc == 0);
    });
    std::thread t_gpu([&]() {
        if (!plat::which_exe("nvidia-smi").empty()) {
            auto g = plat::run_cmd_capture({ "nvidia-smi", "--query-gpu=name", "--format=csv,noheader" }, 3000);
            if (g.rc == 0 && !trim_str(g.out).empty()) {
                gpu_name_ = trim_str(split_lines(g.out)[0]);
            }
        }
        if (!ffmpeg_ok_) return;
#ifdef __APPLE__
        auto r = plat::run_cmd_capture({
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "color=c=black:s=256x144:r=30:d=0.1",
            "-c:v", "h264_videotoolbox", "-f", "null", "-"
        }, 5000);
        vt_ok_ = (r.rc == 0);
        if (vt_ok_ && gpu_name_.empty()) gpu_name_ = "Apple VideoToolbox";
#else
        const std::vector<std::vector<std::string>> cands = {
            {"-cbr", "true", "-strict_gop", "1"},
            {"-cbr", "true"},
            {"-strict_gop", "1"},
            {}
        };
        for (const auto& extra : cands) {
            std::vector<std::string> cmd = {
                "ffmpeg", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "color=c=black:s=1920x1080:r=30:d=0.1",
                "-c:v", "h264_nvenc", "-profile:v", "baseline", "-level:v", "4.0",
                "-preset", "p1", "-tune", "ull", "-rc", "cbr"
            };
            cmd.insert(cmd.end(), extra.begin(), extra.end());
            cmd.insert(cmd.end(), {
                "-zerolatency", "1", "-delay", "0", "-bf", "0", "-no-scenecut", "1", "-aud", "1",
                "-b:v", "1350k", "-minrate", "1350k", "-maxrate", "1350k", "-bufsize", "270k",
                "-f", "null", "-"
            });
            auto r = plat::run_cmd_capture(cmd, 6000);
            if (r.rc == 0) {
                nvenc_ok_ = true;
                nvenc_extra_ = extra;
                nvenc_probe_err_.clear();
                break;
            }
            nvenc_probe_err_ = trim_str(r.err);
        }
#endif
    });
    t_dev.join();
    t_tqs.join();
    t_gpu.join();

    reconcile_devices_locked();
    atomic_write(clock_file_, "TX 0000-00-00 00:00:00.000", 26);
    atomic_write(bar_file_, encode_optical_bar(), 54);
    atomic_write(ping_file_, "    ", 4);
    overlay_thread_ = std::thread(&CamEngine::overlay_clock_loop, this);

    log_event("INIT", "native_cpp=true os=" + devices.os_name +
              " gpu=" + (gpu_name_.empty() ? "none" : gpu_name_) +
              " nvenc_ok=" + (nvenc_ok_ ? "true" : "false") +
              " input_tqs=" + (input_tqs_ok_ ? "true" : "false") +
              " videos=" + std::to_string(devices.videos.size()) +
              " audios=" + std::to_string(devices.audios.size() > 0 ? devices.audios.size() - 1 : 0));
}

CamEngine::~CamEngine() {
    stop_bg_ = true;
    overlay_cv_.notify_all();
    stop();
    if (overlay_thread_.joinable()) overlay_thread_.join();
}

void CamEngine::reconcile_devices_locked() {
    bool vfound = false;
    for (const auto& v : devices.videos) if (v.id == cfg.video_dev) { vfound = true; break; }
    if (!vfound) cfg.video_dev = devices.videos.empty() ? "" : devices.videos[0].id;

    bool afound = false;
    for (const auto& a : devices.audios) if (a.id == cfg.audio_dev) { afound = true; break; }
    if (!afound) cfg.audio_dev = (devices.audios.size() > 1) ? devices.audios[1].id : "none";
}

DeviceList CamEngine::refresh_devices() {
    auto d = detect_devices();
    std::lock_guard<std::mutex> lk(mu);
    devices = d;
    reconcile_devices_locked();
    return devices;
}

void CamEngine::atomic_write(const std::string& path, const std::string& text, size_t fixed_bytes) {
    std::string out = text;
    if (fixed_bytes > 0) {
        if (out.size() < fixed_bytes) out.append(fixed_bytes - out.size(), ' ');
        else if (out.size() > fixed_bytes) out.resize(fixed_bytes);
    }
#ifdef _WIN32
    // On Windows, write in-place with FILE_SHARE_READ|WRITE and NEVER truncate to 0 bytes,
    // so FFmpeg's drawtext reload=1 never maps an empty/locked file!
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
        if (fixed_bytes == 0) SetEndOfFile(h);
        CloseHandle(h);
    }
#else
    std::string tmp = path + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (ofs) ofs.write(out.data(), static_cast<std::streamsize>(out.size()));
    }
    std::rename(tmp.c_str(), path.c_str());
#endif
}

void CamEngine::overlay_clock_loop() {
    bool prev_ping = false;
    while (!stop_bg_.load()) {
        bool need = false;
        bool ping_on = false;
        {
            std::unique_lock<std::mutex> lk(mu);
            overlay_cv_.wait(lk, [&]() {
                return stop_bg_.load() || (mode == "streaming" && cfg.latency_overlay);
            });
            if (stop_bg_.load()) break;
            need = (mode == "streaming" && cfg.latency_overlay);
            ping_on = (std::chrono::steady_clock::now() < ping_until_);
        }
        if (need) {
            atomic_write(clock_file_, "TX " + now_ymd_hms_ms(), 26);
            atomic_write(bar_file_, encode_optical_bar(), 54);
            if (ping_on != prev_ping) {
                atomic_write(ping_file_, ping_on ? "PING" : "    ", 4);
                prev_ping = ping_on;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        } else if (prev_ping) {
            atomic_write(ping_file_, "    ", 4);
            prev_ping = false;
        }
    }
}

int64_t CamEngine::trigger_ping() {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    {
        std::lock_guard<std::mutex> lk(mu);
        last_ping_sent_ms_ = ms;
        ping_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(550);
    }
    overlay_cv_.notify_all();
    atomic_write(ping_file_, "PING", 4);
    return ms;
}

void CamEngine::add_ping_result(const Json& body) {
    std::lock_guard<std::mutex> lk(mu);
    Json entry = Json::object();
    entry["time"]        = now_hms();
    entry["total_ms"]    = body.get("total_ms");
    entry["rx_buf_ms"]   = body.get("rx_buf_ms");
    entry["rf_chain_ms"] = body.get("rf_chain_ms");
    ping_history_.push_back(std::move(entry));
    while (ping_history_.size() > 30) ping_history_.pop_front();
}

void CamEngine::sync_log_config(bool enabled, const std::string& dir) {
    std::lock_guard<std::mutex> lk(log_mu_);
    log_to_disk_ = enabled;
    logs_dir_ = trim_str(dir);
}

void CamEngine::log_event(const std::string& cat, const std::string& msg) {
    std::string line = "[" + now_ymd_hms_ms() + "] [" + cat + "] " + msg;
    std::lock_guard<std::mutex> lk(log_mu_);
    live_log_.push_back(line);
    while (live_log_.size() > 250) live_log_.pop_front();
    if (log_to_disk_ && !logs_dir_.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(logs_dir_, ec);
        std::string lp = (std::filesystem::path(logs_dir_) / "dvbt_cam_live.log").string();
        std::ofstream ofs(lp, std::ios::app);
        if (ofs) ofs << line << "\n";
    }
}

void CamEngine::clear_live_log() {
    std::lock_guard<std::mutex> lk(log_mu_);
    live_log_.clear();
}

std::shared_ptr<plat::ChildProc> CamEngine::detach_proc_locked() {
    auto p = proc_;
    proc_.reset();
    mode = "idle";
    return p;
}

void CamEngine::stop() {
    std::shared_ptr<plat::ChildProc> old_p;
    {
        std::lock_guard<std::mutex> lk(mu);
        old_p = detach_proc_locked();
        stats_line_.clear();
    }
    // Always wait for ffmpeg exit OUTSIDE mu so read_stderr_loop & /api/status never deadlock!
    if (old_p && old_p->valid()) {
        old_p->stop_graceful(1500);
    }
}

std::pair<std::vector<std::string>, std::string> CamEngine::build_capture_inputs_locked(bool with_audio) {
    int w = std::max(160, std::min(3840, cfg.width));
    int h = std::max(120, std::min(2160, cfg.height));
    std::string cap_fps = (cfg.fps == "29.97" || cfg.fps == "30") ? "30" : cfg.fps;
    bool use_mjpeg = true;
    for (const auto& v : devices.videos) {
        if (v.id == cfg.video_dev) { use_mjpeg = v.mjpeg; break; }
    }
    int cap_w = w, cap_h = h;
    if (use_mjpeg && !((cap_w == 1920 && cap_h == 1080) || (cap_w == 1280 && cap_h == 720))) {
        if (w > 1280 || h > 720) { cap_w = 1920; cap_h = 1080; }
        else { cap_w = 1280; cap_h = 720; }
    }

    std::vector<std::string> args = {
        "ffmpeg", "-hide_banner", "-loglevel", "warning", "-stats",
        "-fflags", "+nobuffer+genpts+discardcorrupt", "-flags", "low_delay",
        "-err_detect", "ignore_err",
        "-probesize", "1M", "-analyzeduration", "150000"
    };
    auto add_tqs = [&]() {
        if (input_tqs_ok_) { args.push_back("-thread_queue_size"); args.push_back("64"); }
    };
    std::string sz = std::to_string(cap_w) + "x" + std::to_string(cap_h);
    std::string audio_map = "1:a:0";

#ifdef __linux__
    add_tqs();
    args.insert(args.end(), { "-f", "v4l2" });
    if (use_mjpeg) args.insert(args.end(), { "-input_format", "mjpeg" });
    args.insert(args.end(), { "-video_size", sz, "-framerate", cap_fps, "-i", cfg.video_dev });
    if (with_audio) {
        if (cfg.audio_dev.rfind("pulse:", 0) == 0) {
            add_tqs();
            args.insert(args.end(), { "-f", "pulse", "-ar", "48000", "-ac", "2", "-i", cfg.audio_dev.substr(6) });
        } else if (cfg.audio_dev.rfind("alsa:", 0) == 0) {
            add_tqs();
            args.insert(args.end(), { "-f", "alsa", "-ar", "48000", "-ac", "2", "-i", cfg.audio_dev.substr(5) });
        } else {
            args.insert(args.end(), { "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000" });
        }
    }
#elif defined(_WIN32)
    add_tqs();
    args.insert(args.end(), { "-f", "dshow" });
    if (use_mjpeg) args.insert(args.end(), { "-vcodec", "mjpeg" });
    args.insert(args.end(), { "-video_size", sz, "-framerate", cap_fps, "-rtbufsize", "100M", "-i", "video=" + cfg.video_dev });
    if (with_audio) {
        if (cfg.audio_dev.rfind("dshow:", 0) == 0) {
            add_tqs();
            args.insert(args.end(), { "-f", "dshow", "-audio_buffer_size", "20", "-i", "audio=" + cfg.audio_dev.substr(6) });
        } else {
            args.insert(args.end(), { "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000" });
        }
    }
#elif defined(__APPLE__)
    std::string av_a = (with_audio && cfg.audio_dev.rfind("avf:", 0) == 0) ? cfg.audio_dev.substr(4) : "none";
    add_tqs();
    args.insert(args.end(), { "-f", "avfoundation", "-pixel_format", "nv12",
                              "-video_size", sz, "-framerate", cap_fps, "-i", cfg.video_dev + ":" + av_a });
    if (with_audio) {
        if (av_a != "none") audio_map = "0:a:0";
        else args.insert(args.end(), { "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000" });
    }
#endif
    return { args, audio_map };
}

bool CamEngine::start_preview(const Json* override_cfg) {
    std::shared_ptr<plat::ChildProc> old_p;
    std::string vdev;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (override_cfg && override_cfg->get("auto").as_bool() &&
            (mode == "streaming" || mode == "preview") && proc_ && !proc_->exited.load()) {
            return true;
        }
        if (override_cfg) { cfg.merge_from(*override_cfg, false); save_config(cfg); }
        if (cfg.video_dev.empty()) { last_error = "No USB webcam selected or detected."; return false; }
        old_p = detach_proc_locked();
        last_error.clear();
        vdev = cfg.video_dev;
    }
    if (old_p && old_p->valid()) old_p->stop_graceful(1200);
    camctrl::ensure_awake(vdev);
    std::lock_guard<std::mutex> lk(mu);
    auto [cmd, _] = build_capture_inputs_locked(false);
    cmd.insert(cmd.end(), {
        "-vf", "scale=640:-2", "-r", "20",
        "-c:v", "mjpeg", "-q:v", "7", "-flush_packets", "1",
        "-f", "image2pipe", "pipe:1"
    });
    return spawn_locked(cmd, "preview");
}

bool CamEngine::start_stream(const Json* override_cfg, bool force_sw) {
    std::shared_ptr<plat::ChildProc> old_p;
    std::string vdev;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (override_cfg) { cfg.merge_from(*override_cfg, false); save_config(cfg); }
        if (cfg.sdr_ip.empty() || !is_safe_host(cfg.sdr_ip)) {
            last_error = "Enter a valid LibreSDR IP address first."; return false;
        }
        if (cfg.video_dev.empty()) { last_error = "No USB webcam selected or detected."; return false; }
        old_p = detach_proc_locked();
        last_error.clear();
        vdev = cfg.video_dev;
    }
    if (old_p && old_p->valid()) old_p->stop_graceful(1200);
    camctrl::ensure_awake(vdev);

    std::lock_guard<std::mutex> lk(mu);

    int muxrate = dvbt_muxrate_bps(cfg.bw_mhz, cfg.fec_rate, cfg.gi_sel, cfg.modulation);
    int vb = std::max(250, std::min(24000, cfg.vbitrate_kbps));
    int ab = std::max(32, std::min(320, cfg.abitrate_kbps));
    std::string h264_lvl = (vb > 14000) ? "4.1" : "4.0";
    bool is_ntsc30 = (cfg.fps == "30" || cfg.fps == "29.97");
    double fps_val = is_ntsc30 ? (30000.0 / 1001.0) : std::max(5.0, std::strtod(cfg.fps.c_str(), nullptr));
    int gop = std::max(12, static_cast<int>(std::llround(fps_val)));
    bool is_low_lat = (cfg.profile == "low_latency");

    bool use_nvenc = (!force_sw) && ((cfg.encoder == "nvenc") || (cfg.encoder == "auto" && nvenc_ok_));
    bool use_vt    = (!force_sw) && ((cfg.encoder == "videotoolbox") || (cfg.encoder == "auto" && !use_nvenc && vt_ok_));
    stream_used_nvenc_ = use_nvenc;
    if (!force_sw) stream_fallback_tried_ = false;
    stream_got_frames_ = 0;

    int buf_kbps = std::max(250, static_cast<int>(std::llround(vb * (is_low_lat ? 0.25 : 0.40))));
    std::vector<std::string> vcodec_args;
    if (use_nvenc) {
        std::string nv_preset = is_low_lat ? "p1" : "p4";
        active_encoder_ = "NVENC (" + (gpu_name_.empty() ? "GPU" : gpu_name_) + " · " + nv_preset + ")";
        vcodec_args = {
            "-c:v", "h264_nvenc", "-profile:v", "baseline", "-level:v", h264_lvl,
            "-preset", nv_preset, "-tune", "ull", "-rc", "cbr"
        };
        vcodec_args.insert(vcodec_args.end(), nvenc_extra_.begin(), nvenc_extra_.end());
        vcodec_args.insert(vcodec_args.end(), {
            "-zerolatency", "1", "-delay", "0", "-bf", "0", "-g", std::to_string(gop),
            "-no-scenecut", "1", "-aud", "1",
            "-b:v", std::to_string(vb) + "k", "-minrate", std::to_string(vb) + "k",
            "-maxrate", std::to_string(vb) + "k", "-bufsize", std::to_string(buf_kbps) + "k"
        });
    } else if (use_vt) {
        active_encoder_ = "Apple VideoToolbox (GPU)";
        vcodec_args = {
            "-c:v", "h264_videotoolbox", "-profile:v", "baseline", "-level:v", h264_lvl,
            "-realtime", "true", "-allow_sw", "true", "-bf", "0", "-g", std::to_string(gop),
            "-b:v", std::to_string(vb) + "k", "-maxrate", std::to_string(vb) + "k",
            "-bufsize", std::to_string(buf_kbps) + "k"
        };
    } else {
        std::string preset = is_low_lat ? "ultrafast" : "veryfast";
        int ncpu = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
        int threads = is_low_lat ? std::min(6, std::max(2, ncpu / 4)) : std::min(8, std::max(4, ncpu / 3));
        int lookahead = is_low_lat ? 0 : 6;
        active_encoder_ = "x264 (CPU · " + preset + " · " + std::to_string(threads) + "T)";
        std::string x264p = "nal-hrd=cbr:force-cfr=1:pic-struct=1:aud=1:slices=1:sliced-threads=0:"
            "threads=" + std::to_string(threads) + ":sync-lookahead=0:bframes=0:rc-lookahead=" + std::to_string(lookahead) +
            ":keyint=" + std::to_string(gop) + ":min-keyint=" + std::to_string(gop) + ":scenecut=0:"
            "vbv-maxrate=" + std::to_string(vb) + ":vbv-bufsize=" + std::to_string(buf_kbps) + ":repeat-headers=1";
        vcodec_args = {
            "-c:v", "libx264", "-profile:v", "baseline", "-level:v", h264_lvl,
            "-preset", preset, "-threads", std::to_string(threads),
            "-b:v", std::to_string(vb) + "k", "-minrate", std::to_string(vb) + "k",
            "-maxrate", std::to_string(vb) + "k", "-bufsize", std::to_string(buf_kbps) + "k",
            "-x264-params", x264p
        };
    }

    std::string out_fps = is_ntsc30 ? "30000/1001" : cfg.fps;
    std::string bsf_v   = is_ntsc30
        ? "h264_metadata=tick_rate=60000/1001:fixed_frame_rate_flag=1"
        : "h264_metadata=fixed_frame_rate_flag=1";
    std::string dest_url = (cfg.transport == "tcp")
        ? ("tcp://" + cfg.sdr_ip + ":9002")
        : ("udp://" + cfg.sdr_ip + ":5000?pkt_size=1316&buffer_size=524288&overrun_nonfatal=1");

    auto [cmd, audio_map] = build_capture_inputs_locked(true);

    std::string overlay_chain;
    if (cfg.latency_overlay) {
        std::string chosen_font, font_arg;
        const char* wdir = std::getenv("WINDIR");
        std::string windir = wdir ? std::string(wdir) : "C:/Windows";
        for (char& c : windir) if (c == '\\') c = '/';
        const std::vector<std::string> fonts = {
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationMono-Bold.ttf",
            windir + "/Fonts/consolab.ttf",
            windir + "/Fonts/lucon.ttf",
            "/System/Library/Fonts/Menlo.ttc"
        };
        for (const auto& fp : fonts) {
            std::error_code ec;
            if (std::filesystem::exists(fp, ec)) {
                chosen_font = fp;
                font_arg = "fontfile='" + ff_filter_path(fp) + "':";
                break;
            }
        }
        int tx_fs = std::max(16, static_cast<int>(std::llround(cfg.height * 0.032)));
        int tx_pad = std::max(6, static_cast<int>(std::llround(cfg.height * 0.011)));
        int tx_y = static_cast<int>(std::llround(cfg.height * 0.066));
        int bar_fs = std::max(14, static_cast<int>(std::llround(cfg.height * 0.024)));
        int bar_y = tx_y + tx_fs + tx_pad * 2 + 2;
        double adv = (lower_str(chosen_font).find("consola") != std::string::npos) ? 0.550 : 0.602;
        int cell_w = std::max(8, static_cast<int>(std::llround(bar_fs * adv)));
        int bar_px_w = static_cast<int>(std::llround(18 * bar_fs * adv));
        int bar_h = std::max(12, bar_fs);
        int mag_x = cfg.width - cell_w;
        int txt_x = mag_x - bar_px_w;
        int cyn_x = std::max(0, txt_x - cell_w);
        overlay_chain =
            ",drawtext=" + font_arg + "textfile='" + ff_filter_path(clock_file_) + "':reload=1:x=w-tw-" + std::to_string(tx_pad) +
            ":y=" + std::to_string(tx_y) + ":fontsize=" + std::to_string(tx_fs) + ":fontcolor=0xEBEBEB@0.96:box=1:boxcolor=black@0.50:boxborderw=" + std::to_string(tx_pad) +
            ",drawbox=x=" + std::to_string(cyn_x) + ":y=" + std::to_string(bar_y) + ":w=" + std::to_string(cfg.width - cyn_x) + ":h=" + std::to_string(bar_h) + ":color=black@1.0:t=fill" +
            ",drawtext=" + font_arg + "textfile='" + ff_filter_path(bar_file_) + "':reload=1:x=" + std::to_string(txt_x) + ":y=" + std::to_string(bar_y) + ":fontsize=" + std::to_string(bar_fs) + ":fontcolor=white@1.0:box=0" +
            ",drawbox=x=" + std::to_string(cyn_x) + ":y=" + std::to_string(bar_y) + ":w=" + std::to_string(cell_w) + ":h=" + std::to_string(bar_h) + ":color=0x00FFFF@1.0:t=fill" +
            ",drawbox=x=" + std::to_string(mag_x) + ":y=" + std::to_string(bar_y) + ":w=" + std::to_string(cell_w) + ":h=" + std::to_string(bar_h) + ":color=0xFF00FF@1.0:t=fill" +
            ",drawtext=" + font_arg + "textfile='" + ff_filter_path(ping_file_) + "':reload=1:x=w-tw-12:y=" + std::to_string(bar_y + bar_h + 6) + ":fontsize=" + std::to_string(tx_fs) + ":fontcolor=0x00FF00:box=1:boxcolor=0x00FF00@1.0:boxborderw=8";
    }

    std::string fc = "[0:v]fps=" + out_fps + ",scale=" + std::to_string(cfg.width) + ":" + std::to_string(cfg.height) +
                     ",format=yuv420p" + overlay_chain + ",split=2[vtx][vp0];[vp0]fps=15,scale=640:-2[vprev]";

    cmd.insert(cmd.end(), { "-filter_complex", fc, "-map", "[vtx]", "-map", audio_map });
    cmd.insert(cmd.end(), vcodec_args.begin(), vcodec_args.end());
    cmd.insert(cmd.end(), { "-bsf:v", bsf_v });
    if (cfg.audio_dev != "none" && (cfg.audio_denoise || cfg.audio_dynrange)) {
        std::string af;
        if (cfg.audio_denoise) af += "highpass=f=80,afftdn=nf=-25:tn=1";
        if (cfg.audio_dynrange) {
            if (!af.empty()) af += ",";
            af += "acompressor=threshold=-18dB:ratio=3:attack=5:release=120:makeup=4dB,alimiter=limit=-1.5dB:attack=5:release=50:level=false";
        }
        cmd.insert(cmd.end(), { "-af", af });
    }
    cmd.insert(cmd.end(), {
        "-c:a", "aac", "-b:a", std::to_string(ab) + "k", "-ar", "48000", "-ac", "2",
        "-flush_packets", "1",
        "-muxdelay", "0.25", "-muxpreload", "0.25", "-max_interleave_delta", "50000",
        "-f", "mpegts", "-mpegts_flags", "+resend_headers",
        "-mpegts_transport_stream_id", "435", "-mpegts_original_network_id", "435",
        "-mpegts_service_id", "435", "-mpegts_pmt_start_pid", "0x0640", "-mpegts_start_pid", "0x0641",
        "-muxrate", std::to_string(muxrate),
        "-pcr_period", "20", "-pat_period", "0.08", "-sdt_period", "0.20",
        dest_url,
        "-map", "[vprev]", "-c:v", "mjpeg", "-q:v", "8", "-flush_packets", "1",
        "-f", "image2pipe", "pipe:1"
    });
    return spawn_locked(cmd, "streaming");
}

bool CamEngine::spawn_locked(const std::vector<std::string>& cmd, const std::string& new_mode) {
    cmd_str_.clear();
    for (size_t i = 0; i < cmd.size(); ++i) { if (i) cmd_str_.push_back(' '); cmd_str_ += cmd[i]; }
    log_event("SPAWN", "mode=" + new_mode + " enc=" + (active_encoder_.empty() ? "mjpeg" : active_encoder_) + " cmd=" + cmd_str_);

    auto p = std::make_shared<plat::ChildProc>();
    if (!p->spawn(cmd)) {
        last_error = "Failed to launch ffmpeg (is ffmpeg on PATH?)";
        mode = "idle";
        log_event("ERR", last_error);
        return false;
    }
    proc_ = p;
    mode = new_mode;
    started_at_ = std::chrono::steady_clock::now();
    overlay_cv_.notify_all();
    std::thread(&CamEngine::read_mjpeg_loop, this, p).detach();
    std::thread(&CamEngine::read_stderr_loop, this, p).detach();
    return true;
}

void CamEngine::read_mjpeg_loop(std::shared_ptr<plat::ChildProc> proc) {
    std::vector<uint8_t> buf;
    buf.reserve(65536);
    uint8_t chunk[16384];
    size_t scan_pos = 0;
    auto find_marker = [](const std::vector<uint8_t>& b, size_t from, uint8_t m2) -> size_t {
        size_t n = b.size();
        while (from + 1 < n) {
            const void* hit = std::memchr(b.data() + from, 0xFF, n - 1 - from);
            if (!hit) return std::string::npos;
            size_t idx = static_cast<const uint8_t*>(hit) - b.data();
            if (b[idx + 1] == m2) return idx;
            from = idx + 1;
        }
        return std::string::npos;
    };
    for (;;) {
        int n = proc->read_stdout(chunk, sizeof(chunk));
        if (n <= 0) break;
        buf.insert(buf.end(), chunk, chunk + n);
        for (;;) {
            size_t soi = find_marker(buf, 0, 0xD8);
            if (soi == std::string::npos) {
                if (buf.size() > 131072) buf.clear();
                scan_pos = 0;
                break;
            }
            if (soi > 0) {
                buf.erase(buf.begin(), buf.begin() + soi);
                scan_pos = (scan_pos > soi) ? (scan_pos - soi) : 2;
            }
            if (scan_pos < 2) scan_pos = 2;
            size_t eoi = find_marker(buf, scan_pos, 0xD9);
            if (eoi == std::string::npos) {
                scan_pos = buf.size() > 2 ? buf.size() - 1 : 2;
                break;
            }
            auto jpg = std::make_shared<std::vector<uint8_t>>(buf.begin(), buf.begin() + eoi + 2);
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                latest_jpeg_ = std::move(jpg);
                ++frame_seq_;
            }
            frame_cv_.notify_all();
            buf.erase(buf.begin(), buf.begin() + eoi + 2);
            scan_pos = 0;
        }
    }
}

void CamEngine::read_stderr_loop(std::shared_ptr<plat::ChildProc> proc) {
    std::string buf;
    char ch[512];
    for (;;) {
        int n = proc->read_stderr(ch, sizeof(ch));
        if (n <= 0) break;
        buf.append(ch, n);
        for (;;) {
            size_t pos = buf.find_first_of("\r\n");
            if (pos == std::string::npos) break;
            std::string line = trim_str(buf.substr(0, pos));
            buf.erase(0, pos + 1);
            if (line.empty()) continue;
            std::lock_guard<std::mutex> lk(mu);
            if (proc_ != proc) continue;
            stderr_log_.push_back("[" + now_hms() + "] " + line);
            while (stderr_log_.size() > 120) stderr_log_.pop_front();
            if (line.rfind("frame=", 0) == 0) {
                stats_line_ = line;
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - last_stats_log_).count() >= 3) {
                    last_stats_log_ = now;
                    log_event("STAT", line);
                }
                const char* p = line.c_str() + 6;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p >= '0' && *p <= '9') {
                    stream_got_frames_ = std::atoi(p);
                    if (stream_got_frames_ >= 5) last_error.clear();
                }
            } else {
                log_event("FFMPEG", line);
                std::string lo = lower_str(line);
                for (const char* kw : { "error", "invalid", "failed", "cannot", "busy", "refused", "permission", "denied" }) {
                    if (lo.find(kw) != std::string::npos) {
                        if (line.find("Error submitting packet to decoder") == std::string::npos) last_error = line;
                        break;
                    }
                }
            }
        }
    }
    int rc = proc->wait_exit();
    bool do_sw_fallback = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (proc_ == proc) {
            double up = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at_).count();
            log_event("EXIT", "mode=" + mode + " rc=" + std::to_string(rc) + " last_err=" + last_error);
            if (rc != 0 && mode == "streaming" && cfg.encoder == "auto" &&
                stream_used_nvenc_ && !stream_fallback_tried_ && (up < 5.0 || stream_got_frames_ < 5)) {
                stream_fallback_tried_ = true;
                do_sw_fallback = true;
                log_event("FALLBACK", "NVENC failed at startup — retrying with x264 CPU");
            }
            if (rc != 0 && last_error.empty()) last_error = "ffmpeg exited (code " + std::to_string(rc) + ")";
            proc_.reset();
            mode = "idle";
        }
    }
    if (do_sw_fallback) {
        std::thread([this]() { start_stream(nullptr, true); }).detach();
    }
}

void CamEngine::touch_client() {
    std::lock_guard<std::mutex> lk(mu);
    last_client_seen_ = std::chrono::steady_clock::now();
}

std::shared_ptr<const std::vector<uint8_t>> CamEngine::get_latest_jpeg(uint64_t& seq, uint64_t wait_after_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(frame_mu_);
    if (!latest_jpeg_ || latest_jpeg_->empty() || (wait_after_seq != 0 && frame_seq_ == wait_after_seq)) {
        frame_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
            return latest_jpeg_ && !latest_jpeg_->empty() && (wait_after_seq == 0 || frame_seq_ != wait_after_seq);
        });
    }
    if (!latest_jpeg_ || latest_jpeg_->empty()) return nullptr;
    seq = frame_seq_;
    return latest_jpeg_;
}

Json CamEngine::status_json() {
    std::lock_guard<std::mutex> lk(mu);
    double up = (proc_ && mode != "idle")
        ? std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at_).count()
        : 0.0;
    double c_age = std::chrono::duration<double>(std::chrono::steady_clock::now() - last_client_seen_).count();

    Json j = Json::object();
    j["ok"]             = true;
    j["native_app"]     = true;
    j["boot_id"]        = boot_id;
    j["client_active"]  = (c_age < 6.0);
    j["mode"]           = mode;
    j["frame_seq"]      = static_cast<uint64_t>(frame_seq_);
    j["uptime_s"]       = std::round(up * 10.0) / 10.0;
    j["stats"]          = stats_line_;
    j["error"]          = last_error;
    j["cfg"]            = cfg.to_json(false);
    j["devices"]        = devices.to_json();
    j["ffmpeg_ok"]      = ffmpeg_ok_;
    j["nvenc_ok"]       = nvenc_ok_;
    j["vt_ok"]          = vt_ok_;
    j["gpu_name"]       = gpu_name_;
    j["active_encoder"] = active_encoder_;

    Json ph = Json::array();
    size_t start_p = ping_history_.size() > 10 ? ping_history_.size() - 10 : 0;
    for (size_t i = start_p; i < ping_history_.size(); ++i) ph.push(ping_history_[i]);
    j["ping_history"] = std::move(ph);

    Json ll = Json::array();
    {
        std::lock_guard<std::mutex> lk2(log_mu_);
        size_t s = live_log_.size() > 40 ? live_log_.size() - 40 : 0;
        for (size_t i = s; i < live_log_.size(); ++i) ll.push(live_log_[i]);
    }
    j["live_log"] = std::move(ll);
    return j;
}

Json CamEngine::save_debug_log(const Json& client_info, const Json& sdr_tx, const Json& sdr_rx,
                               const std::string& save_dir) {
    auto t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm);
    std::string fname = std::string("dvbt_cam_debug_") + stamp + ".json";

    Json rep = Json::object();
    {
        std::lock_guard<std::mutex> lk(mu);
        rep["timestamp"] = now_ymd_hms_ms();
        rep["native_app"] = "dvbt-cam C++20";
        rep["os"] = devices.os_name;
        rep["cpu_count"] = static_cast<int>(std::thread::hardware_concurrency());
        rep["mode"] = mode;
        Json safe_cfg = cfg.to_json(false);
        if (!cfg.sdr_ip.empty()) safe_cfg["sdr_ip"] = "<sdr-ip>";
        rep["cfg"] = std::move(safe_cfg);
        Json ep = Json::object();
        ep["nvenc_ok"] = nvenc_ok_;
        ep["vt_ok"] = vt_ok_;
        ep["input_tqs_ok"] = input_tqs_ok_;
        ep["gpu_name"] = gpu_name_;
        ep["active_encoder"] = active_encoder_;
        ep["nvenc_probe_err"] = nvenc_probe_err_;
        rep["encoder_probe"] = std::move(ep);
        rep["devices"] = devices.to_json();
        std::string safe_cmd = cmd_str_;
        if (!cfg.sdr_ip.empty() && cfg.sdr_ip.size() >= 4) {
            size_t p = 0;
            while ((p = safe_cmd.find(cfg.sdr_ip, p)) != std::string::npos) {
                safe_cmd.replace(p, cfg.sdr_ip.size(), "<sdr-ip>");
                p += 8;
            }
        }
        rep["ffmpeg_cmd"] = safe_cmd;
        rep["ffmpeg_stats"] = stats_line_;
        rep["last_error"] = last_error;
        Json tail = Json::array();
        for (const auto& s : stderr_log_) tail.push(s);
        rep["ffmpeg_stderr_tail"] = std::move(tail);
    }
    rep["sdr_tx_status"] = sdr_tx;
    rep["sdr_rx_status"] = sdr_rx;
    rep["browser_metrics"] = client_info;

    std::string written_path;
    std::string dir_clean = trim_str(save_dir);
    if (!dir_clean.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir_clean, ec);
        std::string fpath = (std::filesystem::path(dir_clean) / fname).string();
        std::ofstream ofs(fpath);
        if (ofs) {
            ofs << rep.dump(2) << "\n";
            written_path = fpath;
        }
    }

    Json out = Json::object();
    out["ok"] = true;
    out["filename"] = fname;
    out["path"] = written_path;
    out["report"] = std::move(rep);
    return out;
}
