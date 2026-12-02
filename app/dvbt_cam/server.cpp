#include "server.h"
#include "embedded_assets.h"
#include "platform.h"
#include "tiny_gunzip.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace {

#ifndef _WIN32
std::atomic<int> g_wake_wr{-1};
#endif

std::string lower_s(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string trim_s(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool read_file_bytes(const std::string& path, std::string& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0);
    if (sz > 0 && !ifs.read(&out[0], sz)) return false;
    return true;
}

int parse_http_status_line(const std::string& raw) {
    size_t sp = raw.find(' ');
    if (sp == std::string::npos) return 0;
    while (sp < raw.size() && raw[sp] == ' ') ++sp;
    return std::atoi(raw.c_str() + sp);
}

void send_http_bytes(sock_t s, int code, const char* ctype, const void* data, size_t len,
                     const char* extra_hdr = nullptr) {
    const char* reason = (code == 200) ? "OK" : (code == 204 ? "No Content" : (code == 400 ? "Bad Request" :
                         (code == 401 ? "Unauthorized" : (code == 404 ? "Not Found" : "Error"))));
    char hdr[512];
    int n = std::snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "%s"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        code, reason, ctype, len, extra_hdr ? extra_hdr : "");
    if (n > 0) plat::send_all(s, hdr, static_cast<size_t>(n));
    if (len > 0) plat::send_all(s, data, len);
}

void send_http_json(sock_t s, const Json& j, int code = 200) {
    std::string b = j.dump();
    send_http_bytes(s, code, "application/json", b.data(), b.size());
}

bool recv_http_request(sock_t s, std::string& method, std::string& path,
                       std::map<std::string, std::string>& headers, std::string& body) {
    plat::set_timeout_ms(s, 5000);
    std::string buf;
    buf.reserve(2048);
    char tmp[4096];
    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos && buf.size() < 65536) {
#ifdef _WIN32
        int n = recv(s, tmp, sizeof(tmp), 0);
#else
        ssize_t n = recv(s, tmp, sizeof(tmp), 0);
#endif
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
        hdr_end = buf.find("\r\n\r\n");
    }
    if (hdr_end == std::string::npos) return false;

    size_t line_end = buf.find("\r\n");
    if (line_end == std::string::npos || line_end > hdr_end) line_end = hdr_end;

    // Parse "METHOD /path HTTP/1.1" without istringstream
    size_t sp1 = buf.find(' ');
    if (sp1 == std::string::npos || sp1 >= line_end) return false;
    method.assign(buf, 0, sp1);
    size_t pstart = sp1 + 1;
    while (pstart < line_end && buf[pstart] == ' ') ++pstart;
    size_t sp2 = buf.find(' ', pstart);
    if (sp2 == std::string::npos || sp2 > line_end) sp2 = line_end;
    path.assign(buf, pstart, sp2 - pstart);
    if (method.empty() || path.empty()) return false;
    size_t qpos = path.find('?');
    if (qpos != std::string::npos) path.resize(qpos);

    size_t pos = (line_end < hdr_end) ? line_end + 2 : hdr_end;
    size_t content_len = 0;
    while (pos < hdr_end) {
        size_t e = buf.find("\r\n", pos);
        if (e == std::string::npos || e > hdr_end) e = hdr_end;
        size_t col = buf.find(':', pos);
        if (col != std::string::npos && col < e) {
            std::string k = lower_s(trim_s(buf.substr(pos, col - pos)));
            std::string v = trim_s(buf.substr(col + 1, e - col - 1));
            if (k == "content-length") content_len = static_cast<size_t>(std::strtoul(v.c_str(), nullptr, 10));
            headers.emplace(std::move(k), std::move(v));
        }
        pos = e + 2;
    }

    if (content_len > 1048576) return false;
    body.assign(buf, hdr_end + 4, buf.size() - (hdr_end + 4));
    while (body.size() < content_len) {
#ifdef _WIN32
        int n = recv(s, tmp, sizeof(tmp), 0);
#else
        ssize_t n = recv(s, tmp, sizeof(tmp), 0);
#endif
        if (n <= 0) break;
        body.append(tmp, static_cast<size_t>(n));
    }
    if (body.size() > content_len) body.resize(content_len);
    return true;
}

void proxy_rx_stream(sock_t client, const std::string& sdr_ip, const std::string& sdr_tok,
                     const std::atomic<bool>& stop_flag) {
    if (sdr_ip.empty() || !is_safe_host(sdr_ip)) {
        const char* m = "No SDR IP configured";
        send_http_bytes(client, 400, "text/plain", m, std::strlen(m));
        return;
    }
    sock_t up = plat::tcp_connect(sdr_ip, 8088, 5000);
    if (up == INVALID_SOCK) {
        const char* m = "Cannot connect to SDR RX :8088";
        send_http_bytes(client, 502, "text/plain", m, std::strlen(m));
        return;
    }
    std::string rstr;
    rstr.reserve(160 + sdr_ip.size() + sdr_tok.size());
    rstr += "GET /stream.ts HTTP/1.1\r\nHost: ";
    rstr += sdr_ip;
    rstr += ":8088\r\nConnection: close\r\n";
    if (!sdr_tok.empty()) {
        rstr += "Authorization: Bearer ";
        rstr += sdr_tok;
        rstr += "\r\n";
    }
    rstr += "\r\n";
    if (!plat::send_all(up, rstr.data(), rstr.size())) { plat::close_sock(up); return; }

    std::string hbuf;
    hbuf.reserve(1024);
    char tmp[4096];
    size_t hend = std::string::npos;
    while (hend == std::string::npos && hbuf.size() < 16384) {
#ifdef _WIN32
        int n = recv(up, tmp, sizeof(tmp), 0);
#else
        ssize_t n = recv(up, tmp, sizeof(tmp), 0);
#endif
        if (n <= 0) { plat::close_sock(up); return; }
        hbuf.append(tmp, static_cast<size_t>(n));
        hend = hbuf.find("\r\n\r\n");
    }
    if (hend == std::string::npos) { plat::close_sock(up); return; }
    int status = parse_http_status_line(hbuf);
    std::string leftover = hbuf.substr(hend + 4);
    if (status != 200) {
        send_http_bytes(client, status ? status : 502, "text/plain", leftover.data(), leftover.size());
        plat::close_sock(up);
        return;
    }

    plat::set_nodelay(up);
    plat::set_nodelay(client);
    plat::set_timeout_ms(up, 500);
    static const char kHdr[] =
        "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (!plat::send_all(client, kHdr, sizeof(kHdr) - 1)) { plat::close_sock(up); return; }
    if (!leftover.empty() && !plat::send_all(client, leftover.data(), leftover.size())) { plat::close_sock(up); return; }

    char chunk[188 * 64];
    while (!stop_flag.load()) {
        if (!plat::sock_readable(up, 500)) {
            if (plat::sock_readable(client, 0)) {
                char probe[16];
#ifdef _WIN32
                int pn = recv(client, probe, sizeof(probe), 0);
#else
                ssize_t pn = recv(client, probe, sizeof(probe), 0);
#endif
                if (pn <= 0) break;
            }
            continue;
        }
#ifdef _WIN32
        int n = recv(up, chunk, sizeof(chunk), 0);
#else
        ssize_t n = recv(up, chunk, sizeof(chunk), 0);
#endif
        if (n <= 0) break;
        if (!plat::send_all(client, chunk, static_cast<size_t>(n))) break;
    }
    plat::close_sock(up);
}

void stream_mjpeg(sock_t client, CamEngine& engine, const std::atomic<bool>& stop_flag) {
    static const char kHdr[] =
        "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (plat::send_all(client, kHdr, sizeof(kHdr) - 1)) {
        uint64_t last_seq = 0;
        char part[128];
        while (!stop_flag.load()) {
            uint64_t seq = 0;
            auto jpg = engine.get_latest_jpeg(seq, last_seq, 1000);
            if (!jpg || jpg->empty() || seq == last_seq) continue;
            last_seq = seq;
            int pn = std::snprintf(part, sizeof(part),
                "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n", jpg->size());
            if (pn <= 0 || !plat::send_all(client, part, static_cast<size_t>(pn))) break;
            if (!plat::send_all(client, jpg->data(), jpg->size())) break;
            if (!plat::send_all(client, "\r\n", 2)) break;
        }
    }
    plat::close_sock(client);
}

void handle_client(sock_t client, CamEngine& engine, const std::string& web_dir, std::atomic<bool>& stop_flag) {
    plat::set_nodelay(client);
    std::string method, path, body;
    std::map<std::string, std::string> headers;
    if (!recv_http_request(client, method, path, headers, body)) {
        plat::close_sock(client);
        return;
    }

    auto accepts_gzip = [&]() -> bool {
        auto it = headers.find("accept-encoding");
        return it != headers.end() && lower_s(it->second).find("gzip") != std::string::npos;
    };

    auto load_asset = [&](const std::string& fname, const uint8_t* emb_gz, size_t emb_gz_len, const char* ctype) {
        std::string disk;
        if (!web_dir.empty() && read_file_bytes((std::filesystem::path(web_dir) / fname).string(), disk)) {
            send_http_bytes(client, 200, ctype, disk.data(), disk.size());
            return;
        }
        if (accepts_gzip()) {
            send_http_bytes(client, 200, ctype, emb_gz, emb_gz_len,
                            "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n");
        } else {
            std::vector<uint8_t> plain;
            if (tinygz::gunzip(emb_gz, emb_gz_len, plain) && !plain.empty()) {
                send_http_bytes(client, 200, ctype, plain.data(), plain.size());
            } else {
                const char* err = "Asset decompression failed";
                send_http_bytes(client, 500, "text/plain", err, std::strlen(err));
            }
        }
    };

    if (method == "GET") {
        if (path == "/" || path == "/index.html" || path == "/webcam.html") {
            load_asset("webcam.html", ASSET_WEBCAM_HTML_GZ, ASSET_WEBCAM_HTML_GZ_LEN, "text/html; charset=utf-8");
        } else if (path == "/mpegts.js") {
            load_asset("mpegts.js", ASSET_MPEGTS_JS_GZ, ASSET_MPEGTS_JS_GZ_LEN, "application/javascript; charset=utf-8");
        } else if (path == "/api/status") {
            engine.touch_client();
            send_http_json(client, engine.status_json());
        } else if (path == "/api/devices") {
            Json out = Json::object();
            out["ok"] = true;
            out["devices"] = engine.refresh_devices().to_json();
            send_http_json(client, out);
        } else if (path == "/api/sdr/discover") {
            Json out = Json::object();
            out["ok"] = true;
            out["devices"] = discover_sdrs_ssdp(1200);
            send_http_json(client, out);
        } else if (path == "/api/camctrl/state") {
            std::string vdev; ViscaCfg vc;
            { std::lock_guard<std::mutex> lk(engine.mu); vdev = engine.cfg.video_dev; vc = engine.cfg.visca; }
            send_http_json(client, camctrl::get_camera_state(vdev, vc));
        } else if (path == "/preview.jpg") {
            uint64_t seq = 0;
            auto jpg = engine.get_latest_jpeg(seq, 0, 500);
            if (jpg && !jpg->empty()) send_http_bytes(client, 200, "image/jpeg", jpg->data(), jpg->size());
            else send_http_bytes(client, 204, "image/jpeg", "", 0);
        } else if (path == "/preview.mjpg") {
            // Detach long-lived stream so API worker thread returns to pool immediately
            std::thread(stream_mjpeg, client, std::ref(engine), std::cref(stop_flag)).detach();
            return;
        } else if (path == "/proxy/sdr/status") {
            std::string ip, tok, user;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; user = engine.cfg.sdr_user; }
            Json out = Json::object();
            out["ok"] = false; out["auth_required"] = false; out["auth_user"] = user;
            out["rx"] = nullptr; out["tx"] = nullptr;
            if (!ip.empty() && is_safe_host(ip)) {
                auto rt = sdr_http_request(ip, 8089, "/api/tx/status", "GET", "", 1500, tok);
                if (rt.status == 401) out["auth_required"] = true;
                else if (rt.status == 200) { Json j; if (Json::parse(rt.body, j)) { out["tx"] = std::move(j); out["ok"] = true; } }
                auto rr = sdr_http_request(ip, 8088, "/api/status", "GET", "", 1500, tok);
                if (rr.status == 401) out["auth_required"] = true;
                else if (rr.status == 200) { Json j; if (Json::parse(rr.body, j)) { out["rx"] = std::move(j); out["ok"] = true; } }
            }
            send_http_json(client, out);
        } else if (path == "/proxy/rx/stream.ts") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            std::thread([client, ip = std::move(ip), tok = std::move(tok), &stop_flag]() {
                proxy_rx_stream(client, ip, tok, stop_flag);
                plat::close_sock(client);
            }).detach();
            return;
        } else {
            const char* nf = "Not Found";
            send_http_bytes(client, 404, "text/plain", nf, std::strlen(nf));
        }
        plat::close_sock(client);
        return;
    }

    if (method == "POST") {
        Json jbody = Json::object();
        if (!body.empty()) Json::parse(body, jbody);

        if (path == "/api/config") {
            bool dl = false;
            std::string dld;
            {
                std::lock_guard<std::mutex> lk(engine.mu);
                engine.cfg.merge_from(jbody, false);
                save_config(engine.cfg);
                dl = engine.cfg.debug_log;
                dld = engine.cfg.debug_log_dir;
            }
            engine.sync_log_config(dl, dld);
            engine.notify_overlay();
            send_http_json(client, engine.status_json());
        } else if (path == "/api/sdr/login") {
            std::string ip = trim_s(jbody.get("sdr_ip").as_str());
            if (ip.empty()) { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; }
            std::string user = trim_s(jbody.get("username").as_str());
            std::string pass = jbody.get("password").as_str();
            if (ip.empty() || !is_safe_host(ip)) {
                Json e = Json::object(); e["ok"] = false; e["error"] = "Enter a valid LibreSDR IP address first.";
                send_http_json(client, e, 400);
            } else {
                Json lb = Json::object(); lb["username"] = user; lb["password"] = pass; lb["remember"] = true;
                auto r = sdr_http_request(ip, 8089, "/api/auth/login", "POST", lb.dump(), 3000);
                Json jr;
                if (r.status == 200 && Json::parse(r.body, jr) && jr.get("ok").as_bool()) {
                    std::string u = jr.get("username").as_str();
                    if (u.empty()) u = user;
                    {
                        std::lock_guard<std::mutex> lk(engine.mu);
                        engine.cfg.sdr_ip = ip;
                        engine.cfg.sdr_token = jr.get("token").as_str();
                        engine.cfg.sdr_user = u;
                        save_config(engine.cfg);
                    }
                    Json ok = Json::object(); ok["ok"] = true; ok["username"] = u; ok["role"] = jr.get("role").as_str();
                    send_http_json(client, ok);
                } else {
                    Json e = Json::object(); e["ok"] = false;
                    std::string msg = r.err.empty() ? ("HTTP " + std::to_string(r.status)) : ("Cannot reach SDR: " + r.err);
                    if (Json::parse(r.body, jr) && !jr.get("error").as_str().empty()) msg = jr.get("error").as_str();
                    e["error"] = msg;
                    send_http_json(client, e, r.status ? r.status : 502);
                }
            }
        } else if (path == "/api/sdr/logout") {
            { std::lock_guard<std::mutex> lk(engine.mu); engine.cfg.sdr_token.clear(); engine.cfg.sdr_user.clear(); save_config(engine.cfg); }
            Json ok = Json::object(); ok["ok"] = true;
            send_http_json(client, ok);
        } else if (path == "/api/preview/start") {
            bool ok = engine.start_preview(&jbody);
            send_http_json(client, engine.status_json(), ok ? 200 : 400);
        } else if (path == "/api/stream/start") {
            std::string ip, tok, fec, mod, tr;
            double bw = 2.0, freq = 0.0;
            int gi = 0; int tx_port = 1; bool want_arm = false;
            {
                std::lock_guard<std::mutex> lk(engine.mu);
                engine.cfg.merge_from(jbody, false);
                save_config(engine.cfg);
                want_arm = engine.cfg.arm_sdr_tx;
                ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token;
                bw = engine.cfg.bw_mhz; fec = engine.cfg.fec_rate; gi = engine.cfg.gi_sel;
                mod = engine.cfg.modulation; freq = engine.cfg.tx_freq_mhz;
                tx_port = engine.cfg.tx_rf_port;
                tr = (engine.cfg.transport == "tcp") ? "tcp" : "udp";
            }
            std::string arm_err;
            if (want_arm && !ip.empty() && is_safe_host(ip)) {
                engine.stop();
                Json arm = Json::object();
                arm["freq_mhz"] = freq; arm["bw_mhz"] = bw; arm["fec_rate"] = fec;
                arm["gi_sel"] = gi; arm["modulation"] = mod; arm["source"] = tr; arm["auto_key"] = true;
                arm["rf_port"] = (tx_port == 2) ? 2 : 1;
                auto r = sdr_http_request(ip, 8089, "/api/tx/start", "POST", arm.dump(), 2500, tok);
                if (r.status == 401) arm_err = "LibreSDR requires sign-in before TX can be armed.";
                else if (r.status != 200) {
                    Json ej;
                    if (Json::parse(r.body, ej) && !ej.get("error").as_str().empty()) arm_err = "SDR TX arm rejected: " + ej.get("error").as_str();
                    else arm_err = r.err.empty() ? ("SDR TX arm failed (HTTP " + std::to_string(r.status) + ")") : ("Could not arm SDR TX: " + r.err);
                }
            }
            bool ok = engine.start_stream(&jbody);
            if (!arm_err.empty()) { std::lock_guard<std::mutex> lk(engine.mu); engine.last_error = arm_err; }
            send_http_json(client, engine.status_json(), ok ? 200 : 400);
        } else if (path == "/api/stop") {
            engine.log_event("STOP", "reason=" + jbody.get("reason").as_str("ui"));
            engine.stop();
            std::string vdev, ip, tok; bool arm_tx = false;
            { std::lock_guard<std::mutex> lk(engine.mu); vdev = engine.cfg.video_dev; ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; arm_tx = engine.cfg.arm_sdr_tx; }
            if (jbody.get("sleep_cam").as_bool()) camctrl::sleep_if_obsbot(vdev);
            bool mute = jbody.get("mute_sdr").as_bool() || (arm_tx && (!jbody.has("mute_sdr") || jbody.get("mute_sdr").as_bool()));
            if (mute && !ip.empty() && is_safe_host(ip)) sdr_http_request(ip, 8089, "/api/tx/stop", "POST", "{}", 2000, tok);
            send_http_json(client, engine.status_json());
        } else if (path == "/api/debug/event") {
            std::string cat = jbody.get("cat").as_str("UI");
            std::string msg = jbody.get("msg").as_str();
            if (!msg.empty()) engine.log_event(cat, msg);
            Json ok = Json::object(); ok["ok"] = true;
            send_http_json(client, ok);
        } else if (path == "/api/debug/clear") {
            engine.clear_live_log();
            Json ok = Json::object(); ok["ok"] = true;
            send_http_json(client, ok);
        } else if (path == "/api/latency/ping") {
            Json out = Json::object(); out["ok"] = true; out["sent_ms"] = engine.trigger_ping();
            send_http_json(client, out);
        } else if (path == "/api/latency/result") {
            engine.add_ping_result(jbody);
            Json ok = Json::object(); ok["ok"] = true;
            send_http_json(client, ok);
        } else if (path == "/api/camctrl/action") {
            std::string vdev = jbody.get("video_dev").as_str();
            ViscaCfg vc;
            { std::lock_guard<std::mutex> lk(engine.mu); if (vdev.empty()) vdev = engine.cfg.video_dev; vc = engine.cfg.visca; }
            Json res = camctrl::apply_camera_action(vdev, vc, jbody.get("action").as_str(), jbody.get("value"));
            send_http_json(client, res, res.get("ok").as_bool() ? 200 : 400);
        } else if (path == "/api/camctrl/visca") {
            std::string vdev; ViscaCfg vc;
            {
                std::lock_guard<std::mutex> lk(engine.mu);
                if (jbody.has("enabled")) engine.cfg.visca.enabled = jbody.get("enabled").as_bool();
                if (jbody.has("host"))    engine.cfg.visca.host    = trim_s(jbody.get("host").as_str());
                if (jbody.has("port"))    engine.cfg.visca.port    = jbody.get("port").as_int(52381);
                if (jbody.has("proto"))   engine.cfg.visca.proto   = jbody.get("proto").as_str("udp");
                engine.cfg.normalize();
                save_config(engine.cfg);
                vdev = engine.cfg.video_dev; vc = engine.cfg.visca;
            }
            send_http_json(client, camctrl::get_camera_state(vdev, vc));
        } else if (path == "/api/debug/save") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            Json stx, srx;
            if (!ip.empty() && is_safe_host(ip)) {
                auto rt = sdr_http_request(ip, 8089, "/api/tx/status", "GET", "", 1500, tok);
                Json::parse(rt.body, stx);
                auto rr = sdr_http_request(ip, 8088, "/api/status", "GET", "", 1500, tok);
                Json::parse(rr.body, srx);
            }
            std::string save_dir = jbody.get("save_dir").as_str();
            Json out = engine.save_debug_log(jbody, stx, srx, save_dir);
            send_http_json(client, out);
        } else if (path == "/proxy/tx/stop") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            auto r = sdr_http_request(ip, 8089, "/api/tx/stop", "POST", "{}", 2000, tok);
            if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
            else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
        } else if (path == "/proxy/tx/freq") {
            std::string ip, tok, fec, mod, src; double bw = 2.0, f = jbody.get("freq_mhz").as_num(0.0); int gi = 0, tx_port = 1;
            if (f < 70.0 || f > 6000.0) {
                Json e = Json::object(); e["ok"] = false; e["error"] = "Enter a valid TX frequency (70–6000 MHz).";
                send_http_json(client, e, 400);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(engine.mu);
                engine.cfg.tx_freq_mhz = f;
                if (jbody.has("bw_mhz"))     engine.cfg.bw_mhz     = normalize_bw_mhz(jbody.get("bw_mhz").as_num(2.0));
                if (jbody.has("fec_rate"))   engine.cfg.fec_rate   = normalize_fec_rate(jbody.get("fec_rate").as_str("2/3"));
                if (jbody.has("gi_sel"))     engine.cfg.gi_sel     = normalize_gi_sel(jbody.get("gi_sel").as_int(0));
                if (jbody.has("modulation")) engine.cfg.modulation = normalize_modulation(jbody.get("modulation").as_str("QPSK"));
                if (jbody.has("rf_port"))    engine.cfg.tx_rf_port = (jbody.get("rf_port").as_int(1) == 2) ? 2 : 1;
                if (jbody.has("tx_rf_port")) engine.cfg.tx_rf_port = (jbody.get("tx_rf_port").as_int(1) == 2) ? 2 : 1;
                save_config(engine.cfg);
                ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token;
                bw = engine.cfg.bw_mhz; fec = engine.cfg.fec_rate; gi = engine.cfg.gi_sel;
                mod = engine.cfg.modulation; tx_port = engine.cfg.tx_rf_port;
                src = (engine.cfg.transport == "tcp") ? "tcp" : "udp";
            }
            if (ip.empty()) {
                Json ok = Json::object(); ok["ok"] = true; ok["freq_mhz"] = f;
                send_http_json(client, ok);
            } else {
                Json b = Json::object();
                b["freq_mhz"] = f; b["bw_mhz"] = bw; b["fec_rate"] = fec; b["gi_sel"] = gi;
                b["modulation"] = mod; b["source"] = src; b["auto_key"] = true;
                b["rf_port"] = (tx_port == 2) ? 2 : 1;
                auto r = sdr_http_request(ip, 8089, "/api/tx/start", "POST", b.dump(), 2500, tok);
                if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
                else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
            }
        } else if (path == "/proxy/tx/atten") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            Json b = Json::object(); b["atten_db"] = jbody.get("atten_db").as_num(-5.0);
            auto r = sdr_http_request(ip, 8089, "/api/tx/atten", "POST", b.dump(), 2000, tok);
            if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
            else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
        } else if (path == "/proxy/tx/iq_gain") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            Json b = Json::object(); b["iq_gain_db"] = jbody.get("iq_gain_db").as_num(0.0);
            auto r = sdr_http_request(ip, 8089, "/api/tx/iq_gain", "POST", b.dump(), 2000, tok);
            if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
            else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
        } else if (path == "/proxy/rx/port") {
            std::string ip, tok;
            int rp = (jbody.get("rf_port").as_int(1) == 2) ? 2 : 1;
            {
                std::lock_guard<std::mutex> lk(engine.mu);
                engine.cfg.rx_rf_port = rp;
                save_config(engine.cfg);
                ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token;
            }
            if (ip.empty() || !is_safe_host(ip)) {
                Json ok = Json::object(); ok["ok"] = true; ok["rf_port"] = rp;
                send_http_json(client, ok);
            } else {
                auto cur = sdr_http_request(ip, 8088, "/api/status", "GET", "", 1500, tok);
                Json b = Json::object();
                b["rf_port"] = rp;
                Json cj;
                if (cur.status == 200 && Json::parse(cur.body, cj)) {
                    if (cj.get("freq_hz").as_num() > 0) b["freq_mhz"] = cj.get("freq_hz").as_num() / 1e6;
                    b["bw_mhz"] = cj.get("fpga").get("decim3").as_bool() ? 2 : 6;
                    if (!cj.get("fec_rate").as_str().empty()) b["fec_rate"] = cj.get("fec_rate").as_str();
                    b["gi_sel"] = cj.get("gi_sel").as_int(0);
                    if (!cj.get("gain_mode").as_str().empty()) b["gain_mode"] = cj.get("gain_mode").as_str();
                    b["gain_db"] = cj.get("gain_db").as_int(50);
                }
                auto r = sdr_http_request(ip, 8088, "/api/config", "POST", b.dump(), 2000, tok);
                if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
                else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
            }
        } else if (path == "/proxy/cam/claim") {
            std::string ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            if (ip.empty()) { Json ok = Json::object(); ok["ok"] = true; send_http_json(client, ok); }
            else {
                Json b = Json::object(); b["id"] = jbody.get("id").as_str();
                auto r = sdr_http_request(ip, 8089, "/api/cam/claim", "POST", b.dump(), 1500, tok);
                if (r.status > 0) send_http_bytes(client, r.status, "application/json", r.body.data(), r.body.size());
                else { Json e = Json::object(); e["ok"] = false; e["error"] = r.err; send_http_json(client, e, 502); }
            }
        } else if (path == "/api/shutdown") {
            engine.log_event("SHUTDOWN", "reason=" + jbody.get("reason").as_str("exit"));
            engine.stop();
            std::string vdev, ip, tok;
            { std::lock_guard<std::mutex> lk(engine.mu); vdev = engine.cfg.video_dev; ip = engine.cfg.sdr_ip; tok = engine.cfg.sdr_token; }
            if (jbody.get("sleep_cam").as_bool()) camctrl::sleep_if_obsbot(vdev);
            if (!jbody.has("mute_sdr") || jbody.get("mute_sdr").as_bool()) {
                if (!ip.empty() && is_safe_host(ip)) sdr_http_request(ip, 8089, "/api/tx/stop", "POST", "{}", 1500, tok);
            }
            Json ok = Json::object(); ok["ok"] = true;
            send_http_json(client, ok);
            stop_flag = true;
            wake_http_server();
        } else {
            const char* nf = "Not Found";
            send_http_bytes(client, 404, "text/plain", nf, std::strlen(nf));
        }
        plat::close_sock(client);
        return;
    }

    const char* ma = "Method Not Allowed";
    send_http_bytes(client, 405, "text/plain", ma, std::strlen(ma));
    plat::close_sock(client);
}

// Lazy-growing bounded thread pool: 0 extra threads at idle, up to kMaxWorkers under load.
struct WorkerPool {
    static constexpr size_t kMaxWorkers = 8;
    CamEngine& engine;
    const std::string& web_dir;
    std::atomic<bool>& stop_flag;

    std::mutex mu;
    std::condition_variable cv;
    std::queue<sock_t> q;
    std::vector<std::thread> workers;
    size_t idle_workers = 0;
    bool shutting_down = false;

    WorkerPool(CamEngine& e, const std::string& wd, std::atomic<bool>& sf)
        : engine(e), web_dir(wd), stop_flag(sf) {}

    ~WorkerPool() { shutdown(); }

    void enqueue(sock_t c) {
        std::unique_lock<std::mutex> lk(mu);
        q.push(c);
        if (idle_workers == 0 && workers.size() < kMaxWorkers) {
            workers.emplace_back([this]() { worker_loop(); });
        }
        lk.unlock();
        cv.notify_one();
    }

    void worker_loop() {
        for (;;) {
            sock_t c = INVALID_SOCK;
            {
                std::unique_lock<std::mutex> lk(mu);
                ++idle_workers;
                cv.wait(lk, [&]() { return shutting_down || !q.empty(); });
                --idle_workers;
                if (shutting_down && q.empty()) return;
                c = q.front();
                q.pop();
            }
            handle_client(c, engine, web_dir, stop_flag);
        }
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (shutting_down) return;
            shutting_down = true;
        }
        cv.notify_all();
        for (auto& t : workers) if (t.joinable()) t.join();
        workers.clear();
        while (!q.empty()) {
            plat::close_sock(q.front());
            q.pop();
        }
    }
};

} // namespace

void wake_http_server() {
#ifndef _WIN32
    int fd = g_wake_wr.load(std::memory_order_relaxed);
    if (fd >= 0) {
        char b = 1;
        ssize_t r = ::write(fd, &b, 1);
        (void)r;
    }
#endif
}

HttpResp sdr_http_request(const std::string& host, int port, const std::string& path,
                          const std::string& method, const std::string& json_body,
                          int timeout_ms, const std::string& token) {
    HttpResp res;
    if (host.empty() || !is_safe_host(host)) { res.err = "Invalid host"; return res; }
    sock_t s = plat::tcp_connect(host, port, timeout_ms);
    if (s == INVALID_SOCK) { res.err = "Connection failed"; return res; }

    std::string rstr;
    rstr.reserve(192 + host.size() + path.size() + token.size() + json_body.size());
    rstr += method;
    rstr += ' ';
    rstr += path;
    rstr += " HTTP/1.1\r\nHost: ";
    rstr += host;
    rstr += ':';
    rstr += std::to_string(port);
    rstr += "\r\nConnection: close\r\n";
    if (!token.empty()) {
        rstr += "Authorization: Bearer ";
        rstr += token;
        rstr += "\r\n";
    }
    if (!json_body.empty()) {
        rstr += "Content-Type: application/json\r\nContent-Length: ";
        rstr += std::to_string(json_body.size());
        rstr += "\r\n";
    }
    rstr += "\r\n";
    rstr += json_body;

    if (!plat::send_all(s, rstr.data(), rstr.size())) {
        res.err = "Send failed";
        plat::close_sock(s);
        return res;
    }

    std::string raw;
    raw.reserve(4096);
    char tmp[4096];
    for (;;) {
#ifdef _WIN32
        int n = recv(s, tmp, sizeof(tmp), 0);
#else
        ssize_t n = recv(s, tmp, sizeof(tmp), 0);
#endif
        if (n <= 0) break;
        raw.append(tmp, static_cast<size_t>(n));
        if (raw.size() > 1048576) break;
    }
    plat::close_sock(s);

    size_t hend = raw.find("\r\n\r\n");
    if (hend == std::string::npos) { res.err = "Empty HTTP response"; return res; }
    res.status = parse_http_status_line(raw);
    res.body = raw.substr(hend + 4);
    return res;
}

Json discover_sdrs_ssdp(int timeout_ms) {
    Json arr = Json::array();
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCK) return arr;

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &dst.sin_addr);

    const char* msearch =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\n"
        "ST: urn:schemas-tezuka-dvbt:device:Transceiver:1\r\n\r\n";
    sendto(s, msearch, static_cast<int>(std::strlen(msearch)), 0,
           reinterpret_cast<sockaddr*>(&dst), sizeof(dst));

    std::set<std::string> seen;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[2048];
    while (std::chrono::steady_clock::now() < deadline) {
        int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count());
        if (rem <= 0 || !plat::sock_readable(s, rem)) break;
        sockaddr_in from{};
#ifdef _WIN32
        int flen = sizeof(from);
#else
        socklen_t flen = sizeof(from);
#endif
        int n = static_cast<int>(recvfrom(s, buf, sizeof(buf) - 1, 0,
                                          reinterpret_cast<sockaddr*>(&from), &flen));
        if (n <= 0) break;
        buf[n] = '\0';
        std::string lo = lower_s(buf);
        if (lo.find("tezuka") == std::string::npos && lo.find("dvbt") == std::string::npos) continue;
        char ipb[64]{};
        inet_ntop(AF_INET, &from.sin_addr, ipb, sizeof(ipb));
        std::string ip(ipb);
        if (!seen.insert(ip).second) continue;

        Json d = Json::object();
        d["ip"] = ip;
        d["name"] = "LibreSDR DVB-T";
        d["callsign"] = "";
        auto info = sdr_http_request(ip, 8087, "/device.json", "GET", "", 800);
        Json dj;
        if (info.status == 200 && Json::parse(info.body, dj)) {
            if (!dj.get("callsign").as_str().empty()) d["callsign"] = dj.get("callsign").as_str();
            if (!dj.get("friendly_name").as_str().empty()) d["name"] = dj.get("friendly_name").as_str();
        }
        arr.push(std::move(d));
    }
    plat::close_sock(s);
    return arr;
}

int run_http_server(CamEngine& engine, int port, const std::string& web_dir,
                    std::atomic<bool>& stop_flag, std::atomic<bool>* ready_flag) {
    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCK) return 1;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        plat::close_sock(srv);
        return 2;
    }
    if (listen(srv, 64) != 0) {
        plat::close_sock(srv);
        return 3;
    }

#ifndef _WIN32
    int wake_fds[2] = {-1, -1};
    if (::pipe(wake_fds) == 0) {
        ::fcntl(wake_fds[0], F_SETFL, O_NONBLOCK);
        ::fcntl(wake_fds[1], F_SETFL, O_NONBLOCK);
        g_wake_wr.store(wake_fds[1], std::memory_order_release);
    }
#endif

    if (ready_flag) ready_flag->store(true, std::memory_order_release);

    WorkerPool pool(engine, web_dir, stop_flag);

    while (!stop_flag.load()) {
#ifndef _WIN32
        if (wake_fds[0] >= 0) {
            struct pollfd pfds[2] = {
                { srv, POLLIN, 0 },
                { wake_fds[0], POLLIN, 0 }
            };
            int pr = ::poll(pfds, 2, -1); // True zero-wakeup idle block
            if (pr <= 0) continue;
            if (pfds[1].revents & POLLIN) {
                char drain[32];
                while (::read(wake_fds[0], drain, sizeof(drain)) > 0) {}
                if (stop_flag.load()) break;
            }
            if (!(pfds[0].revents & POLLIN)) continue;
        } else {
            if (!plat::sock_readable(srv, 250)) continue;
        }
#else
        if (!plat::sock_readable(srv, 250)) continue;
#endif
        sock_t c = accept(srv, nullptr, nullptr);
        if (c == INVALID_SOCK) continue;
        pool.enqueue(c);
    }

    pool.shutdown();
#ifndef _WIN32
    g_wake_wr.store(-1, std::memory_order_release);
    if (wake_fds[0] >= 0) ::close(wake_fds[0]);
    if (wake_fds[1] >= 0) ::close(wake_fds[1]);
#endif
    plat::close_sock(srv);
    return 0;
}
