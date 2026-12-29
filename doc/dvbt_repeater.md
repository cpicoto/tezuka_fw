# DVB-T repeater: user guide

The DVB-T images can work as a repeater: the board receives a DVB-T signal on
one channel and retransmits it on another, with DVB tables (PAT, PMT, SDT,
NIT, EIT, TDT/TOT) that the board builds itself. It is run from the
**DVB-T Repeater** page (Dashboard menu entry, or
`http://<board>:8089/DVB-T/repeater.html`). The page needs a paired browser
with the operator or admin role.

Developer and API details: [dvbt_repeater_dev.md](dvbt_repeater_dev.md).

## Starting and stopping

1. Set the receive frequency and bandwidth (Receive card), and the transmit
   frequency, bandwidth, modulation, FEC and guard interval (Transmit card).
   The output standard is DVB-T, or DVB-T2 when the FPGA image has it (the
   choice is greyed out otherwise); in DVB-T2 the constellation and the LDPC
   code rate take the place of modulation and FEC. The received signal can be
   DVB-T or DVB-T2 as well, chosen in the Receive card; DVB-T2 up to 6 MHz wide
   (16-QAM up to 4 MHz, QPSK at 5 and 6 MHz).
   **Automatic** as the receive bandwidth lets the receiver find the width and the
   standard by itself. The narrow channels (62.5 to 667 kHz) are in both lists when
   the FPGA file has them. The narrow channels, 2 and 6 MHz, and with a newer FPGA
   file 1 MHz, work together in any combination; other widths only with the same width
   on both sides, because both directions share one sample clock. The program is not
   coded again: it must fit in the transmitted channel.
   The two channels must not overlap. The RF ports default to RX1 and TX1;
   a port you change is remembered in that browser.
2. Press **Start Repeater**. The page turns the multiplexer on, arms the
   transmitter in auto-key mode on its network input and asks the receiver to
   feed it the received stream.
3. **Stop Repeater** stops the feed, mutes the transmitter (back to armed
   standby) and ends netmode.

### H.265 (HEVC) and the viewers' receivers

The repeater passes the video on as it comes, H.264 or H.265. Whether an H.265
picture appears depends on the viewer's receiver:

| Receiver | H.265 |
|---|---|
| TBS 5530 tuner with VLC on Windows | plays, over DVB-T and DVB-T2 (tested 16 Dec 2026) |
| Receiver page of the boards | plays where the browser decodes H.265; the page shows the codec and says so when the browser cannot (tested) |
| HiDes HV-120 | its documentation lists MPEG-2 and H.264 only: expect sound without a picture (not tested) |
| Older set-top boxes and TV sets | most DVB-T-only models have no H.265 decoder; DVB-T2 models from countries that broadcast in H.265 do (not tested) |

Use H.264 when you do not know what the viewers have. The second service of the
repeater (test card) can be set to H.265, so viewers can try their receiver while
the main program stays H.264.

### Deadman and the received signal

The TX deadman mutes and disarms the transmitter when nothing has told it
"still here" for longer than the deadman time (Safety Timers line on the page;
"TRIPPED (session lost)" when it fired). Three things count as that heartbeat:

- the repeater page while it is open (a heartbeat every 3 s);
- another program calling `POST /api/tx/heartbeat` (or a netmode request);
- **the received signal itself**: while the receiver is locked and feeding the
  transmitter, every packet it forwards counts as a heartbeat.

The deadman only counts while the transmitter is on the air. In armed standby
(waiting for a signal, RF muted) nothing is transmitted, so the deadman never
fires there. Together this means:

- A repeater retransmitting a received signal never trips the deadman, even
  with no page open.
- When the signal goes away the transmitter unkeys (2 s later) and waits,
  armed, for the next signal for as long as needed. No page or program has to
  stay open for an unattended repeater.
- Any other transmission (netmode, a stream sent over the network, the
  browser webcam) still needs a page or program sending heartbeats: if the
  transmitter is on the air and no heartbeat arrives within the deadman time,
  it mutes and disarms, and Safety Timers shows "TRIPPED (session lost)" until
  the repeater is started again.

The TX time-out timer (TOT) still limits each continuous transmission, signal
or not.

## Operating modes

| Mode | Transmitter |
|---|---|
| **Repeater mode** (default) | On only while the receiver has a signal (TS lock); off 2 s after the signal is lost. |
| **Netmode** | On all the time, signal or not, until 1 h 10 min after the last netmode request. |

Switch with the **Repeater mode** / **Netmode** buttons of the Operating Mode
card, or with `POST /api/repeater/mode`.

Netmode, exactly:

- Entering netmode keys the transmitter at once, even with no received signal.
  While nothing is received it sends the tables plus the auxiliary stream or
  the test card (below), so receivers stay locked on the service.
- Every netmode request (pressing **Renew netmode**, or another
  `{"mode":"net"}` call) restarts the 1 h 10 min.
- When 1 h 10 min have passed since the last netmode request with no new one,
  the board goes back to repeater mode by itself: the transmitter then follows
  the received signal again, and the configured deadman and TX time-out apply
  again.
- While in netmode the deadman (control-link heartbeat timeout) and the TX
  time-out timer (TOT) are both at least 1 h 30 min. The values you configured
  are not changed: they come back as soon as netmode ends. A timer that you
  turned off (0) stays off.
- Pressing **Repeater mode**, Stop Repeater, TX inhibit, SDR disarm or a safety
  trip (deadman or TOT) ends netmode at once.
- On leaving netmode the TX time-out and the deadman restart from that moment:
  a carrier still up on a received signal gets the full repeater-mode TOT, and
  the controller has one deadman period to send its next heartbeat.
- Netmode is not remembered across a restart: the board always starts in
  repeater mode.

The Operating Mode card shows the time left in netmode and the deadman and
TOT values in effect.

## Service name

The **Service name** (and **Provider name**) of the Service & Auxiliary Stream
card are what receivers show for the transmitted service (DVB SDT, and the
WW7T directory). Empty service name: the station callsign. Up to 32 printable
ASCII characters. Saved on the SD card (`/boot/dvbt/mux.json`) with the other
multiplexer settings, so it survives a reboot.

The second service can be a receiver's spectrum, see
[dvbt_spectrum_service.md](dvbt_spectrum_service.md). Its name
(`s1_name` in `POST /api/mux/config`) may have up to 48 characters.

## Auxiliary stream and test card

An auxiliary MPEG-TS stream can be merged into the transmitted service: its
first video stream (for example a future spectrum display) and its first audio
stream (AllStar audio). Settings:

| Setting | Meaning |
|---|---|
| Aux stream | On / Off. Off: nothing is added (as before). |
| Aux UDP/RTP listen port | The board listens there (default 5010; 0 = no endpoint). Send MPEG-TS over UDP, 1 to 7 packets of 188 bytes per datagram, or RTP carrying MPEG-TS (payload type 33). Not 5000 (the repeater input). |
| Multicast group | Optional IPv4 multicast group to join (e.g. 239.1.1.10); empty for unicast to the board. |
| Test card when no aux stream | Colour bars are sent as the aux video whenever the aux endpoint has sent nothing for 1 s. |
| Aux audio label | Name of the aux audio in the WW7T directory (default AllStar). |

For example, from a PC with ffmpeg:

```
ffmpeg -re -i spectrum_and_allstar.ts -c copy -f mpegts udp://<board>:5010?pkt_size=1316
```

The test card is a 4 s loop of 720x480 H.264 colour bars, about 130 kbps on
air on average (peaks paced at 200 kbps). It has no audio.

### PIDs on air

Service 1 keeps its usual layout (service id 435, PMT PID 0x640):

| PID | Content |
|---|---|
| 0x641 | Video. The received video while the received signal has video; otherwise the aux video (or test card). |
| 0x642 | Received audio (first audio stream) |
| 0x643 | WW7T data / directory |
| 0x644 | Aux video (or test card) while the received video is on 0x641 |
| 0x645 | Aux audio (AllStar). On an image with an AllStarLink node whose sound is switched on ([allstar_node.md](allstar_node.md)), the node's sound instead, with or without an aux stream. |
| 0x646..0x648 | Further received audio streams, while the aux stream or the node's sound is on (0x644 and 0x645 are kept for them) |

So with no received signal (netmode) receivers see the aux video or the test
card on the usual video PID 0x641; as soon as a signal is received, the
retransmitted video takes 0x641 and the aux video moves to 0x644. Every change
is announced with a new PMT version, which receivers follow without losing
lock.

### Default audio

Receivers such as the HiDes IT9070 boxes play the **first audio stream listed
in the PMT**. The **Default audio for receivers** setting (or
`POST /api/repeater/default_audio`) picks which audio PID is listed first:
Automatic keeps the received audio first; AllStar / aux audio (0x645) puts the
AllStar audio first. Apps that read the WW7T directory on PID 0x643 get the
same PID as the default audio PID. If the chosen PID is not on air at the
moment (for example no aux stream), the order falls back to automatic.

### Bit rate

The received program has priority; the aux stream and test card only use the
capacity it leaves free, and are dropped first when the channel is full. At
2 MHz QPSK the channel carries about 1.5 Mbps (FEC 1/2) to 2 Mbps (FEC 2/3):
the test card takes under 10 % of it. Watch the Drops column of the
Transmitted Multiplex table; `aux_cap_kbps` (API) can cap the aux stream.

The line under the Transmit settings compares the received program (its
packets without the null packets) plus the aux stream with the capacity of
the transmit settings. It turns orange when they do not both fit, or when the
multiplexer is already dropping aux packets, and red when the received program
itself is losing packets. Each warning names the slowest faster transmit mode,
at the same bandwidth and guard interval, that carries both.

Mind that the repeater output must be faster than its input to carry anything
extra: a 2 MHz 64-QAM 2/3 input (6.03 Mbps) fills a 6 MHz QPSK 2/3 output
(also 6.03 Mbps) completely. With that input use QPSK 3/4 or faster at 6 MHz.

## Remote receivers: programs from other boards

A receiver on another board can send the transport stream it decodes to this repeater over the
network. The repeater carries it as one more service of the transmitted multiplex, next to the
locally received program: up to three remote receivers, services 2 to 4.

| | Service id | PMT PID | Video | Audio |
|---|---|---|---|---|
| Local program (service 1) | 435 | 0x640 | 0x641 | 0x642 |
| Remote receiver, slot 1 | 436 | 0x650 | 0x651 | 0x652 |
| Remote receiver, slot 2 | 437 | 0x660 | 0x661 | 0x662 |
| Remote receiver, slot 3 | 438 | 0x670 | 0x671 | 0x672 |

Each service keeps its own clock (PCR); the first program of the remote stream is carried.

### Setting it up

1. On the **repeater** page, card **Remote Receivers**: type a service name on a free slot and press
   **Add remote receiver**. The page shows the **feed key** of that slot once. Copy it.
2. On the **other board's receiver page** (`http://<other board>:8088/`), card **Forward to
   Repeater**: enter the repeater's address, port 8089, the slot number and the feed key, then
   **Save & Start Forwarding**.
3. The Remote Receivers card shows the link: "waiting for the receiver", "connected, no signal" or
   "signal", with the rate and the packets cut for lack of room.

The receiver sends only while it has a signal (TS lock). It reconnects by itself after a network
break or a restart of either board; both boards remember the settings on their SD card.

### Who may feed the transmitter

- A feed key is made for one slot and opens only that slot's stream input. It is not a pairing
  token: it cannot change settings, start the transmitter or read anything.
- The key itself never crosses the network (the receiver proves it knows the key) and the repeater
  stores only a check value. **New key** replaces it and disconnects the receiver until it has the
  new one; **Delete** removes the feed and its service.
- A wrong key is logged (`FEED_REJECT` in the access log) and that address has to wait 2 s, then
  4 s ... up to 60 s before its next attempt.
- No feeds exist until you add one.

### May key TX

By default a remote receiver only adds its program while the repeater is already on the air (local
signal, or netmode). Tick **May key TX** to let it put the repeater on the air by itself: while
that receiver is locked on a signal the transmitter keys up, even with no local signal, and unkeys
2 s after the signal is gone. Its signal then also counts as the deadman heartbeat, like the local
receiver's. The TX time-out timer still limits each transmission. This needs the repeater started
(armed, multiplexer on).

### Capacity

The local program keeps priority. Remote receivers share what it leaves, in slot order, and are cut
first when the output mode is too slow; the card turns orange or red and names the slowest faster
mode that carries everything. A cap per remote receiver can be set with `cap_kbps` (API).

## The transmitted stream on a PC

`http://<board>:8089/stream.ts` (paired device) is the transport stream exactly as it is
transmitted, all services included, without the null packets (`?nulls=1` keeps them). It flows
only while the transmitter is on the air. HiDesReceiver reads it with its "Repeater output"
source, lists the programs and re-sends each one on its own UDP port for OBS. Up to 4 clients.

## Known limit: 2 MHz 64-QAM 5/6 and 7/8 on 23 cm

At 1265 MHz, a 2 MHz 64-QAM 7/8 signal decodes with about 8 uncorrectable packets per second, in
blocks of 8, although the receiver shows a normal MER (about 26 dB) and stays locked. 64-QAM 5/6
has errors too. Use 64-QAM 3/4 or a lower mode at 2 MHz on 23 cm, or 6 MHz bandwidth for 7/8.

Bench result (PlutoSky R2 and LibreSDR, dvbt.7 with the 64-QAM full-rate TX bitstream, December 2026):

| Frequency | Bandwidth | Mode | Result |
|---|---|---|---|
| 1265 MHz | 2 MHz | 64-QAM 7/8, GI 1/32 | about 8 bad packets per second, MER 25 to 27 dB |
| 1265 MHz | 2 MHz | 64-QAM 5/6 | 27 to 82 bad packets in 15 s (bench matrix of issue 14, before that bitstream) |
| 1265 MHz | 2 MHz | 64-QAM 3/4, GI 1/32 | 1 bad packet in 15 s, 324 corrected: little margin left (same matrix) |
| 435.25 MHz | 2 MHz | 64-QAM 7/8, GI 1/32 | clean (0 bad packets, MER 26 dB) |
| 1265 MHz | 6 MHz | 64-QAM 7/8, GI 1/32 | clean |

It does not depend on which board transmits or receives, on the source (repeater or file), on the
receiver gain mode, on the level over 10 dB, or on the reference clock offset (13 ppm or 1 ppm).
No counter on either side reports a fault and the FEC decoder does not overrun.

Most likely cause (it fits every result above; phase noise was not measured directly): close-in phase
noise of the AD936x local oscillator. It rises with frequency, and at 2 MHz the carriers are 1116 Hz
apart (3348 Hz at 6 MHz), so phase wander within one symbol becomes interference between carriers.
The equalizer removes the phase error common to a symbol, not that interference; MER is an average
over 64 symbols and hardly moves, while the worst symbols fail at 7/8, the code rate with the least
margin. This is a limit of the radio chip, not of the DVB-T cores.
