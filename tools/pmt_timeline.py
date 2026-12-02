#!/usr/bin/env python3
"""Print every change of a program's PMT in a transport stream: when it changed, its version, CRC check,
and the elementary streams in listed order (PID, stream type, ISO 639 language).

The first audio stream listed is the one receivers such as the HiDes IRDs play, so this shows which audio
a receiver would switch to and when.

usage: tools/pmt_timeline.py <file.ts> [--pmt-pid 0x640] [--muxrate 4524064] [--json]
"""
import argparse
import json
import sys

AUDIO_TYPES = {0x03, 0x04, 0x0F, 0x11, 0x81, 0x87}
AUDIO_PRIVATE_DESCRIPTORS = {0x6A, 0x7A, 0x7C}    # AC-3, E-AC-3, AAC: mark audio in a PES-private (0x06) stream


def is_audio(stream_type, descriptor_tags):
    """Same classification as sw/dvbt_mux.h mux_is_audio(), so the first audio reported is the one the mux moves."""
    return stream_type in AUDIO_TYPES or (stream_type == 0x06 and bool(AUDIO_PRIVATE_DESCRIPTORS & set(descriptor_tags)))


def crc32_mpeg(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def parse_pmt(sec):
    version = (sec[5] >> 1) & 0x1F
    pcr = ((sec[8] & 0x1F) << 8) | sec[9]
    pil = ((sec[10] & 0x0F) << 8) | sec[11]
    pos, end = 12 + pil, len(sec) - 4
    es = []
    while pos + 5 <= end:
        st = sec[pos]
        pid = ((sec[pos + 1] & 0x1F) << 8) | sec[pos + 2]
        il = ((sec[pos + 3] & 0x0F) << 8) | sec[pos + 4]
        lang, tags = None, []
        d, dend = pos + 5, min(pos + 5 + il, end)
        while d + 2 <= dend:
            tag, ln = sec[d], sec[d + 1]
            tags.append(tag)
            if tag == 0x0A and ln >= 3:
                lang = bytes(sec[d + 2:d + 5]).decode("latin-1")
            d += 2 + ln
        es.append({"pid": pid, "type": st, "lang": lang, "audio": is_audio(st, tags)})
        pos = pos + 5 + il
    return version, pcr, es


class SectionAssembler:
    """Reassembles PSI sections of one PID per ISO/IEC 13818-1: in a PUSI packet the bytes before the pointer
    field's target finish the pending section, then every section that starts in the packet is taken (several
    may share a packet; stuffing 0xFF ends them). Yields each complete section."""

    def __init__(self):
        self.buf, self.need = b"", 0

    def _take(self):
        while self.need and len(self.buf) >= self.need:
            sec, self.buf = self.buf[:self.need], self.buf[self.need:]
            self.need = self._next_need()
            yield sec

    def _next_need(self):
        if len(self.buf) < 3 or self.buf[0] == 0xFF:
            self.buf = b""
            return 0
        return 3 + (((self.buf[1] & 0x0F) << 8) | self.buf[2])

    def feed(self, payload, pusi, discontinuity=False):
        if discontinuity:
            self.buf, self.need = b"", 0
        if pusi:
            ptr = payload[0]
            if self.need:                            # finish the pending section first
                self.buf += payload[1:1 + ptr]
                yield from self._take()
            self.buf = payload[1 + ptr:]
            self.need = self._next_need()
            yield from self._take()
        elif self.need:
            self.buf += payload
            yield from self._take()


def _pmt(version, es):
    """Build a PMT section (program 435, PCR 0x641): es = [(stream_type, pid, descriptor bytes)]."""
    body = bytearray([0x02, 0, 0, 0x01, 0xB3, 0xC1 | (version << 1), 0, 0, 0xE6, 0x41, 0xF0, 0])
    for st, pid, desc in es:
        body += bytes([st, 0xE0 | (pid >> 8), pid & 255, 0xF0 | (len(desc) >> 8), len(desc) & 255]) + desc
    ln = len(body) + 4 - 3
    body[1], body[2] = 0xB0 | (ln >> 8), ln & 255
    return bytes(body) + crc32_mpeg(body).to_bytes(4, "big")


def _packets(payloads, pid=0x640):
    """payloads: [(pusi, bytes)] -> TS packets with continuity counters, padded with 0xFF."""
    out = b""
    for cc, (pusi, pl) in enumerate(payloads):
        out += bytes([0x47, (0x40 if pusi else 0) | (pid >> 8), pid & 255, 0x10 | (cc & 15)]) + pl + b"\xff" * (184 - len(pl))
    return out


def self_test():
    lang = lambda c: bytes([0x0A, 4]) + c.encode() + b"\0"                     # noqa: E731
    v0 = _pmt(0, [(0x1B, 0x641, b""), (0x03, 0x642, lang("eng")), (0x87, 0x644, lang("spa"))])
    pad = bytes([0x80, 120]) + b"\0" * 120                     # user-private descriptor: makes v1 longer than a packet
    v1 = _pmt(1, [(0x1B, 0x641, pad), (0x06, 0x644, bytes([0x6A, 1, 0]) + lang("spa")), (0x03, 0x642, lang("eng"))])
    v2 = _pmt(2, [(0x1B, 0x641, b""), (0x06, 0x645, bytes([0x59, 8]) + b"\0" * 8), (0x87, 0x644, lang("spa"))])
    v3 = _pmt(3, [(0x1B, 0x641, b""), (0x03, 0x642, lang("eng"))])
    head = 183 - len(v0)                                       # v1's first part fills the packet after v0 (no stuffing)
    assert 0 < head < len(v1) and 1 + (len(v1) - head) + len(v2) <= 184
    stream = _packets([
        (True, b"\x00" + v0 + v1[:head]),                      # v0 complete, then v1 starts and fills the packet
        (True, bytes([len(v1) - head]) + v1[head:] + v2),      # v1 ends before the pointer target, then v2
        (True, b"\x00" + v3 + v0),                             # two complete sections in one packet
    ])
    asm, got, last_cc = SectionAssembler(), [], None
    for k in range(len(stream) // 188):
        p = stream[188 * k:188 * k + 188]
        for sec in asm.feed(p[4:], bool(p[1] & 0x40)):
            assert crc32_mpeg(sec) == 0
            got.append(parse_pmt(sec))
    vers = [g[0] for g in got]
    firsts = [next((e["pid"] for e in g[2] if e["audio"]), None) for g in got]
    ok = True
    for cond, what in ((vers == [0, 1, 2, 3, 0], f"every section kept, in order (versions {vers})"),
                       (firsts == [0x642, 0x644, 0x644, 0x642, 0x642], f"first audio per version {[hex(f) for f in firsts]}"),
                       (got[0][2][2]["audio"], "type 0x87 counted as audio"),
                       (got[1][2][1]["audio"], "type 0x06 with an AC-3 descriptor counted as audio"),
                       (not got[2][2][1]["audio"], "type 0x06 without an audio descriptor (subtitles) not audio")):
        print(("  PASS " if cond else "  FAIL ") + what)
        ok &= bool(cond)
    print("== pmt_timeline self-test:", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


def main():
    if "--self-test" in sys.argv:
        return self_test()
    ap = argparse.ArgumentParser()
    ap.add_argument("ts")
    ap.add_argument("--pmt-pid", type=lambda s: int(s, 0), default=0x640)
    ap.add_argument("--muxrate", type=int, default=4524064, help="bit/s, to turn packet index into time")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    data = open(a.ts, "rb").read()
    n = len(data) // 188
    asm, last_key, out, last_cc = SectionAssembler(), None, [], None
    bad_crc = 0
    for k in range(n):
        p = data[188 * k:188 * k + 188]
        if p[0] != 0x47 or (((p[1] & 0x1F) << 8) | p[2]) != a.pmt_pid:
            continue
        afc = (p[3] >> 4) & 3
        o = 4 + (1 + p[4] if afc & 2 else 0)
        if not afc & 1 or o >= 188:
            continue
        cc = p[3] & 0x0F
        lost = last_cc is not None and cc not in (last_cc, (last_cc + 1) & 0x0F)
        last_cc = cc
        for sec in asm.feed(p[o:], bool(p[1] & 0x40), discontinuity=lost):
            if sec[0] != 0x02:
                continue
            if crc32_mpeg(sec) != 0:
                bad_crc += 1
                continue
            ver, pcr, es = parse_pmt(sec)
            key = (ver, tuple((e["pid"], e["type"], e["lang"]) for e in es))
            if key != last_key:
                t = k * 1504.0 / a.muxrate
                audio = [e for e in es if e["audio"]]
                out.append({"t": round(t, 3), "version": ver, "pcr_pid": pcr,
                            "first_audio": audio[0]["pid"] if audio else None,
                            "first_audio_lang": audio[0]["lang"] if audio else None,
                            "es": [{"pid": e["pid"], "type": e["type"], "lang": e["lang"], "audio": e["audio"]} for e in es]})
                last_key = key
    if a.json:
        print(json.dumps({"changes": out, "bad_crc": bad_crc}, indent=1))
    else:
        for c in out:
            order = ", ".join(f"0x{e['pid']:03X}/{e['type']:#04x}{'/' + e['lang'] if e['lang'] else ''}" for e in c["es"])
            print(f"t={c['t']:8.3f} s  v{c['version']:<2}  first audio 0x{c['first_audio'] or 0:03X} "
                  f"({c['first_audio_lang']})  ES: {order}")
        print(f"{len(out)} PMT versions seen, {bad_crc} sections with a bad CRC")
    return 0 if bad_crc == 0 and out else 1


if __name__ == "__main__":
    sys.exit(main())
