#!/usr/bin/env python3
"""Check an MPEG-TS (a multiplexer output or a received /stream.ts): PSI/SI tables, CRCs, repetition
intervals, continuity, PCR interval / accuracy and PID rates, against ETSI TR 101 290 limits.

usage: ts_si_check.py <file.ts> [--muxrate BPS] [--json out.json]

Time base: with --muxrate (a CBR multiplexer output) packet k is at k*1504/muxrate s, which makes the PCR
accuracy check exact. Without it (a received capture) packet times are interpolated between the PCRs of the
first PCR PID: repetition and PCR-interval checks still run, the absolute PCR-accuracy check does not.

Required tables (PAT, SDT, NIT, and each advertised service's PMT) are also checked over the leading and
trailing gaps of the capture, so a table that stops being sent fails. A PMT is checked only while the PAT
advertises its program, and must carry that program_number; an active service (packets on its streams) must
carry PCRs on the PMT's PCR PID.

TR 101 290 limits used: PAT / PMT <= 0.5 s, SDT <= 2 s, NIT <= 10 s, EIT p/f <= 2 s, TDT <= 30 s,
PCR repetition <= 40 ms, PCR accuracy +/- 500 ns; CRC errors and continuity errors = 0.
"""
import argparse
import bisect
import json
import struct
import sys

ACT_GAP_PKTS = 2000   # a service whose media stops for more than this many packets (~0.7 s at 4.5 Mbit/s) is
                      # inactive in between: its PCR is checked only while it sends media
LIMITS = {"PAT": 0.5, "PMT": 0.5, "SDT": 2.0, "NIT": 10.0, "EIT_pf": 2.0, "TDT": 30.0, "TOT": 30.0}


def crc32_mpeg(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def mjd_utc(b):
    mjd = (b[0] << 8) | b[1]
    y = int((mjd - 15078.2) / 365.25)
    m = int((mjd - 14956.1 - int(y * 365.25)) / 30.6001)
    d = mjd - 14956 - int(y * 365.25) - int(m * 30.6001)
    k = 1 if m in (14, 15) else 0
    bcd = lambda v: (v >> 4) * 10 + (v & 0xF)
    return "%04d-%02d-%02d %02d:%02d:%02d" % (1900 + y + k, m - 1 - k * 12, d, bcd(b[2]), bcd(b[3]), bcd(b[4]))


def descs(buf):
    out, i = [], 0
    while i + 2 <= len(buf):
        t, l = buf[i], buf[i + 1]
        out.append((t, buf[i + 2:i + 2 + l]))
        i += 2 + l
    return out


def decode(tid, s):
    """Decode one section (bytes incl. header and CRC) into a dict."""
    if tid == 0x00:
        progs = {}
        for i in range(8, len(s) - 4, 4):
            n = (s[i] << 8) | s[i + 1]
            progs[n] = ((s[i + 2] & 0x1F) << 8) | s[i + 3]
        return {"tsid": (s[3] << 8) | s[4], "programs": progs}
    if tid == 0x02:
        pcr = ((s[8] & 0x1F) << 8) | s[9]
        pil = ((s[10] & 0x0F) << 8) | s[11]
        i, es = 12 + pil, []
        while i + 5 <= len(s) - 4:
            st, pid, el = s[i], ((s[i + 1] & 0x1F) << 8) | s[i + 2], ((s[i + 3] & 0x0F) << 8) | s[i + 4]
            d = descs(s[i + 5:i + 5 + el])
            lang = next((v[:3].decode("latin1") for t, v in d if t == 0x0A), None)
            reg = next((v[:4].decode("latin1") for t, v in d if t == 0x05), None)
            es.append({"type": st, "pid": pid, "lang": lang, "registration": reg})
            i += 5 + el
        return {"program": (s[3] << 8) | s[4], "pcr_pid": pcr, "es": es}
    if tid == 0x42:
        i, sv = 11, []
        while i + 5 <= len(s) - 4:
            sid, flags = (s[i] << 8) | s[i + 1], s[i + 2]
            rs, dl = s[i + 3] >> 5, ((s[i + 3] & 0x0F) << 8) | s[i + 4]
            name = prov = None
            for t, v in descs(s[i + 5:i + 5 + dl]):
                if t == 0x48:
                    pl = v[1]
                    prov = v[2:2 + pl]
                    name = v[3 + pl:3 + pl + v[2 + pl]]
            sv.append({"sid": sid, "eit_pf": bool(flags & 1), "running_status": rs,
                       "provider": prov.rstrip(b"\0").decode("latin1") if prov else None,
                       "name": name.rstrip(b"\0").decode("latin1") if name else None,
                       "name_len": len(name) if name else 0})
            i += 5 + dl
        return {"tsid": (s[3] << 8) | s[4], "onid": (s[8] << 8) | s[9], "services": sv}
    if tid == 0x40:
        ndl = ((s[8] & 0x0F) << 8) | s[9]
        net = next((v.decode("latin1") for t, v in descs(s[10:10 + ndl]) if t == 0x40), None)
        i = 10 + ndl
        tsl = ((s[i] & 0x0F) << 8) | s[i + 1]
        i += 2
        tss = []
        end = i + tsl
        while i + 6 <= end:
            tsid, onid, tdl = (s[i] << 8) | s[i + 1], (s[i + 2] << 8) | s[i + 3], ((s[i + 4] & 0x0F) << 8) | s[i + 5]
            info = {"tsid": tsid, "onid": onid}
            for t, v in descs(s[i + 6:i + 6 + tdl]):
                if t == 0x5A:
                    f = struct.unpack(">I", v[:4])[0] * 10
                    info["delivery"] = {"freq_hz": f, "bandwidth_mhz": {0: 8, 1: 7, 2: 6, 3: 5}.get(v[4] >> 5),
                                        "constellation": ["QPSK", "16QAM", "64QAM", "?"][v[5] >> 6],
                                        "code_rate": ["1/2", "2/3", "3/4", "5/6", "7/8", "?", "?", "?"][v[5] & 7],
                                        "guard": ["1/32", "1/16", "1/8", "1/4"][(v[6] >> 3) & 3],
                                        "mode": ["2k", "8k", "4k", "?"][(v[6] >> 1) & 3]}
                elif t == 0x41:
                    info["services"] = [((v[k] << 8) | v[k + 1], v[k + 2]) for k in range(0, len(v), 3)]
                elif t == 0x83:
                    info["lcn"] = {((v[k] << 8) | v[k + 1]): (((v[k + 2] << 8) | v[k + 3]) & 0x3FF) for k in range(0, len(v), 4)}
                elif t == 0x5F:
                    info["private_data_specifier"] = "0x%08X" % struct.unpack(">I", v[:4])[0]
            tss.append(info)
            i += 6 + tdl
        return {"network_id": (s[3] << 8) | s[4], "network_name": net, "ts": tss}
    if tid == 0x4E:
        i, ev = 14, []
        while i + 12 <= len(s) - 4:
            dl = ((s[i + 10] & 0x0F) << 8) | s[i + 11]
            e = {"event_id": (s[i] << 8) | s[i + 1], "start_utc": mjd_utc(s[i + 2:i + 7]), "running_status": s[i + 10] >> 5}
            for t, v in descs(s[i + 12:i + 12 + dl]):
                if t == 0x4D:
                    nl = v[3]
                    e["name"] = v[4:4 + nl].decode("latin1")
            ev.append(e)
            i += 12 + dl
        return {"sid": (s[3] << 8) | s[4], "section": s[6], "events": ev}
    if tid in (0x70, 0x73):
        return {"utc": mjd_utc(s[3:8])}
    if tid == 0xFD:
        d = {"format": s[3], "dir_version": s[4], "default_sid": (s[5] << 8) | s[6],
             "default_video_pid": (s[7] << 8) | s[8], "default_audio_pid": (s[9] << 8) | s[10], "services": []}
        i, n = 12, s[11]
        for _ in range(n):
            sv = {"sid": (s[i] << 8) | s[i + 1], "lcn": (s[i + 2] << 8) | s[i + 3], "running": bool(s[i + 4] & 1),
                  "video_pid": (s[i + 5] << 8) | s[i + 6]}
            i += 7
            nl = s[i]; sv["name"] = s[i + 1:i + 1 + nl].decode("utf-8", "replace"); i += 1 + nl
            na = s[i]; i += 1
            sv["audio"] = []
            for _a in range(na):
                pid, lang, ll = (s[i] << 8) | s[i + 1], s[i + 2:i + 5].decode("latin1"), s[i + 5]
                sv["audio"].append({"pid": pid, "lang": lang, "label": s[i + 6:i + 6 + ll].decode("utf-8", "replace")})
                i += 6 + ll
            d["services"].append(sv)
        return d
    return {}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ts")
    ap.add_argument("--muxrate", type=float, default=0)
    ap.add_argument("--json")
    a = ap.parse_args()
    data = open(a.ts, "rb").read()
    n = len(data) // 188
    sync_err = sum(1 for k in range(n) if data[188 * k] != 0x47)

    pid_cnt, cc_last, cc_err = {}, {}, {}
    act = {}                        # pid -> [[k_first, k_last], ...]: a gap over ACT_GAP_PKTS ends a period
    psi_pids = {0x00, 0x10, 0x11, 0x12, 0x14, 0x643}
    asm, sections = {}, []          # (k_start, pid, bytes)
    pcr = {}                        # pid -> list of (k, pcr27)

    def tsec(k):
        return k * 1504.0 / a.muxrate if a.muxrate else None

    pmt_pids = set()
    pats = []                       # (k, {program: pmt_pid}) of every good PAT

    def extract(pid):
        nonlocal pmt_pids
        st = asm[pid]
        buf = st[1]
        while len(buf) >= 3 and buf[0] != 0xFF:
            sl = ((buf[1] & 0x0F) << 8) | buf[2]
            if len(buf) < 3 + sl:
                break
            sec = bytes(buf[:3 + sl])
            sections.append((st[0], pid, sec))
            del buf[:3 + sl]
            if pid == 0 and sec[0] == 0 and crc32_mpeg(sec) == 0:
                progs = {pn: pp for pn, pp in decode(0, sec)["programs"].items() if pn != 0}
                pats.append((st[0], progs))
                pmt_pids = set(progs.values())
        if buf and buf[0] == 0xFF:
            del buf[:]

    for k in range(n):
        p = data[188 * k:188 * k + 188]
        if p[0] != 0x47:
            continue
        pid = ((p[1] & 0x1F) << 8) | p[2]
        pid_cnt[pid] = pid_cnt.get(pid, 0) + 1
        per = act.get(pid)                                  # activity periods per PID (packet index ranges)
        if per and k - per[-1][1] <= ACT_GAP_PKTS:
            per[-1][1] = k
        else:
            act.setdefault(pid, []).append([k, k])
        afc = (p[3] >> 4) & 3
        cc = p[3] & 0xF
        if afc in (2, 3) and p[4] > 0 and (p[5] & 0x80):
            cc_last.pop(pid, None)  # discontinuity_indicator: a CC reset here is legal
        if pid != 0x1FFF and afc in (1, 3):
            if pid in cc_last and cc != ((cc_last[pid] + 1) & 0xF):
                cc_err[pid] = cc_err.get(pid, 0) + 1
            cc_last[pid] = cc
        off = 4
        if afc in (2, 3):
            al = p[4]
            if al >= 7 and (p[5] & 0x10):
                b = p[6:12]
                base = (b[0] << 25) | (b[1] << 17) | (b[2] << 9) | (b[3] << 1) | (b[4] >> 7)
                ext = ((b[4] & 1) << 8) | b[5]
                pcr.setdefault(pid, []).append((k, base * 300 + ext))
            off = 5 + al
        if afc not in (1, 3) or off >= 188:
            continue
        if pid in psi_pids or pid in pmt_pids:
            pay = p[off:]
            if p[1] & 0x40:
                ptr = pay[0]
                if pid in asm and ptr:
                    asm[pid][1] += pay[1:1 + ptr]      # tail of the previous section ...
                    extract(pid)                        # ... completes it before the new one starts
                asm[pid] = [k, bytearray(pay[1 + ptr:])]
            elif pid in asm:
                asm[pid][1] += pay
            else:
                continue
            extract(pid)

    # tables
    crc_err, tables, occ = 0, {}, {}
    names = {0x00: "PAT", 0x02: "PMT", 0x42: "SDT", 0x40: "NIT", 0x4E: "EIT_pf", 0x70: "TDT", 0x73: "TOT", 0xFD: "WW7T_dir", 0xFC: "WW7T_msg"}
    for k, pid, s in sections:
        tid = s[0]
        if tid not in (0x70,) and crc32_mpeg(s) != 0:
            crc_err += 1
            continue
        nm = names.get(tid, "0x%02X" % tid)
        key = (nm, pid, (s[3] << 8 | s[4]) if tid not in (0x70, 0x73, 0xFC, 0xFD) else 0, s[6] if tid == 0x4E else 0)
        occ.setdefault(key, []).append(k)
        if tid in names:
            tables[key] = decode(tid, s)

    # time base: CBR position, or interpolation between the first PCR PID's PCRs (unwrapped)
    ref = None
    if not a.muxrate and pcr:
        ref_pid = min(pcr, key=lambda q: pcr[q][0][0])
        rk, rt, wraps, last = [], [], 0, None
        for kk, p27 in pcr[ref_pid]:
            if last is not None and p27 + (1 << 32) * 300 < last:
                wraps += 1
            last = p27
            t = (p27 + wraps * (1 << 33) * 300) / 27e6
            if rk and (kk <= rk[-1] or t <= rt[-1]):
                continue                                    # keep it monotonic
            rk.append(kk)
            rt.append(t)
        if len(rk) >= 2:
            ref = (ref_pid, rk, rt)

    def T(k):
        if a.muxrate:
            return k * 1504.0 / a.muxrate
        _, rk, rt = ref
        i = min(max(bisect.bisect_right(rk, k) - 1, 0), len(rk) - 2)
        return rt[i] + (rt[i + 1] - rt[i]) * (k - rk[i]) / (rk[i + 1] - rk[i])

    timed = bool(a.muxrate) or ref is not None

    def max_gap(ks, start=None, end=None):
        """largest interval between occurrences, plus the leading / trailing gap to start / end (packets)"""
        if not timed:
            return None
        pts = ([start] if start is not None else []) + list(ks) + ([end] if end is not None else [])
        if len(pts) < 2:
            return None
        return max(T(b) - T(a2) for a2, b in zip(pts, pts[1:]))

    rep = {}
    for key, ks in occ.items():
        rep["%s pid 0x%X id %d sec %d" % key] = {"count": len(ks), "max_interval_s": max_gap(ks)}

    # PCR
    pcr_res = {}
    for pid, lst in pcr.items():
        ks = [k for k, _ in lst]
        gaps = [T(b) - T(a2) for a2, b in zip(ks, ks[1:])] if timed else []
        r = {"count": len(lst), "max_interval_ms": round(max(gaps) * 1e3, 2) if gaps else None}
        if a.muxrate and len(lst) > 10:
            # PCR_AC as in TR 101 290: error against the transport-rate position, after removing frequency
            # offset and drift, here with a straight-line fit over a sliding +/- 0.5 s window per PCR
            t = [k * 1504.0 / a.muxrate for k in ks]
            v, wraps, last = [], 0, None
            for _, p27 in lst:                       # unwrap 33-bit PCR
                if last is not None and p27 + (1 << 32) * 300 < last:
                    wraps += 1
                last = p27
                v.append((p27 + wraps * (1 << 33) * 300) / 27e6)
            mt, mv = sum(t) / len(t), sum(v) / len(v)
            sxx = sum((x - mt) ** 2 for x in t)
            b = sum((x - mt) * (y - mv) for x, y in zip(t, v)) / sxx
            r["clock_ppm"] = round((b - 1) * 1e6, 2)
            worst, lo, hi = 0.0, 0, 0
            for i in range(len(t)):
                while t[lo] < t[i] - 0.5:
                    lo += 1
                while hi < len(t) and t[hi] <= t[i] + 0.5:
                    hi += 1
                tw, vw = t[lo:hi], v[lo:hi]
                if len(tw) < 3:
                    continue
                mtw, mvw = sum(tw) / len(tw), sum(vw) / len(vw)
                sx = sum((x - mtw) ** 2 for x in tw)
                bw = sum((x - mtw) * (y - mvw) for x, y in zip(tw, vw)) / sx if sx > 0 else 1.0
                worst = max(worst, abs(v[i] - (mvw + bw * (t[i] - mtw))))
            r["accuracy_max_ns"] = round(worst * 1e9, 1)
        pcr_res["0x%X" % pid] = r

    dur = (n * 1504.0 / a.muxrate) if a.muxrate else ((T(n - 1) - T(0)) if timed and n > 1 else 0)
    rates = {"0x%X" % pid: round(c * 1504.0 / dur / 1e3, 1) for pid, c in sorted(pid_cnt.items())} if dur > 0 else {}

    checks = []
    def chk(ok, what):
        checks.append({"ok": bool(ok), "check": what})
    chk(sync_err == 0, f"TS sync ({sync_err} errors)")
    chk(crc_err == 0, f"section CRCs ({crc_err} errors)")
    chk(not cc_err, f"continuity ({sum(cc_err.values())} errors on {len(cc_err)} PIDs: {', '.join('0x%X' % p for p in cc_err) or '-'})")
    # repetition: PAT / SDT / NIT over the whole capture (leading and trailing gaps included), each PMT over
    # the periods its program is advertised, the other tables between occurrences
    first_k, last_k = 0, n - 1
    adv = {}                                    # (pmt_pid, program) -> [(k_from, k_to)] advertised periods
    for i, (kp, progs) in enumerate(pats):
        k_next = pats[i + 1][0] if i + 1 < len(pats) else last_k
        for pn, pp in progs.items():
            per = adv.setdefault((pp, pn), [])
            if per and per[-1][1] == kp:
                per[-1] = (per[-1][0], k_next)
            else:
                per.append((kp, k_next))
    for key, ks in occ.items():
        nm = key[0]
        if nm not in LIMITS or not timed or nm == "PMT":
            continue
        g = max_gap(ks, first_k, last_k) if nm in ("PAT", "SDT", "NIT") else max_gap(ks)
        chk(g is not None and g <= LIMITS[nm], f"{nm} 0x{key[1]:X} id {key[2]} sec {key[3]} repetition {g if g is None else round(g, 3)} s <= {LIMITS[nm]} s")
    if timed:
        for (pp, pn), periods in sorted(adv.items()):
            ks = occ.get(("PMT", pp, pn, 0), [])
            worst = 0.0
            for k0, k1 in periods:
                g = max_gap([k for k in ks if k0 <= k <= k1], k0, k1)
                worst = max(worst, g if g is not None else float("inf"))
            chk(worst <= LIMITS["PMT"], f"PMT 0x{pp:X} program {pn} repetition {round(worst, 3)} s <= {LIMITS['PMT']} s while advertised")
    for pid, r in pcr_res.items():
        if timed:
            chk(r["max_interval_ms"] is not None and r["max_interval_ms"] <= 40.0, f"PCR {pid} interval {r['max_interval_ms']} ms <= 40 ms")
        if a.muxrate and "accuracy_max_ns" in r:
            chk(r["accuracy_max_ns"] <= 500.0, f"PCR {pid} accuracy {r['accuracy_max_ns']} ns <= 500 ns (clock {r['clock_ppm']:+} ppm)")
    have = {k[0] for k in occ}
    for need in ("PAT", "SDT", "NIT"):
        chk(need in have, f"{need} present")
    # every program in the last PAT: its PMT on the advertised PID with that program_number and, when the
    # service is active (packets on its streams), PCRs on its PCR PID
    last_progs = pats[-1][1] if pats else {}
    chk(bool(last_progs), f"PAT lists programs ({len(last_progs)})")
    for pn, pp in sorted(last_progs.items()):
        pm = tables.get(("PMT", pp, pn, 0))
        chk(pm is not None and pm.get("program") == pn, f"PMT for program {pn} on 0x{pp:X} present")
        if pm is None:
            continue
        active = any(pid_cnt.get(e["pid"], 0) for e in pm["es"])
        pcr_pid = pm["pcr_pid"]
        if active and pcr_pid != 0x1FFF:
            chk(bool(pcr.get(pcr_pid)), f"program {pn} PCR on 0x{pcr_pid:X} ({len(pcr.get(pcr_pid, []))} PCRs)")
            if timed and pcr.get(pcr_pid):
                # PCR repetition over the service's whole activity: from its first media packet to the first
                # PCR, between PCRs, and from the last PCR to its last media packet, per active period. A PCR PID
                # that stops while the service keeps sending media fails here.
                spans = sorted(sp for e in pm["es"] for sp in act.get(e["pid"], []))
                merged = []
                for k0, k1 in spans:
                    if merged and k0 - merged[-1][1] <= ACT_GAP_PKTS:
                        merged[-1][1] = max(merged[-1][1], k1)
                    else:
                        merged.append([k0, k1])
                pks = [k for k, _ in pcr[pcr_pid]]
                worst = 0.0
                for k0, k1 in merged:
                    g = max_gap([k for k in pks if k0 <= k <= k1], k0, k1)
                    worst = max(worst, g if g is not None else float("inf"))
                chk(worst * 1e3 <= 40.0, f"program {pn} PCR 0x{pcr_pid:X} repetition over the service's active "
                                          f"periods {round(worst * 1e3, 2)} ms <= 40 ms ({len(merged)} periods)")

    out = {"file": a.ts, "packets": n, "seconds": round(dur, 2) if dur else None,
           "time_base": "muxrate" if a.muxrate else ("PCR 0x%X" % ref[0] if ref else None),
           "pid_kbps": rates, "pcr": pcr_res, "repetition": rep,
           "tables": {"%s pid 0x%X id %d sec %d" % k: v for k, v in tables.items()}, "checks": checks}
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1, default=str)
    for c in checks:
        print(("PASS  " if c["ok"] else "FAIL  ") + c["check"])
    for k, v in out["tables"].items():
        print("  " + k + ": " + json.dumps(v, default=str)[:400])
    print("  PID kbit/s: " + json.dumps(rates))
    nf = sum(1 for c in checks if not c["ok"])
    print(f"== {len(checks) - nf}/{len(checks)} checks passed")
    sys.exit(1 if nf else 0)


if __name__ == "__main__":
    main()
