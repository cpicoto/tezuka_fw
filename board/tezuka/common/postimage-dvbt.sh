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

# Boot console on the serial port only. The shared environment puts it on USB
# (usbacm) as well; with the USB port on a PC a PlutoSky R2 then stayed in the
# boot menu for good (issue 69): any character received ends the countdown, and
# the USB link to the PC was failing. These repeater boards must start
# unattended. U-Boot imports this file before it shows the menu, so this also
# holds with an older BOOT.bin. To have the menu on USB again, put ",usbacm"
# back on the stdin, stdout and stderr lines of uEnv.txt.
sed -i 's/serial@e0001000,usbacm/serial@e0001000/g' "$UENV"
if grep -q '^std[a-z]*=.*usbacm' "$UENV"; then
	echo "postimage-dvbt: uEnv.txt still has the USB console" >&2
	exit 1
fi
echo "postimage-dvbt: uEnv.txt console on the serial port only"

# No boot menu: it waits 10 s, and any character on the serial port during that
# time, noise included, ends the countdown and the board never starts. With 0
# U-Boot runs the first entry at once. Not -2: this U-Boot then stays at its
# prompt. To have the menu again, set bootdelay=10 in uEnv.txt on the card.
sed -i 's/^bootdelay=.*/bootdelay=0/' "$UENV"
grep -q '^bootdelay=0$' "$UENV" || { echo "postimage-dvbt: no bootdelay in uEnv.txt" >&2; exit 1; }
echo "postimage-dvbt: uEnv.txt starts without the boot menu"

# Firmware update rollback (dvbt_fwupdate, doc/dvbt_fwupdate.md). uenvboot runs
# uenvcmd after importing this file and before loading the kernel, ramdisk,
# devicetree and bitstream. While /dvbt_update/pending exists a new image is on
# trial: the first boot marks it tried; a second boot without the confirmation
# (which deletes pending) loads each file from /dvbt_update/backup instead.
# uenvboot expands $uenvcmd unquoted (test -n $uenvcmd), which U-Boot's old
# hush parser does not survive for a value full of ';' and nested ifs, so
# uenvcmd is one word and the script lives in fwupdate_boot.
sed -i '/^uenvcmd=/d; /^fwupdate_boot=/d' "$UENV"
cat >> "$UENV" << 'EOF'
uenvcmd=run fwupdate_boot
fwupdate_boot=if test -e mmc 0 /dvbt_update/pending; then if test -e mmc 0 /dvbt_update/tried; then echo fwupdate: unconfirmed update, booting the backup; if test -e mmc 0 /dvbt_update/backup/${kernel_image}; then setenv kernel_image dvbt_update/backup/${kernel_image}; fi; if test -e mmc 0 /dvbt_update/backup/${ramdisk_image}; then setenv ramdisk_image dvbt_update/backup/${ramdisk_image}; fi; if test -e mmc 0 /dvbt_update/backup/${devicetree_image}; then setenv devicetree_image dvbt_update/backup/${devicetree_image}; fi; if test -e mmc 0 /dvbt_update/backup/${bitstream_image}; then setenv bitstream_image dvbt_update/backup/${bitstream_image}; fi; else echo fwupdate: trial boot of an update; fatwrite mmc 0 ${loadbootenv_addr} /dvbt_update/tried 1; fi; fi
EOF
echo "postimage-dvbt: uEnv.txt uenvcmd (fwupdate rollback)"
