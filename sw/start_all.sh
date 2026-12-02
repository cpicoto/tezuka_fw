#!/usr/bin/env bash
# Start both the LibreSDR DVB-T RX bridge (:8088) and TX Web Control Panel (:8089).
# Usage: ./sw/start_all.sh [SDR_IP=192.168.2.1]
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOG_DIR="${ROOT_DIR}/logs"
mkdir -p "${LOG_DIR}"
SDR_IP="${1:-192.168.2.1}"

pkill -f "dvbt_tx_web.py" 2>/dev/null || true
pkill -f "pl_demod_live" 2>/dev/null || true

nohup python3 "${ROOT_DIR}/sw/dvbt_tx_web.py" --sdr "${SDR_IP}" --port 8089 >"${LOG_DIR}/dvbt_tx_web.log" 2>&1 </dev/null &
nohup "${ROOT_DIR}/sw/run_live_bridge.sh" --1255 "${SDR_IP}" >"${LOG_DIR}/dvbt_rx_bridge.log" 2>&1 </dev/null &
sleep 1
echo "Started LibreSDR DVB-T services for ${SDR_IP}:"
echo "  RX Monitor : http://localhost:8088/  (and http://${SDR_IP}:8088/)"
echo "  TX Control : http://localhost:8089/"
