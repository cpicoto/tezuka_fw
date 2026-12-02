#pragma once
// HTTP/1.1 API server, LibreSDR proxy, SSDP LAN discovery, and single-instance shutdown.

#include "engine.h"
#include <atomic>
#include <string>

struct HttpResp {
    int status = 0;
    std::string body;
    std::string err;
};

HttpResp sdr_http_request(const std::string& host, int port, const std::string& path,
                          const std::string& method = "GET", const std::string& json_body = "",
                          int timeout_ms = 2500, const std::string& token = "");

Json discover_sdrs_ssdp(int timeout_ms = 1200);

void wake_http_server();

int run_http_server(CamEngine& engine, int port, const std::string& web_dir,
                    std::atomic<bool>& stop_flag, std::atomic<bool>* ready_flag = nullptr);
