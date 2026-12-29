# AllStarLink node on the board: setup

The `*_dvbt_asl` images carry an AllStarLink (ASL3) node next to DVB-T. It is a
**hub node**: other nodes and IAX clients can link through it. It has no audio
connection to the DVB-T receiver or transmitter, so nothing received by DVB-T
goes out to AllStar and AllStar never keys the transmitter. That connection is
phase 4 of `doc/allstar_port_plan.md`.

Tested on the build machine only (`doc/allstar_validation.md`). Not yet run on
a board, and never yet registered with AllStarLink.

## Turning it on

The node does nothing until `/boot/asl/node.conf` exists on the SD card. On the
board:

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

## Everyday commands

```sh
asl_node status                              # uptime, registration, restarts
asl_node cli rpt lstats 63999                # links
asl_node cli rpt cmd 63999 ilink 3 2000      # connect to node 2000
asl_node cli rpt cmd 63999 ilink 1 2000      # disconnect it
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
never go out over IAX: do not connect received audio to the node here.

## How it runs

- Asterisk runs as the user `asterisk`, not as root, at normal priority. The
  DVB-T receiver keeps its higher one.
- Its configuration is written at each start to `/run/asl3/etc`, which is RAM,
  readable by root and `asterisk` only. Logs are in `/run/asl3/log`, also RAM:
  `messages.log` and `console.log` start over at 512 kB, keeping one old copy.
- If Asterisk dies it is started again after 5 seconds, then 10, and so on up to
  5 minutes. `asl_node status` shows the last restarts.
- The start waits up to two minutes for the clock, because registration needs
  the right date.
- The only port it opens is the link port. ASL3's shared public logins and the
  manager port are off.
- Firmware updates do not touch `/boot/asl`.
