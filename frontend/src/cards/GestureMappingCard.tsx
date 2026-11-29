import { ReactNode, useEffect, useMemo, useRef, useState } from 'react';
import { ChevronRight, Minus, Network, Plus, Power, PowerOff, Repeat, Send, Sun, ToggleRight, Trash2 } from 'lucide-react';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { Dialog, DialogContent, DialogHeader, DialogTitle } from '@/components/ui/dialog';
import { Input } from '@/components/ui/input';
import { useConnection } from '@/context/connection';
import { fallbackNodeLabel, fetchKnownNodes, MeshNode } from '@/lib/meshProtocol';
import { ActionKind, defaultRow, GestureKind, GestureRow, InputKind, matchesMeshAddr, parseGestureCsv, serializeRow } from '@/lib/gestures';
import { Trans, useI18n } from '@/i18n';

/** Bluetooth Mesh all-nodes address - every lamp in the mesh, the sender included. */
const MESH_ALL_NODES = 0xffff;

type InputOption = { value: string; label: string; kind: InputKind; index: number };

const isMeshAction = (a: ActionKind) => a.startsWith('mesh_');
// "this lamp" action <-> its mesh counterpart, so switching the target scope
// keeps the chosen verb (toggle stays toggle).
const LOCAL_TO_MESH: Partial<Record<ActionKind, ActionKind>> = { toggle: 'mesh_toggle', on: 'mesh_on', off: 'mesh_off', bri: 'mesh_bri' };
const MESH_TO_LOCAL: Partial<Record<ActionKind, ActionKind>> = { mesh_toggle: 'toggle', mesh_on: 'on', mesh_off: 'off', mesh_bri: 'bri' };

function actionIcon(a: ActionKind) {
  switch (a) {
    case 'toggle':
    case 'mesh_toggle':
      return ToggleRight;
    case 'on':
    case 'mesh_on':
      return Power;
    case 'off':
    case 'mesh_off':
      return PowerOff;
    case 'bri':
    case 'mesh_bri':
      return Sun;
    default:
      return Repeat;
  }
}

function Chip({ active, onClick, children }: { active: boolean; onClick: () => void; children: ReactNode }) {
  return (
    <button
      type="button"
      onClick={onClick}
      className={`inline-flex items-center gap-1.5 rounded-full border px-3 py-1.5 text-sm transition ${
        active ? 'border-accent bg-accent/15 text-accent' : 'border-border/70 bg-white/5 text-muted hover:border-accent/60 hover:text-text'
      }`}
    >
      {children}
    </button>
  );
}

function Section({ title, children }: { title: ReactNode; children: ReactNode }) {
  return (
    <section className="space-y-2.5">
      <h3 className="text-[11px] font-semibold uppercase tracking-wider text-muted">{title}</h3>
      {children}
    </section>
  );
}

function Stepper({ value, min, max, onChange, format }: { value: number; min: number; max: number; onChange: (v: number) => void; format: (v: number) => string }) {
  return (
    <div className="inline-flex items-center rounded-full border border-border/70 bg-white/5">
      <button type="button" className="p-2 text-muted hover:text-accent disabled:opacity-30" disabled={value <= min} onClick={() => onChange(value - 1)}>
        <Minus className="h-4 w-4" />
      </button>
      <span className="min-w-[3.5rem] text-center text-sm font-semibold text-text">{format(value)}</span>
      <button type="button" className="p-2 text-muted hover:text-accent disabled:opacity-30" disabled={value >= max} onClick={() => onChange(value + 1)}>
        <Plus className="h-4 w-4" />
      </button>
    </div>
  );
}

export function GestureMappingCard() {
  const { t } = useI18n();
  const { status, sendCmd, log } = useConnection();
  const [rows, setRows] = useState<GestureRow[]>([]);
  const [meshNodes, setMeshNodes] = useState<MeshNode[]>([]);
  // The binding being edited (a copy - committed on save) and whether it's new.
  const [draft, setDraft] = useState<GestureRow | null>(null);
  const [draftIsNew, setDraftIsNew] = useState(false);
  const logRef = useRef(log);
  logRef.current = log;

  useEffect(() => {
    if (status.gestCsv !== undefined) setRows(parseGestureCsv(status.gestCsv));
  }, [status.gestCsv]);

  // Named lamps for the mesh target chips - every lamp in a mesh gets the
  // list from the managing lamp. Best effort: without it, "All lamps" and a
  // custom address still work.
  useEffect(() => {
    if (status.meshNodeCount === undefined) return;
    fetchKnownNodes(sendCmd, () => logRef.current)
      .then(setMeshNodes)
      .catch(() => undefined);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [status.meshNodeCount]);

  const meshAvailable = !!status.meshRole && status.meshRole !== 'none';

  // Only inputs the firmware's gesture detectors track (ROLE_POWER /
  // ROLE_MODE_NEXT - see inputs.cpp), plus the poti if present.
  const inputOptions = useMemo(() => {
    const opts: InputOption[] = [];
    (status.buttons ?? []).forEach((b, i) => {
      if (b.role !== 'power' && b.role !== 'modenext') return;
      const kind: InputKind = b.type === 'toggle' ? 'sw' : 'bt';
      opts.push({ value: `${kind}-${i}`, label: b.label, kind, index: i });
    });
    if (status.hasPoti) opts.push({ value: 'po-0', label: t('label.poti', 'Poti'), kind: 'po', index: 0 });
    return opts;
  }, [status.buttons, status.hasPoti, t]);

  const inputLabel = (row: GestureRow) =>
    inputOptions.find((o) => o.kind === row.inputKind && (o.kind === 'po' || o.index === row.inputIndex))?.label ??
    (row.inputKind === 'po' ? t('label.poti', 'Poti') : `${t('label.gestInput', 'Input')} ${row.inputIndex + 1}`);

  const gestureKindsFor = (kind: InputKind): GestureKind[] => (kind === 'po' ? ['swing'] : kind === 'bt' ? ['tap', 'lp', 'dl'] : ['tap']);

  // "2× press" / "2× flip" / "2× swing" depending on the input - a toggle
  // switch is flipped, not pressed.
  const countPhrase = (row: GestureRow) => {
    const n = String(row.count);
    if (row.gestureKind === 'swing') return t('label.gestSwingN', '{n}× swing').replace('{n}', n);
    if (row.inputKind === 'sw') return t('label.gestFlipN', '{n}× flip').replace('{n}', n);
    return t('label.gestPressN', '{n}× press').replace('{n}', n);
  };

  const gestureKindLabel = (g: GestureKind) =>
    g === 'lp' ? t('label.gestLongPress', 'Long press') : g === 'dl' ? t('label.gestDoubleLong', 'Double-long') : g === 'swing' ? t('label.gestKindSwing', 'Swing') : t('label.gestKindTap', 'Press');

  const stateOptions = (g: GestureKind) =>
    g === 'swing'
      ? [
          { value: '', label: t('label.gestStateAny', 'Any') },
          { value: 'up', label: t('label.gestSwingUp', 'Up then down') },
          { value: 'dn', label: t('label.gestSwingDown', 'Down then up') },
        ]
      : [
          { value: '', label: t('label.gestStateAny', 'Any') },
          { value: 'on', label: t('label.gestWhenOn', 'If on') },
          { value: 'off', label: t('label.gestWhenOff', 'If off') },
        ];

  const triggerText = (row: GestureRow) => {
    const parts = [inputLabel(row)];
    parts.push(row.gestureKind === 'tap' || row.gestureKind === 'swing' ? countPhrase(row) : gestureKindLabel(row.gestureKind));
    const st = stateOptions(row.gestureKind).find((o) => o.value === row.state && o.value !== '');
    if (st) parts.push(st.label);
    return parts.join(' · ');
  };

  const meshTargetLabel = (param: string) => {
    if (matchesMeshAddr(param, MESH_ALL_NODES)) return t('label.gestMeshAll', 'All lamps');
    const node = meshNodes.find((n) => matchesMeshAddr(param, n.addr));
    if (node) return node.name || fallbackNodeLabel(node.addr);
    return param || '?';
  };

  const verbLabel = (a: ActionKind) => {
    switch (MESH_TO_LOCAL[a] ?? a) {
      case 'toggle':
        return t('label.actionToggle', 'Toggle on/off');
      case 'on':
        return t('label.actionOn', 'Turn on');
      case 'off':
        return t('label.actionOff', 'Turn off');
      case 'bri':
        return t('label.actionBri', 'Set brightness');
      default:
        return t('label.actionQuick', 'Cycle quick mode');
    }
  };

  // List summary: short enough for one line on a phone - "Alle Lampen aus",
  // "Erleuchtung 30 %", "Helligkeit 80 %".
  const actionText = (row: GestureRow) => {
    if (!isMeshAction(row.action)) {
      if (row.action === 'bri') return `${t('label.gestBrightness', 'Brightness')} ${row.param1 || '50'} %`;
      return verbLabel(row.action);
    }
    const target = meshTargetLabel(row.param1);
    switch (row.action) {
      case 'mesh_on':
        return `${target} ${t('label.gestShortOn', 'on')}`;
      case 'mesh_off':
        return `${target} ${t('label.gestShortOff', 'off')}`;
      case 'mesh_toggle':
        return `${target} ${t('label.gestShortToggle', 'toggle')}`;
      default:
        return `${target} ${row.param2 || '50'} %`;
    }
  };

  const persist = (next: GestureRow[]) => {
    setRows(next);
    sendCmd(`gest set ${next.map(serializeRow).join(';')}`).catch((e) => console.warn(e));
  };

  const openNew = () => {
    const first = inputOptions[0];
    const row = defaultRow();
    if (first) {
      row.inputKind = first.kind;
      row.inputIndex = first.index;
      row.gestureKind = gestureKindsFor(first.kind)[0];
    }
    row.count = 2;
    setDraft(row);
    setDraftIsNew(true);
  };

  const openEdit = (row: GestureRow) => {
    setDraft({ ...row });
    setDraftIsNew(false);
  };

  const patch = (p: Partial<GestureRow>) => setDraft((d) => (d ? { ...d, ...p } : d));

  const saveDraft = () => {
    if (!draft) return;
    persist(draftIsNew ? [...rows, draft] : rows.map((r) => (r.id === draft.id ? draft : r)));
    setDraft(null);
  };

  const deleteDraft = () => {
    if (!draft) return;
    if (!draftIsNew) persist(rows.filter((r) => r.id !== draft.id));
    setDraft(null);
  };

  const sendTest = (row: GestureRow) => {
    if (!row.param1) return;
    const cmd =
      row.action === 'mesh_on'
        ? `mesh on ${row.param1}`
        : row.action === 'mesh_off'
          ? `mesh off ${row.param1}`
          : row.action === 'mesh_toggle'
            ? `mesh cmd ${row.param1} toggle`
            : row.action === 'mesh_bri'
              ? `mesh bri ${row.param1} ${row.param2 || '50'}`
              : null;
    if (cmd) sendCmd(cmd).catch((e) => console.warn(e));
  };

  // ---- editor pieces ----
  const renderEditor = (d: GestureRow) => {
    const kinds = gestureKindsFor(d.inputKind);
    const hasCount = d.gestureKind === 'tap' || d.gestureKind === 'swing';
    const mesh = isMeshAction(d.action);
    const meshTargets: MeshNode[] = [{ addr: MESH_ALL_NODES, uuidShort: '', name: '' }, ...meshNodes];
    const customTarget = mesh && !meshTargets.some((n) => matchesMeshAddr(d.param1, n.addr));
    const localVerbs: ActionKind[] = ['toggle', 'on', 'off', 'bri', 'quick'];
    const meshVerbs: ActionKind[] = ['mesh_toggle', 'mesh_on', 'mesh_off', 'mesh_bri'];
    const briKey: 'param1' | 'param2' = d.action === 'mesh_bri' ? 'param2' : 'param1';
    const bri = Math.max(1, Math.min(100, parseInt(d[briKey] || '50', 10) || 50));

    return (
      <div className="space-y-5">
        <Section title={<Trans k="label.gestTrigger">Trigger</Trans>}>
          {inputOptions.length > 1 && (
            <div className="flex flex-wrap gap-2">
              {inputOptions.map((o) => (
                <Chip
                  key={o.value}
                  active={o.kind === d.inputKind && (o.kind === 'po' || o.index === d.inputIndex)}
                  onClick={() => {
                    const ks = gestureKindsFor(o.kind);
                    patch({ inputKind: o.kind, inputIndex: o.index, gestureKind: ks.includes(d.gestureKind) ? d.gestureKind : ks[0], state: '' });
                  }}
                >
                  {o.label}
                </Chip>
              ))}
            </div>
          )}
          {kinds.length > 1 && (
            <div className="flex flex-wrap gap-2">
              {kinds.map((g) => (
                <Chip key={g} active={d.gestureKind === g} onClick={() => patch({ gestureKind: g, state: '' })}>
                  {gestureKindLabel(g)}
                </Chip>
              ))}
            </div>
          )}
          {hasCount && <Stepper value={d.count} min={1} max={9} onChange={(v) => patch({ count: v })} format={() => countPhrase(d)} />}
          {hasCount && (
            <div className="flex flex-wrap items-center gap-2">
              {stateOptions(d.gestureKind).map((o) => (
                <Chip key={o.value || 'any'} active={d.state === o.value} onClick={() => patch({ state: o.value })}>
                  {o.label}
                </Chip>
              ))}
            </div>
          )}
        </Section>

        <Section title={<Trans k="label.gestAction">Action</Trans>}>
          {(meshAvailable || mesh) && (
            <div className="grid grid-cols-2 rounded-xl border border-border/70 bg-white/5 p-1 text-sm">
              {[false, true].map((m) => (
                <button
                  key={String(m)}
                  type="button"
                  onClick={() => {
                    if (m === mesh) return;
                    const action = m ? LOCAL_TO_MESH[d.action] ?? 'mesh_toggle' : MESH_TO_LOCAL[d.action] ?? 'toggle';
                    // Keep the brightness when switching scope (param1 <-> param2).
                    patch(
                      m
                        ? { action, param1: `0x${MESH_ALL_NODES.toString(16)}`, param2: d.action === 'bri' ? d.param1 : '' }
                        : { action, param1: d.action === 'mesh_bri' ? d.param2 : '', param2: '' },
                    );
                  }}
                  className={`flex items-center justify-center gap-1.5 rounded-lg px-3 py-1.5 transition ${
                    m === mesh ? 'bg-accent/15 text-accent' : 'text-muted hover:text-text'
                  }`}
                >
                  {m ? <Network className="h-4 w-4" /> : <Power className="h-4 w-4" />}
                  {m ? t('label.gestOtherLamps', 'Mesh lamps') : t('label.gestThisLamp', 'This lamp')}
                </button>
              ))}
            </div>
          )}

          {mesh && (
            <div className="flex flex-wrap gap-2">
              {meshTargets.map((n) => (
                <Chip key={n.addr} active={matchesMeshAddr(d.param1, n.addr)} onClick={() => patch({ param1: `0x${n.addr.toString(16)}` })}>
                  {n.addr === MESH_ALL_NODES ? t('label.gestMeshAll', 'All lamps') : n.name || fallbackNodeLabel(n.addr)}
                </Chip>
              ))}
              <Chip active={customTarget} onClick={() => patch({ param1: '' })}>
                {t('label.gestMeshCustom', 'Custom address…')}
              </Chip>
              {customTarget && (
                <Input
                  autoFocus
                  placeholder="0xC001"
                  className="w-28"
                  value={d.param1}
                  onChange={(e) => patch({ param1: e.target.value })}
                />
              )}
            </div>
          )}

          <div className="flex flex-wrap gap-2">
            {(mesh ? meshVerbs : localVerbs).map((a) => {
              const Icon = actionIcon(a);
              return (
                <Chip key={a} active={d.action === a} onClick={() => patch({ action: a })}>
                  <Icon className="h-3.5 w-3.5" />
                  {verbLabel(a)}
                </Chip>
              );
            })}
          </div>

          {(d.action === 'bri' || d.action === 'mesh_bri') && (
            <div className="flex items-center gap-3">
              <input
                type="range"
                min={1}
                max={100}
                value={bri}
                onChange={(e) => patch({ [briKey]: e.target.value })}
                className="flex-1 accent-accent"
              />
              <span className="w-12 text-right text-sm font-semibold text-text">{bri} %</span>
            </div>
          )}
        </Section>
      </div>
    );
  };

  return (
    <Card>
      <CardHeader className="items-start">
        <div className="min-w-0">
          <CardTitle>
            <Trans k="title.gestures">Gestures</Trans>
          </CardTitle>
          <p className="text-sm text-muted">
            <Trans k="desc.gestures">Extra actions for presses, flips or knob swings - for this lamp or other lamps in the mesh.</Trans>
          </p>
        </div>
        <Button size="sm" onClick={openNew} title={t('btn.gestAdd', 'Add gesture')} disabled={inputOptions.length === 0}>
          <Plus className="h-4 w-4" />
        </Button>
      </CardHeader>
      <CardContent>
        {rows.length === 0 ? (
          <button
            type="button"
            onClick={openNew}
            disabled={inputOptions.length === 0}
            className="w-full rounded-xl border border-dashed border-border/70 p-4 text-sm text-muted transition hover:border-accent/60 hover:text-text"
          >
            <Trans k="label.gestNone">No gestures yet - every input does what it always does.</Trans>
          </button>
        ) : (
          <ul className="divide-y divide-accent/10 overflow-hidden rounded-xl border border-accent/15">
            {rows.map((row) => {
              const Icon = actionIcon(row.action);
              const mesh = isMeshAction(row.action);
              return (
                <li key={row.id}>
                  <button
                    type="button"
                    onClick={() => openEdit(row)}
                    className="flex w-full items-center gap-3 bg-white/[0.03] px-3 py-2.5 text-left transition hover:bg-accent/5"
                  >
                    <span className={`relative grid h-9 w-9 shrink-0 place-items-center rounded-full ${mesh ? 'bg-accent2/15 text-accent2' : 'bg-accent/15 text-accent'}`}>
                      <Icon className="h-4 w-4" />
                      {mesh && <Network className="absolute -bottom-0.5 -right-0.5 h-3.5 w-3.5 rounded-full bg-panel p-0.5 text-accent2" />}
                    </span>
                    <span className="min-w-0 flex-1">
                      <span className="block truncate text-xs text-muted">{triggerText(row)}</span>
                      <span className="block truncate text-sm font-medium text-text">{actionText(row)}</span>
                    </span>
                    <ChevronRight className="h-4 w-4 shrink-0 text-muted" />
                  </button>
                </li>
              );
            })}
          </ul>
        )}
      </CardContent>

      <Dialog open={!!draft} onOpenChange={(o) => !o && setDraft(null)}>
        {/* Bottom sheet on phones, centered dialog from sm up. */}
        <DialogContent onOpenAutoFocus={(e) => e.preventDefault()} className="max-h-[90vh] overflow-y-auto bottom-0! top-auto! w-full! max-w-none! translate-y-0! rounded-b-none! p-5! sm:bottom-auto! sm:top-1/2! sm:w-[90vw]! sm:max-w-md! sm:-translate-y-1/2! sm:rounded-b-xl!">
          <DialogHeader className="mb-4 pr-6">
            <DialogTitle>{draftIsNew ? t('btn.gestAdd', 'Add gesture') : t('title.gestEdit', 'Edit gesture')}</DialogTitle>
          </DialogHeader>
          {draft && renderEditor(draft)}
          {draft && (
            <div className="mt-6 flex items-center gap-2">
              {!draftIsNew && (
                <Button variant="danger" size="sm" onClick={deleteDraft} title={t('btn.gestRemove', 'Delete')}>
                  <Trash2 className="h-4 w-4" />
                </Button>
              )}
              <div className="flex-1" />
              {isMeshAction(draft.action) && (
                <Button size="sm" onClick={() => sendTest(draft)} disabled={!draft.param1}>
                  <Send className="mr-1 h-4 w-4" />
                  {t('btn.gestSendTest', 'Test')}
                </Button>
              )}
              <Button variant="primary" onClick={saveDraft} disabled={isMeshAction(draft.action) && !draft.param1}>
                <Trans k="btn.save">Save</Trans>
              </Button>
            </div>
          )}
        </DialogContent>
      </Dialog>
    </Card>
  );
}
