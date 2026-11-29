import { useEffect, useRef, useState } from 'react';
import { RefreshCw } from 'lucide-react';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { LampPowerTile } from '@/components/LampPowerTile';
import { PatternPalette } from '@/components/PatternPalette';
import { useConnection } from '@/context/connection';
import { patternLabel } from '@/data/patterns';
import { fallbackNodeLabel, fetchKnownNodes, fmtAddr, MeshNode, sendMeshBrightness, sendMeshCommand } from '@/lib/meshProtocol';
import { Trans, useI18n } from '@/i18n';

const BRIGHTNESS_SEND_INTERVAL_MS = 250;

type MeshLampState = { on: boolean; brightness: number; pattern: number | null };

// There's no state readback over mesh, so each tile shows what was last sent
// from here. Kept at module level (keyed by node address) so it survives
// switching tabs, not just this card's lifetime.
const lastSent = new Map<number, MeshLampState>();

// One mesh lamp: the same tap-to-toggle / drag-for-brightness tile as the
// connected lamp, routed over the mesh ("mesh on|off" / "mesh bri" /
// "mesh cmd ... mode <n>" - see lib/meshProtocol.ts).
function MeshLampTile({ node, sendCmd }: { node: MeshNode; sendCmd: (cmd: string) => Promise<void> }) {
  const { t } = useI18n();
  const [state, setStateRaw] = useState<MeshLampState>(
    () => lastSent.get(node.addr) ?? { on: false, brightness: 50, pattern: null },
  );
  const [paletteOpen, setPaletteOpen] = useState(false);
  const setState = (next: MeshLampState) => {
    lastSent.set(node.addr, next);
    setStateRaw(next);
  };

  // Throttled brightness: at most one send per interval while dragging, and
  // the final value always lands (trailing send).
  const lastSendAt = useRef(0);
  const trailing = useRef<ReturnType<typeof setTimeout> | null>(null);
  useEffect(() => () => {
    if (trailing.current) clearTimeout(trailing.current);
  }, []);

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
    setState({ ...state, on: next });
    sendCmd(`mesh ${next ? 'on' : 'off'} ${fmtAddr(node.addr)}`).catch((e) => console.warn(e));
  };

  // A brightness above 0 also switches the receiving lamp on (src/mesh.cpp's
  // lightness handler), so mirror that here.
  const onBrightness = (pct: number) => {
    setState({ ...state, on: true, brightness: pct });
    sendBrightness(pct);
  };

  const onPattern = (idx: number) => {
    setState({ ...state, on: true, pattern: idx });
    sendMeshCommand(sendCmd, node.addr, `mode ${idx}`).catch((e) => console.warn(e));
  };

  return (
    <>
      <LampPowerTile
        title={node.name || fallbackNodeLabel(node.addr)}
        on={state.on}
        brightness={state.brightness}
        onToggle={onToggle}
        onBrightness={onBrightness}
        patternText={state.pattern === null ? t('btn.meshPickPattern', 'Pattern') : patternLabel(state.pattern)}
        onPatternClick={() => setPaletteOpen(true)}
      />
      <PatternPalette open={paletteOpen} setOpen={setPaletteOpen} onSelect={onPattern} />
    </>
  );
}

// The home screen's lamp control, repeated for every other lamp in this
// lamp's mesh - control the whole mesh from one connection.
//
// The managing lamp keeps the list of mesh lamps and broadcasts it (names
// included) to every member (src/mesh.cpp's rosterTick()), so this works
// from any lamp in the mesh. HomeSection fetches the mesh status group so
// status.meshRole/meshNodeCount are known here.
export function MeshLampsCard() {
  const { status, sendCmd, log } = useConnection();
  const logRef = useRef(log);
  logRef.current = log;

  const [nodes, setNodes] = useState<MeshNode[]>([]);
  const [loading, setLoading] = useState(false);

  const refresh = async () => {
    setLoading(true);
    try {
      setNodes(await fetchKnownNodes(sendCmd, () => logRef.current));
    } catch {
      // Lamp didn't answer in time - keep showing the previous list.
    } finally {
      setLoading(false);
    }
  };

  const isManager = status.meshRole === 'provisioner' && !!status.meshNet;
  const isMember = status.meshRole === 'node';

  useEffect(() => {
    if (isManager || isMember) refresh();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [isManager, isMember, status.meshNodeCount]);

  // A member that hasn't received the list yet has nothing to show or do here.
  if (!isManager && !(isMember && nodes.length > 0)) return null;

  return (
    <Card>
      <CardHeader className="items-start">
        <div>
          <CardTitle><Trans k="title.meshLamps">Other lamps in this mesh</Trans></CardTitle>
          <p className="text-sm text-muted">
            <Trans k="desc.meshLamps">
              Shows what you last set here. Changes made on the lamp itself or from another phone don't appear.
            </Trans>
          </p>
        </div>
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
              <MeshLampTile key={node.addr} node={node} sendCmd={sendCmd} />
            ))}
          </div>
        )}
      </CardContent>
    </Card>
  );
}
