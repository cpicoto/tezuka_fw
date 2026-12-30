#!/usr/bin/env python3
# Runs asl_fm on a simulated radio chip (iio_shim.c) and checks what it does to the chip, in which order and when.
# The node is played here: packets as chan_usrp sends them. For test_fm.sh:
#   fm_radio_sim.py <asl_fm> <shim.so> <tb_fm_modem> <work directory>
import json, os, shutil, signal, socket, struct, subprocess, sys, threading, time
import numpy as np

FM, SHIM, TB, WORK = sys.argv[1:5]
results = {}

class Sim:
    """One asl_fm with its own chip, ports and files."""
    ports = iter(range(15900, 16000, 2))
    def __init__(self, name, conf='', iq=None, **files):
        self.name, self.out = name, []
        results[name] = self.out
        self.d = d = os.path.join(WORK, name.replace(' ', '_'))
        for s in ('phy', 'rx/buffer', 'rx/scan_elements', 'tx/buffer', 'tx/scan_elements'): os.makedirs(f'{d}/{s}')
        put = lambda f, t: open(f'{d}/{f}', 'w').write(t)
        put('rx/name', 'cf-ad9361-lpc\n'); put('tx/name', 'cf-ad9361-dds-core-lpc\n'); put('phy/name', 'ad9361-phy\n')
        for k in 'rx', 'tx':
            put(f'{k}/buffer/enable', '0'); put(f'{k}/buffer/length', '0')
            put(f'{k}/{"in" if k == "rx" else "out"}_voltage_sampling_frequency', '6857143')
            for i in range(4): put(f'{k}/scan_elements/{"in" if k == "rx" else "out"}_voltage{i}_en', '0')
        # as the chip is after a start: transmitter on
        for f, t in {'ensm_mode': 'fdd', 'trx_rate_governor': 'nominal', 'calib_mode': 'auto', 'in_voltage_sampling_frequency': '6857143',
                     'out_voltage_sampling_frequency': '6857143', 'in_out_voltage_filter_fir_en': '1', 'in_voltage_filter_fir_en': '1',
                     'out_voltage_filter_fir_en': '1', 'in_voltage_rf_bandwidth': '0', 'out_voltage_rf_bandwidth': '0',
                     'in_voltage0_gain_control_mode': 'manual', 'in_voltage1_gain_control_mode': 'manual', 'in_voltage0_hardwaregain': '60.0 dB',
                     'in_voltage1_hardwaregain': '60.0 dB', 'out_voltage0_hardwaregain': '-10', 'out_voltage1_hardwaregain': '-10',
                     'out_altvoltage0_RX_LO_frequency': '0', 'out_altvoltage1_TX_LO_frequency': '0', 'out_altvoltage0_RX_LO_powerdown': '1',
                     'out_altvoltage1_TX_LO_powerdown': '0'}.items(): put('phy/' + f, t)
        put('dbg_direct_reg_access', '0x03'); put('led_brightness', '0')
        if iq: os.symlink(iq, f'{d}/rx.iq')
        for f, t in files.items(): put(f, t)
        put('fm.conf', 'rx_hz 446000000\ntx_hz 441000000\nwide 1\nsquelch 10\natten 30\nlimit 30\n' + conf)
        self.pin = next(Sim.ports); self.pout = self.pin + 1
        self.node = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.node.bind(('127.0.0.1', self.pout)); self.node.settimeout(0.05)
        self.got, self.seq, self.p = [], 1, None
        self.live = True
        threading.Thread(target=self.listen, daemon=True).start()
    def listen(self):
        while self.live:
            try: b = self.node.recv(2000)
            except socket.timeout: continue
            except OSError: return
            self.got.append((time.monotonic(), b))
    def start(self, wait=True):
        self.p = subprocess.Popen([FM, '-c', f'{self.d}/fm.conf', '-s', f'{self.d}/status', '-i', str(self.pin), '-o', str(self.pout)],
                                  env={**os.environ, 'LD_PRELOAD': SHIM, 'FM_SIM': self.d}, stderr=open(f'{self.d}/err', 'a'))
        if wait: self.wait(lambda: self.state() == 'listening' or 'receiving' in self.state(), 5, 'starts')
        return self
    def state(self):
        try: return open(f'{self.d}/status').read().split()[1]
        except (OSError, IndexError): return ''
    def worker(self): return int(subprocess.run(['pgrep', '-P', str(self.p.pid)], capture_output=True, text=True).stdout.split()[0])
    def ok(self, good, what, info=''): self.out.append((bool(good), what, str(info)))
    def wait(self, f, t, what):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f(): return True
            time.sleep(0.02)
        self.ok(False, what, 'did not happen'); return False
    def talk(self, seconds, hz=1000, amp=15729, stop=lambda: False):
        """What the node sends while it is keyed"""
        t0 = time.monotonic()
        for k in range(int(seconds * 50)):
            n = np.arange(k * 160, k * 160 + 160)
            x = (amp * np.sin(2 * np.pi * hz * n / 8000)).astype('<i2').tobytes()
            self.node.sendto(b'USRP' + struct.pack('>7I', self.seq, 0, 1, 0, 0, 0, 0) + x, ('127.0.0.1', self.pin)); self.seq += 1
            if stop(): return
            time.sleep(max(0, t0 + (k + 1) * 0.02 - time.monotonic()))
        self.said = time.monotonic()
    def unkey(self): self.node.sendto(b'USRP' + struct.pack('>7I', self.seq, 0, 0, 0, 0, 0, 0), ('127.0.0.1', self.pin))
    def events(self):
        try: return [(float(l.split(' ', 1)[0]), l.split(' ', 1)[1].strip()) for l in open(f'{self.d}/events')]
        except OSError: return []
    def when(self, what, after=0): return [t for t, e in self.events() if e == what and t > after]
    def put(self, f): open(f'{self.d}/{f}', 'w').close()
    def muted(self, what):
        v = {f: open(f'{self.d}/{f}').read().strip() for f in ('phy/out_voltage0_hardwaregain', 'phy/out_voltage1_hardwaregain',
             'phy/out_altvoltage1_TX_LO_powerdown', 'phy/calib_mode', 'dbg_direct_reg_access', 'led_brightness')}
        self.ok(list(v.values())[:4] == ['-89.00', '-89.00', '1', 'manual_tx_quad'] and not int(v['dbg_direct_reg_access'], 16) & 0x10 and
                int(v['dbg_direct_reg_access'], 16) & 3 == 3 and v['led_brightness'] == '0', what, v)
    def end(self, how=signal.SIGTERM):
        if self.p.poll() is None: self.p.send_signal(how)
        try: self.p.wait(6)
        except subprocess.TimeoutExpired: self.ok(False, 'ends when asked to'); self.p.kill()
    def done(self): self.live = False; self.node.close(); [os.remove(f'{self.d}/{f}') for f in ('tx.iq',) if os.path.exists(f'{self.d}/{f}')]

ON, OFF = 'phy/out_altvoltage1_TX_LO_powerdown 0', 'phy/out_altvoltage1_TX_LO_powerdown 1'
UP, DOWN, PTT1, PTT0 = 'phy/out_voltage0_hardwaregain -30.00', 'phy/out_voltage0_hardwaregain -89.00', 'dbg_direct_reg_access 0x27 0x13', 'dbg_direct_reg_access 0x27 0x3'

def receive():
    s = Sim('receive', 'rx_tone 100\nppm 2\n', f'{WORK}/tone.iq').start()
    e = [x for _, x in s.events()]
    s.ok(DOWN in e and OFF in e and e.index(DOWN) < e.index('phy/ensm_mode fdd') and e.index(OFF) < e.index('phy/ensm_mode fdd'), 'mutes the transmitter before anything else')
    s.ok('phy/out_altvoltage0_RX_LO_frequency 445807108' in e, 'tunes 192 kHz below the channel, corrected for the crystal', [x for x in e if 'RX_LO_f' in x])
    s.ok({x for x in e if 'calib_mode' in x} == {'phy/calib_mode manual_tx_quad'}, 'calibration mode is only ever manual_tx_quad')
    s.talk(1); time.sleep(4.5)
    e = [x for _, x in s.events()]
    s.ok(ON not in e and not any('tx ' in x or 'tx/' in x and 'enable 1' in x for x in e), 'without tx 1 in the settings a keyed node does not transmit')
    g = [struct.unpack('>7I', b[4:32]) for _, b in s.got]
    s.ok(130 <= len(g) <= 165 and all(len(b) == 352 and b[:4] == b'USRP' for _, b in s.got), 'sound goes to the node only while the signal is there', f'{len(g)} packets for 3 s with the tone')
    s.ok(g and [x[0] for x in g] == list(range(1, len(g) + 1)) and {x[2] for x in g} == {1}, 'packets are numbered and keyed')
    x = np.frombuffer(b''.join(b[32:] for _, b in s.got), '<i2').astype(float)[4000:20000]
    n = np.arange(len(x)); f = np.exp(-2j * np.pi * 1000 * n / 8000); a = 2 * abs((x * f).mean()); r = x - 2 * ((x * f).mean() / f).real
    s.ok(abs(20 * np.log10(a / 15729)) < 0.5 and 20 * np.log10(a / np.sqrt(2) / r.std()) > 30, 'with the right level, clean', f'{a:.0f} of 15729')
    st = dict(l.split() for l in open(f'{s.d}/status'))
    s.ok(set(st) == {'STATE', 'LEVEL', 'QUIET', 'OFFSET', 'LOAD', 'GAIN'}, 'status file', st)
    s.end(); s.muted('muted at the end'); s.done()

def transmit():
    s = Sim('transmit', 'tx 1\ntx_tone 100\n').start()
    t0 = time.monotonic() * 1000
    s.talk(3); s.unkey(); said = s.said * 1000; time.sleep(1)
    first, on, ptt, up = (s.when(x, t0) for x in ('tx first_block', ON, PTT1, UP))
    s.ok(all(len(x) == 1 for x in (first, on, ptt, up)) and first[0] < on[0] < ptt[0] <= up[0] - 28, 'carrier first, then the PTT line, then 30 ms, then the power', [first, on, ptt, up])
    s.ok(up[0] - t0 < 250, 'on the air soon', f'{up[0] - t0:.0f} ms after the first packet')
    down = s.when(DOWN, up[0])
    s.ok(down and 40 < down[0] - said < 400, 'off soon after the node lets go, and not before the last word is out', f'{down[0] - said:.0f} ms')
    s.ok(down and s.when(OFF, up[0])[0] - down[0] < 5 and s.when(PTT0, up[0])[0] - down[0] < 5, 'power, carrier and PTT line go off together')
    s.ok(not [e for _, e in s.events() if 'underrun' in e], 'no gap in the samples', [e for _, e in s.events() if 'underrun' in e])
    s.ok('phy/out_altvoltage1_TX_LO_frequency 441000000' in [e for _, e in s.events()], 'on its frequency')
    j = json.loads(subprocess.run([TB, 'look', f'{s.d}/tx.iq'], capture_output=True, text=True).stdout)
    s.ok(abs(j['tone_1000'] - 3000) < 100 and abs(j['tone_100'] - 600) < 40 and j['peak_hz'] < 5000 and 2.9 < j['seconds'] < 3.5, 'the samples carry the sound and the tone', j)
    n = len(s.when(ON)); s.talk(0.04); time.sleep(0.5)
    s.ok(len(s.when(ON)) == n, 'one or two stray packets do not key it')
    s.talk(1); time.sleep(0.6)
    s.ok(len(s.when(ON)) == n + 1 and len(s.when(DOWN, s.when(UP)[-1])) >= 1, 'it goes off also when the packets just stop')
    s.end(); s.muted('muted at the end'); s.done()

def limit():
    s = Sim('time limit', 'tx 1\nlimit 10\n').start()
    s.talk(12.5); up = s.when(UP); down = s.when(DOWN, up[0])
    s.ok(len(up) == 1 and 9.5 < (down[0] - up[0]) / 1000 < 10.6, 'the time limit ends a transmission', f'{(down[0] - up[0]) / 1000:.1f} s of 10')
    s.ok(s.state() == 'time_limit', 'and it stays off while the node is keyed', s.state())
    time.sleep(0.6); s.talk(1)
    s.ok(len(s.when(UP)) == 2, 'after a pause it transmits again')
    s.end(); s.muted('muted at the end'); s.done()

def fault(name, what, do, within, restart=False):
    s = Sim(name, 'tx 1\n').start()
    t = threading.Thread(target=s.talk, args=(4,)); t.start(); time.sleep(1)
    s.ok(s.when(UP) and not s.when(DOWN, s.when(UP)[0]), '(it was transmitting)')
    t0 = time.monotonic() * 1000; pid = s.worker(); do(s, pid)
    s.wait(lambda: s.when(DOWN, t0), 6, what)
    d = s.when(DOWN, t0)
    s.ok(d and d[0] - t0 < within, what, f'after {d[0] - t0:.0f} ms' if d else '')
    t.join(); time.sleep(0.3)
    s.ok(not s.when(UP, t0), 'and it does not come back by itself')
    if name == 'inhibit':
        s.ok(s.state() == 'inhibited', 'the status says why', s.state()); os.remove(f'{s.d}/tmp_dvbt_tx_inhibit'); s.talk(0.8)
        s.ok(s.when(UP, t0), 'it works again when the lock is taken off')
    s.end(); s.wait(lambda: not os.path.exists(f'/proc/{pid}'), 4, 'nothing is left running'); s.muted('muted at the end'); s.done()

def simplex():
    s = Sim('simplex', 'tx 1\nsimplex 1\ntx_hz 446000000\n', f'{WORK}/long.iq').start()
    s.wait(lambda: s.got, 4, 'receives'); time.sleep(0.3)
    a = time.monotonic(); s.talk(1.5); time.sleep(1)
    on, down = s.when(ON, a * 1000)[0] / 1000, 0; down = s.when(DOWN, on * 1000)[0] / 1000
    s.ok(not [t for t, _ in s.got if on + 0.03 < t < down + 0.08], 'simplex: nothing is received during the own transmission')
    s.ok([t for t, _ in s.got if t > down + 0.08], 'and it is again afterwards')
    s.end(); s.done()
    s = Sim('repeater', 'tx 1\n', f'{WORK}/long.iq').start()
    s.wait(lambda: s.got, 4, 'receives'); time.sleep(0.3)
    a = time.monotonic(); s.talk(1.5); b = time.monotonic()
    n = len([t for t, _ in s.got if a + 0.2 < t < b]); s.ok(60 <= n <= 70, 'repeater: it receives while it transmits', f'{n} packets in 1.3 s')
    s.end(); s.done()

def levels():
    s = Sim('levels', 'tx 1\nrx_gain 40\n', f'{WORK}/long.iq').start()
    g = lambda f: open(f'{s.d}/phy/{f}').read().split()[0]
    s.ok(g('in_voltage0_gain_control_mode') == 'manual' and g('in_voltage0_hardwaregain') == '40', 'a fixed receiver gain is set', g('in_voltage0_hardwaregain'))
    base = 'rx_hz 446000000\ntx_hz 441000000\nwide 1\nlimit 30\ntx 1\n'
    def new(t): open(f'{s.d}/new', 'w').write(base + t); os.replace(f'{s.d}/new', f'{s.d}/fm.conf')
    loud = lambda t0, t1: max((max(abs(x) for x in struct.unpack('<160h', b[32:352])) for t, b in list(s.got) if t0 < t < t1), default=0)
    s.wait(lambda: s.got, 4, 'receives'); time.sleep(0.5); a = time.monotonic(); time.sleep(0.6); one = loud(a, a + 0.6)
    pid = s.p.pid; w = s.worker()
    new('squelch 10\natten 30\nrx_audio -12\n'); time.sleep(0.6); a = time.monotonic(); time.sleep(0.6); two = loud(a, a + 0.6)
    s.ok(g('in_voltage0_gain_control_mode') == 'slow_attack', 'automatic gain comes back without a restart')
    s.ok(one and 0.22 < two / one < 0.29, 'receive audio 12 dB down is a quarter', f'{one} {two}')
    t = threading.Thread(target=lambda: s.talk(2.5)); t0 = time.monotonic() * 1000; t.start(); time.sleep(1.2)
    before = g('out_voltage0_hardwaregain'); new('squelch 10\natten 41\n'); time.sleep(0.6); during = g('out_voltage0_hardwaregain'); t.join(); time.sleep(0.5)
    s.ok(float(before) == -30 and float(during) == -41, 'the attenuation changes during a transmission', f'{before} {during}')
    new('squelch 10\natten 95\n'); time.sleep(0.4); s.talk(0.6); time.sleep(0.3)
    s.ok(not [e for _, e in s.events() if 'hardwaregain -95' in e] and s.worker() == w, 'a wrong level is ignored, and nothing was restarted')
    s.end(); s.muted('muted at the end'); s.done()

def shared():
    import fcntl
    s = Sim('shared radio', 'tx 1\n')
    l = open(f'{s.d}/run_radio.lock', 'w'); fcntl.flock(l, fcntl.LOCK_EX)
    s.start(False); s.talk(1.5)
    s.ok(s.state() == 'waiting' and not [e for _, e in s.events() if e.startswith(('phy', 'dbg', 'tx', 'rx'))], 'while DVB-T has the radio, nothing of it is touched', s.events()[:3])
    p = Sim('shared radio, stopped', 'tx 1\n'); l2 = open(f'{p.d}/run_radio.lock', 'w'); fcntl.flock(l2, fcntl.LOCK_EX); p.start(False); time.sleep(0.8); p.end()
    p.ok(not [e for _, e in p.events() if e.startswith(('phy', 'dbg'))], 'stopping it then does not mute DVB-T', p.events()[:3]); p.done()
    l.close(); s.wait(lambda: s.state() == 'listening', 3, 'takes the radio when it is free')
    q = open(f'{s.d}/run_radio.lock', 'w')
    try: fcntl.flock(q, fcntl.LOCK_EX | fcntl.LOCK_NB); s.ok(False, 'then the radio is locked for DVB-T')
    except OSError: s.ok(True, 'then the radio is locked for DVB-T')
    s.end(); fcntl.flock(q, fcntl.LOCK_EX | fcntl.LOCK_NB); s.ok(not os.path.exists(f'{s.d}/run_ptt_owner'), 'and free again at the end, the PTT line too')
    s.done()

def refused():
    s = Sim('refused settings')
    for bad in 'rx_hz 446000000 rx_hz 462000000', 'tx 1 tx_hz 460000000', 'atten -5', 'limit 9999', 'tx_port 3', 'rx_hz x':
        open(f'{s.d}/fm.conf', 'w').write('rx_hz 446000000\ntx_hz 441000000\n' + bad); s.start(False); rc = s.p.wait(3)
        s.ok(rc == 2 and not s.events(), f'"{bad}" is refused', rc)
    s.done()

# recordings: with the 100 Hz tone, and a longer one
jobs = [subprocess.Popen([TB, 'make', f'{WORK}/{n}.iq', t, '1000', '100']) for n, t in (('tone', '3'), ('long', '8'))]
if any(j.wait() for j in jobs): sys.exit('no recordings')
stop = lambda sig: lambda s, pid: os.kill(pid, sig)
run = [receive, transmit, limit, simplex, levels, shared, refused,
       lambda: fault('worker killed', 'its guard mutes the radio', stop(signal.SIGKILL), 200),
       lambda: fault('worker hangs', 'its guard mutes the radio', stop(signal.SIGSTOP), 2200),
       lambda: fault('guard killed', 'the worker mutes the radio', lambda s, pid: s.p.kill(), 300),
       lambda: fault('stopped', 'it mutes the radio', lambda s, pid: s.p.terminate(), 300),
       lambda: fault('transmitter hangs', 'the radio is muted', lambda s, pid: s.put('hang_tx'), 1500),
       lambda: fault('receiver hangs', 'the radio is muted', lambda s, pid: s.put('hang_rx'), 2200),
       lambda: fault('inhibit', 'TX INHIBIT ends a transmission', lambda s, pid: s.put('tmp_dvbt_tx_inhibit'), 150)]
def guard(f):
    try: f()
    except Exception as e:
        import traceback
        results.setdefault('script', []).append((False, 'the test itself failed', traceback.format_exc()))
ts = [threading.Thread(target=guard, args=(f,)) for f in run]
[t.start() for t in ts]; [t.join() for t in ts]
bad = 0
for name, out in results.items():
    for good, what, info in out:
        print(f'{"PASS" if good else "FAIL"}  {name}: {what}' + (f' ({info})' if info and not good else '')); bad += not good
for f in 'tone', 'long': os.remove(f'{WORK}/{f}.iq')
sys.exit(bad != 0)
