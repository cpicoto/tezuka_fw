# AllStar node with a USB radio interface (SHARI and others)

The AllStarLink node of the `*_dvbt_asl` images can use a radio interface on the
board's USB port instead of the board's own radio chip. DVB-T then goes on as usual:
the radio chip stays with it, and the node has its own radio on 2 m or 70 cm.

**State: tested in emulation, and on a PlutoSky R2 with one interface.** See the last two sections.

## Which interfaces

Those that app_rpt's `chan_simpleusb` knows: a C-Media CM108, CM108AH, CM108B, CM119,
CM119A or CM119B sound chip whose GPIO pins carry push to talk and the carrier signal. SHARI
and its relatives (an SA818 radio module with such a chip) are of this kind.

An SA818 or SA868 module on a CH340 serial chip can be set from the AllStar page: see
"Frequency and tones". Any other radio keeps what it was set to elsewhere.

## Connecting

1. The board's USB port must become a USB host. With an OTG adapter that connects the ID
   pin it does so by itself. For an adapter that does not, there is `USB_HOST=force`.
2. **Power.** On boards that are fed through that same USB port (the PlutoSky R2 can be), the
   board and the interface both need 5 V from elsewhere: an OTG adapter or hub that
   feeds the board while the board is the host. Not every adapter can do that.
   An SA818 can take about 1 A while it transmits; do not take that from the board.
   **PlutoSky R2** (from its schematic, not measured): feed the board at the DEBUG connector,
   which goes straight to its 5 V, and connect the interface to USB2.0. As host the board
   switches its 5 V through to USB2.0, so the supply at DEBUG must be enough for both.
   Its ID signal is on the SBU pins of USB2.0, where common USB-C adapters connect
   nothing: `USB_HOST=force` is needed. The board cannot tell whether USB2.0 itself gets 5 V.
3. How a HAT for a Raspberry Pi gets its 5 V differs: from the Pi's pin header, or from its
   USB plugs. Check the board or the maker's drawing before connecting anything.
   Example: the "Allstar Raspberry 2/3/4 RF Node" board (2024/07, CM108B, CH340C, SA818S) has no
   pin header. Judging by its tracks, any of its three USB connectors feeds all of it, so plug in only one.
   Its USB-C is reported to give the sound chip with the plug one way up and the
   serial chip the other way up. The node needs the sound chip (USB ID `0d8c`).
   Only the chips that the driver takes count as a radio, and only their USB devices are open to the node.
4. While the port is a host, the board's USB network and serial console are gone. Use Ethernet.

Never use `USB_HOST=force` with a PC on that port: both sides would then feed the cable.
The node refuses it while a PC is talking to the board, but it cannot see a cable that
is plugged in later.

## Settings

On the AllStar page: Radio, "USB radio interface". Or in `/boot/asl/node.conf`:

| Setting | Values | |
|---|---|---|
| `RADIO` | `usb` | |
| `USB_HOST` | `auto` (default), `force` | who decides that the port is a host |
| `USB_COS` | `usbinvert` (default), `usb` | the carrier signal is active low or active high |
| `USB_RX_LEVEL` | 0 to 999, default 500 | sound from the radio |
| `USB_TX_LEVEL` | 0 to 999, default 500 | sound to the radio |
| `USB_RX_BOOST` | `no` (default), `yes` | automatic gain of the sound chip's input |
| `USB_DTMF` | `no` (default), `yes` | telephone tones received by the interface command the node |
| `APP_VOICE` | `no` (default), `yes` | browsers and paired apps may talk and listen |

The levels and the automatic gain have a card of their own on the page, "USB radio levels". They
count at once, without a restart of the node. **Measure** shows the sound of the last second from
and to the interface: talk to it from another radio and set the receive level so that the loudest
moments reach about -6 dB. The rest needs a restart of the node, which the page does.

The page says whether the interface is there: "Connected", "Not found on the USB port", or
that the port is not in host mode. It may be plugged in while the node runs.

With `USB_DTMF=yes` anybody who is heard can connect and disconnect nodes with telephone tones.

**The interface transmits as soon as somebody talks on a linked node, and with the
announcements.** The board's TX INHIBIT switch does not stop it: that one is for the radio
chip. app_rpt's own time limit (180 s) applies. Stop the node to be sure that it is quiet.

With `APP_VOICE=yes` a browser or a paired app (`doc/allstar_voice.md`) talks to the linked nodes
**and on the interface's frequency**, and hears both. It joins the node as a client without a name,
so nothing is announced and other nodes do not see it. The node's sound is not on DVB-T, nor
DVB-T sound on the node.

The node is half duplex (`duplex = 1`), as these interfaces have one radio.

## Frequency and tones

The card "USB radio frequency" sets receive and transmit frequency, channel width, tones (CTCSS,
or DCS where the module already has one), squelch and volume. They are written to the radio module, which keeps
them without power. They are not in `node.conf`.

The module is set over the interface's serial chip (CH340, USB ID `1a86`). Where a USB-C plug reaches
either that or the sound chip:

1. Turn the plug over at the interface. The AllStar node has no radio now.
2. The page shows the card with the module's settings. Change them and press "Write to the radio".
3. Turn the plug back. The node finds the sound chip again.

A CH340 is in many other things too, and the board cannot tell them apart: opening the page asks the one that is there
for a radio's settings. So connect no other CH340 adapter. With two of them none is asked, and the page says so.

With only the sound chip there, the card shows what was last read or written (kept in
`/boot/asl/usb_radio`). It does not notice when the radio was set elsewhere in the meantime.

Before writing, the program reads the module. It writes only when something differs, reads again
and reports a difference. The module refuses a frequency outside its own band. It has 38 CTCSS tones; 69.3 Hz
is not among them. The volume cannot be read back, and it changes the receive level: measure again after changing it.
Nothing is transmitted by this. Stay within the band plan and your licence: the page allows
420.01 to 449.99 and 144.01 to 147.99 MHz.

Squelch 0 is always open. The node then takes noise for a station all the time and sends it to the linked nodes.

API: `GET` and `POST /api/asl/usb_radio`, for administrators (`app/dvbt/src/dvbt_asl.h`).

## With DVB-T on the same mast

A strong DVB-T transmitter near the antenna can block the interface's receiver, and the
other way round. Keep the antennas apart.

## When the USB port freezes

Seen once on a PlutoSky R2: while the interface transmitted, the port stopped moving data. The node
was then deaf, though the interface still looked connected, until it was unplugged for a moment. The interface did stop
transmitting that time, but its release goes over USB too, so that is not certain. The cause is not known. Transmitted
signal getting into the USB cable, or a dip of the 5 V, are possible: keep the antenna away from cable and board,
use a short shielded cable with a ferrite, and a supply that is strong enough.

While the node runs with `RADIO=usb`, `asl_node` looks once a second whether the port still interrupts and sound still
comes in. When nothing moves for about 2 seconds (sound alone: 5), it switches the port off for 3 seconds and on again.
The page counts these resets. At the third time within ten minutes the port stays off, and the page says so;
starting the node again switches it on, unless a computer is on the port or the node no longer uses a USB radio. The log is `/run/asl3/log/restarts.log`.

Switching the port off also cuts the power of an interface that is fed by it alone, and so ends a transmission.
Tried on a PlutoSky R2 by hand: with the port off for 10 seconds the interface's lights went out, and the node
found it again by itself afterwards. An interface with a supply of its own keeps its power.

## Tested on a PlutoSky R2

- With the board powered at DEBUG and the interface on USB2.0 with a C to C cable, host mode
  forced: the port feeds the interface and its CM108B sound chip (`0d8c:0012`) is found.
- Speech from a handheld radio arrives, and the carrier signal follows it (`usbinvert`).
- With the node: speech from a handheld radio is received, the node keys the interface for
  announcements, and it stays on USB while it transmits (95 s in all, no USB error). With the
  automatic gain off, speech at `USB_RX_LEVEL=680` just reached full scale; about 450 leaves room.
- With the plug turned over the serial chip (`1a86:7523`) is found, and the module (SA818S V1.2) says its
  settings. A new squelch was written from the page and read back.
- A board with a saved password brings its older `/etc/group` back at every start, so the node
  was not in the group `audio` and did not find the interface. `asl_node` now puts that right.
- Without `CONFIG_USB_EHCI_TT_NEWSCHED` the kernel often refuses the sound stream: "cannot
  submit urb 0, error -28: not enough bandwidth". The sound chip then opens but gives no
  sound. The common kernel configuration now has the option on. With it the node opens the
  interface on a PlutoSky R2 and measures its sound. `uImage` must be installed too, not only the
  root file system.

## Not tested yet

- the reset on a real board of a port that is really frozen (done with a simulated port, and by hand with one that worked)
- a new frequency, tones, width and volume on a real radio module (done with a simulated one, `tools/asl3/sa818_sim.py`)
- how the transmission sounds and its deviation at each `USB_TX_LEVEL`
- long transmissions, and the 5 V of the port measured during one
- the load of the board's CPU with DVB-T and this together

Tests that need no board: `tools/asl3/test_usb.sh`, and `WITH=usb tools/asl3/test_voice.sh` for the voice.
