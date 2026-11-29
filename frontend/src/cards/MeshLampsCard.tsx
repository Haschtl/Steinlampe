import { useCallback, useEffect, useRef, useState } from 'react';
import { RefreshCw } from 'lucide-react';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { LampPowerTile } from '@/components/LampPowerTile';
import { PatternPalette } from '@/components/PatternPalette';
import { useConnection } from '@/context/connection';
import { patternLabel } from '@/data/patterns';
import {
  fallbackNodeLabel,
  fetchKnownNodes,
  fetchMeshLampStates,
  fmtAddr,
  MeshLampState,
  MeshNode,
  sendMeshBrightness,
  sendMeshCommand,
} from '@/lib/meshProtocol';
import { Trans, useI18n } from '@/i18n';

const BRIGHTNESS_SEND_INTERVAL_MS = 250;
const POLL_INTERVAL_MS = 15000;
// After a change from here, ask again once the lamp has applied it.
const REFRESH_AFTER_ACTION_MS = 1500;
// While the user is dragging/tapping, a poll result mustn't yank the tile back.
const LOCAL_EDIT_HOLD_MS = 3000;

type TileState = { on: boolean; brightness: number; pattern: number | null; patternName: string };

const fromRemote = (r: MeshLampState): TileState => ({
  on: r.on,
  brightness: r.brightness,
  pattern: r.pattern || null,
  patternName: r.patternName,
});

// One mesh lamp: the same tap-to-toggle / drag-for-brightness tile as the
// connected lamp, routed over the mesh ("mesh on|off" / "mesh bri" /
// "mesh cmd ... mode <n>"). Shows the lamp's real state (asked over the mesh
// with "status brief"), optimistic while the user is changing it.
function MeshLampTile({
  node,
  remote,
  unreachable,
  sendCmd,
  onChanged,
}: {
  node: MeshNode;
  remote?: MeshLampState;
  unreachable: boolean;
  sendCmd: (cmd: string) => Promise<void>;
  onChanged: () => void;
}) {
  const { t } = useI18n();
  const [state, setState] = useState<TileState>(() =>
    remote ? fromRemote(remote) : { on: false, brightness: 50, pattern: null, patternName: '' },
  );
  const [paletteOpen, setPaletteOpen] = useState(false);
  const lastLocalEdit = useRef(0);

  useEffect(() => {
    if (remote && Date.now() - lastLocalEdit.current > LOCAL_EDIT_HOLD_MS) setState(fromRemote(remote));
  }, [remote]);

  const edit = (next: TileState) => {
    lastLocalEdit.current = Date.now();
    setState(next);
    onChanged();
  };

  // Throttled brightness: at most one send per interval while dragging, and
  // the final value always lands (trailing send).
  const lastSendAt = useRef(0);
  const trailing = useRef<ReturnType<typeof setTimeout> | null>(null);
  useEffect(
    () => () => {
      if (trailing.current) clearTimeout(trailing.current);
    },
    [],
  );

  const sendBrightness = (pct: number) => {
    if (trailing.current) clearTimeout(trailing.current);
    const send = () => {
      lastSendAt.current = Date.now();
      sendMeshBrightness(sendCmd, node.addr, pct).catch((e) => console.warn(e));
    };
    const wait = BRIGHTNESS_SEND_INTERVAL_MS - (Date.now() - lastSendAt.current);
    if (wait <= 0) send();
    else trailing.current = setTimeout(send, wait);
  };

  const onToggle = (next: boolean) => {
    edit({ ...state, on: next });
    sendCmd(`mesh ${next ? 'on' : 'off'} ${fmtAddr(node.addr)}`).catch((e) => console.warn(e));
  };

  // A brightness above 0 also switches the receiving lamp on (src/mesh.cpp's
  // lightness handler), so mirror that here.
  const onBrightness = (pct: number) => {
    edit({ ...state, on: true, brightness: pct });
    sendBrightness(pct);
  };

  const onPattern = (idx: number) => {
    edit({ ...state, pattern: idx, patternName: '' });
    sendMeshCommand(sendCmd, node.addr, `mode ${idx}`).catch((e) => console.warn(e));
  };

  const name = node.name || fallbackNodeLabel(node.addr);
  return (
    <div className={unreachable ? 'opacity-60' : undefined}>
      <LampPowerTile
        title={unreachable ? `${name} · ${t('label.meshLampNoAnswer', 'no answer')}` : name}
        on={state.on}
        brightness={state.brightness}
        onToggle={onToggle}
        onBrightness={onBrightness}
        patternText={state.pattern === null ? t('btn.meshPickPattern', 'Pattern') : patternLabel(state.pattern, state.patternName || undefined)}
        onPatternClick={() => setPaletteOpen(true)}
      />
      <PatternPalette open={paletteOpen} setOpen={setPaletteOpen} onSelect={onPattern} />
    </div>
  );
}

// The home screen's lamp control, repeated for every other lamp in this
// lamp's mesh - control the whole mesh from one connection.
//
// The managing lamp keeps the list of mesh lamps and broadcasts it (names
// included) to every member (src/mesh.cpp's rosterTick()), so this works
// from any lamp in the mesh. HomeSection fetches the mesh status group so
// status.meshRole/meshNodeCount are known here. States come from one
// "mesh ask 0xffff status brief" - every lamp answers for itself.
export function MeshLampsCard() {
  const { status, sendCmd, log } = useConnection();
  const logRef = useRef(log);
  logRef.current = log;

  const [nodes, setNodes] = useState<MeshNode[]>([]);
  const [states, setStates] = useState<Map<number, MeshLampState>>(new Map());
  const [polledOnce, setPolledOnce] = useState(false);
  const [loading, setLoading] = useState(false);
  const polling = useRef(false);
  const actionTimer = useRef<ReturnType<typeof setTimeout> | null>(null);

  const pollStates = useCallback(async () => {
    if (polling.current) return;
    polling.current = true;
    try {
      setStates(await fetchMeshLampStates(sendCmd, () => logRef.current));
      setPolledOnce(true);
    } catch {
      // Ask couldn't be sent - keep the previous states.
    } finally {
      polling.current = false;
    }
  }, [sendCmd]);

  const refresh = async () => {
    setLoading(true);
    try {
      setNodes(await fetchKnownNodes(sendCmd, () => logRef.current));
    } catch {
      // Lamp didn't answer in time - keep showing the previous list.
    }
    await pollStates();
    setLoading(false);
  };

  const isManager = status.meshRole === 'provisioner' && !!status.meshNet;
  const isMember = status.meshRole === 'node';
  const visible = isManager || (isMember && nodes.length > 0);

  useEffect(() => {
    if (isManager || isMember) refresh();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [isManager, isMember, status.meshNodeCount]);

  useEffect(() => {
    if (!visible || nodes.length === 0) return;
    const id = setInterval(() => {
      if (document.visibilityState === 'visible') pollStates();
    }, POLL_INTERVAL_MS);
    return () => clearInterval(id);
  }, [visible, nodes.length, pollStates]);

  useEffect(
    () => () => {
      if (actionTimer.current) clearTimeout(actionTimer.current);
    },
    [],
  );

  const onTileChanged = () => {
    if (actionTimer.current) clearTimeout(actionTimer.current);
    actionTimer.current = setTimeout(pollStates, REFRESH_AFTER_ACTION_MS);
  };

  // A member that hasn't received the list yet has nothing to show or do here.
  if (!visible) return null;

  return (
    <Card>
      <CardHeader className="items-start">
        <CardTitle>
          <Trans k="title.meshLamps">Other lamps in this mesh</Trans>
        </CardTitle>
        <Button variant="ghost" size="sm" onClick={refresh} disabled={loading}>
          <RefreshCw className={`h-4 w-4 ${loading ? 'animate-spin' : ''}`} />
        </Button>
      </CardHeader>
      <CardContent>
        {nodes.length === 0 ? (
          <p className="text-sm text-muted">
            <Trans k="label.meshLampsEmpty">No other lamps in this mesh yet - add them in Settings under Mesh network.</Trans>
          </p>
        ) : (
          <div className="space-y-3">
            {nodes.map((node) => (
              <MeshLampTile
                key={node.addr}
                node={node}
                remote={states.get(node.addr)}
                unreachable={polledOnce && !states.has(node.addr)}
                sendCmd={sendCmd}
                onChanged={onTileChanged}
              />
            ))}
          </div>
        )}
      </CardContent>
    </Card>
  );
}
