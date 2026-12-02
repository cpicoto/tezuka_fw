#!/usr/bin/env bash
# Live DVB-T receiver bridge (pre-bitstream mode until Vivado system_top.bin is built).
#
# Modes:
#   Default (1255 MHz, 6 MHz BW, FEC 1/2 -> http://192.168.2.1:8088/):
#     ./sw/run_live_bridge.sh [SDR_IP=192.168.2.1]
#   Local 435.25 MHz test (435.25 MHz, 2 MHz BW, FEC 2/3 -> http://192.168.2.1:8088/):
#     ./sw/run_live_bridge.sh --435 [SDR_IP=192.168.2.1]
#   Local workstation Web UI (http://localhost:8088/):
#     ./sw/run_live_bridge.sh --local [--435] [SDR_IP=192.168.2.1]
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="sdr"
FREQ_HZ=1255000000
FREQ_MHZ=1255.0
BW_MHZ=6
FS_HZ=6857143
BW_HZ=6500000
FEC_RATE="1/2"
GI_SEL=0
WEB_PORT=8088
SDR_IP="192.168.2.1"
IIO_BLK=524288

while [ $# -gt 0 ]; do
    case "$1" in
        --local) MODE="local"; shift ;;
        --435)
            FREQ_HZ=435250000
            FREQ_MHZ=435.25
            BW_MHZ=2
            FS_HZ=6857143
            BW_HZ=2500000
            FEC_RATE="2/3"
            IIO_BLK=524288
            shift
            ;;
        --1255)
            FREQ_HZ=1255000000
            FREQ_MHZ=1255.0
            BW_MHZ=6
            FS_HZ=6857143
            BW_HZ=6500000
            FEC_RATE="1/2"
            IIO_BLK=524288
            shift
            ;;
        --fec) FEC_RATE="$2"; shift 2 ;;
        --gi)  GI_SEL="$2"; shift 2 ;;
        --port) WEB_PORT="$2"; shift 2 ;;
        *) SDR_IP="$1"; shift ;;
    esac
done

DECIM=1
[ "${BW_MHZ}" = "2" ] && DECIM=3
DECIM_FILE="${TMPDIR:-/tmp}/dvbt_rx_decim"
printf '%s\n' "${DECIM}" > "${DECIM_FILE}"

echo "[bridge] Configuring ${SDR_IP} AD9363A (LO=${FREQ_HZ} Hz, FIXED shared Fs=${FS_HZ} SPS, RX BW=${BW_HZ} Hz, RX decim=${DECIM}x, FEC=${FEC_RATE}, slow_attack AGC)..."
iio_attr -u "ip:${SDR_IP}" -c ad9361-phy -i voltage0 sampling_frequency "${FS_HZ}" >/dev/null
iio_attr -u "ip:${SDR_IP}" -c ad9361-phy out voltage_filter_fir_en 0 >/dev/null 2>&1 || true
iio_attr -u "ip:${SDR_IP}" -d ad9361-phy ensm_mode fdd >/dev/null 2>&1 || true
iio_attr -u "ip:${SDR_IP}" -c ad9361-phy -i voltage0 rf_bandwidth "${BW_HZ}" >/dev/null
iio_attr -u "ip:${SDR_IP}" -c ad9361-phy -o altvoltage0 frequency "${FREQ_HZ}" >/dev/null
iio_attr -u "ip:${SDR_IP}" -c ad9361-phy -i voltage0 gain_control_mode slow_attack >/dev/null

if [ "${MODE}" = "local" ]; then
    echo "[bridge] Starting live DVB-T receiver on http://localhost:${WEB_PORT}/ (Ctrl-C to stop)..."
    exec iio_readdev -u "ip:${SDR_IP}" -b "${IIO_BLK}" cf-ad9361-lpc voltage0 voltage1 \
        | "${ROOT_DIR}/sw/pl_demod_live" -g "${GI_SEL}" -D "${DECIM_FILE}" \
        | "${ROOT_DIR}/sim/dvbt_rx_daemon" -i - -r "${FEC_RATE}" -S "${SDR_IP}" -F "${FREQ_MHZ}" -B "${BW_MHZ}" -w "${WEB_PORT}" -W "${ROOT_DIR}/web"
else
    echo "[bridge] Streaming live decoded MPEG-TS to BOTH http://localhost:${WEB_PORT}/ and http://${SDR_IP}:8088/ (Ctrl-C to stop)..."
    exec iio_readdev -u "ip:${SDR_IP}" -b "${IIO_BLK}" cf-ad9361-lpc voltage0 voltage1 \
        | "${ROOT_DIR}/sw/pl_demod_live" -g "${GI_SEL}" -D "${DECIM_FILE}" \
        | "${ROOT_DIR}/sim/dvbt_rx_daemon" -i - -r "${FEC_RATE}" -S "${SDR_IP}" -F "${FREQ_MHZ}" -B "${BW_MHZ}" -w "${WEB_PORT}" -W "${ROOT_DIR}/web" -o - \
        | nc "${SDR_IP}" 9000
fi
