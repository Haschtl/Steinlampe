import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { notify as message } from '@/lib/notify';
import { AlarmClock, Bell, LayoutGrid, Nfc, PhoneCall, SquareChevronDown, Workflow } from 'lucide-react';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { Button } from '@/components/ui/button';
import { Collapsible } from '@/components/ui/collapsible';
import { SliderRow } from '@/components/ui/slider-row';
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@/components/ui/select';
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog';
import { Input } from '@/components/ui/input';
import { useI18n } from '@/i18n';
import {
  LampBridge,
  nfcCommandUri,
  type AppEntry,
  type LampBridgeConfig,
  type LampFeatures,
} from '@/lib/lampBridge';

type T = (key: string, fallback?: string) => string;

const NOTIFY_PATTERNS = [
  { value: '', key: 'android.pattern.standard', label: 'Standard' },
  { value: '150', key: 'android.pattern.short', label: 'Short' },
  { value: '120 80 120 80 120 200', key: 'android.pattern.triple', label: 'Triple' },
  { value: '800', key: 'android.pattern.long', label: 'Long' },
];

const NFC_ACTIONS = [
  { cmd: 'toggle', key: 'android.nfc.toggle', label: 'Switch on/off' },
  { cmd: 'on', key: 'android.nfc.on', label: 'On' },
  { cmd: 'off', key: 'android.nfc.off', label: 'Off' },
  ...[1, 2, 3, 4, 5, 6].map((n) => ({ cmd: `profile load ${n}`, key: 'android.nfc.profile', label: `Profile ${n}`, n })),
  { cmd: 'sleep', key: 'android.nfc.sleep', label: 'Fall asleep (slow fade out)' },
] as { cmd: string; key: string; label: string; n?: number }[];

const fmtTime = (ms: number) =>
  new Date(ms).toLocaleString(undefined, { weekday: 'short', hour: '2-digit', minute: '2-digit' });

/**
 * Android app only: per lamp, which of the phone's features may drive it - quick settings
 * tile, blinking on notifications, sunrise before the phone's alarm, Tasker and NFC tags.
 */
export function AndroidFeaturesCard() {
  const { t } = useI18n();
  const [config, setConfig] = useState<LampBridgeConfig | null>(null);
  const [notifyAccess, setNotifyAccess] = useState(true);
  const [alarm, setAlarm] = useState<{ nextAlarm: number | null; exact: boolean; starts: Record<string, number> } | null>(null);
  const [nfc, setNfc] = useState<{ available: boolean; enabled: boolean }>({ available: false, enabled: false });
  const saveTimer = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);

  const reload = useCallback(async () => {
    const [{ config: c }, access, al, nf] = await Promise.all([
      LampBridge.getConfig(),
      LampBridge.notificationAccess(),
      LampBridge.alarmInfo(),
      LampBridge.nfcStatus(),
    ]);
    setConfig(c);
    setNotifyAccess(access.granted);
    setAlarm(al);
    setNfc(nf);
  }, []);

  // Also when coming back from a system settings page the user was sent to.
  useEffect(() => {
    reload().catch((e) => console.warn(e));
    const onVisible = () => document.visibilityState === 'visible' && reload().catch(() => undefined);
    document.addEventListener('visibilitychange', onVisible);
    return () => document.removeEventListener('visibilitychange', onVisible);
  }, [reload]);

  const update = useCallback((id: string, change: (l: LampFeatures) => LampFeatures) => {
    setConfig((prev) => {
      if (!prev) return prev;
      const lamps = { ...prev.lamps, [id]: change({ ...prev.lamps[id] }) };
      // A tile slot belongs to one lamp only.
      const slot = lamps[id].tile;
      if (slot) for (const other of Object.keys(lamps)) if (other !== id && lamps[other].tile === slot) lamps[other] = { ...lamps[other], tile: 0 };
      const next = { ...prev, lamps };
      clearTimeout(saveTimer.current);
      saveTimer.current = setTimeout(() => {
        LampBridge.setConfig({ config: next })
          .then(() => LampBridge.alarmInfo().then(setAlarm))
          .catch((e) => {
            console.warn(e);
            message.failed(t('android.saveFailed', "Couldn't save the setting."));
          });
      }, 300);
      return next;
    });
  }, []);

  const ids = config ? Object.keys(config.lamps) : [];
  const anyNotify = ids.some((id) => config?.lamps[id].notify?.enabled);
  const anyOnAir = ids.some((id) => config?.lamps[id].onAir);
  const anyWake = ids.some((id) => config?.lamps[id].wake?.enabled);

  return (
    <Card>
      <CardHeader>
        <CardTitle>{t('android.title', 'Phone features')}</CardTitle>
      </CardHeader>
      <CardContent className="space-y-3 text-sm">
        {!config ? null : ids.length === 0 ? (
          <p className="text-muted">{t('android.noLamps', 'Connect to a lamp once - then you can choose here what your phone may do with it.')}</p>
        ) : (
          <>
            {(anyNotify || anyOnAir) && !notifyAccess && (
              <PermissionRow
                text={
                  anyNotify
                    ? t('android.notifyAccessMissing', 'To blink on notifications, the app needs access to your notifications.')
                    : t('android.onAirAccessMissing', 'To notice calls while the app is closed, it needs access to your notifications.')
                }
                action={t('android.allow', 'Allow')}
                onClick={() => LampBridge.openNotificationAccess()}
              />
            )}
            {anyWake && alarm && !alarm.exact && (
              <PermissionRow
                text={t('android.exactMissing', 'Allow "Alarms & reminders" so the sunrise starts on the minute, not just roughly.')}
                action={t('android.allow', 'Allow')}
                onClick={() => LampBridge.openExactAlarmSettings()}
              />
            )}
            {ids.map((id) => (
              <LampPanel
                key={id}
                id={id}
                lamp={config.lamps[id]}
                defaultOpen={ids.length === 1}
                alarm={alarm}
                nfc={nfc}
                update={update}
                t={t}
              />
            ))}
          </>
        )}
        <Collapsible title={t('android.howTo', 'Widgets, tiles and Tasker')}>
          <div className="space-y-2 px-3 pb-3 text-xs text-muted">
            <p>
              <b className="text-text">{t('android.howWidgetTitle', 'Widget')}:</b>{' '}
              {t('android.howWidget', 'Long-press an empty spot on the home screen, choose Widgets, then Quarzlampe. You pick the lamp when placing it.')}
            </p>
            <p>
              <b className="text-text">{t('android.howTileTitle', 'Tile')}:</b>{' '}
              {t('android.howTile', 'Assign a tile above, then pull down quick settings fully, tap the pencil and drag "Lamp 1" (2, 3) in.')}
            </p>
            <p>
              <b className="text-text">Tasker:</b>{' '}
              {t('android.howTasker', 'Task → System → Send Intent. Action: de.kellerbase.quarzlampe.COMMAND, Extra: command:on (or toggle, bri 40, profile load 2, sleep 15, wake 600 …), optionally a second extra lamp:<name of the lamp>, Target: Broadcast Receiver. Only lamps with "Tasker & NFC" switched on react.')}
            </p>
          </div>
        </Collapsible>
      </CardContent>
    </Card>
  );
}

function PermissionRow({ text, action, onClick }: { text: string; action: string; onClick: () => void }) {
  return (
    <div className="flex items-center justify-between gap-3 rounded-lg border border-amber-400/40 bg-amber-400/10 px-3 py-2">
      <span className="text-xs">{text}</span>
      <Button size="sm" variant="primary" onClick={onClick}>
        {action}
      </Button>
    </div>
  );
}

function Toggle({ checked, onChange, icon: Icon, label }: { checked: boolean; onChange: (v: boolean) => void; icon: typeof Bell; label: string }) {
  return (
    <label className="flex cursor-pointer items-center gap-2 py-1">
      <input type="checkbox" className="accent-accent" checked={checked} onChange={(e) => onChange(e.target.checked)} />
      <Icon className="h-4 w-4 text-muted" />
      <span>{label}</span>
    </label>
  );
}

function LampPanel({
  id,
  lamp,
  defaultOpen,
  alarm,
  nfc,
  update,
  t,
}: {
  id: string;
  lamp: LampFeatures;
  defaultOpen: boolean;
  alarm: { nextAlarm: number | null; starts: Record<string, number> } | null;
  nfc: { available: boolean; enabled: boolean };
  update: (id: string, change: (l: LampFeatures) => LampFeatures) => void;
  t: T;
}) {
  const notify = lamp.notify ?? { enabled: false, apps: [], pattern: '' };
  const wake = lamp.wake ?? { enabled: false, leadMin: 20, bri: 100 };
  const [appsOpen, setAppsOpen] = useState(false);
  const [nfcOpen, setNfcOpen] = useState(false);

  const active = [
    lamp.tile ? LayoutGrid : null,
    notify.enabled ? Bell : null,
    lamp.onAir ? PhoneCall : null,
    wake.enabled ? AlarmClock : null,
    lamp.automation ? Workflow : null,
  ].filter(Boolean) as (typeof Bell)[];

  const tryCmd = (command: string) =>
    LampBridge.test({ id, command }).catch((e) => message.failed(e instanceof Error ? e.message : String(e)));

  return (
    <Collapsible
      defaultOpen={defaultOpen}
      title={<span className="font-semibold text-text">{lamp.name}</span>}
      headerRight={
        <span className="flex gap-1 text-accent">
          {active.map((I, i) => (
            <I key={i} className="h-4 w-4" />
          ))}
        </span>
      }
    >
      <div className="space-y-3 px-3 pb-3">
        {/* Quick settings tile */}
        <div className="flex items-center justify-between gap-2">
          <span className="flex min-w-0 items-center gap-2">
            <SquareChevronDown className="h-4 w-4 shrink-0 text-muted" />
            {t('android.tile', 'Quick settings tile')}
          </span>
          <Select value={String(lamp.tile ?? 0)} onValueChange={(v) => update(id, (l) => ({ ...l, tile: Number(v) }))}>
            <SelectTrigger className="w-28! shrink-0">
              <SelectValue />
            </SelectTrigger>
            <SelectContent>
              <SelectItem value="0">{t('android.tileNone', 'None')}</SelectItem>
              {[1, 2, 3].map((n) => (
                <SelectItem key={n} value={String(n)}>
                  {t('android.tileSlot', 'Lamp {n}').replace('{n}', String(n))}
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
        </div>

        {/* Notifications */}
        <div className="space-y-2">
          <Toggle
            icon={Bell}
            label={t('android.notify', 'Blink on notifications')}
            checked={notify.enabled}
            onChange={(v) => update(id, (l) => ({ ...l, notify: { ...notify, enabled: v } }))}
          />
          {notify.enabled && (
            <div className="flex flex-wrap items-center gap-2 pl-6">
              <Button size="sm" onClick={() => setAppsOpen(true)}>
                {notify.apps.length
                  ? t('android.appsChosen', '{n} apps').replace('{n}', String(notify.apps.length))
                  : t('android.chooseApps', 'Choose apps')}
              </Button>
              <Select value={notify.pattern || 'std'} onValueChange={(v) => update(id, (l) => ({ ...l, notify: { ...notify, pattern: v === 'std' ? '' : v } }))}>
                <SelectTrigger className="w-32!">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  {NOTIFY_PATTERNS.map((p) => (
                    <SelectItem key={p.key} value={p.value || 'std'}>
                      {t(p.key, p.label)}
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
              <Button size="sm" variant="ghost" onClick={() => tryCmd(notify.pattern ? `notify ${notify.pattern}` : 'notify')}>
                {t('android.try', 'Try')}
              </Button>
            </div>
          )}
          <AppPickerDialog
            open={appsOpen}
            onOpenChange={setAppsOpen}
            selected={notify.apps}
            onChange={(apps) => update(id, (l) => ({ ...l, notify: { ...notify, apps } }))}
            t={t}
          />
        </div>

        {/* On-Air */}
        <div>
          <Toggle
            icon={PhoneCall}
            label={t('android.onAir', 'On-Air during calls')}
            checked={!!lamp.onAir}
            onChange={(v) => update(id, (l) => ({ ...l, onAir: v }))}
          />
          <p className="pl-6 text-xs text-muted">
            {t('android.onAirHint', 'On while you are on a call - phone, WhatsApp, Signal, Teams, Zoom & co. - and off again afterwards.')}
          </p>
        </div>

        {/* Alarm sync */}
        <div className="space-y-2">
          <Toggle
            icon={AlarmClock}
            label={t('android.wake', 'Wake up with the phone alarm')}
            checked={wake.enabled}
            onChange={(v) => update(id, (l) => ({ ...l, wake: { ...wake, enabled: v } }))}
          />
          {wake.enabled && (
            <div className="space-y-2 pl-6">
              <SliderRow
                label={t('android.wakeLead', 'Sunrise length')}
                valueLabel={`${wake.leadMin} min`}
                inputProps={{ min: 5, max: 60, step: 5, value: wake.leadMin }}
                onInputChange={(v) => update(id, (l) => ({ ...l, wake: { ...wake, leadMin: v } }))}
              />
              <SliderRow
                label={t('android.wakeBri', 'Brightness at the alarm')}
                valueLabel={`${wake.bri || 100} %`}
                inputProps={{ min: 10, max: 100, step: 5, value: wake.bri || 100 }}
                onInputChange={(v) => update(id, (l) => ({ ...l, wake: { ...wake, bri: v } }))}
              />
              <p className="text-xs text-muted">
                {alarm?.nextAlarm
                  ? t('android.wakeNext', 'Next alarm {alarm} - the lamp starts at {start}.')
                      .replace('{alarm}', fmtTime(alarm.nextAlarm))
                      .replace('{start}', alarm.starts[id] ? fmtTime(alarm.starts[id]) : '–')
                  : t('android.wakeNone', 'No alarm set on the phone right now.')}
              </p>
            </div>
          )}
        </div>

        {/* Tasker & NFC */}
        <div className="space-y-2">
          <Toggle
            icon={Workflow}
            label={t('android.automation', 'Tasker & NFC tags')}
            checked={!!lamp.automation}
            onChange={(v) => update(id, (l) => ({ ...l, automation: v }))}
          />
          {lamp.automation && nfc.available && (
            <div className="pl-6">
              <Button size="sm" onClick={() => (nfc.enabled ? setNfcOpen(true) : LampBridge.openNfcSettings())}>
                <Nfc className="mr-1 h-4 w-4" />
                {nfc.enabled ? t('android.nfcWrite', 'Write NFC tag') : t('android.nfcOff', 'Turn on NFC')}
              </Button>
            </div>
          )}
          <NfcWriteDialog open={nfcOpen} onOpenChange={setNfcOpen} lampId={id} lampName={lamp.name} t={t} />
        </div>
      </div>
    </Collapsible>
  );
}

let appsCache: AppEntry[] | null = null;

function AppPickerDialog({
  open,
  onOpenChange,
  selected,
  onChange,
  t,
}: {
  open: boolean;
  onOpenChange: (v: boolean) => void;
  selected: string[];
  onChange: (apps: string[]) => void;
  t: T;
}) {
  const [apps, setApps] = useState<AppEntry[] | null>(appsCache);
  const [query, setQuery] = useState('');
  useEffect(() => {
    if (!open || apps) return;
    LampBridge.listApps()
      .then(({ apps: a }) => {
        appsCache = a;
        setApps(a);
      })
      .catch((e) => {
        console.warn(e);
        message.failed(t('android.appsFailed', "Couldn't load the list of apps."));
      });
  }, [open, apps]); // eslint-disable-line react-hooks/exhaustive-deps

  // Chosen apps first, so they're easy to review and remove.
  const shown = useMemo(() => {
    const q = query.trim().toLowerCase();
    const list = (apps ?? []).filter((a) => !q || a.label.toLowerCase().includes(q));
    return [...list.filter((a) => selected.includes(a.pkg)), ...list.filter((a) => !selected.includes(a.pkg))];
  }, [apps, query, selected]);

  const toggle = (pkg: string) => onChange(selected.includes(pkg) ? selected.filter((p) => p !== pkg) : [...selected, pkg]);

  return (
    <Dialog open={open} onOpenChange={onOpenChange}>
      <DialogContent className="max-h-[85vh] flex flex-col">
        <DialogHeader>
          <DialogTitle>{t('android.chooseAppsTitle', 'Which apps make the lamp blink?')}</DialogTitle>
        </DialogHeader>
        <Input placeholder={t('android.search', 'Search')} value={query} onChange={(e) => setQuery(e.target.value)} />
        <div className="min-h-0 flex-1 overflow-y-auto">
          {!apps ? (
            <p className="p-3 text-sm text-muted">{t('android.loading', 'Loading…')}</p>
          ) : (
            shown.map((a) => (
              <label key={a.pkg} className="flex cursor-pointer items-center gap-3 rounded-md px-2 py-1.5 hover:bg-panel">
                <input type="checkbox" className="accent-accent" checked={selected.includes(a.pkg)} onChange={() => toggle(a.pkg)} />
                {a.icon ? <img src={a.icon} alt="" className="h-7 w-7" /> : <span className="h-7 w-7" />}
                <span className="truncate text-sm">{a.label}</span>
              </label>
            ))
          )}
        </div>
        <DialogFooter>
          <Button variant="primary" onClick={() => onOpenChange(false)}>
            {t('android.done', 'Done')}
          </Button>
        </DialogFooter>
      </DialogContent>
    </Dialog>
  );
}

function NfcWriteDialog({
  open,
  onOpenChange,
  lampId,
  lampName,
  t,
}: {
  open: boolean;
  onOpenChange: (v: boolean) => void;
  lampId: string;
  lampName: string;
  t: T;
}) {
  const [cmd, setCmd] = useState('toggle');
  const [waiting, setWaiting] = useState(false);
  const [error, setError] = useState<string | null>(null);

  useEffect(() => {
    if (!waiting) return;
    const sub = LampBridge.addListener('nfcError', (e) => setError(e.error));
    return () => {
      sub.then((s) => s.remove());
    };
  }, [waiting]);

  const start = () => {
    setWaiting(true);
    setError(null);
    LampBridge.writeNfcTag({ uri: nfcCommandUri(cmd, lampId) })
      .then(() => {
        message.done(t('android.nfcDone', 'Tag written - hold the phone to it to use it.'));
        onOpenChange(false);
      })
      .catch((e) => {
        if ((e as { code?: string })?.code !== 'CANCELLED') setError(e instanceof Error ? e.message : String(e));
      })
      .finally(() => setWaiting(false));
  };

  const close = (v: boolean) => {
    if (!v && waiting) LampBridge.cancelNfcWrite().catch(() => undefined);
    onOpenChange(v);
  };

  return (
    <Dialog open={open} onOpenChange={close}>
      <DialogContent>
        <DialogHeader>
          <DialogTitle>{t('android.nfcTitle', 'NFC tag for {lamp}').replace('{lamp}', lampName)}</DialogTitle>
          <DialogDescription>
            {waiting
              ? t('android.nfcHold', 'Now hold the tag to the back of the phone…')
              : t('android.nfcDesc', 'Choose what happens when the phone touches the tag.')}
          </DialogDescription>
        </DialogHeader>
        {error && <p className="text-sm text-red-400">{error}</p>}
        {!waiting && (
          <Select value={cmd} onValueChange={setCmd}>
            <SelectTrigger>
              <SelectValue />
            </SelectTrigger>
            <SelectContent>
              {NFC_ACTIONS.map((a) => (
                <SelectItem key={a.cmd} value={a.cmd}>
                  {a.n ? t(a.key, 'Profile {n}').replace('{n}', String(a.n)) : t(a.key, a.label)}
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
        )}
        <DialogFooter>
          <Button onClick={() => close(false)}>{t('android.cancel', 'Cancel')}</Button>
          {!waiting && (
            <Button variant="primary" onClick={start}>
              {t('android.nfcStart', 'Write')}
            </Button>
          )}
        </DialogFooter>
      </DialogContent>
    </Dialog>
  );
}
