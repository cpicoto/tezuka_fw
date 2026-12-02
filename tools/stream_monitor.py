#!/usr/bin/env python3
"""Passive end-to-end stream monitor: a TX board feeding a repeater, and an RX board on the output.

Read-only: it never keys, tunes or changes anything. Every second it prints
  TX  (from /api/tx/status on --tx-host): on air, packets in, null packets shed by the live
      catch-up, ingest backlog, payload share, unkey reason, FPGA underruns
  RX  (from /api/status on --rx-host): TS lock, decoded / bad packets, RS corrections,
      pre-Viterbi SNR estimate, RSSI
  TS  (from the RX board's /stream.ts): continuity-counter errors on PIDs that carry payload,
      transport-error-indicator packets, PCR discontinuities (> 100 ms jump or backwards),
      the SDT service name(s) seen
and a summary at the end. The RX board must already be tuned to the repeater output.

  python tools/stream_monitor.py --tx-host <pluto-ip> --rx-host <libre-ip> --seconds 300
"""
import argparse
import threading
import time
import urllib.request

import board_test as bt


class TsWatch(threading.Thread):
    """Reads /stream.ts and keeps continuity / TEI / PCR / SDT statistics."""

    def __init__(self, board):
        super().__init__(daemon=True)
        self.board = board
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.pkts = self.cc_err = self.tei = self.pcr_jumps = self.reconnects = 0
        self.services = set()
        self.cc = {}
        self.last_pkt = {}
        self.last_pcr = {}

    def snapshot(self):
        with self.lock:
            return {"pkts": self.pkts, "cc_err": self.cc_err, "tei": self.tei,
                    "pcr_jumps": self.pcr_jumps, "reconnects": self.reconnects,
                    "services": sorted(self.services)}

    def _sdt(self, pkt):
        # SDT: PID 0x11, table 0x42; pull printable service names (good enough for a callsign)
        if not (pkt[1] & 0x40):
            return
        off = 4 + (1 + pkt[4] if pkt[3] & 0x20 else 0)
        sec = pkt[off + 1 + pkt[off]:] if off < 188 else b""
        if not sec or sec[0] != 0x42:
            return
        i = 11
        while i + 5 < len(sec) - 4:
            loop_len = ((sec[i + 3] & 0x0F) << 8) | sec[i + 4]
            j = i + 5
            end = min(j + loop_len, len(sec))
            while j + 2 <= end:
                tag, ln = sec[j], sec[j + 1]
                if tag == 0x48 and j + 2 + ln <= len(sec):
                    d = sec[j + 2:j + 2 + ln]
                    pl = d[1]
                    nl = d[2 + pl] if 2 + pl < len(d) else 0
                    name = d[3 + pl:3 + pl + nl].decode("latin-1", "replace").strip("\x00 ")
                    if name:
                        with self.lock:
                            self.services.add(name)
                j += 2 + ln
            i = end

    def handle(self, pkt):
        pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
        with self.lock:
            self.pkts += 1
            if pkt[1] & 0x80:
                self.tei += 1
                return
        if pid == 0x1FFF:
            return
        afc = (pkt[3] >> 4) & 3
        cc = pkt[3] & 0x0F
        disc = bool((afc & 2) and pkt[4] > 0 and (pkt[5] & 0x80))
        if disc:
            self.cc.pop(pid, None)
            self.last_pkt.pop(pid, None)
        if afc & 1:                                   # payload present: CC must increment (unless identical dup)
            prev = self.cc.get(pid)
            prev_pkt = self.last_pkt.get(pid)
            is_dup = (prev is not None and cc == prev and prev_pkt == pkt)
            if prev is not None and not disc and cc != ((prev + 1) & 0x0F) and not is_dup:
                with self.lock:
                    self.cc_err += 1
            self.cc[pid] = cc
            self.last_pkt[pid] = pkt
        if (afc & 2) and pkt[4] >= 7 and (pkt[5] & 0x10):
            b = pkt[6:12]
            base = (b[0] << 25) | (b[1] << 17) | (b[2] << 9) | (b[3] << 1) | (b[4] >> 7)
            pcr = (base * 300 + (((b[4] & 1) << 8) | b[5])) / 27e6
            last = self.last_pcr.get(pid)
            if last is not None and (pcr < last or pcr - last > 0.1):
                with self.lock:
                    self.pcr_jumps += 1
            self.last_pcr[pid] = pcr
        if pid == 0x11:
            self._sdt(pkt)

    def run(self):
        buf = b""
        while not self.stop.is_set():
            try:
                req = urllib.request.Request(f"http://{self.board.host}:8088/stream.ts")
                self.board.auth_headers(req)
                with urllib.request.urlopen(req, timeout=5) as resp:
                    while not self.stop.is_set():
                        chunk = resp.read1(65536)
                        if not chunk:
                            break
                        buf += chunk
                        while len(buf) >= 188:
                            if buf[0] != 0x47:
                                k = buf.find(b"\x47", 1)
                                buf = buf[k:] if k > 0 else b""
                                continue
                            self.handle(buf[:188])
                            buf = buf[188:]
            except Exception:  # noqa: BLE001 - the stream drops while the RX is unlocked
                pass
            with self.lock:
                self.reconnects += 1
            buf = b""
            self.cc.clear()
            self.last_pkt.clear()
            self.last_pcr.clear()
            time.sleep(0.5)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tx-host", help="TX board feeding the repeater (optional)")
    ap.add_argument("--rx-host", required=True, help="RX board tuned to the repeater output")
    ap.add_argument("--seconds", type=float, default=300.0)
    ap.add_argument("--quiet", action="store_true", help="print only lines with something abnormal")
    a = ap.parse_args()
    rx = bt.Board(a.rx_host)
    tx = bt.Board(a.tx_host) if a.tx_host else None
    rx.ensure_http_auth(need_admin=False)
    if tx:
        tx.ensure_http_auth(need_admin=False)
    r0 = rx.rx_status()
    print(f"== RX {rx.host}: {r0.get('freq_hz', 0) / 1e6:.3f} MHz, {r0.get('bw_hz', 0) / 1e6:.1f} MHz analog BW, "
          f"FEC {r0.get('fec_rate')}, RX{r0.get('rf_port')}  (read-only monitor, {a.seconds:.0f} s)")
    ts = TsWatch(rx)
    ts.start()
    t_start = time.time()
    prev_r, prev_t, prev_s = r0, (tx.tx_status() if tx else {}), ts.snapshot()
    tot = {"unlocked_s": 0, "bad": 0, "ok": 0, "rs": 0, "tx_unkeys": 0, "tx_drops": 0, "tx_on_s": 0}
    snr_vals = []
    last_on = prev_t.get("on_air")
    try:
        while time.time() - t_start < a.seconds:
            time.sleep(1.0)
            r = rx.rx_status()
            t = tx.tx_status() if tx else {}
            s = ts.snapshot()
            d_ok = (r.get("ok_pkts") or 0) - (prev_r.get("ok_pkts") or 0)
            d_bad = (r.get("bad_pkts") or 0) - (prev_r.get("bad_pkts") or 0)
            d_rs = (r.get("rs_fixes") or 0) - (prev_r.get("rs_fixes") or 0)
            tot["ok"] += max(0, d_ok); tot["bad"] += max(0, d_bad); tot["rs"] += max(0, d_rs)
            # ts_locked is not cleared when the FPGA stops delivering soft bits, so only count the
            # receiver as locked while packets are actually being decoded.
            locked = bool(r.get("ts_locked")) and d_ok > 0 and bool((r.get("fpga") or {}).get("eq_locked", True))
            tot["unlocked_s"] += 0 if locked else 1
            if r.get("snr_est_db", -99) > -99:
                snr_vals.append(r["snr_est_db"])
            line = (f"{time.time() - t_start:6.0f}s RX lock {'Y' if locked else 'N'} ok {d_ok:5d} "
                    f"bad {d_bad:3d} rs {d_rs:4d} snr {r.get('snr_est_db')} rssi {r.get('rssi_db')} | "
                    f"TS cc_err +{s['cc_err'] - prev_s['cc_err']} tei +{s['tei'] - prev_s['tei']} "
                    f"pcr_jump +{s['pcr_jumps'] - prev_s['pcr_jumps']}")
            abnormal = (not locked) or d_bad or s["cc_err"] > prev_s["cc_err"] or \
                s["tei"] > prev_s["tei"] or s["pcr_jumps"] > prev_s["pcr_jumps"]
            if tx:
                lt, plt = t.get("latency") or {}, prev_t.get("latency") or {}
                d_drop = (lt.get("catchup_drops") or 0) - (plt.get("catchup_drops") or 0)
                d_in = (t.get("in_pkts") or 0) - (prev_t.get("in_pkts") or 0)
                und = ((t.get("fpga") or {}).get("underruns") or 0) - ((prev_t.get("fpga") or {}).get("underruns") or 0)
                tot["tx_drops"] += max(0, d_drop)
                tot["tx_on_s"] += 1 if t.get("on_air") else 0
                if last_on and not t.get("on_air"):
                    tot["tx_unkeys"] += 1
                    abnormal = True
                    line += f" | TX UNKEY ({lt.get('unkey_reason')})"
                last_on = t.get("on_air")
                line += (f" | TX {'ON ' if t.get('on_air') else 'off'} in {d_in:5d} shed {d_drop:4d} "
                         f"backlog {lt.get('ingest_backlog_ms')} ms payload {lt.get('payload_pct')}% und +{und}")
                abnormal = abnormal or und > 0
            if not a.quiet or abnormal:
                print(line, flush=True)
            prev_r, prev_t, prev_s = r, t, s
    except KeyboardInterrupt:
        pass
    finally:
        ts.stop.set()
    s = ts.snapshot()
    dur = time.time() - t_start
    n = tot["ok"] + tot["bad"]
    print(f"== summary over {dur:.0f} s: RX unlocked {tot['unlocked_s']} s, {tot['ok']} ok / {tot['bad']} bad "
          f"({100.0 * tot['bad'] / max(1, n):.3f} %), {tot['rs'] / max(1, dur):.0f} RS fixes/s, "
          f"SNR est {min(snr_vals) if snr_vals else None}..{max(snr_vals) if snr_vals else None} dB")
    print(f"   TS: {s['pkts']} packets read, {s['cc_err']} continuity errors, {s['tei']} TEI, "
          f"{s['pcr_jumps']} PCR jumps, {s['reconnects']} stream reconnects, services {s['services']}")
    if tx:
        print(f"   TX: on air {tot['tx_on_s']} s, {tot['tx_unkeys']} unkeys, {tot['tx_drops']} null packets shed")
    rx.close()
    if tx:
        tx.close()


if __name__ == "__main__":
    main()
