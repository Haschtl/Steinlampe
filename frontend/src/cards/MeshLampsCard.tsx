import { useEffect, useRef, useState } from 'react';
import { Palette, RefreshCw } from 'lucide-react';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { SliderRow } from '@/components/ui/slider-row';
import { PatternPalette } from '@/components/PatternPalette';
import { useConnection } from '@/context/connection';
import { fallbackNodeLabel, fetchKnownNodes, MeshNode, sendMeshBrightness, sendMeshCommand } from '@/lib/meshProtocol';
import { Trans, useI18n } from '@/i18n';

const BRIGHTNESS_SEND_DEBOUNCE_MS = 250;

// One lamp's mini control row: a brightness slider + a pattern picker,
// talking to that lamp over the mesh ("mesh bri"/"mesh cmd" - see
// lib/meshProtocol.ts) instead of the normal direct-connection sendCmd. Each
// row owns its own local pct/pattern state - there is no status readback
// over mesh (see MeshLampsCard's own comment), so this is what was last
// sent, not a live echo of that lamp's real state.
function MeshLampRow({ node, sendCmd }: { node: MeshNode; sendCmd: (cmd: string) => Promise<void> }) {
  const { t } = useI18n();
  const [pct, setPct] = useState(50);
  const [patternOpen, setPatternOpen] = useState(false);
  const [patternIdx, setPatternIdx] = useState<number | null>(null);
  const debounceRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  const onBrightnessChange = (val: number) => {
    setPct(val);
    if (debounceRef.current) clearTimeout(debounceRef.current);
    debounceRef.current = setTimeout(() => {
      sendMeshBrightness(sendCmd, node.addr, val).catch(() => undefined);
    }, BRIGHTNESS_SEND_DEBOUNCE_MS);
  };

  const onPatternPick = (idx: number) => {
    setPatternIdx(idx);
    sendMeshCommand(sendCmd, node.addr, `mode ${idx}`).catch(() => undefined);
  };

  return (
    <div className="space-y-2 rounded-lg border border-border p-3">
      <div className="flex items-center justify-between gap-2">
        <div className="min-w-0">
          <div className="truncate text-sm font-medium">{node.name || fallbackNodeLabel(node.addr)}</div>
          <div className="truncate text-xs text-muted">{`0x${node.addr.toString(16)}`}</div>
        </div>
        <Button variant="ghost" size="sm" onClick={() => setPatternOpen(true)}>
          <Palette className="h-4 w-4" />
          {' '}{patternIdx === null ? t('btn.meshPickPattern', 'Pattern') : `#${patternIdx}`}
        </Button>
      </div>
      <SliderRow
        valueLabel={`${pct}%`}
        inputProps={{ min: 0, max: 100, value: pct }}
        onInputChange={onBrightnessChange}
      />
      <PatternPalette
        open={patternOpen}
        setOpen={setPatternOpen}
        multi
        selected={patternIdx === null ? [] : [patternIdx]}
        onToggle={(idx) => {
          onPatternPick(idx);
          setPatternOpen(false);
        }}
      />
    </div>
  );
}

// Duplicates the home screen's pattern+brightness control for every other
// lamp known to be in this lamp's mesh - lets you control the whole mesh
// from the one connection instead of walking over to each lamp. Reuses the
// exact same "known nodes" plumbing MeshProvisioningCard/GestureMappingCard
// already use (lib/meshProtocol.ts's fetchKnownNodes()).
//
// Only renders for a Provisioner connection: `knownNodes[]` lives entirely on
// the self-provisioning Provisioner lamp (src/mesh.cpp) - a lamp that was
// itself provisioned has no roster of its mesh siblings at all, so showing
// this card there would just be permanently empty.
export function MeshLampsCard() {
  const { t } = useI18n();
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

  useEffect(() => {
    if (status.meshRole === 'provisioner') refresh();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [status.meshRole, status.meshNodeCount]);

  if (status.meshRole !== 'provisioner' || !status.meshNet) return null;

  return (
    <Card>
      <CardHeader className="items-start">
        <div>
          <CardTitle><Trans k="title.meshLamps">Other lamps in this mesh</Trans></CardTitle>
          <p className="text-sm text-muted">
            <Trans k="desc.meshLamps">
              Sends settings to every lamp below, but doesn't show their real current state back - there's no status
              readback over mesh yet.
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
            <Trans k="label.meshLampsEmpty">No other lamps in this mesh yet - add some from the Mesh Network card.</Trans>
          </p>
        ) : (
          <div className="space-y-2">
            {nodes.map((node) => (
              <MeshLampRow key={node.addr} node={node} sendCmd={sendCmd} />
            ))}
          </div>
        )}
      </CardContent>
    </Card>
  );
}
