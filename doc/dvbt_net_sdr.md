# DVB-T images: network SDR access and the root password

## Network SDR access is off by default

Two services let any client on the network retune and key the transceiver
without logging in:

- `iiod` (TCP 30431, and the USB IIO function), used by SDR applications
  (SDR++, SDRangel, GNU Radio, `iio_info -u ip:...`).
- `maia-httpd` (TCP 80 and 443), whose API drives the AD9361 directly.

On the `*_dvbt` images they are no longer reachable from the network unless a
switch file exists. Other images are unchanged.

| Switch file absent (default) | Switch file present |
|---|---|
| `iiod` is not started; the USB IIO function is not created | `iiod` runs as before |
| `maia-httpd` listens on `127.0.0.1:8000` only | `maia-httpd` listens on ports 80 and 443 as before |
| busybox `httpd` serves the Dashboard (static files in `/root`) on port 80, `socat` adds TLS on 443 | `maia-httpd` serves the Dashboard |
| the MQTT broker listens on `127.0.0.1:1883`; from the network it is reached as WebSocket only (9001, 9002 with TLS) and refuses commands that tune, key, calibrate or feed the transceiver or choose its reference clock (`/etc/mosquitto/dvbt.acl`) | the broker takes every command on 1883, 9001 and 9002 |
| `dvbt_tx_daemon` forwards the Maia pages to `127.0.0.1:8000` for paired users whose role allows it | same, to port 80 |

To turn network SDR access on, create the switch file and reboot:

```sh
touch /boot/dvbt/net_sdr      # SD card
# or, on a board that boots from flash:
touch /mnt/jffs2/net_sdr
reboot
```

Remove the file and reboot to turn it off again. `/usr/sbin/net_sdr_enabled`
is the one place that decides; `S23udc`, `S60maia-httpd` and `S99dvbt` ask it.

What still works with the switch off: the Dashboard, the DVB-T receiver and
transmitter pages and their APIs (8088, 8089, 8488, 8489), the updater, SSH. The DVB-T daemons use the AD9361 through sysfs, not through `iiod`.

What needs the switch on: SDR applications that connect over the network or
over USB IIO, the "external SDR" mode of the transmitter page when the SDR
application runs on another computer, and the Dashboard's own Maia SDR page
on port 80 (the copy behind the transmitter page's port keeps working), the
Dashboard's controls for frequency, gain, sampling rate, bandwidth, frequency
correction, reference clock, signal generator, GPIO and the DVB-S modes, and MQTT clients on other computers that
use port 1883 or those commands.

The broker itself has no login. Values can be read by anyone on the network,
and the settings of the Dashboard (Persistent page, VPN, operator, reboot) can
be changed, among them the stored frequency correction and reference clock, which
act at the next start. Do not forward ports 1883, 9001, 9002 or 30431 on a router.

## Root password warning

Every image ships with the same public factory password for root. While it is
unchanged, the Dashboard shows a banner on every page, with a form to change
it. The banner asks `dvbt_tx_daemon` (`GET /api/admin/rootpw`), so it shows
only in a browser paired with the board as an administrator.

`POST /api/admin/rootpw` with `{"current": "...", "new_password": "..."}`
changes it through `/usr/sbin/dvbt_rootpw`: the current password must be
right, the new one needs 10 or more printable ASCII characters. The password
database is saved in `/mnt/jffs2/etc` (the same place `device_passwd` uses)
and restored at boot by `S21misc`.
