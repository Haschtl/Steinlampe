import { useEffect, useRef, useState } from 'react';
import { AlertTriangle, CheckCircle2, Download, RefreshCw } from 'lucide-react';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog';
import { useConnection } from '@/context/connection';
import { compareVersions, createLineWaiter, fetchOtaBinary, fetchOtaManifest, OtaManifest, runOtaUpdate } from '@/lib/ota';
import { Trans } from '@/i18n';

const BLE_CHUNK_BYTES = 180;
const SERIAL_CHUNK_BYTES = 4096;

type Phase = 'idle' | 'checking' | 'up-to-date' | 'available' | 'confirm' | 'updating' | 'success' | 'error';

export function OtaUpdateCard() {
  const { status, sendCmd, sendCmdReliableSilent, sendOtaData, transport, log } = useConnection();
  const [manifest, setManifest] = useState<OtaManifest | null>(null);
  const [phase, setPhase] = useState<Phase>('idle');
  const [error, setError] = useState<string | null>(null);
  const [progress, setProgress] = useState(0);
  const logRef = useRef(log);
  logRef.current = log;
  // Read through refs inside the (long) update loop: a reconnect replaces both.
  const connectedRef = useRef(status.connected);
  connectedRef.current = status.connected;
  const sendOtaDataRef = useRef(sendOtaData);
  sendOtaDataRef.current = sendOtaData;
  const [reconnecting, setReconnecting] = useState(false);

  useEffect(() => {
    setPhase('checking');
    fetchOtaManifest().then((m) => {
      setManifest(m);
      setPhase('idle');
    });
  }, []);

  const env = status.firmwareEnv;
  const entry = manifest && env ? manifest.envs[env] : undefined;
  const isNewer = entry ? compareVersions(entry.version, status.firmwareVersion ?? '0.0.0') > 0 : false;

  useEffect(() => {
    if (phase !== 'idle' && phase !== 'available' && phase !== 'up-to-date') return;
    if (!manifest || !env) return;
    setPhase(entry ? (isNewer ? 'available' : 'up-to-date') : 'idle');
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [manifest, env, isNewer]);

  const startUpdate = async () => {
    if (!entry || !env) return;
    setPhase('updating');
    setProgress(0);
    setError(null);
    try {
      const bytes = await fetchOtaBinary(env);
      const waitForLine = createLineWaiter(() => logRef.current);
      const chunkSize = transport === 'ble' ? BLE_CHUNK_BYTES : SERIAL_CHUNK_BYTES;
      const sendChunk = transport === 'ble' ? sendCmdReliableSilent : sendCmd;
      const waitUntil = async (cond: () => boolean, ms: number) => {
        const t0 = Date.now();
        while (!cond()) {
          if (Date.now() - t0 > ms) return false;
          await new Promise((r) => setTimeout(r, 250));
        }
        return true;
      };
      // A BLE link can drop mid-transfer (the lamp shares one radio between mesh and
      // the connection). The lamp keeps the session for 60 s; once the app has
      // reconnected, "ota begin" again resumes where it stopped (offset=N).
      for (let attempt = 0; ; attempt++) {
        try {
          await runOtaUpdate({
            bytes,
            md5: entry.md5,
            version: entry.version,
            chunkSize,
            sendCmd,
            sendChunk,
            waitForLine,
            logLength: () => logRef.current.length,
            onProgress: ({ sentBytes, totalBytes }) => setProgress(Math.round((sentBytes / totalBytes) * 100)),
            // Lamps with the binary OTA characteristic: raw 500-byte writes (fits the 517 MTU
            // the firmware negotiates) instead of 180-byte base64 commands.
            sendBinary: transport === 'ble' ? (b) => sendOtaDataRef.current!(b) : null,
            binaryChunkSize: 500,
          });
          break;
        } catch (e) {
          // Only a lost link is worth retrying - a refusal from the lamp isn't.
          const linkLost = transport === 'ble' && !(await waitUntil(() => connectedRef.current, 1500));
          if (!linkLost || attempt >= 5) throw e;
          setReconnecting(true);
          const back = await waitUntil(() => connectedRef.current && !!sendOtaDataRef.current, 50000);
          setReconnecting(false);
          if (!back) throw e;
        }
      }
      setPhase('success');
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
      setPhase('error');
    }
  };

  return (
    <Card>
      <CardHeader>
        <CardTitle><Trans k="title.otaUpdate">Firmware Update</Trans></CardTitle>
      </CardHeader>
      <CardContent className="space-y-3">
        <div className="flex flex-wrap items-center justify-between gap-2 text-sm">
          <span className="text-muted">
            <Trans k="label.currentVersion">Current</Trans>: {status.firmwareVersion ?? '?'}
            {status.firmwareEnv ? ` (${status.firmwareEnv})` : ''}
          </span>
          {entry && (
            <span className="text-muted">
              <Trans k="label.availableVersion">Available</Trans>: {entry.version}
            </span>
          )}
        </div>

        {phase === 'checking' && (
          <p className="text-xs text-muted"><Trans k="label.otaChecking">Checking for updates…</Trans></p>
        )}

        {phase === 'idle' && !env && (
          <p className="text-xs text-muted">
            <AlertTriangle className="mr-1 inline h-3.5 w-3.5" />
            <Trans k="label.otaUnknownVariant">
              Can't determine which firmware variant this device is running - update unavailable.
            </Trans>
          </p>
        )}

        {phase === 'idle' && env && !entry && manifest && (
          <p className="text-xs text-muted">
            <Trans k="label.otaNoBundle">No bundled firmware found for this variant.</Trans>
          </p>
        )}

        {phase === 'idle' && !manifest && (
          <p className="text-xs text-muted">
            <Trans k="label.otaNoManifest">
              No firmware update available right now.
            </Trans>
          </p>
        )}

        {phase === 'up-to-date' && (
          <p className="flex items-center gap-1.5 text-xs text-emerald-400">
            <CheckCircle2 className="h-3.5 w-3.5" /> <Trans k="label.otaUpToDate">Up to date</Trans>
          </p>
        )}

        {phase === 'available' && (
          <Button onClick={() => setPhase('confirm')}>
            <Download className="mr-1 h-4 w-4" /> <Trans k="btn.otaUpdate">Update available - install</Trans>
          </Button>
        )}

        {phase === 'updating' && (
          <div className="space-y-1">
            <div className="h-2 w-full overflow-hidden rounded-full bg-panel">
              <div className="h-full rounded-full bg-accent transition-all" style={{ width: `${progress}%` }} />
            </div>
            <p className="flex items-center gap-1.5 text-xs text-muted">
              <RefreshCw className="h-3.5 w-3.5 animate-spin" />
              {reconnecting ? (
                <Trans k="label.otaReconnecting">Connection lost - reconnecting, the update continues where it stopped</Trans>
              ) : (
                <>
                  <Trans k="label.otaUploading">Uploading</Trans> {progress}%
                </>
              )}
            </p>
          </div>
        )}

        {phase === 'success' && (
          <p className="flex items-center gap-1.5 text-xs text-emerald-400">
            <CheckCircle2 className="h-3.5 w-3.5" />
            <Trans k="label.otaSuccess">Update successful - device is rebooting, it will auto-reconnect.</Trans>
          </p>
        )}

        {phase === 'error' && (
          <div className="space-y-2">
            <p className="flex items-center gap-1.5 text-xs text-red-400">
              <AlertTriangle className="h-3.5 w-3.5" /> {error}
            </p>
            <Button variant="ghost" onClick={() => setPhase(isNewer ? 'available' : 'idle')}>
              <Trans k="btn.dismiss">Dismiss</Trans>
            </Button>
          </div>
        )}
      </CardContent>

      <Dialog open={phase === 'confirm'} onOpenChange={(o) => !o && setPhase('available')}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle><Trans k="title.confirmOta">Install firmware update?</Trans></DialogTitle>
            <DialogDescription>
              <Trans k="desc.confirmOta">
                This uploads the new firmware over the current connection and reboots the device
                when done. Don't disconnect or power off the lamp during the update.
              </Trans>
            </DialogDescription>
          </DialogHeader>
          <DialogFooter>
            <Button variant="ghost" onClick={() => setPhase('available')}>
              <Trans k="btn.cancel">Cancel</Trans>
            </Button>
            <Button onClick={() => startUpdate()}>
              <Download className="mr-1 h-4 w-4" /> <Trans k="btn.otaInstall">Install</Trans>
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </Card>
  );
}
