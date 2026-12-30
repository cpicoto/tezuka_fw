# AllStarLink node: validation tests

How to check that the AllStarLink (ASL3) node in the `*_dvbt_asl` images
works. Setting a node up: `doc/allstar_node.md`. The plan and the design:
`doc/allstar_port_plan.md`.

| Image | Board |
|---|---|
| `libre_dvbt_asl` | LibreSDR: the one to test on a board first |
| `plutoskyr2_dvbt_asl` | PlutoSky R2 |
| `fishball7020_dvbt_asl` | Fishball / PlutoSky with a Z7020. On some of these boards the power amplifier is always on (`doc/fishball7020_dvbt.md`) |

Each is its board's `*_dvbt` image plus the node. DVB-T releases carry it as a
separate download, but it is not in the signed firmware update: its updater
board id is its own (`libre_dvbt_asl`), so it is not offered the released
`libre_dvbt` updates, which would remove the node. Install a newer one by hand.

There are nine steps. The first eight need no board; the last is the only
one that proves anything about real hardware, and it has not been run yet.

| Step | Script | Needs | What it proves |
|---|---|---|---|
| 1. Defconfig | `tools/asl3/test_defconfig.sh` | this repository only | Each asl defconfig is its board's DVB-T defconfig plus the node and nothing else; no other image turns the node on. |
| 2. Built image | `tools/asl3/test_image.sh` | a finished build | The node's files are in the image, are 32-bit ARM hard-float, link against what the image carries, follow the image's hardening options; the board's DVB-T2 hardware decoder file is there too; and the image still fits `/boot`. |
| 3. Emulated nodes | `tools/asl3/test_emulated.sh` | a finished build, `qemu-arm-static`, `python3` | The image's own Asterisk starts two nodes, links them over IAX2, carries a tone from one node's audio input to the other's audio output, unlinks and stops cleanly. |
| 4. Node package | `tools/asl3/test_node_package.sh` | as step 3, run as root | `asl_node` and its settings file: wrong settings are refused, nothing starts without `node.conf`, the node runs as its own user, opens only the link port, links both ways, refuses a caller whose address is not the listed one, speaks the time, comes back after a crash, and keeps its allow list over a reboot. |
| 5. Dashboard API | `tools/asl3/test_api.sh` | as step 4, `gcc`, `g++`, `curl` | The requests behind the AllStar page, over HTTP through the transmit daemon (compiled for the PC) to the emulated node: an unpaired browser gets 401, links are made, listed and ended, wrong input is refused and changes nothing, the password is in no reply and no log, the transmitter's requests do not wait for the node, and the node outlives the daemon. |
| 6. DVB-T audio | `tools/asl3/test_bridge.sh` | as step 4, `gcc` | The node's sound on DVB-T: a tone into one emulated node goes over the link, out of the other, through the image's `asl_dvbt_bridge` and the transmitter's multiplexer (compiled for the PC), and the image's own ffmpeg must find it, clean, on PID 0x645. No packet may go into the node that feeds the transmitter; the ports listen on 127.0.0.1 only; the bridge comes back after a crash, ends with the node, and is not there without the setting. |
| 7. DVB-T to AllStar | `tools/asl3/test_rx_audio.sh` | as step 4, `gcc` | Who gets through. Signals of different stations are played in as the receive daemon does. An allowed one is heard on a linked node. One that is not on the list, one whose callsign only begins like an allowed one, one that names nobody, one that takes over in the middle, one taken off the list while it talks, and one whose permission from a program is missing, for somebody else, ended or run out: not one packet more goes into the node, counted on the loopback interface. Also: pauses release the node, telephone tones do not command it, and nothing of it runs with the setting off. |
| 8. FM radio | `tools/asl3/test_fm.sh` | as step 4, `gcc`, `numpy` | The node with the board's radio chip as an FM voice radio (`doc/allstar_fm_radio.md`), on a simulated chip: the modem, the order and timing of keying, the transmitter going off after every kind of failure, and sound both ways between the FM side and a linked node. |
| 9. On a board | `tools/asl3/node_test.sh` from a bundle | a board running the asl image | The same node test on the real CPU, next to the DVB-T daemons, with memory and CPU limits. |

## Steps 1 to 8 (build machine)

```bash
./build.sh libre_dvbt_asl
tools/asl3/run_all.sh output/libre_dvbt_asl    # default: output/plutoskyr2_dvbt_asl
```

`run_all.sh` prints one `PASS` or `FAIL` line per check and ends with
`ALL PASSED` or `SOME CHECKS FAILED` (exit status 0 or 1). The steps run at the
same time, in about two minutes on the build PC. If only "the tone from the linked
node is on PID 0x645" fails, run `test_bridge.sh` again by itself: under load the
emulated sound has had a gap of about 0.1 s now and then, cause not known.

The page itself has no automatic test. To look at it with the emulated node
behind it, bundle the dashboard and keep step 5 running:

```bash
TEZUKA_DASHBOARD_FEATURES=dvbt,asl python3 Dashboard/bundle.py /tmp/page.html
KEEP=1 PORT=8089 PAGE=/tmp/page.html tools/asl3/test_api.sh output/libre_dvbt_asl
```

It prints the address and a pairing token, to be stored in the browser as the
cookie `dvbt_auth` and in local storage as `dvbt_auth_token`.

Steps 3 to 8 need user-mode QEMU for ARM (Debian/Ubuntu: `qemu-user-static`), or
`QEMU=/path/to/qemu-arm-static`.

After a change to the `*_dvbt_defconfig` of one of these boards, step 1 fails until the asl defconfigs
follow: `tools/asl3/test_defconfig.sh --fix` rewrites them.

## What the node test does

`node_test.sh` is one POSIX shell script that runs under emulation and on a
board. It takes the ASL3 stock configuration that ships with `app_rpt`,
rewrites it for a test, and starts two private nodes, 1999 and 1998. Each
node's radio channel is `chan_usrp` (audio as UDP packets on localhost), the
driver the DVB-T audio bridge uses:

- modules: `app_rpt`, `res_rpt_http_registrations`, `chan_usrp`, `chan_iax2`,
  `bridge_softmix` and `res_timing_timerfd` are running;
- the node answers `rpt localnodes` and `rpt stats`;
- configuration: the node's own `rxchannel` wins over the one in the template
  it inherits (see "ASL3's patches to Asterisk" below);
- timing: `timing test` gives 50 ticks a second, idle and after audio while
  linked. It is run three times and two must be right: under emulation one
  sample in about thirty counted 5 ticks, which I could not reproduce in 28
  further samples and take to be the emulator. On a board, any wrong sample
  is worth a look (the samples are printed);
- codecs: ulaw, alaw, GSM, ADPCM and G.726 are available;
- link: `ilink 3` from 1999 to 1998 is ESTABLISHED on both sides, over IAX2;
- audio (emulation only, needs `python3`): `usrp_audio.py` sends four seconds
  of keyed 1 kHz tone into node 1999 and must get keyed frames carrying a
  1 kHz tone out of node 1998;
- unlink: `ilink 1` clears it;
- both nodes stop with exit status 0, and the logs hold no crash or
  memory-check message (the image is built with stack protection and
  `_FORTIFY_SOURCE`, which abort on an overflow).

On a board it also checks that one linked, idle node stays under 64 MB of
memory and 10 % of a core (`RSS_MAX_KB`, `CPU_MAX_PCT`), and that the DVB-T
daemons are the same processes before and after.

It is written to be safe on a station that is on the air:

- no registration and no node lookup, so nothing is sent to AllStarLink;
- IAX2 and the manager port listen on 127.0.0.1 only;
- no radio channel driver is loaded, so nothing can key a transmitter;
- `chan_usrp` sends to 127.0.0.1 and, with that address as its peer, also
  listens there only;
- it writes under `/tmp/asl3-test` only;
- it refuses to run if an Asterisk is already running on the board.

It stops before starting anything if its rewritten configuration still has a
registration line or a listener that is not on localhost.

## The multiplexer's own test

`make -C app/dvbt test` includes `tb_mux_link`: the node's sound next to a
received signal, an aux stream, both, or alone. It checks that every sound frame
comes out whole and in order, that the time stamps stay ahead of the clock also
while the transmitter's buffer grows by 900 ms, and that a full channel drops the
sound and not the received signal. It also runs the narrow channels of 333 to
667 kHz, where packets are taken in bursts long before they go out.

## The receiver's own test

`tb_asl_rx`, also in `make -C app/dvbt test`: the receive daemon offers the
right sound stream, and never with a name from before the signal changed (lost
lock, missing packets, a jump in time, other tables, a damaged name table, noise).

## Step 9 (on a board)

The board must run an image built from its own `*_dvbt_asl` variant. An image
is for one board only: never load the LibreSDR image on a PlutoSky or the
other way round. Loading an image is described in
`doc/plutoskyr2_dvbt_build.md`; use the LibreSDR first, not the on-air
PlutoSky station.

```bash
tools/asl3/make_board_bundle.sh output/libre_dvbt_asl    # prints the two commands below
scp output/libre_dvbt_asl/images/asl3-board-test.tar.gz root@<board-ip>:/tmp/
ssh root@<board-ip> 'cd /tmp && tar xzf asl3-board-test.tar.gz && sh asl3-test/node_test.sh'
```

Run it once with DVB-T idle and once while the board transmits and receives
DVB-T, and compare the DVB-T page's own figures (MER, underruns) with and
without the nodes running: that is the test of the two running together.

## ASL3's patches to Asterisk

The audio check found that a node built on Buildroot's stock Asterisk ignored
the `rxchannel` of its own stanza and kept the template's `Local/pseudo`.
ASL3 does not run stock Asterisk: its package (`AllStarLink/asl3-asterisk`)
patches Asterisk's configuration reader, and the first of those patches makes
a setting in a stanza override the template it inherits. The ASL3 stock
`rpt.conf` is written for that behaviour.

`package/asl3-app-rpt/asterisk-patches/` now carries the four `config_c_*`
patches that ASL3 applies to Asterisk 22.8 and later, unchanged, from tag
`22.10.1+asl3-3.10.9-1`. They are applied to Buildroot's Asterisk only when
the node is selected. The other entries of ASL3's series are Debian
packaging, sound-file locations and codecs this image does not build.

## What these tests do not cover

- Audio on a board: the tone check needs `python3`, which the image does not
  have, so on a board the audio path is not tested.
- Registration with AllStarLink and links to real nodes: needs a node number
  and is deliberately left out of an automatic test. Step 4 only shows that a
  registration is set up, with a server name that does not exist.
- The init script at a real boot and shutdown, and settings on a real card.
- A long run (memory growth, timer drift over hours).
- The sound on DVB-T on a real receiver (a HiDes box, HiDesReceiver, VLC), and
  the processor time the bridge takes: only a board shows these. The dashboard's
  performance list names `asl_dvbt_bridge` and `asl_dvbt_rx`.
- Received sound to AllStar from a real signal: level, delay, how often a weak
  signal goes silent, and what other makes of transmitter send as service name.
  The test plays recorded streams, it does not go through the radio.
- Everything about the FM radio that needs a real chip: `doc/allstar_fm_radio.md`,
  "Not tested".
- EchoLink and autopatch: not configured yet (phase 6 of the plan).
