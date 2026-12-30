#!/bin/sh
#https://www.analog.com/media/cn/technical-documentation/user-guides/AD9364_Register_Map_Reference_Manual_UG-672.pdf
#
# PTT follower: drives AD9361 GPO0 (register 0x27 bit 4) and the ptt LED from
# TX DMA activity (the 7c420000.dma interrupt count). Checked once a second.
#
# The loop is fork-free (busybox ash builtins only) and touches the register
# only when the PTT state changes, plus a re-assert every 30 s in case
# something else rewrote 0x27. The log line in /tmp/lnb.txt is written on
# changes only; it used to be appended every second, which grew tmpfs (RAM)
# by about 4 MB a day.

read -r adphys < /sys/bus/iio/devices/iio:device0/name
tx_power_save=$(fw_printenv -n tx_power_save 2>/dev/null)

if [ "$adphys" = "ad9361-phy" ] ; then
        REG=/sys/kernel/debug/iio/iio:device0/direct_reg_access
        PHY=/sys/bus/iio/devices/iio:device0
else
        REG=/sys/kernel/debug/iio/iio:device1/direct_reg_access
        PHY=/sys/bus/iio/devices/iio:device1
fi
LO_PD=/sys/bus/iio/devices/iio:device0/out_altvoltage1_TX_LO_powerdown

# set_ptt 1|0: read-modify-write bit 4 of register 0x27 (GPO outputs; the
# other bits belong to the LNB control in switch_lnb.sh and are kept).
set_ptt()
{
        echo 0x27 > "$REG"
        CURRENT_VALUE=""
        read -r CURRENT_VALUE < "$REG"
        case "$CURRENT_VALUE" in
                0x[0-9a-fA-F]*) ;;
                *)
                        echo "Failed to retrieve the current register value." >> /tmp/watch.txt
                        exit 1 ;;
        esac

        if [ "$1" = 1 ] ; then
                RESULT_VALUE=$(( (CURRENT_VALUE & ~0x10) | 0x10 ))
        else
                RESULT_VALUE=$(( CURRENT_VALUE & ~0x10 ))
        fi
        # the IIO debugfs register write parses "%i %i", so decimal is fine
        echo "0x27 $RESULT_VALUE" > "$REG"

        if [ "$tx_power_save" = "yes" ] ; then
                if [ "$1" = 1 ] ; then echo 0 > "$LO_PD"; else echo 1 > "$LO_PD"; fi
        fi
        [ -e /sys/class/leds/ptt/brightness ] && echo "$1" > /sys/class/leds/ptt/brightness
}

ptt_log()
{
        echo "$(date) watchconsoleTX $1" >> /tmp/lnb.txt
}

# TX DMA interrupt count (sum of the per-CPU columns) into COUNT, no forks
read_tx_count()
{
        COUNT=0
        while read -r _irq _c0 _c1 _rest; do
                case "$_rest" in
                        *7c42*)
                                case "$_c0" in *[!0-9]*|"") _c0=0 ;; esac
                                case "$_c1" in *[!0-9]*|"") _c1=0 ;; esac
                                COUNT=$(( _c0 + _c1 ))
                                return ;;
                esac
        done < /proc/interrupts
}

echo manual_tx_quad > "$PHY/calib_mode"
#Manual GPIO
echo 0x26 0x10 > "$REG"

#MIO for plutoplus : MIO start at 906, EMIO at 960
#echo "906" > /sys/class/gpio/export
#echo out > /sys/class/gpio/gpio906/direction

set_ptt 0
ptt_log PTT_OFF
PTT=0
TICK=0

read_tx_count
LAST_COUNT=$COUNT

while :
do
        sleep 1
        read_tx_count
        if [ "$COUNT" -gt "$LAST_COUNT" ]; then NEW=1; else NEW=0; fi
        LAST_COUNT=$COUNT
        # The FM radio of the AllStar node (asl_fm) drives the line itself, to
        # the millisecond, and names its process here. When that is gone the
        # state of the line is unknown, so it is set again.
        OWNER=""
        [ -r /run/ptt_owner ] && read -r OWNER < /run/ptt_owner
        if [ -n "$OWNER" ] && [ -d "/proc/$OWNER" ]; then PTT=held; continue; fi
        TICK=$(( TICK + 1 ))
        if [ "$NEW" != "$PTT" ]; then
                PTT=$NEW
                TICK=0
                set_ptt "$PTT"
                if [ "$PTT" = 1 ]; then ptt_log PTT_ON; else ptt_log PTT_OFF; fi
        elif [ "$TICK" -ge 30 ]; then
                TICK=0
                set_ptt "$PTT"
        fi
done
