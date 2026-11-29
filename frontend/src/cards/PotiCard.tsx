import { useEffect, useState } from 'react';
import { Link } from '@tanstack/react-router';
import { ArrowRight } from 'lucide-react';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@/components/ui/select';
import { SliderRow } from '@/components/ui/slider-row';
import { useConnection } from '@/context/connection';
import { useSyncedValue } from '@/hooks/useSyncedValue';
import { GestureRow, parseGestureCsv } from '@/lib/gestures';
import { Trans, useI18n } from '@/i18n';

function describeGestureAction(row: GestureRow, t: (k: string, fb: string) => string): string {
  switch (row.action) {
    case 'quick':
      return t('label.actionQuick', 'Cycle quick mode');
    case 'toggle':
      return t('label.actionToggle', 'Toggle on/off');
    case 'on':
      return t('label.actionOn', 'Turn on');
    case 'off':
      return t('label.actionOff', 'Turn off');
    case 'bri':
      return `${t('label.actionBri', 'Set brightness')} ${row.param1}%`;
    case 'mesh_on':
      return t('label.actionMeshOn', 'Mesh: turn on');
    case 'mesh_off':
      return t('label.actionMeshOff', 'Mesh: turn off');
    case 'mesh_toggle':
      return t('label.actionMeshToggle', 'Mesh: toggle on/off');
    case 'mesh_bri':
      return t('label.actionMeshBri', 'Mesh: set brightness');
    default:
      return row.action;
  }
}

export function PotiCard() {
  const { status, sendCmd } = useConnection();
  const { t } = useI18n();
  const [enabled, setEnabled] = useState(true);
  const [mode, setMode] = useState<'brightness' | 'scan'>('brightness');
  const [alpha, editAlpha] = useSyncedValue(status.potiAlpha, {
    tolerance: 0.01,
    send: (v) => sendCmd(`poti alpha ${v.toFixed(2)}`).catch((e) => console.warn(e)),
  });
  const [delta, editDelta] = useSyncedValue(status.potiDelta, {
    tolerance: 0.002,
    send: (v) => sendCmd(`poti delta ${v.toFixed(3)}`).catch((e) => console.warn(e)),
  });
  const [off, editOff] = useSyncedValue(status.potiOff, {
    tolerance: 0.005,
    send: (v) => sendCmd(`poti off ${v.toFixed(3)}`).catch((e) => console.warn(e)),
  });
  const [sample, editSample] = useSyncedValue(status.potiSample, {
    tolerance: 5,
    send: (v) => sendCmd(`poti sample ${Math.round(v)}`).catch((e) => console.warn(e)),
  });
  const [history, setHistory] = useState<number[]>([]);
  const [calMin, setCalMin] = useState(0);
  const [calMax, setCalMax] = useState(1);
  const [invert, setInvert] = useState(false);
  const [potiGestures, setPotiGestures] = useState<GestureRow[]>([]);

  useEffect(() => {
    if (typeof status.potiEnabled === 'boolean') setEnabled(status.potiEnabled);
    if (typeof status.potiMin === 'number') setCalMin(status.potiMin);
    if (typeof status.potiMax === 'number') setCalMax(status.potiMax);
    if (typeof status.potiInvert === 'boolean') setInvert(status.potiInvert);
    if (status.potiMode === 'brightness' || status.potiMode === 'scan') setMode(status.potiMode);
  }, [status.potiEnabled, status.potiMax, status.potiMin, status.potiInvert, status.potiMode]);

  useEffect(() => {
    if (typeof status.potiVal === 'number') {
      const v = Math.min(1, Math.max(0, status.potiVal));
      setHistory((prev) => {
        const next = [...prev, v];
        return next.slice(-120); // keep last ~120 samples
      });
    }
  }, [status.potiVal]);

  useEffect(() => {
    if (status.gestCsv !== undefined) {
      setPotiGestures(parseGestureCsv(status.gestCsv).filter((r) => r.inputKind === 'po'));
    }
  }, [status.gestCsv]);

  const apply = (cmd: string) => sendCmd(cmd).catch((err) => console.warn(err));

  const lastVal = history.length > 0 ? history[history.length - 1] : typeof status.potiVal === 'number' ? status.potiVal : undefined;
  const lastRaw = typeof status.potiRaw === 'number' ? status.potiRaw : undefined;
  const spark = (() => {
    if (history.length === 0) return null;
    const w = 280;
    const h = 90;
    const pad = 10;
    const span = Math.max(1, history.length - 1);
    const pts = history
      .map((v, i) => {
        const x = pad + (i / span) * (w - 2 * pad);
        const y = pad + (1 - v) * (h - 2 * pad);
        return `${x},${y}`;
      })
      .join(' ');
    const offY = off !== undefined ? pad + (1 - Math.min(1, Math.max(0, off))) * (h - 2 * pad) : null;
    const midY = pad + 0.5 * (h - 2 * pad);
    return { w, h, pad, pts, offY, midY };
  })();

  return (
    <Card>
      <CardHeader className="flex items-center justify-between">
        <CardTitle>
          <Trans k="title.poti">Potentiometer</Trans>
        </CardTitle>
        <label className="pill cursor-pointer">
          <input
            type="checkbox"
            className="accent-accent"
            checked={enabled}
            onChange={(e) => {
              const next = e.target.checked;
              setEnabled(next);
              apply(`poti ${next ? 'on' : 'off'}`);
            }}
          />{' '}
          <Trans k="label.enabled">Enabled</Trans>
        </label>
      </CardHeader>
      <CardContent>
        <div>
          <div className="flex items-center justify-between">
            <div>
              <div className="text-sm font-medium">
                <Trans k="label.potiVal">Live value</Trans>
              </div>
              <div className="text-xs text-muted">
                <Trans k="desc.potiVal">Filtered knob position (0..1)</Trans>
              </div>
            </div>
            <div className="text-sm text-muted">
              {typeof lastVal === 'number' ? `${(lastVal * 100).toFixed(1)}%` : '--'}{' '}
              {typeof lastRaw === 'number' ? `(raw ${lastRaw})` : ''}
            </div>
          </div>
          <div className="mt-2 rounded-lg border border-border bg-panel p-3">
            {spark ? (
              <svg viewBox={`0 0 ${spark.w} ${spark.h}`} className="w-full" role="img" aria-label="Poti value">
                <rect
                  x={spark.pad}
                  y={spark.pad}
                  width={spark.w - 2 * spark.pad}
                  height={spark.h - 2 * spark.pad}
                  rx="6"
                  ry="6"
                  fill="rgba(255,255,255,0.02)"
                  stroke="rgba(255,255,255,0.08)"
                />
                <line
                  x1={spark.pad}
                  x2={spark.w - spark.pad}
                  y1={spark.midY}
                  y2={spark.midY}
                  stroke="rgba(255,255,255,0.08)"
                  strokeDasharray="4 4"
                />
                {typeof spark.offY === 'number' && (
                  <line
                    x1={spark.pad}
                    x2={spark.w - spark.pad}
                    y1={spark.offY}
                    y2={spark.offY}
                    stroke="var(--accent-color)"
                    strokeDasharray="6 4"
                    strokeOpacity="0.4"
                  />
                )}
                <polyline
                  points={spark.pts}
                  fill="none"
                  stroke="var(--accent-color)"
                  strokeWidth="2"
                  strokeLinejoin="round"
                  strokeLinecap="round"
                />
              </svg>
            ) : (
              <div className="text-xs text-muted">Waiting for data…</div>
            )}
          </div>
        </div>

        <div className="space-y-2">
          <div className="text-sm font-medium">
            <Trans k="label.potiGestures">Gesture bindings</Trans>
          </div>
          <div className="flex flex-wrap items-center gap-2">
            {potiGestures.length === 0 && (
              <span className="text-xs text-muted">
                <Trans k="label.gestNone">No gestures configured - every input uses its built-in default behavior.</Trans>
              </span>
            )}
            {potiGestures.map((row) => (
              <span key={row.id} className="chip-muted text-xs">
                <Trans k="label.gestSwing">N-swing</Trans> ({row.count}) → {describeGestureAction(row, t)}
              </span>
            ))}
            <Link to="/settings" className="inline-flex items-center gap-1 text-xs text-accent hover:underline">
              <Trans k="btn.editGestures">Edit gestures</Trans> <ArrowRight className="h-3 w-3" />
            </Link>
          </div>
        </div>

        <Card className="p-3">
          <CardTitle className="text-base text-text">
            <Trans k="title.potiCalibration">Hardware calibration</Trans>
          </CardTitle>
          <CardContent className="space-y-3 px-0">
            <SliderRow
              label={<Trans k="label.alpha">Alpha</Trans>}
              description={<Trans k="desc.potiAlpha">Filter strength</Trans>}
              inputProps={{
                min: 0.01,
                max: 1,
                step: 0.01,
                value: alpha ?? 0.25,
              }}
              onInputChange={(val) => {
                if (!Number.isNaN(val)) editAlpha(val);
              }}
              disabled={!enabled}
            />
            <div className="grid grid-cols-1 gap-2 md:grid-cols-2">
              <div>
                <label className="text-sm font-medium">
                  <Trans k="label.potiCalMin">Calib min</Trans>
                </label>
                <div className="flex items-center gap-2 mt-1">
                  <input
                    type="number"
                    step="0.01"
                    min="0"
                    max="1.2"
                    value={calMin}
                    onChange={(e) => setCalMin(Number(e.target.value))}
                    className="w-24 rounded-md border border-border bg-panel px-2 py-1 text-sm"
                  />
                  <button
                    className="rounded-md border border-border px-3 py-1 text-sm hover:border-accent"
                    onClick={() => {
                      const vMin = Math.max(0, Math.min(1.2, calMin));
                      const vMax = Math.min(1.5, Math.max(vMin + 0.05, calMax));
                      setCalMin(vMin);
                      setCalMax(vMax);
                      apply(`poti calib ${vMin.toFixed(3)} ${vMax.toFixed(3)}`);
                    }}
                    disabled={!enabled}
                  >
                    <Trans k="btn.apply">Apply</Trans>
                  </button>
                </div>
              </div>
              <div>
                <label className="text-sm font-medium">
                  <Trans k="label.potiCalMax">Calib max</Trans>
                </label>
                <div className="flex items-center gap-2 mt-1">
                  <input
                    type="number"
                    step="0.01"
                    min="0.05"
                    max="1.5"
                    value={calMax}
                    onChange={(e) => setCalMax(Number(e.target.value))}
                    className="w-24 rounded-md border border-border bg-panel px-2 py-1 text-sm"
                  />
                  <button
                    className="rounded-md border border-border px-3 py-1 text-sm hover:border-accent"
                    onClick={() => {
                      const vMin = Math.max(0, Math.min(1.2, calMin));
                      const vMax = Math.max(vMin + 0.05, Math.min(1.5, calMax));
                      setCalMin(vMin);
                      setCalMax(vMax);
                      apply(`poti calib ${vMin.toFixed(3)} ${vMax.toFixed(3)}`);
                    }}
                    disabled={!enabled}
                  >
                    <Trans k="btn.apply">Apply</Trans>
                  </button>
                </div>
              </div>
            </div>
            <label className="pill cursor-pointer">
              <input
                type="checkbox"
                className="accent-accent"
                checked={invert}
                onChange={(e) => {
                  const next = e.target.checked;
                  setInvert(next);
                  apply(`poti invert ${next ? 'on' : 'off'}`);
                }}
              />{' '}
              <Trans k="label.potiInvert">Invert poti</Trans>
            </label>
            <div>
              <label className="text-sm font-medium">
                <Trans k="label.potiMode">Mode</Trans>
              </label>
              <div className="text-xs text-muted mb-1">
                <Trans k="desc.potiMode">What the knob position controls while the lamp is on</Trans>
              </div>
              <Select
                value={mode}
                onValueChange={(v) => {
                  const next = v === 'scan' ? 'scan' : 'brightness';
                  setMode(next);
                  apply(`poti mode ${next}`);
                }}
              >
                <SelectTrigger>
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="brightness">{t('label.potiModeBrightness', 'Brightness')}</SelectItem>
                  <SelectItem value="scan">{t('label.potiModeScan', 'Scan profiles')}</SelectItem>
                </SelectContent>
              </Select>
            </div>
            <SliderRow
              label={<Trans k="label.delta">Delta</Trans>}
              description={<Trans k="desc.potiDelta">Min. change before updating</Trans>}
              inputProps={{
                min: 0.001,
                max: 0.3,
                step: 0.001,
                value: delta ?? 0.025,
              }}
              onInputChange={(val) => {
                if (!Number.isNaN(val)) editDelta(val);
              }}
              disabled={!enabled}
            />
            <SliderRow
              label={<Trans k="label.offThresh">Off threshold</Trans>}
              description={<Trans k="desc.potiOff">Below this the lamp switches off</Trans>}
              inputProps={{
                min: 0,
                max: 0.4,
                step: 0.005,
                value: off ?? 0.02,
              }}
              onInputChange={(val) => {
                if (!Number.isNaN(val)) editOff(val);
              }}
              disabled={!enabled}
            />
            <SliderRow
              label={<Trans k="label.sampleMs">Sample (ms)</Trans>}
              description={<Trans k="desc.potiSample">Read interval</Trans>}
              inputProps={{
                min: 10,
                max: 2000,
                step: 10,
                value: sample ?? 80,
              }}
              onInputChange={(val) => {
                if (!Number.isNaN(val)) editSample(val);
              }}
              disabled={!enabled}
            />
          </CardContent>
        </Card>
      </CardContent>
    </Card>
  );
}
