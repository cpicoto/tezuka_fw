#!/usr/bin/env bash
# ============================================================================
# Install user-level systemd services so the workstation RX bridge (:8088)
# and TX web control panel (:8089) auto-start and auto-restart on boot/power loss.
#
# Usage:
#   ./scripts/install_systemd.sh [SDR_IP=192.168.2.1]
#   ./scripts/install_systemd.sh --uninstall
# ============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIT_DIR="${HOME}/.config/systemd/user"
PYTHON_BIN="$(command -v python3)"

if [ "${1:-}" = "--uninstall" ]; then
    systemctl --user disable --now libresdr-dvbt-rx.service libresdr-dvbt-tx.service 2>/dev/null || true
    rm -f "${UNIT_DIR}/libresdr-dvbt-rx.service" "${UNIT_DIR}/libresdr-dvbt-tx.service"
    systemctl --user daemon-reload
    echo "Removed LibreSDR DVB-T systemd user services."
    exit 0
fi

SDR_IP="${1:-192.168.2.1}"
mkdir -p "${UNIT_DIR}"

cat > "${UNIT_DIR}/libresdr-dvbt-rx.service" <<EOF
[Unit]
Description=LibreSDR DVB-T Fixed-Clock Live RX Bridge (:8088)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=${ROOT_DIR}
ExecStart=${ROOT_DIR}/sw/run_live_bridge.sh --1255 ${SDR_IP}
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
EOF

cat > "${UNIT_DIR}/libresdr-dvbt-tx.service" <<EOF
[Unit]
Description=LibreSDR DVB-T TX Web Control Panel (:8089)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=${ROOT_DIR}
ExecStart=${PYTHON_BIN} ${ROOT_DIR}/sw/dvbt_tx_web.py --sdr ${SDR_IP} --port 8089
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
EOF

systemctl --user daemon-reload
systemctl --user enable --now libresdr-dvbt-rx.service libresdr-dvbt-tx.service

echo "Installed and started user systemd services for SDR=${SDR_IP}:"
echo "  - libresdr-dvbt-rx.service  (http://localhost:8088/)"
echo "  - libresdr-dvbt-tx.service  (http://localhost:8089/)"
echo ""
echo "To auto-start after power loss BEFORE logging in to the desktop, run once:"
echo "  sudo loginctl enable-linger ${USER}"
echo ""
echo "Check status / logs anytime:"
echo "  systemctl --user status libresdr-dvbt-rx libresdr-dvbt-tx"
echo "  journalctl --user -u libresdr-dvbt-tx -f"
