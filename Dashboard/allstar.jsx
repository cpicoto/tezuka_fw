// allstar.jsx — AllStarLink node page, on images built with the "asl" dashboard feature
// (package/asl3-node, the *_dvbt_asl variants).
//
// It goes through dvbt_tx_daemon's /api/asl/* (app/dvbt/src/dvbt_asl.h) with the pairing token the
// DVB-T pages keep, like the updater on the Versions page. The node password is only ever sent to the
// board: the board answers whether one is saved, never what it is.
const { useState: useAS, useEffect: useAEf } = React;

const aslApi = async (what, body) => {
  const r = await fetch(fwTxBase() + '/api/asl/' + what, body
    ? { method: 'POST', cache: 'no-store', headers: fwAuthHeaders({ 'Content-Type': 'application/json' }), body: JSON.stringify(body) }
    : { cache: 'no-store', headers: fwAuthHeaders() });
  let j = null;
  try { j = await r.json(); } catch (e) {}
  if (r.status === 401) { const e = new Error('not paired'); e.unpaired = true; throw e; }
  if (!r.ok || !j || j.ok === false) throw new Error((j && j.error) || `HTTP ${r.status}`);
  return j;
};

const aslUptime = (s) => {
  const d = Math.floor(s / 86400), h = Math.floor(s / 3600) % 24, m = Math.floor(s / 60) % 60;
  return d ? `${d} d ${h} h` : h ? `${h} h ${m} min` : `${m} min`;
};
const ASL_MODES = { transceive: 'Talk and listen', monitor: 'Listen only', local_monitor: 'Listen only, local' };
// 1000 to 1999 are private numbers: AllStarLink has no page about them.
const ASL_RX_STATES = {
  no_signal: () => 'Waiting for a signal',
  no_sound: () => 'The received signal has no sound',
  no_callsign: (r) => (r.station ? `“${r.station}” is not a callsign: stays here` : 'The signal does not say who it is: stays here'),
  not_allowed: (r) => `${r.callsign} is not allowed: stays here`,
  quiet: (r) => `${r.callsign} is allowed, nobody talks`,
  talking: (r) => `${r.callsign} is on AllStar`,
};
const ASL_FM_STATES = {
  starting: 'Starting', waiting: 'Waiting: DVB-T still has the radio', no_radio: 'The radio chip did not take the settings',
  listening: 'Listening', no_tone: 'A signal without the CTCSS tone', receiving: 'Receiving', transmitting: 'Transmitting', both: 'Receiving and transmitting',
  time_limit: 'Transmitter off: time limit reached', inhibited: 'Listening. TX INHIBIT is on',
};
const ASL_TONES = ['none', '67.0', '69.3', '71.9', '74.4', '77.0', '79.7', '82.5', '85.4', '88.5', '91.5', '94.8', '97.4', '100.0', '103.5', '107.2', '110.9', '114.8', '118.8', '123.0',
  '127.3', '131.8', '136.5', '141.3', '146.2', '151.4', '156.7', '162.2', '167.9', '173.8', '179.9', '186.2', '192.8', '203.5', '210.7', '218.1', '225.7', '233.6', '241.8', '250.3']
  .map((v) => ({ v, l: v === 'none' ? 'None' : `${v} Hz` }));
const ASL_FM = ['fm_rx_mhz', 'fm_tx_mhz', 'fm_mode', 'fm_width', 'fm_rx_tone', 'fm_tx_tone', 'fm_tx', 'fm_rx_port', 'fm_tx_port', 'fm_tx_limit', 'fm_ppm', 'fm_dtmf'];
// Levels: they count at once, everything else restarts the node.
const ASL_LEVELS = ['fm_tx_atten', 'fm_tx_audio', 'fm_rx_gain', 'fm_rx_audio', 'fm_squelch'];
const ASL_ZONES = [['UTC0', 'UTC'], ['PST8PDT,M3.2.0,M11.1.0', 'US Pacific'], ['MST7MDT,M3.2.0,M11.1.0', 'US Mountain'], ['MST7', 'Arizona'], ['CST6CDT,M3.2.0,M11.1.0', 'US Central'],
  ['EST5EDT,M3.2.0,M11.1.0', 'US Eastern'], ['AST4ADT,M3.2.0,M11.1.0', 'Atlantic'], ['AKST9AKDT,M3.2.0,M11.1.0', 'Alaska'], ['HST10', 'Hawaii'], ['GMT0BST,M3.5.0/1,M10.5.0', 'United Kingdom, Portugal'],
  ['CET-1CEST,M3.5.0,M10.5.0/3', 'Central Europe'], ['EET-2EEST,M3.5.0/3,M10.5.0/4', 'Eastern Europe'], ['JST-9', 'Japan'], ['AEST-10AEDT,M10.1.0,M4.1.0/3', 'Sydney']].map(([v, l]) => ({ v, l }));
// What each button makes the node say or play
const ASL_TESTS = [
  ['time', 'Say the time', 'The node says the time.'],
  ['id', 'Send the callsign', 'The node sends its callsign in Morse.'],
  ['status', 'Say the status', 'The node says its number and its links.'],
  ['tone', 'Test tone, 10 s', 'A 1000 Hz tone for 10 seconds.'],
  ['parrot', 'Parrot', 'Now talk to the node, by radio or from an app: it plays that back once.'],
];
const aslPublic = (n) => /^[2-9]\d{3,5}$|^1\d{4,5}$/.test(n);

function AslNode({ n }) {
  return aslPublic(n)
    ? <a href={`https://stats.allstarlink.org/stats/${n}`} target="_blank" rel="noopener noreferrer" style={{ color: 'inherit' }}>{n}</a>
    : <>{n}</>;
}

function AslFmFields({ f, setF }) {
  const text = (k, label, hint, mode = 'decimal') => (
    <Field label={label} hint={hint}>
      <div className="text-input"><input className="mono" inputMode={mode} aria-label={label} value={f[k]} onChange={(e) => setF({ ...f, [k]: e.target.value })} /></div>
    </Field>
  );
  const pick = (k, label, options, hint) => (
    <Field label={label} hint={hint}><Select value={f[k]} onChange={(v) => setF({ ...f, [k]: v })} options={options} /></Field>
  );
  const rep = f.fm_mode === 'repeater', twoM = [f.fm_rx_mhz, f.fm_tx_mhz].some((v) => /^14\d/.test(v.trim()));
  return (
    <>
      {pick('fm_mode', 'Operation', [{ v: 'repeater', l: 'Repeater: two frequencies' }, { v: 'simplex', l: 'Simplex: one frequency' }],
        rep ? 'What is received goes to AllStar and out again on the transmit frequency.' : 'It hears nothing while it transmits.')}
      {text('fm_rx_mhz', rep ? 'Receive frequency (MHz)' : 'Frequency (MHz)', twoM ? '2 m is untested: the radio chip of some boards is only specified from 325 MHz up.' : '420.01 to 449.99, or 144.01 to 147.99.')}
      {rep && text('fm_tx_mhz', 'Transmit frequency (MHz)')}
      {pick('fm_width', 'Channel', [{ v: 'wide', l: 'Wide: 5 kHz deviation' }, { v: 'narrow', l: 'Narrow: 2.5 kHz deviation' }])}
      {pick('fm_rx_tone', 'CTCSS needed to be heard', ASL_TONES)}
      {pick('fm_rx_port', 'Receive socket', [{ v: '1', l: 'RX1' }, { v: '2', l: 'RX2' }])}
      {text('fm_ppm', 'Frequency correction (ppm)', 'How far the crystal of the board is off, -100 to 100.', 'text')}
      <Field label="Transmit" hint={f.fm_tx ? 'Only with an antenna or a load on the socket, and a filter behind it.' : 'The radio only listens.'}>
        <Toggle on={f.fm_tx} onChange={(v) => setF({ ...f, fm_tx: v })} labels={['Off', 'On']} />
      </Field>
      {f.fm_tx && (
        <>
          {pick('fm_tx_port', 'Transmit socket', [{ v: '1', l: 'TX1' }, { v: '2', l: 'TX2' }])}
          {pick('fm_tx_tone', 'CTCSS sent', ASL_TONES)}
          {text('fm_tx_limit', 'Longest transmission (seconds)', 'After that the transmitter stays off until the node lets go.', 'numeric')}
        </>
      )}
      <Field label="Commands by telephone tones" hint="Anybody who is heard could then connect and disconnect nodes.">
        <Toggle on={f.fm_dtmf} onChange={(v) => setF({ ...f, fm_dtmf: v })} labels={['No', 'Yes']} />
      </Field>
    </>
  );
}

// Announcements and other sounds of the node itself. Linked nodes do not hear them.
function AslTests({ st, fm, usb, busy, act }) {
  const mute = fm && !fm.transmit ? 'Transmit is off in the settings, so nobody would hear these.' : fm && fm.state === 'inhibited' ? 'TX INHIBIT is on, so nobody would hear these.' : '';
  return (
    <Card title="Announcements and tests" sub="Only here, not on linked nodes">
      <div style={{ display: 'flex', gap: 10, flexWrap: 'wrap' }}>
        {ASL_TESTS.map(([action, label, text]) => (
          <button key={action} className="btn sm ghost" disabled={!!busy || !st.ready || !!mute} onClick={() => act('t' + action, 'test', { action }, () => text)}>{busy === 't' + action ? 'Wait…' : label}</button>
        ))}
      </div>
      <span className="field-hint" style={{ display: 'block', marginTop: 12 }}>{mute || (fm ? `Each button transmits on ${fm.tx_mhz} MHz.` : usb ? 'Each button transmits on the USB radio.' : `You hear them ${[st.voice && st.voice.enabled && 'in this browser or a connected app', st.dvbt_audio && 'in the AllStar sound on DVB-T'].filter(Boolean).join(' and ')}.`)}</span>
    </Card>
  );
}

function AslLevels({ fm }) {
  const [saved, setSaved] = useAS(null);
  const [f, setF] = useAS(null);
  const [busy, setBusy] = useAS(false);
  const [msg, setMsg] = useAS(null);
  const load = async () => {
    const j = await aslApi('config'), v = Object.fromEntries(ASL_LEVELS.map((k) => [k, j[k]]));
    setSaved(v); setF(v);
  };
  useAEf(() => { load().catch((e) => setMsg({ bad: true, text: e.message })); }, []);
  const save = async (e) => {
    e.preventDefault();
    setBusy(true); setMsg(null);
    try {
      await aslApi('config', Object.fromEntries(ASL_LEVELS.filter((k) => f[k] !== saved[k]).map((k) => [k, f[k]])));
      await load();
      setMsg({ text: 'Saved. The levels count from now on.' });
    } catch (ex) { setMsg({ bad: true, text: ex.message }); }
    setBusy(false);
  };
  if (!f) return <Card title="Levels">{msg ? msg.text : 'Asking the board…'}</Card>;
  const slide = (k, label, min, max, unit, hint) => (
    <Field label={label} hint={hint}><Slider value={Number(f[k])} min={min} max={max} unit={unit} onChange={(v) => setF({ ...f, [k]: String(v) })} /></Field>
  );
  const auto = f.fm_rx_gain === 'auto', same = ASL_LEVELS.every((k) => f[k] === saved[k]);
  return (
    <Card title="Levels" sub="Saved on the memory card, without a restart">
      <form onSubmit={save}>
        {slide('fm_tx_atten', 'Transmit attenuation', 0, 89, ' dB', 'RF power: 0 is the strongest signal, 89 the weakest. An amplifier needs a high value to begin with.')}
        {slide('fm_tx_audio', 'Transmit audio gain', -20, 20, ' dB', 'How loud AllStar is on the air. Deviation stays within the channel.')}
        <Field label="Receiver gain" hint={auto ? `Follows the signal${fm.state === 'waiting' ? '' : `, now ${fm.rx_gain_db} dB`}.` : 'Fixed. Less helps against strong signals nearby, more against noise.'}>
          <Toggle on={!auto} onChange={(v) => setF({ ...f, fm_rx_gain: v ? String(Math.max(0, Math.min(73, fm.rx_gain_db || 50))) : 'auto' })} labels={['Automatic', 'Fixed']} />
        </Field>
        {!auto && slide('fm_rx_gain', 'Fixed receiver gain', 0, 73, ' dB')}
        {slide('fm_rx_audio', 'Receive audio gain', -20, 20, ' dB', 'How loud a received station is on AllStar.')}
        {slide('fm_squelch', 'Squelch', 4, 40, ' dB', 'How much a signal must quiet the noise: 4 opens early, 40 late.')}
        <div style={{ display: 'flex', gap: 10 }}>
          <button className="btn primary" type="submit" disabled={busy || same}>{busy ? 'Saving…' : 'Save levels'}</button>
          <button className="btn ghost" type="button" disabled={busy || same} onClick={() => setF(saved)}>Undo</button>
        </div>
        {msg && <span className="field-hint" role="status" style={{ color: msg.bad ? 'var(--warn)' : 'var(--ok)', fontSize: 13 }}>{msg.text}</span>}
      </form>
    </Card>
  );
}

// ---- The node's voice in this browser: /ws/asl (dvbt_asl_ws.h). 8 kHz u-law both ways, 160 samples a message.

const ASL_FRAME = 160;
const ASL_SOUND = 1, ASL_KEYED = 2, ASL_TAKEN = 4, ASL_LIMIT = 8;
const ASL_ULAW = Float32Array.from({ length: 256 }, (_, i) => {
  const u = ~i & 255, v = ((((u & 15) << 3) + 132) << ((u >> 4) & 7)) - 132;
  return (u & 128 ? -v : v) / 32768;
});
const aslUlaw = (x) => {
  let v = Math.max(-32635, Math.min(32635, Math.round(x * 32767))), e = 7;
  const s = v < 0 ? 128 : 0;
  v = Math.abs(v) + 132;
  for (let m = 0x4000; e > 0 && !(v & m); m >>= 1) e--;
  return ~(s | (e << 4) | ((v >> (e + 3)) & 15)) & 255;
};
// The microphone: from the sound card's rate to 8 kHz, with everything above 3.4 kHz removed.
const ASL_MIC = `registerProcessor('asl-mic', class extends AudioWorkletProcessor {
  constructor() {
    super();
    this.step = sampleRate / 8000; this.half = Math.ceil(this.step * 8);
    this.tab = new Float32Array(this.half * 32 + 2);
    const w = 2 * 3400 / sampleRate;
    for (let i = 0; i < this.half * 32; i++) {
      const d = i / 32, a = Math.PI * w * d;
      this.tab[i] = w * (a ? Math.sin(a) / a : 1) * (0.5 + 0.5 * Math.cos(Math.PI * d / this.half));
    }
    this.buf = new Float32Array(this.half * 2 + 4096); this.n = this.half * 2; this.t = this.half;
    this.out = new Float32Array(${ASL_FRAME}); this.k = 0;
  }
  process(inputs) {
    const x = inputs[0] && inputs[0][0];
    if (!x) return true;
    this.buf.set(x, this.n); this.n += x.length;
    while (this.t + this.half < this.n) {
      let s = 0;
      for (let i = Math.ceil(this.t - this.half); i < this.t + this.half; i++) s += this.buf[i] * this.tab[Math.round(Math.abs(i - this.t) * 32)];
      this.t += this.step;
      this.out[this.k++] = s;
      if (this.k === this.out.length) { this.port.postMessage(this.out.slice()); this.k = 0; }
    }
    const old = Math.floor(this.t - this.half);
    if (old > 0) { this.buf.copyWithin(0, old, this.n); this.n -= old; this.t -= old; }
    return true;
  }
});`;

// Plays 8 kHz frames without gaps between them: each becomes one buffer at the sound card's rate.
class AslPlayer {
  constructor(ctx, gain) {
    this.ctx = ctx; this.gain = gain; this.next = 0;
    this.n = Math.round(ctx.sampleRate / 50);
    this.old = new Float32Array(16);
    this.tab = Array.from({ length: this.n }, (_, m) => {      // for each new sample 16 weights of old ones
      const t = m * ASL_FRAME / this.n, at = Math.floor(t);
      return Float32Array.from({ length: 16 }, (__, j) => {
        const d = t - at + 7 - j, a = Math.PI * 0.9 * d;
        return 0.9 * (Math.abs(a) > 1e-9 ? Math.sin(a) / a : 1) * (0.5 + 0.5 * Math.cos(Math.PI * d / 8.5));
      });
    });
  }
  play(x) {
    const now = this.ctx.currentTime;
    if (this.next < now + 0.005) { this.next = now + 0.1; this.old.fill(0); }      // the first one, or too late
    const all = new Float32Array(16 + ASL_FRAME);
    all.set(this.old); all.set(x, 16);
    this.old = all.slice(ASL_FRAME);
    if (this.next > now + 0.5) return;                                             // too much waits already
    const b = this.ctx.createBuffer(1, this.n, this.ctx.sampleRate), y = b.getChannelData(0);
    for (let m = 0; m < this.n; m++) {
      const at = Math.floor(m * ASL_FRAME / this.n), w = this.tab[m];
      let s = 0;
      for (let j = 0; j < 16; j++) s += all[at + 1 + j] * w[j];
      y[m] = s;
    }
    const src = this.ctx.createBufferSource();
    src.buffer = b; src.connect(this.gain); src.start(this.next);
    this.next += this.n / this.ctx.sampleRate;
  }
}
const aslPeak = (x) => { let p = 0; for (const v of x) p = Math.max(p, Math.abs(v)); return p ? 20 * Math.log10(p) : -96; };

function AslMeter({ label, db, note }) {
  const w = Math.max(0, Math.min(100, (db + 60) / 0.6)), hot = db > -1.5;
  return (
    <div style={{ display: 'flex', alignItems: 'center', gap: 10, margin: '8px 0', fontSize: 13 }}>
      <span style={{ width: 92 }} className="dim">{label}</span>
      <div role="meter" aria-label={label} aria-valuemin={-60} aria-valuemax={0} aria-valuenow={Math.round(Math.max(-60, db))}
        style={{ flex: 1, height: 8, borderRadius: 4, background: 'var(--line, rgba(128,128,128,.25))', overflow: 'hidden' }}>
        <div style={{ width: `${w}%`, height: '100%', background: hot ? 'var(--warn)' : 'var(--ok)', transition: 'width .1s linear' }} />
      </div>
      <span className="mono" style={{ width: 74, textAlign: 'right' }}>{note || (db <= -60 ? '–' : `${Math.round(db)} dB`)}</span>
    </div>
  );
}

// Talk and listen here. usb: the node's radio is on the air with it.
function AslVoice({ st, usb, busy, turnOn }) {
  const [on, setOn] = useAS(false);
  const [up, setUp] = useAS(false);
  const [fl, setFl] = useAS(0);
  const [talk, setTalk] = useAS(false);
  const [mic, setMic] = useAS('');            // '', 'ready' or why there is none
  const [msg, setMsg] = useAS('');
  const [lev, setLev] = useAS({ mic: -96, ear: -96 });
  const [vol, setVol] = useAS(() => { try { return Number(localStorage.getItem('asl_volume') || 80); } catch (e) { return 80; } });
  const [keep, setKeep] = useAS(false);
  const R = React.useRef({}).current;
  const secure = window.isSecureContext;

  const press = (v) => {
    if (v && (!R.up || !R.mic || R.talk)) return;
    if (!v && !R.talk) return;
    R.talk = v; setTalk(v);
    if (!v && R.ws && R.ws.readyState === 1) for (let i = 0; i < 3; i++) R.ws.send(new Uint8Array(1));
    volume();
  };
  // Silent while this browser talks: the loudspeaker would come back through the microphone.
  const volume = () => { if (R.gain) R.gain.gain.setTargetAtTime(R.talk ? 0 : (R.vol / 100) ** 2, R.ctx.currentTime, 0.01); };
  const stop = () => {
    press(false);
    const { ws, ctx, stream } = R;
    clearInterval(R.timer); clearInterval(R.meter);
    if (ws) { ws.onclose = ws.onmessage = null; try { ws.close(); } catch (e) {} }
    if (stream) stream.getTracks().forEach((t) => t.stop());
    if (ctx) ctx.close().catch(() => {});
    R.ws = R.ctx = R.stream = R.gain = null; R.up = R.mic = false;
    setOn(false); setUp(false); setFl(0); setMic(''); setKeep(false); setLev({ mic: -96, ear: -96 });
  };
  const microphone = async (ctx) => {
    if (!secure || !navigator.mediaDevices || !window.AudioWorkletNode) return;
    try {
      const stream = await navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } });
      if (R.ctx !== ctx) { stream.getTracks().forEach((t) => t.stop()); return; }      // stopped while it was asked
      R.stream = stream;
      const url = URL.createObjectURL(new Blob([ASL_MIC], { type: 'text/javascript' }));
      await ctx.audioWorklet.addModule(url);
      URL.revokeObjectURL(url);
      if (R.ctx !== ctx) return;            // stopped meanwhile, with its microphone
      const node = new AudioWorkletNode(ctx, 'asl-mic', { numberOfOutputs: 1 });
      node.port.onmessage = (e) => {
        R.micDb = Math.max(R.micDb, aslPeak(e.data));
        if (!R.talk || !R.up || R.ws.readyState !== 1 || R.ws.bufferedAmount > 4000) return;    // a slow network: rather a gap than old sound
        const b = new Uint8Array(1 + ASL_FRAME);
        b[0] = 1;
        for (let i = 0; i < ASL_FRAME; i++) b[1 + i] = aslUlaw(e.data[i]);
        R.ws.send(b);
      };
      ctx.createMediaStreamSource(stream).connect(node);
      node.connect(ctx.destination);        // silent: it only keeps it running
      stream.getTracks()[0].onended = () => { press(false); R.mic = false; setMic('The microphone was unplugged.'); };
      R.mic = true; setMic('ready');
    } catch (e) {
      if (R.ctx !== ctx) return;
      if (R.stream) R.stream.getTracks().forEach((t) => t.stop());      // no open microphone that nothing uses
      R.stream = null;
      setMic(e.name === 'NotAllowedError' ? 'The browser does not let this page use the microphone. Allow it next to the address, then start again.'
        : e.name === 'NotFoundError' ? 'No microphone was found.' : `The microphone does not start: ${e.message}`);
    }
  };
  const start = () => {
    setMsg(''); setOn(true);
    const ctx = R.ctx = new (window.AudioContext || window.webkitAudioContext)();
    ctx.resume();
    R.gain = ctx.createGain(); R.gain.connect(ctx.destination); R.vol = vol; volume();
    R.player = new AslPlayer(ctx, R.gain);
    R.micDb = R.earDb = -96;
    microphone(ctx);
    const base = fwTxBase() || location.origin;
    let tok = '';
    try { tok = localStorage.getItem('dvbt_auth_token') || ''; } catch (e) {}
    const ws = R.ws = new WebSocket(`${base.replace(/^http/, 'ws')}/ws/asl${tok ? `?token=${tok}` : ''}`);
    ws.binaryType = 'arraybuffer';
    ws.onmessage = (e) => {
      if (typeof e.data === 'string') {
        const j = JSON.parse(e.data);
        if (j.ok) { R.up = true; R.limit = j.talk_limit_s; setUp(true); } else { stop(); setMsg(j.error); }
        return;
      }
      const b = new Uint8Array(e.data);
      setFl(b[0]);
      if (b[0] & ASL_LIMIT) { press(false); setKeep(false); setMsg('Your time limit was reached.'); }
      if (b.length !== 1 + ASL_FRAME) return;
      const x = new Float32Array(ASL_FRAME);
      for (let i = 0; i < ASL_FRAME; i++) x[i] = ASL_ULAW[b[1 + i]];
      R.earDb = Math.max(R.earDb, aslPeak(x));
      R.player.play(x);
    };
    ws.onclose = () => { stop(); setMsg('The connection to the board ended.'); };
    R.timer = setInterval(() => { if (R.up && !R.talk && ws.readyState === 1) ws.send(new Uint8Array(1)); }, 1000);
    R.meter = setInterval(() => { setLev({ mic: R.micDb, ear: R.earDb }); R.micDb = R.earDb = -96; }, 120);
  };
  useAEf(() => { R.vol = vol; volume(); try { localStorage.setItem('asl_volume', String(vol)); } catch (e) {} }, [vol]);
  useAEf(() => {
    // A key or button that is let go somewhere else must not leave the transmitter on.
    const off = () => { if (!R.keep) press(false); };
    const hidden = () => { if (document.hidden) { setKeep(false); press(false); } };
    const typing = (e) => /^(INPUT|SELECT|TEXTAREA|BUTTON|A)$/.test(e.target.tagName);
    const down = (e) => { if (e.code === 'Space' && !typing(e) && R.up) { e.preventDefault(); if (!e.repeat && !R.keep) press(true); } };
    const upk = (e) => { if (e.code === 'Space' || e.code === 'Enter') off(); };
    window.addEventListener('blur', off); window.addEventListener('pointerup', off); window.addEventListener('pointercancel', off);
    window.addEventListener('keydown', down); window.addEventListener('keyup', upk);
    document.addEventListener('visibilitychange', hidden);
    return () => {
      window.removeEventListener('blur', off); window.removeEventListener('pointerup', off); window.removeEventListener('pointercancel', off);
      window.removeEventListener('keydown', down); window.removeEventListener('keyup', upk);
      document.removeEventListener('visibilitychange', hidden);
      stop();
    };
  }, []);
  R.keep = keep;

  const v = st.voice || {};
  if (!v.enabled) {
    return (
      <Card title="Talk and listen in this browser">
        <p style={{ marginTop: 0 }}>Your microphone and loudspeaker become part of the node.{usb ? ' What you say also goes out on the USB radio.' : ''} Turning it on restarts the node, which ends the links that are up.</p>
        <button className="btn sm primary" disabled={!!busy} onClick={turnOn}>{busy === 'voice' ? 'Wait…' : 'Turn on'}</button>
      </Card>
    );
  }
  const state = !on ? ['neutral', 'Off'] : !up ? ['warn', 'Connecting'] : fl & ASL_KEYED ? ['bad', usb && (st.usb || {}).state === 'ready' ? 'On the air' : 'Sending to the node'] : talk && fl & ASL_TAKEN ? ['warn', `${v.talker || 'Somebody'} talks: you are not heard`]
    : talk ? ['warn', 'Waiting for the node'] : fl & ASL_SOUND ? ['ok', 'Somebody talks'] : ['ok', 'Listening'];
  const can = up && mic === 'ready';
  return (
    <Card title="Talk and listen in this browser" sub={usb ? 'Also goes out on the USB radio' : undefined} right={<Pill tone={state[0]} dot={on}>{state[1]}</Pill>}>
      {!on ? (
        <button className="btn primary" disabled={!st.ready} onClick={start}>{secure ? 'Start' : 'Listen'}</button>
      ) : (
        <>
          <button type="button" className={`btn block ${talk ? 'primary' : 'ghost'}`} disabled={!can} aria-pressed={talk}
            style={{ height: 84, fontSize: 18, touchAction: 'none', userSelect: 'none', WebkitUserSelect: 'none', WebkitTouchCallout: 'none' }}
            onContextMenu={(e) => e.preventDefault()}
            onPointerDown={(e) => { if (e.button === 0 && !keep) { setMsg(''); press(true); } }}
            onKeyDown={(e) => { if ((e.code === 'Space' || e.code === 'Enter') && !e.repeat && !keep) { e.preventDefault(); setMsg(''); press(true); } }}
            onKeyUp={(e) => { if ((e.code === 'Space' || e.code === 'Enter') && !keep) { e.preventDefault(); press(false); } }}>
            {!can ? (mic ? 'Listening only' : 'Waiting for the microphone') : talk ? 'Talking. Let go to listen' : 'Hold to talk'}
          </button>
          <div style={{ margin: '14px 0 4px' }}>
            <AslMeter label="Microphone" db={lev.mic} note={lev.mic > -1.5 ? 'Too loud' : null} />
            <AslMeter label="AllStar" db={lev.ear} />
          </div>
          <Field label="Volume"><Slider value={vol} min={0} max={100} unit=" %" onChange={setVol} /></Field>
          <div style={{ display: 'flex', gap: 14, flexWrap: 'wrap', alignItems: 'center' }}>
            {can && <Toggle on={keep} onChange={(k) => { setKeep(k); R.keep = k; setMsg(''); press(k); }} labels={['Talk without holding', 'Talking until you turn this off']} />}
            <button className="btn sm ghost" onClick={stop}>Stop</button>
          </div>
        </>
      )}
      <span className="field-hint" role="status" style={{ display: 'block', marginTop: 12, color: msg || (mic && mic !== 'ready') ? 'var(--warn)' : undefined }}>
        {msg || (mic && mic !== 'ready' ? mic : !secure ? <>A browser gives its microphone only to a page with https. To talk, <a href={`https://${location.hostname}/${location.hash}`} style={{ color: 'var(--accent)' }}>open this page with https</a>, accept its certificate and pair again if it asks.</>
          : on ? `The space bar works too. A transmission ends after ${R.limit || 175} seconds.` : 'The browser asks for your microphone when you start.')}
      </span>
    </Card>
  );
}

// The radio module of a USB radio: set over its serial port, which on some interfaces is there only with the plug turned over.
const ASL_SA = ['rx_mhz', 'tx_mhz', 'width', 'rx_tone', 'tx_tone', 'squelch'];
const ASL_SA_TONES = ASL_TONES.filter((t) => t.v !== '69.3');       // the module does not have that one
const aslMhz = (v) => String(v).replace(/(\.\d*?)0+$/, '$1').replace(/\.$/, '');
function AslUsbRadio({ serial, sound }) {
  const [saved, setSaved] = useAS(null);
  const [f, setF] = useAS(null);
  const [busy, setBusy] = useAS(false);
  const [msg, setMsg] = useAS(null);
  const take = (j) => {
    setSaved(j);
    if (j.known) setF({ rx_mhz: aslMhz(j.rx_mhz), tx_mhz: aslMhz(j.tx_mhz), width: j.width, rx_tone: j.rx_tone, tx_tone: j.tx_tone, squelch: j.squelch, volume: '' });
  };
  const load = async () => {
    setBusy(true); setMsg(null);
    try { take(await aslApi('usb_radio')); } catch (e) { setMsg({ bad: true, text: e.message }); }
    setBusy(false);
  };
  useAEf(() => { load(); }, [serial]);
  const val = (k) => (k === 'rx_mhz' ? f.rx_mhz.trim() : k === 'tx_mhz' ? f.tx_mhz.trim() || f.rx_mhz.trim() : f[k]);
  const old = (k) => (k.endsWith('_mhz') ? aslMhz(saved[k]) : saved[k]);
  const save = async (e) => {
    e.preventDefault();
    setBusy(true); setMsg(null);
    try {
      const body = Object.fromEntries(ASL_SA.filter((k) => val(k) !== old(k)).map((k) => [k, val(k)]));
      if (f.volume) body.volume = f.volume;
      take(await aslApi('usb_radio', body));
      setMsg({ text: 'Written to the radio, which keeps it.' });
    } catch (ex) { setMsg({ bad: true, text: ex.message }); }
    setBusy(false);
  };
  const title = 'USB radio frequency';
  if (!serial || !saved || !saved.connected || !f) {
    const s = saved && saved.known && saved;
    return (
      <Card title={title} sub={s ? 'As last read from the radio' : undefined}>
        {s && (
          <div className="rf-readouts" style={{ maxWidth: 460 }}>
            <div className="ro"><span>Receive</span><b>{aslMhz(s.rx_mhz)} MHz{s.rx_tone !== 'none' ? `, tone ${s.rx_tone}` : ''}</b></div>
            <div className="ro"><span>Transmit</span><b>{aslMhz(s.tx_mhz)} MHz{s.tx_tone !== 'none' ? `, tone ${s.tx_tone}` : ''}</b></div>
            <div className="ro"><span>Channel</span><b>{s.width === 'wide' ? 'Wide, 25 kHz' : 'Narrow, 12.5 kHz'}</b></div>
            <div className="ro"><span>Squelch</span><b>{s.squelch}</b></div>
          </div>
        )}
        {serial ? <button className="btn ghost" type="button" disabled={busy} onClick={load}>{busy ? 'Asking the radio…' : 'Read again'}</button>
          : <span className="field-hint">To change it, the board must see the radio's serial port. On a hat with a USB-C socket, turn the plug over at the hat. AllStar has no radio until you turn it back.</span>}
        {msg && <span className="field-hint" role="status" style={{ display: 'block', color: 'var(--warn)', fontSize: 13 }}>{msg.text}</span>}
      </Card>
    );
  }
  const tones = (v) => (ASL_SA_TONES.some((t) => t.v === v) ? ASL_SA_TONES : [...ASL_SA_TONES, { v, l: `DCS ${v}` }]);
  const same = !f.volume && ASL_SA.every((k) => val(k) === old(k));
  const text = (k, label, hint, ph) => (
    <Field label={label} hint={hint}><div className="text-input"><input className="mono" inputMode="decimal" aria-label={label} placeholder={ph} value={f[k]} onChange={(e) => setF({ ...f, [k]: e.target.value })} /></div></Field>
  );
  const pick = (k, label, hint, options) => (
    <Field label={label} hint={hint}><Select value={f[k]} onChange={(v) => setF({ ...f, [k]: v })} options={options} /></Field>
  );
  return (
    <Card title={title} sub="Kept in the radio itself">
      <form onSubmit={save}>
        {!sound && <p style={{ marginTop: 0 }}>The board sees the radio's serial port and not its sound. Turn the plug back when you are done.</p>}
        {text('rx_mhz', 'Receive frequency (MHz)', '420.01 to 449.99, or 144.01 to 147.99 with a 2 m radio.')}
        {text('tx_mhz', 'Transmit frequency (MHz)', 'Empty: the same as receive.', f.rx_mhz)}
        {pick('width', 'Channel', 'As the other radios on this frequency.', [{ v: 'narrow', l: 'Narrow, 12.5 kHz' }, { v: 'wide', l: 'Wide, 25 kHz' }])}
        {pick('rx_tone', 'Tone needed to be heard', undefined, tones(f.rx_tone))}
        {pick('tx_tone', 'Tone sent', undefined, tones(f.tx_tone))}
        {pick('squelch', 'Squelch', 'Higher needs a stronger signal. 0 is always open: linked nodes then hear the noise all the time.', [0, 1, 2, 3, 4, 5, 6, 7, 8].map((n) => ({ v: String(n), l: String(n) })))}
        {pick('volume', 'Volume of the radio', 'It cannot be read. Set the level again after a change.', [{ v: '', l: 'Leave as it is' }, ...[1, 2, 3, 4, 5, 6, 7, 8].map((n) => ({ v: String(n), l: String(n) }))])}
        <div style={{ display: 'flex', gap: 10, flexWrap: 'wrap' }}>
          <button className="btn primary" type="submit" disabled={busy || same}>{busy ? 'Wait…' : 'Write to the radio'}</button>
          <button className="btn ghost" type="button" disabled={busy} onClick={load}>Read again</button>
        </div>
        {msg && <span className="field-hint" role="status" style={{ display: 'block', color: msg.bad ? 'var(--warn)' : 'var(--ok)', fontSize: 13 }}>{msg.text}</span>}
      </form>
    </Card>
  );
}

// The sound chip of a USB radio. Levels count at once.
const ASL_USB_LEVELS = ['usb_rx_level', 'usb_tx_level', 'usb_rx_boost'];
function AslUsbLevels() {
  const [saved, setSaved] = useAS(null);
  const [f, setF] = useAS(null);
  const [busy, setBusy] = useAS(false);
  const [msg, setMsg] = useAS(null);
  const [m, setM] = useAS(null);
  const [run, setRun] = useAS(false);
  const load = async () => {
    const j = await aslApi('config'), v = Object.fromEntries(ASL_USB_LEVELS.map((k) => [k, j[k]]));
    setSaved(v); setF(v);
  };
  useAEf(() => { load().catch((e) => setMsg({ bad: true, text: e.message })); }, []);
  useAEf(() => {
    if (!run) return undefined;
    let stop = false, t = null;
    const end = Date.now() + 180000;           // it costs the board some work, so not for ever
    const loop = async () => {
      try { const j = await aslApi('meter'); if (!stop) setM(j); } catch (e) { if (!stop) { setMsg({ bad: true, text: e.message }); setRun(false); } return; }
      if (Date.now() > end) setRun(false); else if (!stop) t = setTimeout(loop, 700);
    };
    loop();
    return () => { stop = true; clearTimeout(t); setM(null); };
  }, [run]);
  const save = async (e) => {
    e.preventDefault();
    setBusy(true); setMsg(null);
    try {
      await aslApi('config', Object.fromEntries(ASL_USB_LEVELS.filter((k) => f[k] !== saved[k]).map((k) => [k, f[k]])));
      await load();
      setMsg({ text: 'Saved. The levels count from now on.' });
    } catch (ex) { await load().catch(() => {}); setMsg({ bad: true, text: ex.message }); }
    setBusy(false);
  };
  if (!f) return <Card title="USB radio levels">{msg ? msg.text : 'Asking the board…'}</Card>;
  const slide = (k, label, hint) => (
    <Field label={label} hint={hint}><Slider value={Number(f[k])} min={0} max={999} step={1} onChange={(v) => setF({ ...f, [k]: String(v) })} /></Field>
  );
  const same = ASL_USB_LEVELS.every((k) => f[k] === saved[k]);
  const advice = m && m.connected && m.rx.on && (m.rx.clip > 0 || m.rx.peak > -1 ? 'Too loud: lower the receive level.' : m.rx.peak < -15 ? 'Quiet: raise the receive level.' : 'The receive level is good.');
  return (
    <Card title="USB radio levels" sub="Saved on the memory card, without a restart">
      <form onSubmit={save}>
        {slide('usb_rx_level', 'Receive level', 'How loud a received station is on AllStar.')}
        <Field label="Receive gain of the sound chip" hint="Automatic makes weak sound louder, and noise too. Off is right for most interfaces.">
          <Toggle on={f.usb_rx_boost} onChange={(v) => setF({ ...f, usb_rx_boost: v })} labels={['Fixed', 'Automatic']} />
        </Field>
        {slide('usb_tx_level', 'Transmit level', 'How loud AllStar is on the air. Too much sounds distorted.')}
        <div style={{ display: 'flex', gap: 10, flexWrap: 'wrap' }}>
          <button className="btn primary" type="submit" disabled={busy || same}>{busy ? 'Saving…' : 'Save levels'}</button>
          <button className="btn ghost" type="button" disabled={busy || same} onClick={() => setF(saved)}>Undo</button>
          <button className="btn ghost" type="button" onClick={() => { setMsg(null); setRun(!run); }}>{run ? 'Stop measuring' : 'Measure'}</button>
        </div>
        {run && (
          <div style={{ marginTop: 12 }}>
            <AslMeter label={m && m.rx.on ? 'Receiving' : 'Receive'} db={m && m.rx.on ? m.rx.peak : -96} note={m && m.rx.on && m.rx.clip ? 'Too loud' : null} />
            <AslMeter label={m && m.tx.on ? 'Transmitting' : 'Transmit'} db={m && m.tx.on ? m.tx.peak : -96} note={m && m.tx.on && m.tx.clip ? 'Too loud' : null} />
            <span className="field-hint">{!m ? 'Asking the board…' : !m.connected ? 'The interface is not there.' : advice || 'Talk to the USB radio from another radio. The loudest moments should reach about -6 dB.'}</span>
          </div>
        )}
        {msg && <span className="field-hint" role="status" style={{ display: 'block', color: msg.bad ? 'var(--warn)' : 'var(--ok)', fontSize: 13 }}>{msg.text}</span>}
      </form>
    </Card>
  );
}

function AslSettings({ onSaved }) {
  const [saved, setSaved] = useAS(null);
  const [f, setF] = useAS({ node: '', callsign: '', iax_port: '4569', stats: false, dvbt_audio: false, rx_audio: 'off', rx_allow: '', app_voice: false, radio: 'dvbt', timezone: 'UTC0', usb_host: 'auto', usb_cos: 'usbinvert', usb_dtmf: false });
  const [pw, setPw] = useAS('');
  const [dropPw, setDropPw] = useAS(false);
  const [busy, setBusy] = useAS(false);
  const [msg, setMsg] = useAS(null);
  const load = async () => {
    const j = await aslApi('config');
    setSaved(j);
    setF({ node: j.node, callsign: j.callsign, iax_port: j.iax_port, stats: j.stats, dvbt_audio: j.dvbt_audio, rx_audio: j.rx_audio, rx_allow: j.rx_allow, app_voice: j.app_voice, radio: j.radio, timezone: j.timezone, usb_host: j.usb_host, usb_cos: j.usb_cos, usb_dtmf: j.usb_dtmf, ...Object.fromEntries(ASL_FM.map((k) => [k, j[k]])) });
    setPw(''); setDropPw(false);
  };
  useAEf(() => { load().catch((e) => setMsg({ bad: true, text: e.message })); }, []);
  const put = (k) => (e) => setF({ ...f, [k]: e.target.value });
  const save = async (e) => {
    e.preventDefault();
    setBusy(true); setMsg(null);
    try {
      const body = { node: f.node.trim(), callsign: f.callsign.trim().toUpperCase(), iax_port: f.iax_port.trim(), stats: f.stats, dvbt_audio: f.dvbt_audio, rx_audio: f.rx_audio, rx_allow: f.rx_allow.trim().toUpperCase(), app_voice: f.app_voice, radio: f.radio, timezone: f.timezone };
      if (f.radio === 'usb') Object.assign(body, { usb_host: f.usb_host, usb_cos: f.usb_cos, usb_dtmf: f.usb_dtmf });
      if (f.radio === 'fm') {
        ASL_FM.forEach((k) => { body[k] = typeof f[k] === 'string' ? f[k].trim() : f[k]; });
        if (f.fm_mode === 'simplex') body.fm_tx_mhz = '';     // the one frequency
      }
      // The list of callsigns alone needs no restart, so it goes alone.
      const listOnly = saved.configured && !pw && !dropPw && Object.keys(body).every((k) => k === 'rx_allow' || body[k] === saved[k]);
      if (listOnly) Object.keys(body).forEach((k) => { if (k !== 'rx_allow') delete body[k]; });
      if (dropPw) body.password = ''; else if (pw) body.password = pw;
      await aslApi('config', body);
      await load();
      setMsg({ text: listOnly ? 'Saved. The callsigns count from now on.' : 'Saved. The node is starting with the new settings.' });
      onSaved();
    } catch (ex) { setMsg({ bad: true, text: ex.message }); }
    setBusy(false);
  };
  const priv = /^1\d{3}$/.test(f.node.trim());
  return (
    <Card title="Settings" sub="Saved on the board's memory card in asl/node.conf" className="span-5">
      <form onSubmit={save} id="asl-settings">
        <Field label="Node number" hint={priv ? 'A private number (1000 to 1999): not registered, other nodes cannot find it.' : 'From the AllStarLink portal, or 1000 to 1999 for a private node.'}>
          <div className="text-input"><input className="mono" inputMode="numeric" aria-label="Node number" value={f.node} onChange={put('node')} /></div>
        </Field>
        <Field label="Callsign" hint="Sent as the node's Morse identification.">
          <div className="text-input"><input className="mono" aria-label="Callsign" value={f.callsign} onChange={put('callsign')} /></div>
        </Field>
        <Field label="Node password" hint={dropPw ? 'The saved password will be removed: the node will not register.' : 'From the AllStarLink portal, for this node number.'}>
          <div style={{ display: 'flex', gap: 10 }}>
            <div className="text-input" style={{ flex: 1 }}>
              <input type="password" autoComplete="new-password" aria-label="Node password" disabled={dropPw} value={pw} onChange={(e) => setPw(e.target.value)}
                placeholder={saved && saved.password_set ? 'Saved. Type to replace it' : 'None saved'} />
            </div>
            {saved && saved.password_set && (
              <button type="button" className="btn ghost sm" onClick={() => { setDropPw(!dropPw); setPw(''); }}>{dropPw ? 'Keep it' : 'Remove'}</button>
            )}
          </div>
        </Field>
        <Field label="Link port (UDP)" hint="Forward it on the router for incoming links, and enter the same port on the portal.">
          <div className="text-input"><input className="mono" inputMode="numeric" aria-label="Link port" value={f.iax_port} onChange={put('iax_port')} /></div>
        </Field>
        <Field label="Report activity to stats.allstarlink.org">
          <Toggle on={f.stats} onChange={(v) => setF({ ...f, stats: v })} labels={['No', 'Yes']} />
        </Field>
        <Field label="Time zone" hint="For the spoken time.">
          <Select value={f.timezone} onChange={(v) => setF({ ...f, timezone: v })} options={ASL_ZONES.some((z) => z.v === f.timezone) ? ASL_ZONES : [...ASL_ZONES, { v: f.timezone, l: f.timezone }]} />
        </Field>
        <Field label="Radio of the node" hint={f.radio === 'fm' ? 'The board is an FM voice radio for AllStar. DVB-T is off until you change this back.' : f.radio === 'usb' ? 'A radio interface such as a SHARI on the USB port. Its levels are in a card of their own. DVB-T goes on. It transmits as soon as somebody talks, and TX INHIBIT does not stop it.' : 'The board receives and transmits DVB-T, and AllStar can share its sound.'}>
          <Select value={f.radio} onChange={(v) => setF({ ...f, radio: v })} options={[{ v: 'dvbt', l: 'DVB-T' }, { v: 'fm', l: 'FM voice, 70 cm or 2 m' }, { v: 'usb', l: 'USB radio interface' }]} />
        </Field>
        {f.radio === 'fm' ? <AslFmFields f={f} setF={setF} /> : f.radio === 'usb' ? (<>
        <Field label="USB port" hint="A PlutoSky R2 needs it forced, with its power on DEBUG and the interface on USB2.0. Never force it with a PC or a charger on this port.">
          <Select value={f.usb_host} onChange={(v) => setF({ ...f, usb_host: v })} options={[{ v: 'auto', l: 'The adapter decides' }, { v: 'force', l: 'Force host mode' }]} />
        </Field>
        <Field label="Carrier signal" hint="Change it when the node hears a station all the time, or never.">
          <Select value={f.usb_cos} onChange={(v) => setF({ ...f, usb_cos: v })} options={[{ v: 'usbinvert', l: 'Active low (SHARI)' }, { v: 'usb', l: 'Active high' }]} />
        </Field>
        <Field label="Commands by telephone tones" hint="Anybody who is heard could then connect and disconnect nodes.">
          <Toggle on={f.usb_dtmf} onChange={(v) => setF({ ...f, usb_dtmf: v })} labels={['No', 'Yes']} />
        </Field>
        <Field label="Talk from a browser or a paired app" hint="This page, and a program such as WW7ATS on Windows, become a microphone and loudspeaker of the node. What they say also goes out on the USB radio.">
          <Toggle on={f.app_voice} onChange={(v) => setF({ ...f, app_voice: v })} labels={['No', 'Yes']} />
        </Field>
        </>) : (<>
        <Field label="Talk from a browser or a paired app" hint="This page, and a program such as WW7ATS on Windows, become a microphone and loudspeaker of the node. The radio stays with DVB-T.">
          <Toggle on={f.app_voice} onChange={(v) => setF({ ...f, app_voice: v })} labels={['No', 'Yes']} />
        </Field>
        <Field label="Send the node's sound on DVB-T" hint="Viewers hear the linked nodes as the AllStar sound (PID 0x645) while the transmitter is on. It never switches the transmitter on.">
          <Toggle on={f.dvbt_audio} onChange={(v) => setF({ ...f, dvbt_audio: v })} labels={['No', 'Yes']} />
        </Field>
        <Field label="Send received DVB-T sound to AllStar" hint={{
          off: 'Received sound stays on DVB-T.',
          list: 'Every linked node hears these stations while they talk. All others stay on DVB-T.',
          api: 'A paired program names the callsign, and repeats it, over the API. Without it nothing goes to AllStar.',
        }[f.rx_audio]}>
          <Select value={f.rx_audio} onChange={(v) => setF({ ...f, rx_audio: v })} options={[{ v: 'off', l: 'Off' }, { v: 'list', l: 'Only the callsigns I list' }, { v: 'api', l: 'Only while a program allows it' }]} />
        </Field>
        {f.rx_audio === 'list' && (
          <Field label="Callsigns that may go to AllStar" hint="The station's signal must name its callsign as the service name. -SDR at the end does not matter.">
            <div className="text-input"><input className="mono" aria-label="Callsigns that may go to AllStar" placeholder="W7ABC, K7XYZ" value={f.rx_allow} onChange={put('rx_allow')} /></div>
          </Field>
        )}
        </>)}
        <button className="btn primary block" type="submit" disabled={busy || !saved}>{busy ? 'Saving…' : 'Save'}</button>
        <span className="field-hint" role="status" style={msg ? { color: msg.bad ? 'var(--warn)' : 'var(--ok)', fontSize: 13 } : undefined}>
          {msg ? msg.text : 'Saving restarts the node, which ends the links that are up. A change of the callsigns alone does not.'}
        </span>
      </form>
    </Card>
  );
}

function AllStarPage() {
  const [st, setSt] = useAS(null);
  const [err, setErr] = useAS(null);
  const [target, setTarget] = useAS('');
  const [mode, setMode] = useAS('transceive');
  const [busy, setBusy] = useAS('');
  const [msg, setMsg] = useAS(null);
  const refresh = async () => {
    try { setSt(await aslApi('status')); setErr(null); } catch (e) { setErr(e); }
  };
  useAEf(() => {
    let stop = false, t = null;
    // The next question waits for the answer to the last one: a busy board is not asked more often.
    const loop = async () => {
      if (!document.hidden) await refresh();
      if (!stop) t = setTimeout(loop, 4000);
    };
    loop();
    return () => { stop = true; clearTimeout(t); };
  }, []);
  const act = async (name, what, body, done) => {
    setBusy(name); setMsg(null);
    try { const j = await aslApi(what, body); setMsg({ text: done(j) }); } catch (e) { setMsg({ bad: true, text: e.unpaired ? 'This browser is no longer paired with the board.' : e.message }); }
    await refresh();
    setBusy('');
  };

  if (err && err.unpaired) {
    return (
      <div className="page"><Card title="AllStar node">
        This browser is not paired with the board. Pair it on the <a href="#dvbt_tx" onClick={() => { location.hash = 'dvbt_tx'; location.reload(); }} style={{ color: 'var(--accent)' }}>DVB-T Transmitter</a> page, then come back here.
      </Card></div>
    );
  }
  if (!st) return <div className="page"><Card title="AllStar node">{err ? `The board did not answer: ${err.message}` : 'Asking the board…'}</Card></div>;

  const state = !st.configured ? ['neutral', 'Not set up'] : st.problem ? ['bad', 'Settings are wrong'] : !st.running ? ['neutral', 'Stopped'] : !st.ready ? ['warn', 'Starting'] : ['ok', 'Running'];
  const reg = !st.ready ? '–' : !st.register ? 'Off: private node or no password' : st.registration === 'registered' ? 'Registered with AllStarLink' : 'Not registered yet';
  const sound = !st.dvbt_audio ? 'Off' : !st.ready ? '–' : !st.audio_arrives ? 'Not arriving at the transmitter' : !st.mux_enabled ? 'Ready, but the multiplexer is off' : 'On while transmitting';
  const rx = st.rx_audio || { mode: 'off' };
  const toStar = rx.mode === 'off' ? 'Off' : !st.ready ? '–' : (ASL_RX_STATES[rx.state] || (() => '–'))(rx);
  const voice = st.voice || {};
  const apps = !voice.enabled ? 'Off' : !st.ready ? '–' : voice.talker ? `${voice.talker} talks` : voice.open ? `${voice.open} connected` : 'On, none connected';
  const fm = st.radio === 'fm' && (st.fm || { state: 'off' });
  const usb = st.radio === 'usb' && ({ ready: 'Connected', no_device: (st.usb || {}).serial ? 'Plug turned over: only its settings can be reached' : 'Not found on the USB port', no_host: 'The USB port is not in host mode: force it in the settings', frozen: 'Switched off: the USB port froze again and again. Restart the node to try again' }[(st.usb || {}).state] || '–');
  const heard = fm && ['receiving', 'both', 'no_tone'].includes(fm.state);
  const power = (action, label, text) => (
    <button className={`btn sm ${action === 'start' ? 'primary' : 'ghost'}`} disabled={!!busy} onClick={() => act(action, 'power', { action }, () => text)}>{busy === action ? 'Wait…' : label}</button>
  );
  const connect = (e) => {
    e.preventDefault();
    const n = target.trim();
    act('connect', 'connect', { node: n, mode }, (j) => { setTarget(''); return j.connected ? `Connected to ${n}.` : `Calling ${n}…`; });
  };
  const others = st.network_total - st.links.filter((l) => l.connected).length;
  return (
    <div className="page grid-12">
      <Card title="AllStar node" sub={st.node && `${st.node} · ${st.callsign}`} className="span-12"
        right={<Pill tone={state[0]} dot>{state[1]}</Pill>}>
        {err && <p style={{ color: 'var(--warn)', marginTop: 0 }}>The board stopped answering: {err.message}. What you see may be old.</p>}
        {st.problem && <p style={{ color: 'var(--warn)', marginTop: 0 }}>The node cannot start: {st.problem}.</p>}
        {!st.configured && <p style={{ marginTop: 0 }}>Enter a node number and your callsign under Settings and save: the node then starts, now and with the board.</p>}
        <div className="update-row">
          <div className="rf-readouts" style={{ maxWidth: 460 }}>
            <div className="ro"><span>Registration</span><b>{reg}</b></div>
            <div className="ro"><span>Running for</span><b>{st.ready ? aslUptime(st.uptime_s) : '–'}</b></div>
            {fm ? (
              <>
                <div className="ro"><span>FM radio</span><b>{ASL_FM_STATES[fm.state] || '–'}</b></div>
                <div className="ro"><span>Receive</span><b>{fm.rx_mhz} MHz{heard ? `, ${fm.quieting_db} dB quieting, ${fm.offset_hz > 0 ? '+' : ''}${fm.offset_hz} Hz off` : ''}</b></div>
                <div className="ro"><span>Transmit</span><b>{fm.transmit ? `${fm.tx_mhz} MHz` : 'Off in the settings'}</b></div>
              </>
            ) : usb ? (
              <>
                <div className="ro"><span>USB radio</span><b>{usb}{st.ready && st.usb.state === 'ready' ? (st.sending ? ', transmitting' : st.receiving ? ', receiving' : ', quiet') : ''}</b></div>
                {(st.usb || {}).resets > 0 && <div className="ro"><span>USB port</span><b style={{ color: 'var(--warn)' }}>{`Froze and was reset, ${st.usb.resets === 1 ? 'once' : `${st.usb.resets} times`}`}</b></div>}
                {(st.usb || {}).mhz && <div className="ro"><span>Frequency</span><b>{aslMhz(st.usb.mhz)} MHz</b></div>}
                <div className="ro"><span>Voice of browsers and apps</span><b>{apps}</b></div>
              </>
            ) : (
              <>
                <div className="ro"><span>Sound on DVB-T</span><b>{sound}</b></div>
                <div className="ro"><span>DVB-T to AllStar</span><b>{toStar}</b></div>
                <div className="ro"><span>Voice of browsers and apps</span><b>{apps}</b></div>
              </>
            )}
            <div className="ro"><span>Links</span><b>{st.ready ? `${st.links.length}${others > 0 ? `, and ${others} more nodes behind them` : ''}` : '–'}</b></div>
          </div>
          {st.configured && (
            <div className="ab-btns">
              <button className="btn sm ghost" onClick={() => document.getElementById('asl-settings').scrollIntoView({ behavior: 'smooth' })}>Settings</button>
              {st.running ? <>{power('restart', 'Restart', 'The node is starting again.')}{power('stop', 'Stop', 'Stopped. It starts again with the board, or with Start.')}</>
                : !st.problem && power('start', 'Start', 'The node is starting.')}
            </div>
          )}
        </div>
        {msg && <p role="status" style={{ color: msg.bad ? 'var(--warn)' : 'var(--ok)', margin: '14px 0 0' }}>{msg.text}</p>}
      </Card>

      <div className="span-7 tile-stack">
        {st.running && (fm || usb || st.dvbt_audio || voice.enabled) && <AslTests st={st} fm={fm} usb={usb} busy={busy} act={act} />}
        {st.running && !fm && <AslVoice st={st} usb={usb} busy={busy} turnOn={() => act('voice', 'config', { app_voice: true }, () => 'The node is starting again. Then press Start.')} />}
        {fm && <AslLevels fm={fm} />}
        {usb && <AslUsbRadio serial={!!(st.usb || {}).serial} sound={(st.usb || {}).state === 'ready'} />}
        {usb && <AslUsbLevels />}
        <Card title="Connect">
          <form onSubmit={connect} style={{ display: 'flex', gap: 12, flexWrap: 'wrap' }}>
            <div className="text-input" style={{ flex: '1 1 150px' }}>
              <input className="mono" inputMode="numeric" aria-label="Node to connect to" placeholder="Node number" value={target} onChange={(e) => setTarget(e.target.value)} />
            </div>
            <div style={{ flex: '1 1 170px' }}><Select value={mode} onChange={setMode} options={[{ v: 'transceive', l: ASL_MODES.transceive }, { v: 'monitor', l: ASL_MODES.monitor }]} /></div>
            <button className="btn primary" type="submit" disabled={!!busy || !st.ready || !target.trim()}>{busy === 'connect' ? 'Calling…' : 'Connect'}</button>
          </form>
        </Card>
        <Card title="Links" pad={!st.links.length}>
          {!st.links.length ? <span className="dim">{st.ready ? 'No node is connected.' : 'The node is not running.'}</span> : (
            <div style={{ overflowX: 'auto' }}>
              <table className="ver-table compact">
                <thead><tr><th>Node</th><th>State</th><th>Mode</th><th>Called by</th><th>Time</th><th /></tr></thead>
                <tbody>
                  {st.links.map((l) => (
                    <tr key={l.node}>
                      <td className="mono"><b><AslNode n={l.node} /></b></td>
                      <td>{!l.connected ? <Pill tone="warn">Calling</Pill> : l.talking ? <Pill tone="ok" dot>Talking</Pill> : <Pill>Quiet</Pill>}</td>
                      <td>{l.connected ? ASL_MODES[l.mode] : '–'}</td>
                      <td>{l.direction === 'out' ? 'This node' : 'The other node'}</td>
                      <td className="mono">{l.time}</td>
                      <td style={{ textAlign: 'right' }}>
                        <button className="btn ghost sm" disabled={!!busy} onClick={() => act('d' + l.node, 'disconnect', { node: l.node }, () => `Disconnected from ${l.node}.`)}>{busy === 'd' + l.node ? 'Wait…' : 'Disconnect'}</button>
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </div>
          )}
        </Card>
      </div>
      <AslSettings onSaved={() => { setMsg(null); refresh(); }} />
    </div>
  );
}

Object.assign(window, { AllStarPage });
