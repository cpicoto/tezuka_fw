# AllStarLink node on the board: setup

The `*_dvbt_asl` images carry an AllStarLink (ASL3) node next to DVB-T. It is a
**hub node**: other nodes and IAX clients can link through it. If you switch it
on, its sound is also the AllStar sound of the DVB-T transmitter ("Sound on
DVB-T" below). Received DVB-T sound goes to AllStar only for callsigns you
allow, and only if you switch that on too. AllStar never keys the transmitter.

Tested on the build machine only (`doc/allstar_validation.md`). Not yet run on
a board, and never yet registered with AllStarLink.

## Turning it on

The node does nothing until `/boot/asl/node.conf` exists on the SD card.

From the dashboard: open **AllStar node** in a browser that is paired with the
board, enter the node number and callsign (and the password, if the node is to
register), and save. The node starts then and every time the board does.

Or by hand, on the board:

```sh
mkdir -p /boot/asl
cp /usr/share/asl3-node/node.conf.example /boot/asl/node.conf
vi /boot/asl/node.conf            # node number, callsign, password
asl_node check                    # says what is wrong, if anything
/etc/init.d/S98allstar start
asl_node status
```

The file can also be edited on a PC with the card in it. To turn the node off
for good, rename the file and run `/etc/init.d/S98allstar stop`.

| Setting | Meaning | Default |
|---|---|---|
| `NODE` | Node number. 1000 to 1999 are private: never registered. | needed |
| `CALLSIGN` | Sent as the node's Morse identification. | needed |
| `PASSWORD` | Node password from the AllStarLink portal. Without it the node is not registered. | none |
| `IAX_PORT` | UDP port for links. | 4569 |
| `STATS` | `yes` reports activity to stats.allstarlink.org. | `no` |
| `DVBT_AUDIO` | `yes` sends the node's sound to the DVB-T transmitter. | `no` |
| `DVBT_RX_AUDIO` | `list` or `api` lets received DVB-T sound of allowed callsigns go to AllStar. | `off` |
| `APP_VOICE` | `yes` lets paired programs and browsers talk and listen through the node: `doc/allstar_voice.md`. | `no` |
| `DVBT_RX_ALLOW` | The callsigns for `list`, with commas or spaces. | none |
| `RADIO` | `fm` makes the board an FM voice radio on 70 cm or 2 m in place of DVB-T: `doc/allstar_fm_radio.md`, with the `FM_` settings. `usb` leaves the radio with DVB-T and gives the node a radio interface on the USB port, such as a SHARI: `doc/allstar_usb_radio.md`, with the `USB_` settings. | `dvbt` |
| `IAX_BIND` | Address the link port listens on. `127.0.0.1` keeps the node off the network. | `0.0.0.0` |
| `LOOKUP` | `dns` finds nodes through AllStarLink, `file` only those you list. | `dns` |
| `REGISTRAR` | Registration server. | `register.allstarlink.org` |

**Use a new node number.** Do not enter one that is running somewhere else: the
two would take the registration from each other.

For incoming links, forward the UDP port on the router to the board, and give
the same port for the server on the AllStarLink portal. Outgoing links need
neither.

The password is stored in clear text on the card, which has no file
permissions: whoever has the card or root on the board can read it.

## Sound on DVB-T

With `DVBT_AUDIO=yes` (on the page: **Send the node's sound on DVB-T**) viewers
hear the linked nodes as the sound stream on PID 0x645, labelled AllStar.

- **It never switches the transmitter on.** The sound is part of the signal
  while the transmitter is on for another reason: a repeated signal, or netmode.
- It needs the DVB-T multiplexer to be on (repeater page). It does not need the
  aux stream, and a PC can go on sending video there: the node's sound then
  takes the place of the sound in that stream, and the video stays.
- Receivers play the first sound stream. To make it this one, set **Default
  audio for receivers** to AllStar on the repeater page.
- Everything the node says goes with it: announcements, courtesy tones and its
  Morse identification. When nobody talks, silence is sent.
- **Whoever links to the node is heard on the air.** Use the allow list below
  to say who may.
- It is part of DVB-T and DVB-T2 signals, not of FM or AM ATV. A channel that
  carries less than 160 kbit/s (62.5 and 125 kHz, and 250 kHz in the slowest
  modes) goes without it.
- It takes about 105 kbit/s of the channel (MPEG-1 layer II, 96 kbit/s, 48 kHz,
  the format of ordinary DVB sound) and is dropped, not the picture, when the
  channel is full.
- It is about a third of a second late in the node and the bridge, and up to
  half a second more in the DVB-T signal and the receiver's buffer.

## DVB-T sound to AllStar

The other way is a setting of its own, `DVBT_RX_AUDIO` (on the page: **Send
received DVB-T sound to AllStar**), and off unless you change it. Every linked
node then hears the received station while it talks.

| `DVBT_RX_AUDIO` | Who goes to AllStar |
|---|---|
| `off` | Nobody. |
| `list` | Stations whose callsign is in `DVBT_RX_ALLOW`, for example `W7ABC, K7XYZ`. |
| `api` | The one callsign a paired program names, for as long as it repeats it. The program knows the users, as HiDesReceiver does with its audio redirect flag. |

There is no setting that lets everybody pass: the station's rule is that a user
without the audio-redirect flag must never go out over IAX.

**Who is it?** The board takes the callsign from the received signal: the first
word of the service name, without a final `-SDR` or `_SDR`, in capital or small
letters. `W1AW`, `w1aw_sdr` and `W1AW LibreSDR-3A7F` are all W1AW. These
boards send their callsign there; for another transmitter, set its service name.

- A signal that names no callsign never goes to AllStar, in any setting.
- The name is only as honest as the sender: anybody can put a listed callsign
  in their signal. The same is true of HiDesReceiver.
- When the signal is lost, jumps or changes, the name is forgotten until the
  signal gives it again, usually within 2 seconds. A weak signal with errors in
  its sound is therefore silent on AllStar for moments.
- The list and the program's permission are looked at five times a second, also
  in the middle of a transmission. Changing only the list does not restart the
  node; changing `DVBT_RX_AUDIO` does.
- `DVBT_RX_ALLOW` is this board's own list. It is not connected to the redirect
  flags in HiDesReceiver: keep both in step, or use `api`.

**What goes out.** The first sound stream of the received program: MPEG, AAC or
AC-3. PID 0x645 is passed over, because that is a repeater's AllStar sound.
Not from FM or AM ATV, which name no station.

- The node is keyed while there is sound above -40 dB, and released after one
  second without. So a long transmission with pauses is many short ones. Sound
  without any pause for 3 minutes runs into the node's time-out (`totime`), as
  on any repeater.
- Viewers hear the station in its own signal, so the node does not repeat it on
  PID 0x645 (`duplex = 3`).
- Telephone tones in the received sound do not command the node.
- It is at least 0.2 s late, more on narrow channels, on top of the delay of
  the DVB-T signal.
- **Do not let HiDesReceiver send the same station to the same node** at the
  same time: it would be heard twice.

### For a program

With `DVBT_RX_AUDIO=api`, a paired program that may transmit (Operator or
Administrator) says who may pass, for up to 300 seconds, and repeats it for as
long as it should go on:

```
POST /api/asl/rx_gate    {"callsign": "W7ABC", "seconds": 30}
                         {"ok":true,"callsign":"W7ABC","seconds":30,"new":true}
```

`"seconds": 0` ends it at once. If the program stops or loses the network, the
time runs out and nothing more goes to AllStar. It only counts while the signal
itself names that callsign, so it does not pass on to the next station. One
callsign at a time: a new one replaces the old. `GET /api/asl/status` tells the
program what is received:

```
"rx_audio": {"mode":"api", "state":"talking", "station":"W7ABC LibreSDR-3A7F", "callsign":"W7ABC", "lease_s":27}
```

`state` is `off`, `no_signal`, `no_sound`, `no_callsign`, `not_allowed`, `quiet`
(allowed, nobody talks) or `talking`. HiDesReceiver does not use this yet.

## The dashboard page

**AllStar node** shows whether the node runs and is registered, and its links,
with who is talking. It connects to a node (talk and listen, or listen only),
disconnects a link, starts, stops and restarts the node, and changes the number,
callsign, password, port, statistics, the sound to and from DVB-T, and the FM radio. The other settings, and the three files
below, are for a text editor; saving on the page keeps them and any comments.

It only works in a browser paired with the board. **Stop** lasts until the board
starts again. The page never shows the password, only whether one is saved.
Over plain `http://` the password crosses your network unencrypted when you
save it: set it on a network you trust, or over the board's `https://` address.

The page uses these requests of `dvbt_tx_daemon` (port 8089, pairing token):

```
GET  /api/asl/status       running, registered, links (node, direction, mode, talking, time),
                           dvbt_audio (switched on), audio_arrives, mux_enabled,
                           rx_audio (see above), radio, fm
GET  /api/asl/config       settings; of the password only password_set
POST /api/asl/config       any of {node, callsign, password, iax_port, stats, dvbt_audio, rx_audio, rx_allow,
                           timezone, radio, fm_... (doc/allstar_fm_radio.md)};
                           restarts the node, except for rx_allow and the FM levels
POST /api/asl/test         {action}       time, id, status, parrot or tone: said or played here,
                           not on linked nodes. With radio "fm" the node transmits
POST /api/asl/rx_gate      {callsign, seconds}   see above; the role that may transmit is enough
POST /api/asl/connect      {node, mode}   mode: transceive or monitor
POST /api/asl/disconnect   {node}
POST /api/asl/power        {action}       start, stop or restart
```

A refused request answers 4xx with `{"ok":false,"error":"..."}`. Every change is
in the board's access log; of `rx_gate`, each new callsign, not every repeat. The daemon runs `asl_node json ...` for each request,
in a thread of its own, so the transmitter's controls never wait for the node.

## Everyday commands

```sh
asl_node status                              # uptime, registration, restarts
asl_node cli rpt lstats 63999                # links
asl_node cli rpt cmd 63999 ilink 3 2000      # connect to node 2000
asl_node cli rpt cmd 63999 ilink 11 2000     # disconnect it
asl_node cli database put allowlist/63999 2000 ok    # only listed nodes may connect
asl_node cli database put denylist/63999 2001 no     # or: all but these
```

(`63999` stands for your own number.)

The allow and deny lists are copied to the card when the node stops cleanly,
which includes a normal reboot. After a power cut, changes made since the last
stop are lost.

## Your own additions

Three optional files in `/boot/asl/` are added to the end of Asterisk's files:

| File | Added to | For |
|---|---|---|
| `rpt.local.conf` | `rpt.conf` | Node options, private nodes. |
| `iax.local.conf` | `iax.conf` | IAX clients and peers. |
| `ext.local.conf` | `extensions.conf` | Extra dialplan. |

A private node that AllStarLink does not know, in `rpt.local.conf`:

```
[nodes](+)
1998 = radio@192.168.1.50:4569/1998,192.168.1.50
```

Give the node's address again after the comma. ASL3's own examples have `NONE`
there, which turns the address check off: anybody who claims to be node 1998
could then connect.

An IAX client that may call the node, in `iax.local.conf`:

```
[myclient](iaxrpt)
secret = a-long-password
```

These files can change anything, including which audio drivers are configured.
The rule for this station is that a user without the audio-redirect flag must
never go out over IAX: do not connect received audio to the node here. Use
`DVBT_RX_AUDIO`.

## How it runs

- Asterisk runs as the user `asterisk`, not as root, at normal priority. The
  DVB-T receiver keeps its higher one.
- Its configuration is written at each start to `/run/asl3/etc`, which is RAM,
  readable by root and `asterisk` only. Logs are in `/run/asl3/log`, also RAM:
  `messages.log` and `console.log` start over at 512 kB, keeping one old copy.
- `asl_dvbt_bridge` turns the node's sound into MPEG audio for the transmit
  daemon, as the same user, and is started again if it ends.
- `asl_dvbt_rx` is the only program that sends sound to the node, and runs only
  with `DVBT_RX_AUDIO=list` or `api`, in the same way. The receive daemon gives it
  the received sound and name (`app/dvbt/src/dvbt_asl_rx.h`).
- If Asterisk dies it is started again after 5 seconds, then 10, and so on up to
  5 minutes. `asl_node status` shows the last restarts.
- The start waits up to two minutes for the clock, because registration needs
  the right date.
- The only port it opens to the network is the link port. Sound from and to
  DVB-T passes through UDP ports 15645 to 15648 on 127.0.0.1. ASL3's shared public logins and the
  manager port are off.
- Firmware updates do not touch `/boot/asl`.
