# What a board can do: the capabilities API

For programs that control a board: apps, scripts, the web pages. One call per daemon says which standards,
channel widths, modes and RF ports this board and its FPGA bitstream have, so that a program fills its
lists from the board and does not go by a firmware version.

| | Transmitter | Receiver |
|---|---|---|
| Port, HTTP / HTTPS | 8089 / 8489 | 8088 / 8488, or `/rx/...` on the transmitter's port |
| Call | `GET /api/tx/capabilities` | `GET /api/capabilities` |

Both need a paired device (`Authorization: Bearer <token>`), any role. Neither changes anything.
`/device.json` of the discovery service (port 8087) has the two addresses as `services.tx.capabilities` and
`services.rx.capabilities`.

The reply does not change while the board runs. Read it once after connecting, and again after a firmware
update. What is set now is in the status calls and in `/api/tx/standard` and `/api/standard`
(`doc/dvbt_api_standard.md`).

**Older firmware** answers 404. Such a board has `/api/tx/standard` and `/api/standard` if it has DVB-T2 at all;
without those, treat it as DVB-T only.

`schema` is 1. Fields may be added without a new number: ignore the ones you do not know. A list that is
missing means "not stated", not "nothing".

## Transmitter: `GET /api/tx/capabilities`

```json
{"ok":true,"schema":1,"role":"tx","device_name":"Site A",
 "fpga":{"present":true,"cap_ver":"0x0006007F","hw_fec":true},
 "standards":["dvbt","dvbt2"],
 "freq_mhz":{"min":70,"max":6000},"atten_db":{"min":-89,"max":0},"rf_ports":[1,2],
 "bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],
 "dvbt":{"bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],"modulations":["QPSK","16QAM","64QAM"],
  "code_rates":["1/2","2/3","3/4","5/6","7/8"],"guard_intervals":["1/32","1/16","1/8","1/4"],"fft_modes":["2K"]},
 "dvbt2":{"supported":true,"bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],
  "modulations":["QPSK","16QAM","64QAM","256QAM"],
  "code_rates":["1/2","3/5","2/3","3/4","4/5","5/6"],"lite_code_rates":["1/3","2/5"],
  "guard_intervals":["1/32","1/16","1/8","1/4"],"fft_modes":["2K"],
  "pilot_patterns":[0,1,2,3,4,5,7],"frame_ms":{"min":10,"max":250},"time_interleaving":true},
 "duplex":{"shared_clock":true,"free_bandwidths_mhz":[2,6]},
 "inputs":{"rtmp_port":1935,"udp_port":5000,"tcp_port":5000,"websocket":"/ws/tx","cards":"/api/tx/cards"},
 "mux":{"services":4,"feed_slots":[1,2,3],"feeds":"/api/repeater/feeds","codec2_voice":false},
 "output_stream":{"path":"/stream.ts","max_clients":4,"needs_on_air":true},
 "modes":"/api/tx/modes","standard":"/api/tx/standard"}
```

| Field | Meaning |
|---|---|
| `fpga.cap_ver` | the capability word of the transmit core, for a bug report. Go by the lists, not by this number |
| `fpga.hw_fec` | the FPGA does the DVB-T coding |
| `standards` | `dvbt2`, `fmatv` and `amatv` are listed only when the bitstream has them. The modes of FM and AM ATV are in `standard` |
| `rf_ports` | 2 is listed when the bitstream can send on TX2 (`rf_port` of `/api/tx/start`) |
| `bandwidths_mhz` | the channel widths of the board. A bitstream for up to 2 MHz lists 1, 1.7 and 2 only. A bitstream with the narrow channels lists them first: 0.0625, 0.125, 0.25, 0.333, 0.5 and, when it has it, 0.667 |
| `dvbt` | the modes of `modulation`, `fec_rate` and `gi_str` in `/api/tx/start`. 16QAM and 64QAM need a bitstream that has them |
| `dvbt2` | the values of `t2_modulation`, `t2_rate`, `t2_pp`, `t2_frame_ms` and `t2_ti`. `lite_code_rates` send a T2-Lite signal. Pilot pattern 0 follows the guard interval. With `supported` false the width list is empty |
| `duplex` | receiver and transmitter share one sample clock: both run at the same time when each is at one of `free_bandwidths_mhz`, or both have the same width (`doc/dvbt_api_standard.md`, "Limits") |
| `inputs` | where a stream goes in. `cards` lists the test cards |
| `mux` | services the multiplexer can carry, and the slots a remote receiver can feed (`doc/dvbt_repeater_dev.md`); `codec2_voice`: the image can send voice in the narrow channels (`doc/dvbt_codec2_voice.md`) |
| `output_stream` | the transmitted transport stream for a PC, while on the air |
| `modes` | not every combination makes a valid DVB-T2 frame, and the rate depends on the frame: ask this call for the modes of a width and guard interval, with their exact rates |

## Receiver: `GET /api/capabilities`

```json
{"ok":true,"schema":1,"role":"rx","device_name":"Site A",
 "fpga":{"present":true,"cap_ver":"0x000700FF","hw_fec":true,"tps":true,"mer":true},
 "standards":["dvbt","dvbt2"],
 "freq_mhz":{"min":70,"max":6000},"rf_ports":[1,2],
 "gain_modes":["slow_attack","fast_attack","manual"],"pilot_smooth":[1,3,5,7],
 "bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],
 "dvbt":{"bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],"modulations":["QPSK","16-QAM","64-QAM"],
  "code_rates":["1/2","2/3","3/4","5/6","7/8"],"guard_intervals":["1/32","1/16","1/8","1/4"],"fft_modes":["2K"],
  "hierarchical":false,"gi_search":true,"code_rate_search":true},
 "dvbt2":{"supported":true,"bandwidths_mhz":[1,1.7,2,3,4,5,6],"hw_decoder":false,
  "software_limits":[{"max_bw_mhz":2,"modulation":"256QAM"},{"max_bw_mhz":4,"modulation":"16QAM"},
   {"max_bw_mhz":6,"modulation":"QPSK"}]},
 "duplex":{"shared_clock":true,"free_bandwidths_mhz":[2,6]},
 "outputs":{"stream":"/stream.ts","forward":"/api/forward","spectrum_service":"/api/spectrum_service"},
 "standard":"/api/standard"}
```

| Field | Meaning |
|---|---|
| `fpga.tps`, `fpga.mer` | the bitstream reads the transmitter's signalling, and measures the MER |
| `rf_ports` | 2 is listed when the bitstream can take RX2 (`rf_port` of `/api/config`) |
| `pilot_smooth` | the values `pilot_smooth` of `/api/config` takes; `[1]` when the bitstream has no smoothing |
| `dvbt` | what the decoder in use decodes. The receiver names the constellations with a hyphen, as in its status. `gi_search` and `code_rate_search`: it finds the guard interval and the code rate itself |
| `dvbt2.bandwidths_mhz` | wider channels are refused (`t2_bandwidth`) |
| `dvbt2.hw_decoder` | the bitstream has the DVB-T2 hardware decoder (`doc/dvbt2/hardware_decoder.md`) |
| `dvbt2.software_limits` | without the hardware decoder: the highest constellation that is received without gaps, by channel width. Up to 2 MHz every one, up to 4 MHz 16QAM, up to 6 MHz QPSK. A faster mode is not refused: frames are left out (`t2.frames_skipped` in the status) |
| `outputs` | the received transport stream, the forward to a repeater, and the spectrum as a service |

`capabilities` in `GET /api/status` has the DVB-T lists of this call. Firmware up to v0.3.24-dvbt.10 listed
2, 4, 6, 7 and 8 MHz there while it received all nine widths.

## Test

`app/dvbt/test/api_standard.sh` asks both calls on a PC, with and without DVB-T2 in the bitstream and with a
bitstream for narrow channels.
