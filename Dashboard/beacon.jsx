// beacon.jsx — periodic ID beacon (callsign + location + time)
//
// Front-end for root/beacon.sh, which schedules /usr/bin/tezuka_beacon
// (app/tezuka_beacon). The page edits a draft copy of the retained
// state/beacon/config document and sends it back whole on Save
// (cmd/beacon/config); the daemon persists it in /mnt/jffs2/beacon.json.
// Enable, Run now, per-mode Test and Stop are immediate commands.
//
// Frequency planning mirrors tezuka_beacon's planner so the operator sees
// the LO the AD9363 will be tuned to before transmitting:
//   direct   LO = f - offset
//   doubler  TX1 = LO + a (modulated) and TX2 = LO + b (FPGA DDS tone) are
//            mixed externally; the sum product is RF = 2 LO + a + b
//   xvtr     IF = f - LOx (low side) or LOx - f (high side), LO = IF - offset
const { useState: useBcS, useEffect: useBcE } = React;

const BEACON_MODES = [
  { k: 'cw',   l: 'CW',    sub: 'Morse ID, raised-cosine keying' },
  { k: 'rtty', l: 'RTTY',  sub: 'ITA2 FSK, continuous phase' },
  { k: 'ft8',  l: 'FT8',   sub: '15 s slots, WSJT-X compatible' },
  { k: 'q65',  l: 'Q65',   sub: 'WSJT-X Q65, EME / microwave' },
  { k: 'sstv', l: 'SSTV',  sub: 'ID card image, SSB-style or NBFM' },
  { k: 'fmtv', l: 'FM-TV', sub: 'Wideband FM ATV, ID card test pattern' },
  { k: 'amtv', l: 'AM-TV', sub: 'VSB AM ATV, ID card test pattern' },
];
const BEACON_TV = { fmtv: 1, amtv: 1 };
const BEACON_LO_MIN = 70e6, BEACON_LO_MAX = 6e9;

function beaconPlan(c, k, f) {
  const tv = BEACON_TV[k];
  const a = tv ? 0 : +c.off_a || 0;
  const b = tv ? 0 : +c.off_b || 0;
  if (c.plan === 'doubler') return { lo: (f - a - b) / 2, note: `RF = 2·LO + a + b` };
  let ifq = f;
  if (c.plan === 'xvtr') ifq = c.xvtr_side === 'high' ? c.xvtr_lo - f : f - c.xvtr_lo;
  return { lo: ifq - a, ifq, note: c.plan === 'xvtr' ? `IF ${(ifq / 1e6).toFixed(4)} MHz` : '' };
}

function beaconBand(bands, f) {
  return (bands || []).find((b) => f >= b.lo && f <= b.hi);
}

const fmtMHz = (hz) => (hz / 1e6).toFixed(hz % 1000 ? 6 : 3);

function BeaconFreq({ value, onChange }) {
  const [txt, setTxt] = useBcS(fmtMHz(value));
  useBcE(() => { if (Math.round(parseFloat(txt) * 1e6) !== value) setTxt(fmtMHz(value)); }, [value]);
  const ok = !isNaN(parseFloat(txt));
  return (
    <TextInput value={txt} suffix="MHz" invalid={!ok}
      onChange={(v) => { setTxt(v); const n = parseFloat(v); if (!isNaN(n)) onChange(Math.round(n * 1e6)); }} />
  );
}

function NumIn({ value, onChange, suffix, step }) {
  return (
    <TextInput value={value} suffix={suffix} type="number" step={step}
      onChange={(v) => onChange(v === '' ? '' : parseFloat(v))} />
  );
}

function BeaconModeCard({ k, l, sub, c, m, setM, bands, caps, busy, onTest }) {
  const f = m.freq || 0;
  const band = beaconBand(bands, f);
  const plan = beaconPlan(c, k, f);
  const loBad = plan.lo < BEACON_LO_MIN || plan.lo > BEACON_LO_MAX;
  const set = (key) => (v) => setM({ ...m, [key]: v });
  const textKey = m.lines !== undefined ? 'lines' : 'text';

  return (
    <Card title={l} sub={sub} className="span-6"
      right={<Toggle on={!!m.enabled} onChange={set('enabled')} labels={['OFF', 'IN CYCLE']} />}>
      <div className="form-grid">
        <Field label="Frequency" hint={band ? `${band.name} band` : 'outside the amateur bands for this region'}>
          <BeaconFreq value={f} onChange={set('freq')} />
        </Field>
        <Field label="AD9363 LO" hint={plan.note || (BEACON_TV[k] ? 'carrier on LO' : `baseband ${c.off_a / 1e3} kHz`)}>
          <div className={`mono ${loBad ? 'bad' : ''}`} style={{ padding: '8px 0', color: loBad ? 'var(--c-pink)' : undefined }}>
            {fmtMHz(plan.lo)} MHz{loBad && ' — out of 70 MHz … 6 GHz'}
          </div>
        </Field>

        {k === 'cw' && <>
          <Field label="Speed"><NumIn value={m.wpm} onChange={set('wpm')} suffix="WPM" /></Field>
          <Field label="Carrier tail" hint="long dash after the ID"><NumIn value={m.tail} onChange={set('tail')} suffix="s" /></Field>
        </>}
        {k === 'rtty' && <>
          <Field label="Baud"><Select value={String(m.baud)} onChange={(v) => set('baud')(parseFloat(v))} options={['45.45', '50', '75', '100']} /></Field>
          <Field label="Shift"><Select value={String(m.shift)} onChange={(v) => set('shift')(parseFloat(v))} options={['170', '425', '450', '850']} /></Field>
        </>}
        {(k === 'ft8' || k === 'q65') && (
          <Field label="Audio offset" hint="dial = frequency − offset"><NumIn value={m.audio} onChange={set('audio')} suffix="Hz" /></Field>
        )}
        {k === 'q65' && <>
          <Field label="Period"><Select value={String(m.period)} onChange={(v) => set('period')(parseInt(v))} options={['15', '30', '60', '120', '300']} /></Field>
          <Field label="Submode"><Select value={m.sub} onChange={set('sub')} options={['A', 'B', 'C', 'D', 'E']} /></Field>
        </>}
        {k === 'sstv' && <>
          <Field label="SSTV mode"><Select value={m.sstv} onChange={set('sstv')} options={[{ v: 'm1', l: 'Martin M1' }, { v: 's1', l: 'Scottie S1' }, { v: 'r36', l: 'Robot 36' }]} /></Field>
          <Field label="Modulation"><Select value={m.fm ? 'fm' : 'usb'} onChange={(v) => set('fm')(v === 'fm')} options={[{ v: 'usb', l: 'USB (SSB)' }, { v: 'fm', l: 'NBFM' }]} /></Field>
        </>}
        {BEACON_TV[k] && <>
          <Field label="Standard"><Select value={m.std} onChange={set('std')} options={[{ v: 'pal', l: 'PAL 625/50' }, { v: 'ntsc', l: 'NTSC 525/60' }]} /></Field>
          <Field label="Duration"><NumIn value={m.duration} onChange={set('duration')} suffix="s" /></Field>
          {k === 'fmtv' && <Field label="Deviation"><NumIn value={m.dev / 1e6} step="0.1" onChange={(v) => set('dev')(Math.round(v * 1e6))} suffix="MHz" /></Field>}
          <Field label="Sound subcarrier" hint="0 = none"><NumIn value={m.sound / 1e6} step="0.5" onChange={(v) => set('sound')(Math.round(v * 1e6))} suffix="MHz" /></Field>
        </>}
      </div>
      <div style={{ marginTop: 14 }}>
        <Field label={textKey === 'lines' ? 'Image lines (separate with |)' : 'Message'}
          hint={k === 'ft8' || k === 'q65' ? 'standard message (CQ CALL GRID4) or ≤13 chars free text' : undefined}>
          <TextInput value={m[textKey] || ''} onChange={set(textKey)} />
        </Field>
      </div>
      <div style={{ display: 'flex', gap: 8, marginTop: 14 }}>
        <button className="btn ghost" disabled={busy || !band || loBad || (c.plan === 'doubler' && caps && caps.tx2 === false)}
          onClick={() => onTest(k)} title="Save first — the test uses the saved configuration">Test now</button>
      </div>
    </Card>
  );
}

function BeaconPage({ d }) {
  const bc = d.beacon || {};
  const conf = bc.config;
  const st = bc.status || {};
  const caps = bc.caps;
  const [draft, setDraft] = useBcS(null);
  const [dirty, setDirty] = useBcS(false);

  useBcE(() => { if (conf && !dirty) setDraft(JSON.parse(JSON.stringify(conf))); }, [conf, dirty]);

  if (!draft) {
    return (
      <div className="page"><div className="grid-12">
        <Card title="Beacon" className="span-12">
          <div className="info-note"><Icon name="clock" size={16} />
            <p>Waiting for <span className="mono">state/beacon/config</span> — the beacon service (S98beacon) is not running or MQTT is not connected.</p>
          </div>
        </Card>
      </div></div>
    );
  }

  const c = draft;
  const upd = (key) => (v) => { setDraft({ ...c, [key]: v }); setDirty(true); };
  const setMode = (k) => (m) => { setDraft({ ...c, modes: { ...c.modes, [k]: m } }); setDirty(true); };
  const save = () => { d.publish('beacon/config', JSON.stringify(c)); setDirty(false); };
  const busy = st.state === 'tx';
  const last = st.last || {};
  const tone = { tx: 'warn', waiting: 'ok', disabled: 'neutral', idle: 'neutral' }[st.state] || 'neutral';
  const lastTone = { ok: 'ok', error: 'bad', busy: 'warn', stopped: 'warn' }[last.result] || 'neutral';
  const fmtT = (t) => (t ? new Date(t * 1000).toLocaleTimeString() : '—');
  const noTx2 = c.plan === 'doubler' && caps && caps.tx2 === false;

  return (
    <div className="page">
      <div className="grid-12">
        <Card title="Beacon" sub="Periodic ID with locator and time" className="span-7"
          right={<Toggle on={!!c.enabled} labels={['DISABLED', 'ENABLED']}
            onChange={(v) => { d.publish('beacon/enable', v ? 1 : 0); setDraft({ ...c, enabled: v }); }} />}>
          <div className="kv-grid">
            <div className="kv"><span>State</span><b><Pill tone={tone} dot>{st.state || '—'}{st.mode ? ` · ${st.mode}` : ''}</Pill></b></div>
            <div className="kv"><span>{busy ? 'Transmitting on' : 'Next cycle'}</span>
              <b className="mono">{busy ? `${fmtMHz(st.freq)} MHz` : fmtT(st.next)}</b></div>
            <div className="kv"><span>Last transmission</span>
              <b>{last.result ? <Pill tone={lastTone}>{last.result} · {last.mode} · {fmtT(last.time)}</Pill> : '—'}</b></div>
            <div className="kv"><span>Details</span><b className="mono" style={{ fontSize: 12 }}>{last.msg || '—'}</b></div>
          </div>
          <div style={{ display: 'flex', gap: 8, marginTop: 14, flexWrap: 'wrap' }}>
            <button className="btn primary" onClick={save} disabled={!dirty}>Save configuration</button>
            <button className="btn ghost" onClick={() => { setDirty(false); setDraft(JSON.parse(JSON.stringify(conf))); }} disabled={!dirty}>Revert</button>
            <button className="btn ghost" onClick={() => d.publish('beacon/run', 1)} disabled={busy || dirty}>Run cycle now</button>
            <button className="btn ghost" onClick={() => d.publish('beacon/stop', 1)}>Stop</button>
          </div>
        </Card>

        <Card title="Station" sub="Template fields" className="span-5">
          <div className="form-grid">
            <Field label="Callsign" hint="empty = operator callsign"><TextInput value={c.callsign} onChange={(v) => upd('callsign')(v.toUpperCase())} /></Field>
            <Field label="Locator" hint="empty = operator locator"><TextInput value={c.locator} onChange={upd('locator')} /></Field>
            <Field label="Location source"><Checkbox checked={!!c.use_gps} onChange={upd('use_gps')} label="Use GPS fix when available" /></Field>
            <Field label="IARU region"><Select value={String(c.region)} onChange={(v) => upd('region')(parseInt(v))} options={[{ v: '1', l: 'Region 1' }, { v: '2', l: 'Region 2' }, { v: '3', l: 'Region 3' }]} /></Field>
            <Field label="Interval" hint="cycles start on multiples of the interval (UTC)">
              <Select value={String(c.interval)} onChange={(v) => upd('interval')(parseInt(v))}
                options={[60, 120, 300, 600, 900, 1800, 3600].map((s) => ({ v: String(s), l: s < 3600 ? `${s / 60} min` : '1 hour' }))} />
            </Field>
          </div>
          <p className="field-hint" style={{ marginTop: 10 }}>
            <span className="mono">{'{CALL} {LOC} {GRID4} {LAT} {LON} {TIME} {HHMM} {DATE} {FREQ} {MODE}'}</span>
          </p>
        </Card>

        <Card title="RF path" sub="Direct up to 6 GHz, 10 GHz via doubler mixer or transverter" className="span-12">
          <div className="form-grid" style={{ gridTemplateColumns: 'repeat(4, 1fr)' }}>
            <Field label="Frequency plan">
              <Select value={c.plan} onChange={upd('plan')} options={[
                { v: 'direct', l: 'Direct (70 MHz – 6 GHz)' },
                { v: 'doubler', l: 'Doubler: TX1 × TX2 mixer' },
                { v: 'xvtr', l: 'Transverter (IF)' }]} />
            </Field>
            {c.plan === 'xvtr' && <>
              <Field label="Transverter LO"><BeaconFreq value={c.xvtr_lo} onChange={upd('xvtr_lo')} /></Field>
              <Field label="LO side"><Select value={c.xvtr_side} onChange={upd('xvtr_side')} options={[{ v: 'low', l: 'Low (RF = LO + IF)' }, { v: 'high', l: 'High (RF = LO − IF, inverted)' }]} /></Field>
            </>}
            <Field label="TX1 baseband offset a" hint="keeps LO leakage off the signal"><NumIn value={c.off_a / 1e3} onChange={(v) => upd('off_a')(Math.round(v * 1e3))} suffix="kHz" /></Field>
            {c.plan === 'doubler' && <>
              <Field label="TX2 DDS tone b" hint="FPGA DDS, no DMA"><NumIn value={c.off_b / 1e3} onChange={(v) => upd('off_b')(Math.round(v * 1e3))} suffix="kHz" /></Field>
              <Field label="TX2 DDS level"><Slider value={c.tx2_level} min={0.05} max={1} step={0.05} onChange={upd('tx2_level')} fmt={(v) => v.toFixed(2)} /></Field>
              <Field label="TX2 attenuation"><NumIn value={c.gain2} onChange={upd('gain2')} suffix="dB" /></Field>
            </>}
            <Field label="TX1 attenuation" hint="0 = max, −89 = min"><NumIn value={c.gain} onChange={upd('gain')} suffix="dB" /></Field>
            <Field label="Digital level"><Slider value={c.level} min={0.1} max={1} step={0.05} onChange={upd('level')} fmt={(v) => v.toFixed(2)} /></Field>
          </div>
          {c.plan === 'doubler' && (
            <div className="info-note" style={{ marginTop: 12 }}>
              <Icon name="bolt" size={16} />
              <p>
                Feed TX1 and TX2 into a mixer (RF and LO ports) and keep the <b>sum</b> product with a band-pass filter:
                RF = 2·LO + a + b. Products to filter: 2·LO (leakage × leakage), 2·LO + a, 2·LO + b, and the difference
                product near DC. Example: 10 368.2 MHz → LO {fmtMHz((10368.2e6 - c.off_a - c.off_b) / 2)} MHz.
                Needs the AD9363 in 2T2R mode (<span className="mono">fw_setenv mode 2r2t</span> then reboot).
                {noTx2 && <b style={{ color: 'var(--c-pink)' }}> TX2 is not available on this device right now.</b>}
              </p>
            </div>
          )}
          {caps && (
            <p className="field-hint" style={{ marginTop: 10 }}>
              FPGA: TX2 DDS {caps.tx2 ? 'available' : 'not available'} · TX FIR interpolator ×8 {caps.interp ? 'available (narrowband modes run at 1/8 DMA rate)' : 'not in this bitstream'}
              {caps.rate ? ` · current rate ${(caps.rate / 1e6).toFixed(2)} Msps` : ''}
            </p>
          )}
        </Card>

        {BEACON_MODES.map(({ k, l, sub }) => c.modes && c.modes[k] && (
          <BeaconModeCard key={k} k={k} l={l} sub={sub} c={c} m={c.modes[k]} setM={setMode(k)}
            bands={bc.bands} caps={caps} busy={busy || dirty} onTest={(m) => d.publish('beacon/test', m)} />
        ))}

        <Card title="Bands" sub={`Region ${c.region}`} className="span-12">
          <div style={{ display: 'flex', flexWrap: 'wrap', gap: 8 }}>
            {(bc.bands || []).map((b) => (
              <Pill key={b.name}>{b.name} · {fmtMHz(b.lo)}–{fmtMHz(b.hi)} MHz</Pill>
            ))}
          </div>
        </Card>
      </div>
    </div>
  );
}

Object.assign(window, { BeaconPage });
