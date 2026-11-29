// Parses/drives the BLE Mesh self-provisioning firmware feature (src/mesh.cpp)
// from its text-feedback responses. There's no dedicated response channel or
// request/response correlation in this firmware (see useBle.ts/bleClient.ts -
// every sendCmd() reply, like every other log line, lands on the shared
// status/notify characteristic and is just appended to the Log tab's array) -
// same constraint OTA already works around via lib/ota.ts's `waitForLine`.
// This module generalizes that one-line waiter into also collecting the
// multi-line "[Mesh] <Thing> (<n>):" + n fixed-shape follow-on lines that
// mesh.cpp's meshKnownNodesText()/meshProvisionListText() produce (see those
// functions' own comments for the exact wire shape this depends on).

export type MeshNode = { addr: number; uuidShort: string; name: string };
export type MeshDiscovered = { idx: number; uuidShort: string; rssi: number };

type LogLine = { line: string };
type GetLog = () => LogLine[];

function pollUntil<T>(check: () => T | undefined, timeoutMs: number, intervalMs = 80): Promise<T> {
  return new Promise((resolve, reject) => {
    const start = Date.now();
    const tick = () => {
      const result = check();
      if (result !== undefined) {
        resolve(result);
        return;
      }
      if (Date.now() - start > timeoutMs) {
        reject(new Error('Timed out waiting for a response from the lamp'));
        return;
      }
      setTimeout(tick, intervalMs);
    };
    tick();
  });
}

/** Waits for a "[Mesh] <headerWord> (<n>):" header after `since`, then for all n
 * follow-on lines matching `lineRe` to show up, and maps each match with `map`.
 * Resolves with an empty array immediately once the header reports n=0. */
function collectList<T>(
  getLog: GetLog,
  since: number,
  headerRe: RegExp,
  lineRe: RegExp,
  map: (m: RegExpMatchArray) => T,
  timeoutMs: number,
): Promise<T[]> {
  return pollUntil(() => {
    const log = getLog();
    for (let i = since; i < log.length; i++) {
      const header = log[i].line.match(headerRe);
      if (!header) continue;
      const count = parseInt(header[1], 10);
      if (count === 0) return [];
      const items: T[] = [];
      for (let j = i + 1; j < log.length && items.length < count; j++) {
        const m = log[j].line.match(lineRe);
        if (m) items.push(map(m));
      }
      return items.length === count ? items : undefined;
    }
    return undefined;
  }, timeoutMs);
}

export async function fetchKnownNodes(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog): Promise<MeshNode[]> {
  const since = getLog().length;
  await sendCmd('mesh nodes');
  return collectList(
    getLog,
    since,
    /^\[Mesh\] Known nodes \((\d+)\):/,
    /^\s*NODE addr=0x([0-9a-f]+) uuid=([0-9a-f]+) name=(.*)$/i,
    (m) => ({ addr: parseInt(m[1], 16), uuidShort: m[2], name: m[3] ?? '' }),
    4000,
  );
}

export async function fetchDiscovered(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog): Promise<MeshDiscovered[]> {
  const since = getLog().length;
  await sendCmd('mesh provision list');
  return collectList(
    getLog,
    since,
    /^\[Mesh\] Discovered \((\d+)\):/,
    /^\s*DEV idx=(\d+) uuid=([0-9a-f]+) rssi=(-?\d+)$/i,
    (m) => ({ idx: parseInt(m[1], 10), uuidShort: m[2], rssi: parseInt(m[3], 10) }),
    4000,
  );
}

/** Starts a provisioner scan and waits for the firmware's immediate ack line
 * (not the scan's actual duration) - callers then poll fetchDiscovered()
 * themselves on an interval while the scan runs. */
export async function startScan(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog, seconds: number): Promise<void> {
  const since = getLog().length;
  await sendCmd(`mesh provision scan ${seconds}`);
  await pollUntil(() => {
    const log = getLog();
    for (let i = since; i < log.length; i++) {
      if (log[i].line.startsWith('[Mesh] Scanning') || log[i].line.startsWith('[Mesh] BLE scan busy') ||
          log[i].line.startsWith('[Mesh] Run \'mesh network create\'')) {
        if (log[i].line.startsWith('[Mesh] Scanning')) return true;
        throw new Error(log[i].line.replace(/^\[Mesh\]\s*/, ''));
      }
    }
    return undefined;
  }, 3000);
}

export async function stopScan(sendCmd: (cmd: string) => Promise<void>): Promise<void> {
  await sendCmd('mesh provision stop');
}

/** Provisions discovered-list entry `idx` (1-based, per fetchDiscovered()'s
 * own idx field) and follows the mesh.cpp provisioning state machine's own
 * [Mesh] progress lines through to success or failure. `onProgress` fires
 * once per new line (not re-fired on every poll tick). */
export function provisionDevice(
  sendCmd: (cmd: string) => Promise<void>,
  getLog: GetLog,
  idx: number,
  group: number | undefined,
  onProgress?: (line: string) => void,
): Promise<{ addr: number }> {
  return new Promise((resolve, reject) => {
    const since = getLog().length;
    let seen = since;
    const cmd = `mesh provision add ${idx}${group ? ` 0x${group.toString(16)}` : ''}`;
    sendCmd(cmd)
      .then(() => {
        const start = Date.now();
        const tick = () => {
          const log = getLog();
          while (seen < log.length) {
            const line = log[seen].line;
            seen++;
            if (!line.startsWith('[Mesh]')) continue;
            onProgress?.(line);
            const ok = line.match(/^\[Mesh\] Provisioned \+ configured 0x([0-9a-f]+)/i);
            if (ok) {
              resolve({ addr: parseInt(ok[1], 16) });
              return;
            }
            const fail = line.match(/^\[Mesh\] Provisioning (?:0x[0-9a-f]+ )?(?:start )?failed: (.*)$/i);
            if (fail) {
              reject(new Error(fail[1]));
              return;
            }
            if (/^\[Mesh\] (No such discovered device|A provisioning session is already in progress)/.test(line)) {
              reject(new Error(line.replace(/^\[Mesh\]\s*/, '')));
              return;
            }
          }
          if (Date.now() - start > 30000) {
            reject(new Error('Timed out waiting for provisioning to finish'));
            return;
          }
          setTimeout(tick, 100);
        };
        tick();
      })
      .catch(reject);
  });
}

async function sendAndWaitPrefix(
  sendCmd: (cmd: string) => Promise<void>,
  getLog: GetLog,
  cmd: string,
  prefix: string,
  timeoutMs = 4000,
): Promise<string> {
  const since = getLog().length;
  await sendCmd(cmd);
  return pollUntil(() => {
    const log = getLog();
    for (let i = since; i < log.length; i++) {
      if (log[i].line.startsWith(prefix)) return log[i].line;
    }
    return undefined;
  }, timeoutMs);
}

export async function renameNode(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog, addr: number, name: string): Promise<void> {
  const reply = await sendAndWaitPrefix(sendCmd, getLog, `mesh rename 0x${addr.toString(16)} ${name}`, '[Mesh]');
  if (!reply.startsWith('[Mesh] Renamed')) throw new Error(reply.replace(/^\[Mesh\]\s*/, ''));
}

export async function forgetNode(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog, addr: number): Promise<void> {
  const reply = await sendAndWaitPrefix(sendCmd, getLog, `mesh provision remove 0x${addr.toString(16)}`, '[Mesh]');
  if (!reply.startsWith('[Mesh] Forgot')) throw new Error(reply.replace(/^\[Mesh\]\s*/, ''));
}

export async function createOrJoinNetwork(
  sendCmd: (cmd: string) => Promise<void>,
  getLog: GetLog,
  netKeyHex?: string,
  appKeyHex?: string,
): Promise<string> {
  const cmd = netKeyHex && appKeyHex ? `mesh network create ${netKeyHex} ${appKeyHex}` : 'mesh network create';
  // The firmware answers "[Mesh] Network identity: net=... app=..." right
  // away, BEFORE the mesh stack has applied anything; the real outcome
  // follows asynchronously as "[Mesh] Network identity ready" or
  // "[Mesh] Network identity setup failed: ...". Waiting only for the first
  // line reported every failed setup as success. 15s covers the firmware's
  // own per-step timeouts.
  const since = getLog().length;
  await sendCmd(cmd);
  const reply = await pollUntil(() => {
    const log = getLog();
    for (let i = since; i < log.length; i++) {
      const line = log[i].line;
      if (!line.startsWith('[Mesh]') || line.startsWith('[Mesh] Network identity:')) continue;
      return line;
    }
    return undefined;
  }, 15000);
  if (!reply.startsWith('[Mesh] Network identity ready')) {
    throw new Error(reply.replace(/^\[Mesh\]\s*(Network identity setup failed:\s*)?/, ''));
  }
  return reply;
}

/** This lamp's current NetKey/AppKey as hex, or throws if it has no network
 * identity yet ("mesh network create" never ran). */
export async function fetchKeys(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog): Promise<{ netKeyHex: string; appKeyHex: string }> {
  const reply = await sendAndWaitPrefix(sendCmd, getLog, 'mesh keys', '[Mesh]');
  const m = reply.match(/net=([0-9a-f]{32})\s+app=([0-9a-f]{32})/i);
  if (!m) throw new Error(reply.replace(/^\[Mesh\]\s*/, ''));
  return { netKeyHex: m[1], appKeyHex: m[2] };
}

/** The raw nRF Mesh (Mesh Configuration Database) JSON export text - see
 * meshExportNrfJson() in src/mesh.cpp for exactly what it contains and why.
 * Throws with the firmware's own error text if there's no network identity
 * yet (same "[Mesh] No network identity..." feedback fetchKeys() can hit). */
export async function fetchNrfExport(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog): Promise<string> {
  const since = getLog().length;
  await sendCmd('mesh export nrf');
  const line = await pollUntil(() => {
    const log = getLog();
    for (let i = since; i < log.length; i++) {
      const l = log[i].line;
      if (l.startsWith('{') || l.startsWith('[Mesh]')) return l;
    }
    return undefined;
  }, 6000);
  if (!line.startsWith('{')) throw new Error(line.replace(/^\[Mesh\]\s*/, ''));
  return line;
}

/** Extracts the NetKey/AppKey this lamp's own "mesh network create <net>
 * <app>" needs from an nRF Mesh (Mesh Configuration Database) JSON file -
 * either one this lamp exported itself (fetchNrfExport()) or a real export
 * from the nRF Mesh app. Only ever reads the first netKeys[]/appKeys[]
 * entry - this firmware's own network model is a single NetKey+AppKey pair
 * (see meshNetworkCreate() in src/mesh.cpp), so a multi-key nRF export
 * (several networks' worth of keys in one file) only ever contributes its
 * first of each here; which one that is isn't under this function's
 * control, so a file with more than one of either is rejected outright
 * rather than silently picking an arbitrary one. */
export function parseNrfImport(jsonText: string): { netKeyHex: string; appKeyHex: string } {
  let data: unknown;
  try {
    data = JSON.parse(jsonText);
  } catch {
    throw new Error('Not valid JSON');
  }
  const isHex32 = (v: unknown): v is string => typeof v === 'string' && /^[0-9a-f]{32}$/i.test(v);
  const obj = data as Record<string, unknown>;
  const netKeys = Array.isArray(obj?.netKeys) ? obj.netKeys : [];
  const appKeys = Array.isArray(obj?.appKeys) ? obj.appKeys : [];
  if (netKeys.length !== 1 || appKeys.length !== 1) {
    throw new Error(`Expected exactly one netKey and one appKey, found ${netKeys.length}/${appKeys.length}`);
  }
  const netKeyHex = (netKeys[0] as Record<string, unknown>)?.key;
  const appKeyHex = (appKeys[0] as Record<string, unknown>)?.key;
  if (!isHex32(netKeyHex) || !isHex32(appKeyHex)) {
    throw new Error('netKeys[0].key / appKeys[0].key missing or not 32 hex characters');
  }
  return { netKeyHex: netKeyHex.toLowerCase(), appKeyHex: appKeyHex.toLowerCase() };
}

/** Resets this lamp's mesh identity back to factory-fresh (no role, no
 * network, no known nodes) - see meshResetIdentity() in src/mesh.cpp. Does
 * NOT reboot the lamp itself; the firmware's own feedback already says a
 * reboot is needed for the cleared role to take full effect. */
export async function resetMeshIdentity(sendCmd: (cmd: string) => Promise<void>, getLog: GetLog): Promise<void> {
  const reply = await sendAndWaitPrefix(sendCmd, getLog, 'mesh reset', '[Mesh]');
  if (!reply.startsWith('[Mesh] Reset to factory-fresh')) throw new Error(reply.replace(/^\[Mesh\]\s*/, ''));
}

/** `addr` as the same lowercase "0x1a2b" form the rest of this module reads
 * back from firmware log lines - used for display and for round-tripping a
 * node's address into a command. */
export function fmtAddr(addr: number): string {
  return `0x${addr.toString(16)}`;
}

/** Best-effort "lamp X" fallback label for a node with no user-given name. */
export function fallbackNodeLabel(addr: number): string {
  return `Lamp ${fmtAddr(addr)}`;
}

/** Fire-and-forget brightness set for one mesh lamp (see "mesh bri" in
 * src/command.cpp) - no acknowledgement, no status readback; the lamp
 * either already has its Light Lightness Client AppKey-bound (one-time nRF
 * Mesh setup) or this silently does nothing on the receiving end. */
export async function sendMeshBrightness(sendCmd: (cmd: string) => Promise<void>, addr: number, pct: number): Promise<void> {
  await sendCmd(`mesh bri ${fmtAddr(addr)} ${Math.round(pct)}`);
}

/** Fire-and-forget arbitrary text command for one mesh lamp via the Vendor
 * Model (see "mesh cmd" in src/command.cpp) - same fire-and-forget caveat as
 * sendMeshBrightness(). Used for pattern selection ("mode <n>"), which has
 * no dedicated Bluetooth Mesh model of its own. */
export async function sendMeshCommand(sendCmd: (cmd: string) => Promise<void>, addr: number, text: string): Promise<void> {
  await sendCmd(`mesh cmd ${fmtAddr(addr)} ${text}`);
}
