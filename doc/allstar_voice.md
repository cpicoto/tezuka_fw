# Talking on AllStar from an app or a browser

A paired program, such as WW7ATS on Windows, can be the microphone and the
loudspeaker of the board's AllStarLink node. The sound travels over the network,
so the board's radio stays with DVB-T. The AllStar page itself can do the same in a
browser: section "In a browser" at the end.

The node needs `APP_VOICE=yes` (AllStar page, Settings, **Talk from a browser
or a paired app**) and `RADIO=dvbt` or `RADIO=usb`. With `RADIO=usb` what a program says also goes
out on the USB radio. With `RADIO=fm` the FM radio is the node's voice, and programs have none.

## 0. Does the board have it

A program offers AllStar only for a board that supports it. The board says so in its
description, `http://<board>:8087/device.json`, which needs no pairing:

```
"services":{ ..., "allstar":{"present":true,"voice":1,"status":"http://<board>:8089/api/asl/status"}}
```

No `allstar` there, or no `"voice":1`: do not show anything about AllStar. An image
without the node, or with one from before this document, has neither. `voice` counts up
if this protocol ever changes in a way old programs cannot use.

## 1. Pairing and roles

All requests go to `dvbt_tx_daemon`, port 8089 (or `https`, 8489), with the
pairing token the DVB-T requests use: `Authorization: Bearer <token>`.

| Request | Role |
|---|---|
| `GET /api/asl/status` | any paired device |
| `POST /api/asl/voice` | one that may transmit (operator, administrator) |
| `POST /api/asl/connect`, `disconnect`, `config` | administrator |

`404` for any of these: the image has no AllStar node, or an older one.

## 2. Opening the voice

```
POST /api/asl/voice {"action":"open"}
200 {"ok":true,"session":"<32 hex digits>","udp_port":15650,"codec":"ulaw","rate":8000,
     "frame_ms":20,"talk_limit_s":180,"idle_timeout_s":10}
409 {"ok":false,"error":"...","reason":"voice_off|radio_fm|node_off|starting|busy"}

POST /api/asl/voice {"action":"close","session":"..."}
200 {"ok":true}
```

- `voice_off`: `APP_VOICE` is off. `POST /api/asl/config {"app_voice":true}` turns it
  on; that restarts the node and ends its links, so ask first.
- `busy`: four programs have the voice open.
- A new session must send its first UDP packet within 10 seconds.

- `"target":"dvbt"` in both requests: not the node, but the sound of the DVB-T2 transmission, by Codec 2
  (`doc/dvbt_codec2_voice.md`).

## 3. UDP packets

Both directions, to `udp_port` of the board and back to the address the program
sends from. Numbers are big endian.

| Bytes | Content |
|---|---|
| 0-3 | `ASV1` |
| 4 | 1: from the program, 2: from the board |
| 5 | flags, below |
| 6-7 | 0 |
| 8-11 | packet number, counts up by one in each direction |
| 12-27 | the session, 16 bytes |
| 28-187 | 160 bytes of sound, or nothing: a packet has 28 or 188 bytes |

Sound is G.711 u-law, 8000 samples a second, one channel, 20 ms a packet.

Flags from the program:

| Bit | Meaning |
|---|---|
| 0x01 | the talk button is held |

Flags from the board:

| Bit | Meaning |
|---|---|
| 0x01 | the node is sending sound (somebody talks, or an announcement) |
| 0x02 | your voice keys the node now |
| 0x04 | somebody else has the voice: you are not heard |
| 0x08 | your time limit is reached: let go of the button |
| 0x80 | the board does not know this session: open a new one |

The program

- sends a packet without sound every second, talking or not, from the moment
  the session is open. After 10 seconds without a packet the session ends;
- while the button is held sends one packet with flag 0x01 and sound every 20 ms;
- when the button is released sends three packets without the flag;
- shows "on the air" only when the board says 0x02;
- drops packets that are not from the board, or have another session.

The board

- keys the node with the first packet that has flag 0x01, and lets go when the flag is
  gone, after 300 ms without such a packet, or at the time limit. After the limit
  the button must be released first;
- sends sound while the node has some, one packet every 20 ms, and otherwise a
  packet without sound every 500 ms and at once when a flag changes;
- does not send the program its own voice.

The program should keep 60 to 100 ms of sound before it plays, and start over when
the sound stops.

## 4. Links

`GET /api/asl/status` every 2 to 4 seconds has `node`, `callsign`, `ready`,
`registration`, `links` (each with `node`, `connected`, `mode`, `direction`, `time`,
`talking`) and

```
"voice":{"enabled":true,"open":1,"talker":"WW7ATS on Windows"}
```

`POST /api/asl/connect {"node":"2000","mode":"transceive|monitor"}` answers within
about 10 seconds; `connected:false` means that it is still calling. A node connected
with `monitor` does not hear you. `POST /api/asl/disconnect {"node":"2000"}`. While
one of them runs, a second one gets `409`.

## 5. What is never sent

Only what comes in these packets, with the flag, goes to AllStar. The sound of
DVB-T transmissions and receptions does not (`DVBT_RX_AUDIO` decides about that on
its own), and telephone tones in the voice do not command the node.

The session is a secret like the pairing token, and the sound is not encrypted: this
is meant for the local network.

## In a browser

"Talk and listen in this browser" on the AllStar page. A browser cannot send UDP, so it uses a
WebSocket of the board, `/ws/asl` (`app/dvbt/src/dvbt_asl_ws.h`), and the board opens a session of its
own for it. The rules are the same: who may transmit, four sessions together with the
programs, the first one talks, and the time limit.

- **Talking needs https**, `https://<board>/`: browsers give a microphone to no other page. The
  board's certificate is its own, so the browser warns once. Over http the page only listens.
- Hold the button or the space bar. Letting go, leaving the window and a lost connection end the
  transmission. "Talk without holding" goes on until it is switched off, the page is hidden or the
  time limit is reached.
- The page is silent while it talks, so that its loudspeaker does not come back.
- A page of another site is refused, even with this board's cookie.
