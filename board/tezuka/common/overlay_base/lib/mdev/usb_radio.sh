#!/bin/sh
# From mdev.conf, for a new /dev/bus/usb/<bus>/<device>: gives a USB radio interface to the group audio, so that
# Asterisk can use push to talk without being root. Other USB devices stay with root.
# The sound chips are those of usb_known in asl_node.
b=${MDEV#bus/usb/}; d=${b#*/}; b=${b%/*}
while [ "${b#0}" != "$b" ]; do b=${b#0}; done
while [ "${d#0}" != "$d" ]; do d=${d#0}; done
s=/sys/dev/char/189:$(((b - 1) * 128 + d - 1))
read -r v 2> /dev/null < "$s/idVendor"
read -r p 2> /dev/null < "$s/idProduct"
case "$v:$p" in 0d8c:0008|0d8c:000[c-f]|0d8c:001[23]|0d8c:013[ac]|0d8c:6a??) chgrp audio "/dev/$MDEV" ;; esac
