# AllStar on the DVB-T boards: how it is built and what was tested

Report of 30 December 2026. The same report as a PDF: [allstar_report.pdf](allstar_report.pdf).

The `*_dvbt_asl` images turn a PlutoSky R2, LibreSDR or Fishball 7020 into an AllStarLink
node that works next to DVB-T. This report describes all of it in one place: the node, its three kinds of
radio, talking from an app or a browser, the tests, and what is still open. How to set
it up is in the guides listed at the end.

## Summary

| Question | Answer |
|---|---|
| What is it? | A full AllStarLink (ASL3) node on the board itself: Asterisk 22.10.1 with `app_rpt` 3.10.9. No Raspberry Pi is needed. |
| Does DVB-T go on? | Yes, except when the board's own radio chip is used for FM voice. |
| Has it run on a real board? | On a PlutoSky R2: it registers with AllStarLink, and with a USB radio hat it receives and transmits. The LibreSDR and Fishball 7020 images are tested in emulation only. |
| Can I talk without a radio? | Yes: from the AllStar page in a browser, or with push to talk in the WW7ATS app. |
| Does AllStar ever switch the DVB-T transmitter on? | No. |
| Tests | 794 automatic checks on the PlutoSky R2 image, all passed. |
| Not done yet | A new frequency or tone on a real USB radio (tried with a simulated one); long runs; FM with the board's own chip on the air. |

**Where the code is.** In this repository. The files are listed at the end.

## The parts

- **The node** is ASL3's own software, built for the board's 32-bit ARM processor. It runs as an
  ordinary user, not as root, and at normal priority, so that DVB-T reception comes first.
- **Its settings** are one file on the memory card, `/boot/asl/node.conf`. Firmware updates do not touch it.
  Without the file the node does not start.
- **The helpers** (green in the drawing) are small programs of this project. Each connects the node to one
  thing, over ports that only the board itself can reach.
- **The page** is served by the DVB-T transmit daemon and works only in a paired browser. Every request
  to the node runs in a thread of its own, so the transmitter's controls never wait for it.
- **Two ports are open to the network** for it: 4569 for links and, when voice from apps is on, 15650.

![The node on the board and what is connected to it](allstar_report/system.svg)

## Three choices for the radio

![The three choices for the radio of the node](allstar_report/radios.svg)

The radio chip has one tuner for both of its receive sockets. RX1 cannot be on DVB-T at 1255 MHz
while RX2 listens at 435 MHz. That is why FM with the board's own chip replaces DVB-T, and why a second
radio on the USB port is the way to have both.

| | `RADIO=dvbt` | `RADIO=fm` | `RADIO=usb` |
|---|---|---|---|
| DVB-T | goes on | off | goes on |
| Local FM radio | none | the board's chip, repeater or simplex | the USB radio, simplex |
| Browser and app voice | yes | no | yes, and it goes out on the USB radio too |
| Node's sound on DVB-T | if switched on | no | no |
| Received DVB-T sound to AllStar | listed callsigns only | no | no |
| TX INHIBIT stops it | yes (DVB-T) | yes | **no**: stop the node instead |

## The USB radio

The interface is a hat made for a Raspberry Pi: an SA818S radio module, a CM108B sound chip and a CH340 serial
chip. Any interface that `app_rpt`'s `chan_simpleusb` knows should work in the same way; this is the one that was tried.

![The radio hat](allstar_report/hat.jpg)

*The hat. Top: the SA818S radio and its antenna socket. Middle: the CM108B (square) and the CH340 (right of it).
Bottom: USB-C and two USB-A plugs.*

![Sockets of the PlutoSky R2](allstar_report/r2_ports.jpg)

*The PlutoSky R2. Power goes to DEBUG, the hat to USB2.0.*

![How the hat is connected](allstar_report/usb_wiring.svg)

- **Power.** The board is fed at DEBUG and passes 5 V on to USB2.0. The supply must be enough for both.
- **Host mode.** The port has to be forced to be a host (`USB_HOST=force`). With a common C to C cable it
  does not do that by itself. Never force it with a PC or a charger on the port.
- **The plug at the hat has two sides.** One way up the board sees the sound chip, which the node needs. The other
  way up it sees the serial chip, which sets the frequency.

### Setting the frequency

Turn the plug over at the hat. The page then reads the radio and can change frequencies, channel width, tones,
squelch and volume. The radio keeps them without power. Turn the plug back, and the node has its radio again.

![USB radio frequency](allstar_report/usb_radio.png)

### Setting the levels

The levels count at once, without a restart. **Measure** shows the sound of the last second. The loudest moments of
a received station should reach about -6 dB.

![USB radio levels](allstar_report/usb_levels.png)

## Talking from a browser or an app

![Talking from a browser](allstar_report/voice.svg)

![The voice card, listening](allstar_report/talk.png)

- Hold the button, or the space bar. "Talk without holding" is for longer talks.
- **It needs the board's https address.** Browsers give a microphone to no other page. Over http it only listens.
- One person talks at a time. Up to four browsers and apps can listen.
- Letting go, leaving the window, a lost connection and the time limit all end the transmission.
- The app uses the same rules over UDP. Any program can: the packets are described in
  [allstar_voice.md](allstar_voice.md). An app shows AllStar only if the board says that it has it.

## DVB-T sound and AllStar

These two settings are separate, both are off unless switched on, and they work with `RADIO=dvbt`.

**AllStar to DVB-T.** Viewers hear the linked nodes as a sound stream of its own, on PID 0x645. It never switches the
transmitter on, and it takes about 105 kbit/s. When the channel is full, the sound is dropped and not the picture.

**DVB-T to AllStar.** Only stations that are allowed get through:

![Which received sound may go to AllStar](allstar_report/gate.svg)

The callsign is as honest as the sender: anybody can put a listed callsign in their signal.

## The AllStar page

![The AllStar page with a USB radio](allstar_report/page.png)

*The page with a USB radio. The node number, callsign and links are examples.*

The page shows only what fits the radio in use. With the board's own chip as the radio there are levels for
power, sound, receiver gain and squelch:

![Levels of the FM radio](allstar_report/fm_levels.png)

**Announcements and tests** are heard on this radio only, not on linked nodes: the time, the callsign in Morse, the
status, a test tone, and a parrot that plays the next transmission back once. Pressing one transmits.

## Safety

| Risk | What prevents it |
|---|---|
| A transmitter that stays on | Time limit of the node (180 s) and of the voice (175 s). The FM radio has a second process that mutes the chip if the first one crashes or hangs. |
| A lost connection while talking | The node is let go 0.3 s after the last packet. |
| Sound of people who did not agree to it | Received DVB-T sound passes only for listed callsigns. There is no setting for everybody. |
| Strangers using the page | Pairing and roles, as for DVB-T. A page of another site cannot open the voice. |
| Telephone tones in a voice | With `RADIO=dvbt` they do not command the node. With the FM radio they do only if `FM_DTMF=yes`, with a USB radio only if `USB_DTMF=yes`. Both are off by default. |
| The node's password | It is never shown and not in the logs, but it is in clear text on the memory card. |

**Not covered**

- TX INHIBIT does not stop a USB radio.
- The release of a USB radio's transmitter goes over USB. If the port freezes, it may not arrive; the port is then reset.
- Whoever links to the node is heard on its radio. An allow list can limit the node to listed nodes.

## Tests

### On the build machine

All of these passed on 30 December 2026 on the PlutoSky R2 image with the USB radio. The image's own programs run
under emulation, with real links between two nodes.

| Test | Checks | What it proves |
|---|---|---|
| Page requests | 203 | Pairing, every setting, wrong input, password never shown |
| FM radio | 165 | Modem, order of keying, transmitter off after every kind of failure, on a simulated chip |
| Built image | 68 | Files, libraries, hardening, size on the card |
| Voice, with a USB radio | 55 | App and browser voice on the radio and on linked nodes |
| Node package | 54 | Settings, start and stop, comes back after a crash |
| Voice, without a radio | 53 | Push to talk, one talker, time limits, lost connections |
| USB radio | 83 | Port, configuration, levels, tone commands off, frequency setup, frozen port, sound card rights |
| DVB-T sound to AllStar, by a program | 31 | Permission given, renewed, run out |
| Emulated nodes | 30 | Links and sound between two nodes |
| DVB-T sound to AllStar, by list | 29 | Not one packet from a station that is not allowed |
| AllStar sound on DVB-T | 23 | Clean sound on PID 0x645 |
| **Total** | **794** | |

The voice in the browser was also tried in a real browser with a made-up microphone: 100 packets sent, 100 played
back without a gap.

### On a PlutoSky R2

| Tried | Result |
|---|---|
| Registration with AllStarLink | Registered, also after restarts |
| FM radio with the board's chip | Starts and listens. It takes about half of one processor core. Nothing was received or transmitted. |
| Voice from a computer | The board confirmed "on the air" 32 ms after the first packet, and let go at the end. Sent was silence, with no node linked. |
| USB hat, receiving | Speech from a handheld radio at 435.0 MHz arrives, and the carrier signal follows it |
| USB hat, transmitting | 95 s in all, in 12 transmissions, among them three announcements of the time. No USB error. |
| USB hat, settings | Read from the SA818S. A new squelch was written from the page and read back. |
| USB port switched off for 10 s | The hat's lights went out. The node found it again by itself, with its levels. |
| Voice opened in a browser | Opened from the board's page during the same test |
| DVB-T next to it | Both daemons kept running and the DVB-T transmitter stayed off |

### Load on the PlutoSky R2

Measured over 30 s with the USB radio connected and nobody talking.

| | |
|---|---|
| Asterisk | 14 % of one of the two cores |
| `asl_voice` | 0.3 % of one core |
| Whole board | 78 % idle |
| Memory of Asterisk | 23 MB of 746 MB |
| Files on the card | root file system 30.1 MB, kernel 4.7 MB |

### Receive level of the hat

The figures are the highest value of one second while a handheld radio was used nearby.

| Setting | Loudest | Samples at the limit |
|---|---|---|
| Before the levels were adjusted | 0 dB | up to 350 in one second: distorted |
| `USB_RX_LEVEL=680`, automatic gain off | 0 dB | none in most seconds, once 14 |

One step of the sound chip is 1 dB, about 28 units of the setting. By that, about 450 should bring the
loudest moments to about -8 dB. This was calculated, not measured.

## Faults found and fixed

| Fault | Found by | Fix |
|---|---|---|
| A node ignored its own radio setting on stock Asterisk | sound test | The four patches of ASL3 for Asterisk's configuration reader |
| Asterisk did not start on a real board | first start on a PlutoSky R2 | Device files open to every user |
| FM receiver took more than a whole core | the page on the board | Faster receiver, now about half a core |
| "Not enough bandwidth" when the sound chip was opened | hat on the board | A kernel option for sharing the USB time (`CONFIG_USB_EHCI_TT_NEWSCHED`) |
| The hat was found but could not be opened | hat on the board | A saved password brings back an old group file at every start. The node now puts its own group right. |
| A voice call into a node with a radio was never answered | emulation | A patch: `app_rpt` accepts such a client and `chan_usrp` answers |
| Two times printed wrongly on 32-bit processors | compiler warnings | A patch for `app_rpt` |
| The USB port stopped moving data during a transmission, and the node was deaf | hat on the board | Cause not known. The node now notices it and resets the port (tried with a simulated freeze). |

## Still open

- A new frequency, tone, width or volume on a real SA818. Only a new squelch was written to one; the rest was tried with a simulated radio.
- Why the USB port froze, and whether the reset clears a real freeze.
- How the USB radio's transmission sounds, and its deviation at each transmit level.
- Longer transmissions, and the 5 V of the port during one.
- DVB-T transmission and reception while the USB radio is in use, both under load.
- A run over days: memory, timing, registration.
- The board's own chip as an FM radio on the air. It has no output filter, so a dummy load comes first.
- LibreSDR and Fishball 7020 on real boards.
- The `*_dvbt_asl` images are not part of the signed updates. They are updated by hand.

## Where things are

| | |
|---|---|
| Setting up the node | [allstar_node.md](allstar_node.md) |
| USB radio | [allstar_usb_radio.md](allstar_usb_radio.md) |
| FM with the board's chip | [allstar_fm_radio.md](allstar_fm_radio.md) |
| Apps and the browser: protocol | [allstar_voice.md](allstar_voice.md) |
| Running the tests | [allstar_validation.md](allstar_validation.md) |
| Design and decisions | [allstar_port_plan.md](allstar_port_plan.md) |
| Code | `package/asl3-app-rpt/`, `package/asl3-node/`, `app/dvbt/src/dvbt_asl*.h`, `Dashboard/allstar.jsx` |
| Tests | `tools/asl3/` |
