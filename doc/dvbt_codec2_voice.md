# Codec 2 voice for the narrow channels

A DVB-T2 channel of 12.5 kHz carries 4.3 to 7.4 kbit/s with QPSK 1/2: too little for MPEG or AAC sound. With this a paired
program talks over such a channel at 700 to 3200 bit/s. The board does the coding, the program sends the same packets
as for the AllStarLink voice (`doc/allstar_voice.md`). The receivers of datvtools decode it.

State: written and checked on a PC only. Not yet run on a board or on the air, and 12.5 kHz itself is not in the
transmitter yet. Off in all board configurations: `BR2_PACKAGE_DVBT_CODEC2=y` puts it into an image, with
`libcodec2` from Buildroot.

## Using it

```
POST /api/asl/voice {"action":"open","target":"dvbt","codec2_mode":"3200"}
200 {"ok":true,"session":"<32 hex digits>","udp_port":15651,"codec":"ulaw","rate":8000,"frame_ms":20,
     "talk_limit_s":175,"idle_timeout_s":10,"target":"dvbt","codec2_mode":"3200"}
POST /api/asl/voice {"action":"close","target":"dvbt","session":"..."}
```

- `codec2_mode`: 3200 (default), 2400, 1600, 1400, 1300, 1200 or 700C. Without `"target":"dvbt"` it is the AllStarLink voice, as before.
- Role: operator or administrator. Opening needs the control claim if somebody holds it.
- `404`: the image has no Codec 2 voice. `GET /api/tx/capabilities` has `mux.codec2_voice`.
- `409` with a `reason`: `mux_off` (`POST /api/mux/config {"enabled":true}`), `input_active` (a stream or the test card is
  the input), `busy` (four programs have it open), `starting` (the encoder does not run).
- The UDP packets are those of `doc/allstar_voice.md`, section 3, to `udp_port`. The board answers without sound. Flag 2:
  your voice is taken, 4: another program talks, 8: over the time limit.

**Talking never keys the transmitter.** Flag 2 does not mean that it is on the air: `GET /api/tx/status` says that. Key
it with `/api/tx/start` and `"auto_key":false`. What is said while it is off the air is lost.

The callsign in the stream is the one of the transmission. An ending `_TEST` becomes flag 4.

The voice is the sound of service 1, on PID 0x642, with the clock on 0x64F.

## Format

One TS packet holds one PES packet, and that one unit of 170 bytes: 4 + 14 + 170 = 188. So a lost packet costs 0.38 s of
sound at 3200 bit/s and nothing else. The PMT has stream type 0x06 with the registration descriptor `05 04 57 43 32 41`
(`WC2A`, not registered with anybody). The PES packet has stream ID 0xBD and a PTS, the time of the first sample of the first
frame in the unit, on the clock of the service's PCR. Numbers are big endian.

| Bytes | Content |
|---|---|
| 0 | High four bits: version, 1. Low four bits: 1 talking (in every unit), 2 last unit, 4 test station |
| 1 | Mode, as `CODEC2_MODE_*`: 3200 = 0, 2400 = 1, 1600 = 2, 1400 = 3, 1300 = 4, 1200 = 5, 700C = 8 |
| 2 | Codec frames in the unit: at most 19, 26, 19, 22, 24, 26, 44, in the order above. Only the last unit has fewer |
| 3 | 0 |
| 4-7 | Number of the first frame, from 0 at each press of the button |
| 8-13 | Callsign to base 40, first character least significant: space 0 (also none), A-Z 1-26, 0-9 27-36, - 37, / 38, . 39. W1AW = 1474743 |
| 14-169 | The frames as `codec2_encode()` gives them, first bit highest, one behind the other without gaps (1300 and 700C have no whole bytes), then zeros |

datvtools decodes by this table (`crates/datv-codec2/README.md` there): change both or none.

## In the multiplexer

3200 bit/s takes 4.0 kbit/s of the channel with its headers, so the tables must be small. `dvbt_mux.h`:

- The stream has its clock in packets of its own, 25 a second. In a narrow channel they are used for the clock but not
  passed on; the output makes its own.
- Below 10 kbit/s the output sends a PCR packet in 20 packets instead of 10.

Talking for 3 x 174 s through the multiplexer on a PC, at the rates and frame lengths of the 12.5 kHz modes with QPSK 1/2,
with the tables of one and of two services:

| Mode | bit/s | 3200 | 2400, 1600, 1300 |
|---|---|---|---|
| DVB-T2, GI 1/32 | 7131 | nothing lost | nothing lost |
| DVB-T2, GI 1/16 | 7375 | nothing lost | nothing lost |
| DVB-T2, GI 1/8 | 5582 | nothing lost | nothing lost |
| DVB-T2, GI 1/4 | 4343 | **9 to 17 % lost** | nothing lost |
| DVB-T, GI 1/32 | 9425 | nothing lost | nothing lost |

## Parts and tests

| File | What |
|---|---|
| `app/dvbt/src/dvbt_c2enc.c` | the encoder program; also WAV files to a TS file: `dvbt_c2enc -t out.ts -m 3200 -c W1AW in.wav` |
| `app/dvbt/src/dvbt_c2ts.h` | units, tables and clock, without the codec |
| `app/dvbt/src/dvbt_c2voice.h` | the daemon's side |
| `app/dvbt/test/tb_c2ts.c` | format and multiplexer, in `make test` |
| `app/dvbt/test/codec2.sh` | with the real codec: every frame against the library's own `c2enc`, packets over the network, and the daemon, where talking must not key an armed transmitter |
