# Prompt: DVB-T / DVB-T2 selection in the WW7ATS app

Paste everything below the line into the coding agent, in a checkout of `cpicoto/ww7ats`.

---

Add DVB-T2 to the WW7ATS Flutter app. The user must be able to choose DVB-T or DVB-T2 for transmit and,
separately, for receive, on SDR boards that support it. Boards and firmware without DVB-T2 must keep
working exactly as today.

## Rules

- Read `AGENTS.md` first. All work is in `flutter/`; do not touch or restore native apps. Do not change the
  version or make a release.
- Work on a branch and open a pull request. Put new tests in `flutter/test`.
- **Never transmit while testing.** `POST /api/tx/start` puts a real radio on the air. Use the local
  `HttpServer` test pattern that `flutter/test/dvbt_test.dart` already has, not a real board.
- Do not log or commit tokens, stream keys or addresses.
- Line numbers below are from commit `aa49fa8`; go by the names if they moved.

## The board API

Transmit daemon: base is `DvbDevice.transmitApi` (`http://<board>:8089/api/tx/`). Receive daemon: resolve against
`DvbDevice.receiveStatus` (`http://<board>:8088/api/status`), as `_postRxConfig` does with `config`.
Use the existing `_get` and `_post` in `DvbClient`, which add the pairing token.

### Transmit standard: never keys the transmitter

`GET /api/tx/standard`, and `POST /api/tx/standard` with `standard` (required) and any of `t2_modulation`,
`t2_rate`, `bw_mhz`:

```json
{"standard":"dvbt2","t2_modulation":"QPSK","t2_rate":"2/3","bw_mhz":2}
```

Both reply:

```json
{"ok":true,"standard":"dvbt2","t2_supported":true,"standards":["dvbt","dvbt2"],
 "t2_bandwidths_mhz":[1,1.7,2],
 "t2_modulation":"QPSK","t2_rate":"2/3","t2_pp":0,"t2_frame_ms":64,
 "modulation":"QPSK","fec_rate":"2/3","bw_mhz":2,"gi_str":"1/32",
 "muxrate_bps":1986945,"on_air":false}
```

- `standard`: `dvbt` or `dvbt2`
- `t2_modulation`: `QPSK`, `16QAM`, `64QAM`, `256QAM`
- `t2_rate`: `1/2`, `3/5`, `2/3`, `3/4`, `4/5`, `5/6`
- Guard interval and bandwidth are shared by both standards. `modulation` and `fec_rate` are used in DVB-T only.

### Rates of the DVB-T2 modes

`GET /api/tx/modes?standard=dvbt2&bw_mhz=2&gi_sel=0` (`gi_sel` 0 to 3 = 1/32, 1/16, 1/8, 1/4):

```json
{"ok":true,"standard":"dvbt2","bw_mhz":2,"gi_sel":0,"gi_str":"1/32","supported":true,
 "pp_setting":0,"frame_ms":64,"bandwidths_mhz":[1,1.7,2],"live":true,
 "modes":[
  {"modulation":"QPSK","rate":"2/3","muxrate_bps":1986945,"pp":4,"data_symbols":60,"fec_blocks":12},
  {"modulation":"16QAM","rate":"2/3","muxrate_bps":4139468,"pp":4,"data_symbols":60,"fec_blocks":25}
 ]}
```

(Shortened; the list has 24 modes.) A DVB-T2 rate cannot be computed with the DVB-T formula. Take
`muxrate_bps` from here.

### Start: puts the transmitter on the air, or arms it

`POST /api/tx/start` takes the same fields as today plus `standard`, `t2_modulation` and `t2_rate`.
**Without `standard` the board uses the one it has saved.** So today's app transmits DVB-T2 without knowing it
when the board was left in DVB-T2. An unknown `t2_modulation` or `t2_rate` is ignored here without an error.

`GET /api/tx/status` has `standard`, `muxrate_bps` and:

```json
"standard":"dvbt2",
"t2":{"supported":true,"modulation":"QPSK","rate":"2/3","pp":4,"frame_ms":64,"data_symbols":60,"fec_blocks":12}
```

### Receive standard

`GET /api/standard`, and `POST /api/standard` with `{"standard":"dvbt2","bw_mhz":2}` (`bw_mhz` optional).
Frequency, gain and RF input stay. Both reply:

```json
{"ok":true,"standard":"dvbt2","t2_supported":true,"standards":["dvbt","dvbt2"],
 "t2_bandwidths_mhz":[1,1.7,2],"bw_mhz":2}
```

`POST /api/config` also takes `standard` next to the fields the app already sends.

`GET /api/status` of the receiver has new fields (shortened):

```json
"standard":"dvbt2","bw_mhz":2,
"t2":{"supported":true,"active":true,"locked":true,"modulation":"QPSK","rate":"2/3","gi":"1/32","pp":4,
      "mer_db":14.2,"frame_sync":true,"frames":812,"frames_bad":0,"frames_broken":0,"blocks":9744,"bad_blocks":0}
```

`t2.modulation` and `t2.rate` are empty until locked. `t2.mer_db` is -99 without a reading.

### Errors

`{"ok":false,"code":"...","error":"sentence for the user"}`

| HTTP | `code` | Meaning |
|---|---|---|
| 400 | `bad_standard`, `bad_mode`, `bad_bandwidth` | a value is not valid |
| 403 | | role too low; from the receiver also `"net_lock":true` |
| 409 | `t2_unsupported` | the FPGA image has no DVB-T2 |
| 409 | `t2_bandwidth` | too wide for DVB-T2; the reply has `t2_bandwidths_mhz` |
| 409 | `on_air` | `/api/tx/standard`: stop transmitting first |
| 409 | `tx_active` | receiver: the transmitter is on the air and needs another sample clock |
| 500 | `radio` | the radio did not take the sample rate |

### Limits

- Use the list of DVB-T2 bandwidths from the board, with `[1, 1.7, 2]` as the fallback. Receivers list 1, 1.7 and 2 MHz;
  transmitters up to 8 MHz on firmware after v0.3.24-dvbt.10. The two lists differ, so keep them apart.
- Support is `t2_supported` (or `t2.supported` in a status). Do not go by a firmware version. Transmit and
  receive support are reported separately.
- Firmware without this API answers 404 to `/api/tx/standard` and `/api/standard`, and its status has no
  `standard`. Treat that as DVB-T only, send none of the new fields, and show no error.
- Receive and transmit share a sample clock. They work at the same time when both are at 2 or 6 MHz in any
  mix, or when both have the same bandwidth (at 1.7 MHz also the same standard).
- The board's processor makes the DVB-T2 signal. If it falls behind, the board mutes itself and reports
  `unkey_reason` `underrun`. QPSK is the safe default. 256-QAM at 2 MHz is over the limit on some boards.

## What to change

### 1. `DvbTxConfig` (`flutter/lib/dvbt.dart:18`)

- Add `standard` (default `dvbt`), `t2Modulation` (default `QPSK`), `t2Rate` (default `2/3`) and
  `t2MuxrateBps` (nullable: the rate the board gave for this mode), with their allowed values as constants.
- Update the constructor, `copyWith`, `==`, `hashCode` and `summary`. `summary` must name the standard and
  show the mode in use: `DVB-T2 QPSK 2/3`.
- Changing bandwidth, guard interval, `t2Modulation` or `t2Rate` must clear `t2MuxrateBps` unless the caller
  gives a new one.
- `toJson` is used twice: for saved settings (`settings.dart:336` and `:369`) and for the body of
  `/api/tx/start`. Split it: keep `toJson`/`fromJson` for storage, and add a method for the request body that
  leaves out `t2MuxrateBps`, and leaves out every new field when the board does not support the API.
- `fromJson` must restore settings saved by older versions as DVB-T, and turn DVB-T2 with a bandwidth
  above 2 MHz into 2 MHz.
- `muxrateBps` is a synchronous getter used in many places (`main.dart` 1667, 2029, 5234, 5581, 6425). Keep it
  so: in DVB-T2 it returns `t2MuxrateBps`. While that is null, do not fall back to the DVB-T formula;
  use a deliberately low estimate and never start a transmission with it.

### 2. `DvbClient` (`dvbt.dart:1712`)

- Add methods to read and set the transmit standard, to read the DVB-T2 modes, and to read and set the
  receive standard. A 404 means "not supported", not an error.
- `DvbApiException`: add the `code`. `_decodeResponse` replaces every 403 message by "Not allowed by the DVB
  board."; keep the board's text when `net_lock` is true.
- `startTx` (1994): always send `standard` when the board supports the API, also for DVB-T. In DVB-T2 get
  the current rate from `/api/tx/modes` before the encoder is configured, so that the bitrate and the muxrate
  given to the publisher belong to the mode that goes on the air.

### 3. Receiver bandwidth and standard: fix this too

`dvbRxConfig` (676) and `dvbRxTunedTo` (727) compute the bandwidth as `fs_hz * 7 / 8`. The board reports the rate of
its radio, which at 1, 1.7 and 2 MHz is three times the channel's rate (`fpga.decim3` is true). A board at 2 MHz is
therefore taken for 6 MHz: `setRxPort` then retunes it to 6 MHz, and `tuneRx` retunes a 2 MHz channel every time.

- Use `bw_mhz` from the status when it is there. Without it, use `bw_hz` and `fpga.decim3`, then `fs_hz` as today.
- Carry `standard` through both functions when the status has it, so that changing the port or frequency
  never changes the standard. `dvbRxTunedTo` must compare the wanted standard as well.
- `tuneRx` and `_tuneBoardReceiver` (`main.dart:1258`): pass the chosen standard. Add it to the saved receive
  settings, `DvbIqReceive` in `dvbt_iq.dart` (constructor, `copyWith`, `toJson`, `fromJson`, `==`, `hashCode`).
- It applies only to the board's own receiver (`DvbRxSource.automatic`). The app's IQ and RTL-SDR
  demodulators are DVB-T only: say so, and do not offer DVB-T2 for them.

### 4. `DvbRxStatus` (`dvbt.dart:249`, `fromJson` at 443)

- Parse `standard`, `bw_mhz` and `t2`.
- **Lock:** `fromJson` takes `ts_locked && gi_locked && eq_locked`. In DVB-T2 the DVB-T equalizer is
  not used, and some firmware reports `eq_locked` false for good. In DVB-T2 use `ts_locked && t2.locked` only.
- `noTransmission`: `locks.stage` can stay at `gi` in DVB-T2. Use `t2.frame_sync` and `t2.locked` instead.
- `signalSummary` and `signalDetails`: in DVB-T2 show the values of `t2` (modulation, rate, GI, pilot
  pattern). Ignore `tps` and `decoder`.
- MER: in DVB-T2 take `t2.mer_db` (-99 = none). `DvbMerMonitor.add` shows "No signal" when `eqLocked` is not true:
  give it the DVB-T2 lock. `requiredMerDb` and the pre-Viterbi BER are DVB-T figures. Show no margin and no BER in
  DVB-T2.
- `dvb_acquisition_timeline.dart` (from line 75) marks stages and TPS. In DVB-T2 mark frame sync and lock.

### 5. Why the transmitter stopped

`dvbTxStopMessage` (`dvbt.dart:1234`) has no text for `underrun`, so the user sees the transmission end without a
reason. Add: "Transmit stopped: the board could not keep up with this mode. Choose a lower modulation or a narrower
channel." It must not mention the link or the deadman timer. Update the comment on `unkeyReason`.

### 6. Settings screen (`main.dart`)

Transmit, `_dvbTxParameters` (5579):

- Add "Standard" (DVB-T, DVB-T2) as the first picker. Disable DVB-T2 with "This board's FPGA image has no DVB-T2."
  when the board says so, and with "Connect to the board to use DVB-T2." when there is no status yet. Do not
  claim that an image is old before the board has answered.
- In DVB-T2 show constellation and LDPC rate in place of "Modulation" and "Code rate (FEC)", and offer only
  the bandwidths of the board's list. Switching from a wider DVB-T channel selects 2 MHz.
- The "Channel capacity" line at the end uses `muxrateBps`. Fetch the rate when the mode changes; show "checking..."
  until it arrives. Keep the warning when the profile needs more than the channel carries.
- Update the helper text about 2 and 6 MHz with the clock rule above.
- Choosing a standard in settings must not call `/api/tx/start`.

Receive (5370 to 5490): add the same choice, for the board's receiver only, with the same bandwidth rule. Add a
note that a board decodes DVB-T2 best in QPSK. Replace texts that say "DVB-T" where both are now meant.

When the board is on the air, a 409 `on_air` or `tx_active` must be shown as the board's own sentence, and the setting
must go back to what the board reports.

Add the standard to the RX and TX lines of `diagnostics_report.dart`.

### 7. Tests

Extend the existing files:

- `settings_test.dart`: old saved JSON loads as DVB-T; DVB-T2 survives saving and loading; DVB-T2 at 6 MHz
  becomes 2 MHz; `muxrateBps` of DVB-T is unchanged (2010695 for the default).
- `dvbt_test.dart`:
  - the start body has `standard` for DVB-T and for DVB-T2, and no new field for a board that answers 404;
  - switching the standard requests `/api/tx/standard` and never `/api/tx/start`;
  - a DVB-T2 status with `eq_locked` false, `ts_locked` and `t2.locked` true is locked, and is not locked when
    `t2.locked` is false;
  - a status with `fs_hz` 6857143, `fpga.decim3` true and `bw_mhz` 2 is posted back as 2 MHz, with its standard;
  - `underrun` gives the new text, and the `deadman` and `tot` texts are unchanged;
  - errors `t2_unsupported`, `t2_bandwidth`, `on_air`, `tx_active` and `net_lock` keep the board's sentence.
- `dvbt_iq_test.dart`: the receive standard is saved and restored.

Run in `flutter/`, and fix every finding:

```sh
dart format --output=none --set-exit-if-changed lib test
flutter analyze
flutter test --exclude-tags media --reporter expanded
```

## Done when

- A user can choose DVB-T2 for transmit and receive on a board that has it, and go back to DVB-T.
- What goes on the air is always the standard the app shows.
- With a DVB-T-only board, or older firmware, requests and screens are as before, apart from the bandwidth fix.
- All checks pass. The pull request lists what was not tested on real hardware.
