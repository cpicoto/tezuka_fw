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
function AslTests({ st, fm, busy, act }) {
  const mute = fm && !fm.transmit ? 'Transmit is off in the settings, so nobody would hear these.' : fm && fm.state === 'inhibited' ? 'TX INHIBIT is on, so nobody would hear these.' : '';
  return (
    <Card title="Announcements and tests" sub="Only here, not on linked nodes">
      <div style={{ display: 'flex', gap: 10, flexWrap: 'wrap' }}>
        {ASL_TESTS.map(([action, label, text]) => (
          <button key={action} className="btn sm ghost" disabled={!!busy || !st.ready || !!mute} onClick={() => act('t' + action, 'test', { action }, () => text)}>{busy === 't' + action ? 'Wait…' : label}</button>
        ))}
      </div>
      <span className="field-hint" style={{ display: 'block', marginTop: 12 }}>{mute || (fm ? `Each button transmits on ${fm.tx_mhz} MHz.` : `You hear them ${[st.voice && st.voice.enabled && 'in a connected app', st.dvbt_audio && 'in the AllStar sound on DVB-T'].filter(Boolean).join(' and ')}.`)}</span>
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

function AslSettings({ onSaved }) {
  const [saved, setSaved] = useAS(null);
  const [f, setF] = useAS({ node: '', callsign: '', iax_port: '4569', stats: false, dvbt_audio: false, rx_audio: 'off', rx_allow: '', app_voice: false, radio: 'dvbt', timezone: 'UTC0' });
  const [pw, setPw] = useAS('');
  const [dropPw, setDropPw] = useAS(false);
  const [busy, setBusy] = useAS(false);
  const [msg, setMsg] = useAS(null);
  const load = async () => {
    const j = await aslApi('config');
    setSaved(j);
    setF({ node: j.node, callsign: j.callsign, iax_port: j.iax_port, stats: j.stats, dvbt_audio: j.dvbt_audio, rx_audio: j.rx_audio, rx_allow: j.rx_allow, app_voice: j.app_voice, radio: j.radio, timezone: j.timezone, ...Object.fromEntries(ASL_FM.map((k) => [k, j[k]])) });
    setPw(''); setDropPw(false);
  };
  useAEf(() => { load().catch((e) => setMsg({ bad: true, text: e.message })); }, []);
  const put = (k) => (e) => setF({ ...f, [k]: e.target.value });
  const save = async (e) => {
    e.preventDefault();
    setBusy(true); setMsg(null);
    try {
      const body = { node: f.node.trim(), callsign: f.callsign.trim().toUpperCase(), iax_port: f.iax_port.trim(), stats: f.stats, dvbt_audio: f.dvbt_audio, rx_audio: f.rx_audio, rx_allow: f.rx_allow.trim().toUpperCase(), app_voice: f.app_voice, radio: f.radio, timezone: f.timezone };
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
        <Field label="Radio of the node" hint={f.radio === 'fm' ? 'The board is an FM voice radio for AllStar. DVB-T is off until you change this back.' : 'The board receives and transmits DVB-T, and AllStar can share its sound.'}>
          <Select value={f.radio} onChange={(v) => setF({ ...f, radio: v })} options={[{ v: 'dvbt', l: 'DVB-T' }, { v: 'fm', l: 'FM voice, 70 cm or 2 m' }]} />
        </Field>
        {f.radio === 'fm' ? <AslFmFields f={f} setF={setF} /> : (<>
        <Field label="Talk from a paired app" hint="A program such as WW7ATS on Windows, paired with this board, becomes a microphone and loudspeaker of the node. The radio stays with DVB-T.">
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
            ) : (
              <>
                <div className="ro"><span>Sound on DVB-T</span><b>{sound}</b></div>
                <div className="ro"><span>DVB-T to AllStar</span><b>{toStar}</b></div>
                <div className="ro"><span>Voice of apps</span><b>{apps}</b></div>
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
        {st.running && (fm || st.dvbt_audio || voice.enabled) && <AslTests st={st} fm={fm} busy={busy} act={act} />}
        {fm && <AslLevels fm={fm} />}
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
