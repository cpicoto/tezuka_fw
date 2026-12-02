#pragma once
// Unified Camera Control Driver:
//  1. OBSBOT UVC Extension Unit (XU) — Linux V4L2 UVCIOC_CTRL_QUERY & Windows DirectShow IKsControl
//  2. Universal USB UVC PTZ & Image Controls — Linux V4L2 ioctl & Windows DirectShow IAMCameraControl/IAMVideoProcAmp
//  3. VISCA-over-IP Network PTZ — UDP :52381 (Sony/PTZOptics/OBSBOT Tail) & TCP :5678

#include "json_lite.h"
#include <string>

struct ViscaCfg {
    bool enabled = false;
    std::string host;
    int port = 52381;
    std::string proto = "udp"; // "udp" | "tcp"
};

namespace camctrl {

bool is_obsbot_device(const std::string& video_dev);
bool ensure_awake(const std::string& video_dev);
bool sleep_if_obsbot(const std::string& video_dev);

Json get_camera_state(const std::string& video_dev, const ViscaCfg& visca);
Json apply_camera_action(const std::string& video_dev, const ViscaCfg& visca,
                         const std::string& action, const Json& value);

} // namespace camctrl
