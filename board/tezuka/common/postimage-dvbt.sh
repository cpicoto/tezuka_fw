#!/bin/sh
# Post-image step for the *_dvbt variants: run after postimage-sd.sh.
#
# The DVB-T images use both AD9361 channels (TX1/RX1 and TX2/RX2), but the
# shared U-Boot environment defaults to mode=1r1t (AD9364, one channel).
# U-Boot imports uEnv.txt from the SD card before adi_config_rf_mode runs,
# so a mode line there selects 2r2t for this image only.
set -e
BIN_DIR="$1"
UENV="$BIN_DIR/sdimg/uEnv.txt"

[ -f "$UENV" ] || { echo "postimage-dvbt: $UENV not found" >&2; exit 1; }
sed -i '/^mode=/d' "$UENV"
echo "mode=2r2t" >> "$UENV"
echo "postimage-dvbt: uEnv.txt mode=2r2t"
