#!/bin/bash
# The driver of the radio chip must not calibrate the transmitter by itself while that is off: it switches the TX LO on
# for it (a burst on the air). Checks the mode the transmit daemon and the start script leave, against a directory in
# place of the driver's settings, and that no source sets another one. See doc/tx_calibration_bursts.md.
# Needs python3, curl and unshare (root, or a system that lets users make namespaces). Use: make all && test/tx_cal_mode.sh
if [ -z "$TX_CAL_NS" ]; then
    [ "$(id -u)" = 0 ] && U= || U=-r
    unshare $U -mnpf --mount-proc true || { echo "FAIL tx_cal_mode.sh: no namespace here, run it as root"; exit 1; }
    exec env TX_CAL_NS=1 unshare $U -mnpf --mount-proc bash "$0" "$@"
fi
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mount -t tmpfs none /tmp && mount -t tmpfs none /sys/bus || exit 1
python3 - <<'P' || exit 1
import fcntl, socket, struct
fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))
P
D=/sys/bus/iio/devices/iio:device0; P=18090; fail=0
mkdir -p $D /boot/dvbt; echo ad9361-phy > $D/name; echo '{"pairing":false}' > /boot/dvbt/auth.json
is() { if [ "$(cat $D/calib_mode)" = manual_tx_quad ] && [ "$(cat $D/out_altvoltage1_TX_LO_powerdown)" = 1 ]; then echo "PASS $1"; else echo "FAIL $1: $(cat $D/calib_mode)"; fail=1; fi; }
req() { curl -s -m 10 -o /dev/null -w '%{http_code}' ${2:+-d "$2"} localhost:$P$1; }

echo auto > $D/calib_mode
eval "$(sed -n '/^IIO=/p;/^tx_mute()/,/^}/p' ../../package/dvbt/S99dvbt)"; tx_mute; is "start script"

echo auto > $D/calib_mode
./dvbt_tx_daemon -p $P -H web/tx_standalone.html > /tmp/tx.log 2>&1 & TX=$!
for _ in $(seq 50); do [ "$(req /api/tx/status)" = 200 ] && break; sleep 0.1; done
is "start of the transmit daemon"
echo auto > $D/calib_mode                       # as another radio program may leave it
[ "$(req /api/admin/sdr_mode '{"armed":true}')" = 200 ] || { echo "FAIL arm request"; fail=1; }
is "armed again"
kill $TX; wait $TX 2>/dev/null

# every line of code that writes the mode, in the program sources and in what goes into the image
W=$(grep -rnE '(write|>).*calib_mode|calib_mode.*(auto|manual)' src ../../package/dvbt ../../board/tezuka/common --include='*.c' --include='*.h' \
    --include='*.sh' --include='S[0-9]*' | grep -vE 'manual_tx_quad|"?tx_quad')
[ -z "$W" ]; if [ $? = 0 ]; then echo "PASS no source sets another mode"; else echo "FAIL another mode is set: $W"; fail=1; fi
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
