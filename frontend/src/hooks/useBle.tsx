import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { notify } from '@/lib/notify';
import { useI18n } from '@/i18n';
import { Capacitor } from '@capacitor/core';
import {
  BleDroppedAfterConnectError,
  connectDevice,
  disconnectDevice,
  readLines,
  requestDevice,
  subscribeToLines,
  writeBytesWithResponse,
  writeLine,
  writeLineWithResponse,
} from './bleClient';
import { DeviceStatus, parseStatusLine } from './status';

type LogEntry = { ts: number; line: string };

/**
 * Why the app isn't connected, for the header and the connect dialog - a state, not a
 * message that pops up and goes away. The UI words it (and offers retry or help).
 */
export type ConnectionIssue = {
  kind: 'unreachable' | 'noAnswer' | 'lost' | 'rejected' | 'untrusted' | 'staleBond' | 'unsupported' | 'gone';
  /** The lamp it's about, if any. */
  id?: string;
  name?: string;
};
// See connectingSinceRef's own comment - a real connect sequence (requestDevice
// already happened; this is just the GATT connect+discover+handshake) should
// always settle well under this.
const CONNECTING_STUCK_MS = 20000;

// The Android app reaches a remembered lamp directly by its address - no chooser, no
// browser permission that can lapse - so there it keeps trying to get a lost lamp back
// instead of giving up after one retry: these delays, then it stops and says so. Paused
// while the app is in the background; coming back to it starts a fresh round. Only a
// connect that gets all the way to a status snapshot resets the count, so a lamp that
// connects and drops again right away can't keep this going forever.
const NATIVE_APP = Capacitor.isNativePlatform();
const RECONNECT_DELAYS_MS = [1000, 2000, 4000, 8000, 15000, 30000, 30000, 30000];

// The one true "nothing connected" baseline - used both for the initial
// state and to fully reset on disconnect (cleanup() below). DeviceStatus has
// ~100 optional fields (mesh*/pattern*/radar*/filters*/io*/timers*/misc*/
// sensors*/custom*/...) picked up piecemeal from whichever STATUS|/status
// <group> lines happened to arrive - cleanup() used to only clear a
// hand-picked ~15 of them, so switching lamps (or even just reconnecting to
// the same one) kept showing every other field's value from the *previous*
// connection until the new one happened to resend it. Resetting to this
// exact same object both places means a future DeviceStatus field is
// correctly cleared on disconnect automatically, with nothing to remember to
// update here.
const INITIAL_STATUS: DeviceStatus = {
  connected: false,
  statusReady: false,
  connecting: false,
  deviceName: '',
  lastStatusAt: null,
  patternCount: 0,
};

type BleApi = {
  status: DeviceStatus;
  log: LogEntry[];
  liveLog: boolean;
  setLiveLog: (v: boolean) => void;
  setLog: (v: LogEntry[] | ((prev: LogEntry[]) => LogEntry[])) => void;
  filterParsed: boolean;
  setFilterParsed: (v: boolean) => void;
  autoReconnect: boolean;
  setAutoReconnect: (v: boolean) => void;
  autoReconnectState: 'idle' | 'connecting' | 'failed';
  autoReconnectDeviceName: string;
  issue: ConnectionIssue | null;
  /** The lamp waits for its switch/poti to be touched to accept this device. */
  pairPending: boolean;
  knownDevices: Record<string, string>;
  forgetDevice: (id: string) => void;
  renameDevice: (id: string, name: string) => void;
  connect: () => Promise<void>;
  connectKnownDevice: (id: string) => Promise<void>;
  disconnect: () => void;
  refreshStatus: () => Promise<void>;
  sendCmd: (cmd: string) => Promise<void>;
  sendCmdReliable: (cmd: string) => Promise<void>;
  sendCmdReliableSilent: (cmd: string) => Promise<void>;
  sendOtaData: ((bytes: Uint8Array) => Promise<void>) | null;
};

export function useBle(): BleApi {
  const { t } = useI18n();
  const tRef = useRef(t);
  tRef.current = t;
  const [status, setStatus] = useState<DeviceStatus>(INITIAL_STATUS);
  const [issue, setIssue] = useState<ConnectionIssue | null>(null);
  const [pairPending, setPairPending] = useState(false);
  const [log, setLogState] = useState<LogEntry[]>([]);
  const setLog = useCallback((v: LogEntry[] | ((prev: LogEntry[]) => LogEntry[])) => setLogState(v), []);
  const [liveLog, setLiveLog] = useState(true);
  const [filterParsed, setFilterParsed] = useState<boolean>(() => {
    const stored = localStorage.getItem('ql-log-filter');
    return stored !== 'false';
  });
  const filterParsedRef = useRef<boolean>(filterParsed);
  const [autoReconnect, setAutoReconnect] = useState<boolean>(() => {
    const stored = localStorage.getItem('ql-auto-reconnect');
    return stored !== 'false';
  });
  // Tracks the silent reconnect-to-last-device attempt on mount, so the UI can show it
  // (e.g. in the connect overlay) instead of leaving the user staring at a bare dialog
  // while a background connect is already in flight.
  const [autoReconnectState, setAutoReconnectState] = useState<'idle' | 'connecting' | 'failed'>('idle');
  const [autoReconnectDeviceName, setAutoReconnectDeviceName] = useState('');

  const cmdCharRef = useRef<BluetoothRemoteGATTCharacteristic | null>(null);
  const statusCharRef = useRef<BluetoothRemoteGATTCharacteristic | null>(null);
  const otaCharRef = useRef<BluetoothRemoteGATTCharacteristic | null>(null);
  // Whether the connected lamp has the binary OTA data characteristic (state, not just
  // the ref, so consumers re-render when it becomes known).
  const [hasOtaData, setHasOtaData] = useState(false);
  const deviceRef = useRef<BluetoothDevice | null>(null);
  const connectingRef = useRef(false);
  // Timestamp connectingRef last became true. connectWithDevice()'s guard
  // below silently no-ops (no log, no toast) while it's set - correct for
  // the brief real overlap it was written for (StrictMode double-invoke /
  // auto-reconnect racing a manual click), but if the awaited connect
  // sequence itself never settles (e.g. the tab was backgrounded/suspended
  // mid-await - the browser doesn't abort the pending promise, so the
  // try/finally that would clear connectingRef never runs), this flag would
  // otherwise stay stuck true forever, silently blocking every future
  // connect attempt with zero feedback - exactly "clicked Connect, nothing
  // happens, log stays empty". CONNECTING_STUCK_MS below is the ceiling
  // before the guard gives up on it and lets a new attempt through anyway.
  const connectingSinceRef = useRef(0);
  const liveLogRef = useRef(true);
  const lastLogRef = useRef<{ line: string; ms: number }>({ line: '', ms: 0 });
  const pendingLogRef = useRef<LogEntry[]>([]);
  const unsubRef = useRef<(() => void)[]>([]);
  // Resolved the moment STATUS| arrives - that single line is the entire
  // core snapshot now (status protocol redesign retired STATUS1/STATUS2 and,
  // 2026-11-28, the separate STATUS_END| completion marker: it was a pure
  // duplicate of fields STATUS| already carries, and could survive BLE
  // notify-queue eviction while STATUS| itself got dropped, misreporting
  // completion - see memory: status protocol redesign).
  const statusCoreWaiterRef = useRef<(() => void) | null>(null);
  // Set when the firmware reports BLE_PAIR_PENDING| - it's deliberately
  // holding this connection open, waiting for a physical switch/poti gesture
  // to confirm a first-time pairing outside the trust grace window (see
  // confirmPendingPairing in src/comms.cpp). Without this, refreshStatus()'s
  // normal ~1.8s status-snapshot timeout would fire long before a human can
  // react, reporting "Incomplete status snapshot" and disconnecting - which
  // would just restart the firmware's own 20s pending window from zero on
  // the next reconnect attempt, so the gesture could never actually catch up.
  const blePairPendingRef = useRef(false);
  // Timestamp of the last successful connect+service-discovery, and whether a
  // status snapshot ever came back on it. Together they let onDisc() tell an
  // unexpected early drop (device/OS pairing keys out of sync - e.g. after
  // the lamp was reflashed/erased and bonded fresh, but the browser's/OS's
  // Bluetooth stack still holds the old bond) apart from a normal later
  // disconnect, where a generic "NetworkError" gives no such hint on its own.
  const connectedAtRef = useRef<number>(0);
  const statusEverReadyRef = useRef<boolean>(false);
  const refreshInFlightRef = useRef<Promise<void> | null>(null);
  const autoReconnectRef = useRef<boolean>(autoReconnect);
  // onDisc() below retries once, 800ms after an unexpected disconnect - but
  // only once per real connect attempt. Without this, a persistently broken
  // link (bad bond, flaky radio, a lamp stuck failing its own status
  // handshake) retries forever: connect -> fails/drops -> onDisc() retries
  // -> connects -> fails/drops again -> ad infinitum, with the loading
  // overlay flashing the whole time and no way for the user to break out
  // short of reloading the page. Set true the moment that one retry fires;
  // cleared again only by a fresh, explicitly user/auto-initiated connect
  // (tryReconnectLast(), runConnectAttempt(), connectKnownDevice() - never
  // by the retry itself), so a *new* attempt still gets its own one retry.
  const autoReconnectRetryDoneRef = useRef<boolean>(false);
  // Android app: the lamp the user wants to stay connected to - set by every successful
  // connect, cleared by a deliberate disconnect or forgetting the lamp. See RECONNECT_DELAYS_MS.
  const wantedIdRef = useRef<string | null>(null);
  const reconnectTimerRef = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);
  const reconnectAttemptRef = useRef(0);
  const reconnectFnRef = useRef<() => void>(() => undefined);
  // A connect the app started on its own (at startup, or reconnecting). Anything the user
  // asks for takes over: this one is cancelled first instead of making the user wait for it
  // (or silently ignoring their tap because a connect is "already in progress").
  const backgroundRef = useRef<{ dev: BluetoothDevice; done: Promise<unknown> } | null>(null);
  const lastDeviceIdRef = useRef<string | null>(localStorage.getItem('ql-last-device-id'));
  const knownDevicesRef = useRef<Record<string, string>>(JSON.parse(localStorage.getItem('ql-known-devices') || '{}'));
  const [knownDevices, setKnownDevices] = useState<Record<string, string>>(knownDevicesRef.current);
  // id -> the lamp's advertised Bluetooth name. Chrome can drop a remembered
  // device's permission and later hand out a *new* id for the same lamp; the
  // advertised name is how a remembered entry finds its lamp again instead of
  // failing ("Gerät nicht mehr verfügbar") and leaving a dead duplicate.
  const knownBtNamesRef = useRef<Record<string, string>>(JSON.parse(localStorage.getItem('ql-known-device-btnames') || '{}'));

  const saveKnown = useCallback(() => {
    localStorage.setItem('ql-known-devices', JSON.stringify(knownDevicesRef.current));
    localStorage.setItem('ql-known-device-btnames', JSON.stringify(knownBtNamesRef.current));
    setKnownDevices({ ...knownDevicesRef.current });
  }, []);

  // Records a connected/granted device. Keeps a user-given name, and replaces
  // any remembered entry for the same lamp under an id the browser no longer
  // knows (`liveIds`) instead of adding a second one.
  const rememberDevice = useCallback(
    (dev: BluetoothDevice, liveIds?: Set<string>) => {
      if (!dev.id) return;
      const known = knownDevicesRef.current;
      const btNames = knownBtNamesRef.current;
      let friendly = known[dev.id];
      for (const [oldId, oldName] of Object.entries(known)) {
        if (oldId === dev.id) continue;
        const sameLamp = dev.name && (btNames[oldId] === dev.name || (!btNames[oldId] && oldName === dev.name));
        // Only entries the browser provably no longer knows - two lamps can share
        // an advertised name (e.g. two "Quarzlampe"), and a live one must stay.
        if (sameLamp && liveIds && !liveIds.has(oldId)) {
          friendly = friendly || oldName;
          delete known[oldId];
          delete btNames[oldId];
          if (lastDeviceIdRef.current === oldId) lastDeviceIdRef.current = dev.id;
        }
      }
      known[dev.id] = friendly || dev.name || 'Quarzlampe';
      if (dev.name) btNames[dev.id] = dev.name;
      saveKnown();
    },
    [saveKnown],
  );
  // tryReconnectLast()'s own "no known device yet, just try whatever the
  // browser already granted BLE permission for" fallback used to fire right
  // back after forgetDevice() cleared ql-last-device-id below - clearing it
  // is exactly the signal that fallback watches for, so the app kept
  // silently reconnecting to a device the user had just explicitly removed.
  // This flag disables that one fallback until a real connect happens again
  // (cleared in connectWithDevice's success path) - it doesn't touch the
  // normal byId(lastId)/byId(urlBleId) paths at all.
  const autoConnectAnyDisabledRef = useRef<boolean>(localStorage.getItem('ql-autoconnect-any-disabled') === '1');
  const forgetDevice = useCallback((id: string) => {
    if (wantedIdRef.current === id) {
      wantedIdRef.current = null;
      clearTimeout(reconnectTimerRef.current);
    }
    if (knownDevicesRef.current[id]) {
      delete knownDevicesRef.current[id];
      delete knownBtNamesRef.current[id];
      saveKnown();
    }
    // ql-last-device-id is a separate key tryReconnectLast() reads on its own -
    // forgetting a device left it untouched, so the app kept auto-reconnecting
    // to that exact device right after the user removed it (even after
    // forgetting every known device).
    if (lastDeviceIdRef.current === id) {
      lastDeviceIdRef.current = null;
      localStorage.removeItem('ql-last-device-id');
      localStorage.removeItem('ql-last-device-name');
    }
    autoConnectAnyDisabledRef.current = true;
    localStorage.setItem('ql-autoconnect-any-disabled', '1');
    // Best-effort: actually revoke the browser's own remembered Web
    // Bluetooth permission grant for this device, not just our own
    // bookkeeping above - without this, navigator.bluetooth.getDevices()
    // keeps returning it forever regardless of anything the app forgets.
    // BluetoothDevice.forget() isn't guaranteed on every browser, so the
    // flag above is the real fix; this is a bonus on top of it.
    if (navigator.bluetooth?.getDevices) {
      navigator.bluetooth
        .getDevices()
        .then((devices) => devices.find((d) => d.id === id))
        .then((dev) => dev?.forget())
        .catch(() => {});
    }
  }, [saveKnown]);
  const renameDevice = useCallback(
    (id: string, name: string) => {
      if (!id) return;
      const clean = name && name.trim().length > 0 ? name.trim() : 'Quarzlampe';
      knownDevicesRef.current[id] = clean;
      saveKnown();
    },
    [saveKnown],
  );

  const pushLog = useCallback(
    (line: string) => {
      if (!line) return;
      console.debug('[BLE]', line);
      // Filter out noisy status-only lines when enabled
      if (
        filterParsedRef.current &&
        (
          /^Status[:=]/i.test(line) ||
          /^Lamp=/.test(line) ||
          line.startsWith('[Quick]') ||
          line.startsWith('[Touch]') ||
          line.startsWith('Ramp=') ||
          line.startsWith('Device=') ||
          line.startsWith('[Poti]') ||
          line.startsWith('[Push]') ||
          line.startsWith('STATUS|') ||
          line.startsWith('SENSORS|') ||
          line.startsWith('> custom export') ||
          line.startsWith('> status')
        )
      ) {
        return;
      }
      const now = Date.now();
      if (line === lastLogRef.current.line && now - lastLogRef.current.ms < 400) return;
      lastLogRef.current = { line, ms: now };
      const entry = { ts: now, line };
      if (liveLogRef.current) {
        setLog((prev) => [...prev.slice(-400), entry]);
      } else {
        pendingLogRef.current = [...pendingLogRef.current.slice(-400), entry];
      }
    },
    [],
  );

  useEffect(() => {
    liveLogRef.current = liveLog;
    if (!liveLog && pendingLogRef.current.length) return;
    if (liveLog && pendingLogRef.current.length) {
      setLog((prev) => [...prev.slice(-400), ...pendingLogRef.current].slice(-400));
      pendingLogRef.current = [];
    }
  }, [liveLog]);

  useEffect(() => {
    autoReconnectRef.current = autoReconnect;
    localStorage.setItem('ql-auto-reconnect', autoReconnect ? 'true' : 'false');
  }, [autoReconnect]);

  useEffect(() => {
    filterParsedRef.current = filterParsed;
    localStorage.setItem('ql-log-filter', filterParsed ? 'true' : 'false');
  }, [filterParsed]);

  const parseStatus = useCallback((line: string) => parseStatusLine(line, setStatus), []);

  const handleLine = useCallback((line: string) => {
    const handled = parseStatus(line);
    if (!handled || !filterParsedRef.current) pushLog(line);
    if (handled) setStatus((s) => ({ ...s, lastStatusAt: Date.now() }));
    if (line.startsWith('STATUS|')) {
      statusCoreWaiterRef.current?.();
      // A completed status round-trip means the device is trusted (either
      // it already was, or the physical gesture the pairing dialog asked for
      // just happened).
      setPairPending(false);
    }
    if (line.startsWith('BLE_PAIR_PENDING|') && !blePairPendingRef.current) {
      blePairPendingRef.current = true;
      // A live ~20s countdown on the device (BLE_PAIR_TIMEOUT_MS in comms.cpp):
      // the app shows its own dialog until STATUS| arrives or the link ends.
      setPairPending(true);
    }
  }, [parseStatus, pushLog]);

  // One message for any command that didn't reach the lamp, with a retry. Not while the
  // link is down - the header already says so, and every control would add its own.
  const commandFailed = (retry: () => Promise<void>) => {
    if (!cmdCharRef.current) return;
    notify.failed(tRef.current('err.commandFailed', "The lamp didn't get that."), {
      id: 'cmd-failed',
      action: { label: tRef.current('btn.retry', 'Retry'), onClick: () => retry().catch(() => undefined) },
    });
  };

  const sendCmd = useCallback(
    async (cmd: string) => {
      try {
        await writeLine(cmdCharRef.current, cmd);
        pushLog('> ' + cmd);
      } catch (e) {
        pushLog('Command failed: ' + (e instanceof Error ? e.message : String(e)));
        commandFailed(() => sendCmd(cmd));
        throw e;
      }
    },
    [pushLog],
  );

  // Low-level, deliberately silent (no log/toast) - used only by OTA's
  // chunk-send loop (OtaUpdateCard.tsx), which can fire hundreds/thousands
  // of these; logging each would flood the app log. Everything else should
  // use sendCmdReliable below instead, which does log - this one used to be
  // the only "reliable" primitive, so general commands (trust list, filter
  // toggles, etc.) went through it too and silently never appeared in the
  // log at all, making a working command look like it did nothing.
  const sendCmdReliableSilent = useCallback(async (cmd: string) => {
    await writeLineWithResponse(cmdCharRef.current, cmd);
  }, []);

  // Binary OTA data (see bleClient's writeBytesWithResponse) - silent like the above.
  const sendOtaData = useCallback(async (bytes: Uint8Array) => {
    await writeBytesWithResponse(otaCharRef.current, bytes);
  }, []);

  // Waits for the GATT write response instead of firing-and-forgetting - see
  // writeLineWithResponse. Logs on success same as sendCmd, unlike the silent
  // variant above.
  const sendCmdReliable = useCallback(
    async (cmd: string) => {
      try {
        await sendCmdReliableSilent(cmd);
        pushLog('> ' + cmd);
      } catch (e) {
        pushLog('Command failed: ' + (e instanceof Error ? e.message : String(e)));
        commandFailed(() => sendCmdReliable(cmd));
        throw e;
      }
    },
    [pushLog, sendCmdReliableSilent],
  );

  const refreshStatus = useCallback(async () => {
    if (refreshInFlightRef.current) return refreshInFlightRef.current;

    const refresh = (async () => {
      try {
        for (let attempt = 0; attempt < 2; attempt += 1) {
          blePairPendingRef.current = false;
          let timer: ReturnType<typeof setTimeout> | undefined;
          const completed = new Promise<boolean>((resolve) => {
            const normalDeadline = Date.now() + 1800;
            // Matches the firmware's own worst case (the 20s physical-gesture
            // window a brand-new device's bonding gets held in - see
            // BLE_PAIR_TIMEOUT_MS in comms.cpp), plus slack. Only applies
            // once BLE_PAIR_PENDING| is actually seen - an ordinary
            // connection still gets the short deadline.
            const pendingDeadline = Date.now() + 24000;
            const check = () => {
              const deadline = blePairPendingRef.current ? pendingDeadline : normalDeadline;
              if (Date.now() >= deadline) {
                statusCoreWaiterRef.current = null;
                resolve(false);
                return;
              }
              timer = setTimeout(check, 200);
            };
            statusCoreWaiterRef.current = () => {
              if (timer) clearTimeout(timer);
              statusCoreWaiterRef.current = null;
              resolve(true);
            };
            timer = setTimeout(check, 200);
          });

          await sendCmd('status raw');
          if (await completed) return;

          // The firmware leaves STATUS| as the readable value. This recovers
          // initial power state when notify setup failed and also
          // distinguishes a complete snapshot.
          if (statusCharRef.current) {
            try {
              const lines = await readLines(statusCharRef.current);
              // The characteristic's readable value is overwritten every ~8ms by
              // the firmware's chunked notify drain (comms.cpp flushBleNotification),
              // so a read landing mid-chunk can return a torn fragment of whatever
              // line happened to be mid-flight (e.g. ".0.0|fw_env=..." missing its
              // "STATUS|...fw_ver=1" prefix) rather than a complete line. Only trust
              // fragments that start with a recognized line prefix; anything else is
              // noise from that race, not real status data worth parsing or logging.
              const knownPrefix = /^(STATUS\||SENSORS\|)/;
              lines.filter((line) => knownPrefix.test(line)).forEach(handleLine);
              if (lines.some((line) => line.startsWith('STATUS|'))) return;
            } catch (readError) {
              pushLog('Status read fallback failed: ' + (readError instanceof Error ? readError.message : String(readError)));
            }
          }
        }
        throw new Error('Incomplete status snapshot');
      } catch (e) {
        const msg = e instanceof Error ? e.message : String(e);
        pushLog('Status error: ' + msg);
        const id = deviceRef.current?.id;
        setIssue({ kind: 'noAnswer', id, name: id ? knownDevicesRef.current[id] || deviceRef.current?.name : undefined });
        // cleanup() below calls disconnectDevice(), which fires the
        // browser's own 'gattserverdisconnected' event - attachListeners()'s
        // onDisc() handler already does the single-retry-then-stop dance for
        // that (see autoReconnectRetryDoneRef's own comment), so there's
        // nothing left to schedule here. (A retry used to be scheduled right
        // here too, unconditionally and with no cap - but cleanup() had
        // already nulled deviceRef.current a line above by the time it
        // checked it, so it could never actually fire; onDisc() was always
        // the live path. Removed rather than fixed in place, to avoid two
        // separate retry mechanisms that'd each need their own cap.)
        cleanup();
      } finally {
        statusCoreWaiterRef.current = null;
      }
    })();

    refreshInFlightRef.current = refresh;
    try {
      await refresh;
    } finally {
      refreshInFlightRef.current = null;
    }
  }, [handleLine, pushLog, sendCmd]);

  const cleanup = useCallback(() => {
    unsubRef.current.forEach((fn) => fn());
    unsubRef.current = [];
    if (deviceRef.current) {
      disconnectDevice(deviceRef.current);
    }
    deviceRef.current = null;
    connectedAtRef.current = 0;
    statusEverReadyRef.current = false;
    setPairPending(false);
    cmdCharRef.current = null;
    statusCharRef.current = null;
    otaCharRef.current = null;
    setHasOtaData(false);
    // Full replace, not a spread-merge - see INITIAL_STATUS's own comment on
    // why a hand-picked partial reset kept leaking the previous lamp's
    // fields into the next connection.
    setStatus(INITIAL_STATUS);
  }, []);

  const attachListeners = useCallback(
    async (dev: BluetoothDevice, cmdChar: BluetoothRemoteGATTCharacteristic, statusChar: BluetoothRemoteGATTCharacteristic) => {
      // Only subscribe to the status characteristic; command char stays write-only.
      const unsubStat = await subscribeToLines(statusChar, handleLine);
      unsubRef.current = [unsubStat];

      const onDisc = () => {
        // See connectedAtRef/statusEverReadyRef above: dropped this fast
        // after a successful connect, without ever getting a status
        // snapshot, smells like a pairing/bond mismatch rather than a
        // generic link loss (the latter usually happens well into a working
        // session, not in the first few seconds).
        const suspiciouslyEarly =
          !statusEverReadyRef.current &&
          connectedAtRef.current > 0 &&
          Date.now() - connectedAtRef.current < 6000;
        pushLog('Disconnected');
        cleanup();
        setIssue({
          kind: suspiciouslyEarly ? 'staleBond' : 'lost',
          id: dev.id,
          name: knownDevicesRef.current[dev.id] || dev.name,
        });
        // (The Android app has its own, longer reconnect - see RECONNECT_DELAYS_MS.)
        if (!NATIVE_APP && autoReconnectRef.current && !autoReconnectRetryDoneRef.current) {
          autoReconnectRetryDoneRef.current = true;
          setTimeout(() => {
            if (dev.gatt && !dev.gatt.connected) {
              connectWithDevice(dev, true);
            }
          }, 800);
        }
      };
      dev.addEventListener('gattserverdisconnected', onDisc);
      unsubRef.current.push(() => dev.removeEventListener('gattserverdisconnected', onDisc));
    },
    [cleanup, handleLine, pushLog],
  );

  const connectWithDevice = useCallback(
    async (dev?: BluetoothDevice | null, silent = false) => {
      if (!dev) return;
      // Guard against concurrent gatt.connect() (manual connect racing the
      // auto-reconnect effect / StrictMode double-invoke) — BlueZ rejects
      // parallel connects on the same device with a generic NetworkError.
      // Past CONNECTING_STUCK_MS, treat it as abandoned rather than still
      // genuinely in flight - see connectingSinceRef's own comment.
      if (connectingRef.current) {
        if (Date.now() - connectingSinceRef.current < CONNECTING_STUCK_MS) return;
        pushLog('Previous connect attempt never finished - retrying anyway');
      }
      // Already connected to this device (e.g. auto-reconnect firing again):
      // don't tear down the live link with a fresh connect.
      if (dev.gatt?.connected) return;
      connectingRef.current = true;
      connectingSinceRef.current = Date.now();
      deviceRef.current = dev;
      try {
        const { cmdChar, statusChar, otaChar } = await connectDevice(dev);
        cmdCharRef.current = cmdChar;
        statusCharRef.current = statusChar;
        otaCharRef.current = otaChar;
        setHasOtaData(!!otaChar);
        connectedAtRef.current = Date.now();
        await attachListeners(dev, cmdChar, statusChar);
        const liveIds = navigator.bluetooth?.getDevices
          ? new Set((await navigator.bluetooth.getDevices().catch(() => [] as BluetoothDevice[])).map((d) => d.id))
          : undefined;
        rememberDevice(dev, liveIds);
        const friendlyName = (dev.id && knownDevicesRef.current[dev.id]) || dev.name || 'Quarzlampe';

        setStatus((s) => ({
          ...s,
          connected: true,
          connecting: false,
          deviceName: friendlyName,
        }));
        lastDeviceIdRef.current = dev.id || null;
        wantedIdRef.current = dev.id || null;
        if (dev.id) localStorage.setItem('ql-last-device-id', dev.id);
        if (dev.name) localStorage.setItem('ql-last-device-name', friendlyName);
        autoConnectAnyDisabledRef.current = false;
        localStorage.removeItem('ql-autoconnect-any-disabled');
        if (!silent) pushLog('Connected to ' + (dev.name || 'BLE'));
        setIssue(null);
        await refreshStatus();
        // refreshStatus() swallows its own failures (logs + calls cleanup() internally instead
        // of throwing), so a disconnect during that call leaves us here with the link already
        // torn down. Bail out instead of firing a second, redundant "Connect error" for the
        // same disconnect refreshStatus already reported.
        if (!cmdCharRef.current) return;
        // Only now is it safe for connected-triggered effects (e.g. profile preview
        // fetches) to fire their own BLE traffic - any earlier and it races the
        // status snapshot above for the shared BLE notify queue/characteristic.
        setStatus((s) => ({ ...s, statusReady: true }));
        statusEverReadyRef.current = true;
        // A reconnect that actually worked re-arms the single auto-retry, so the
        // next unexpected drop (e.g. a second one during a firmware update) is
        // retried too - still at most one retry per drop, never a loop.
        autoReconnectRetryDoneRef.current = false;
        reconnectAttemptRef.current = 0;
        setAutoReconnectState('idle');
      } catch (e) {
        const msg = e instanceof Error ? e.message : String(e);
        const lower = msg.toLowerCase();
        const untrusted = lower.includes('rejected unknown device') || lower.includes('unknown device');
        pushLog('Connect error: ' + msg);
        const cancelled = /cancel|abort/i.test(msg);
        // The browser only reports a generic "GATT server is disconnected" for a lamp that
        // closes the link itself - see BleDroppedAfterConnectError.
        if (!cancelled) setIssue({
          kind: e instanceof BleDroppedAfterConnectError ? 'rejected' : untrusted ? 'untrusted' : 'unreachable',
          id: dev.id,
          name: knownDevicesRef.current[dev.id] || dev.name,
        });
        setStatus((s) => ({ ...s, connecting: false }));
        cleanup();
        throw e;
      } finally {
        connectingRef.current = false;
      }
    },
    [attachListeners, cleanup, pushLog, refreshStatus, rememberDevice],
  );

  const inBackground = useCallback((dev: BluetoothDevice, p: Promise<unknown>) => {
    const entry = { dev, done: p };
    backgroundRef.current = entry;
    p.catch(() => undefined).finally(() => {
      if (backgroundRef.current === entry) backgroundRef.current = null;
    });
    return p;
  }, []);

  /** The user starts a connect (or disconnects): stop whatever the app was doing on its own. */
  const takeOver = useCallback(async () => {
    clearTimeout(reconnectTimerRef.current);
    wantedIdRef.current = null;
    setAutoReconnectState('idle');
    const bg = backgroundRef.current;
    if (!bg) return;
    pushLog('Cancelling the background connect');
    bg.dev.gatt?.disconnect();
    await bg.done.catch(() => undefined);
  }, [pushLog]);

  // Shared by the normal (service/name-filtered) connect and the "show all devices" retry
  // below. These must stay two separate user-triggered calls rather than one chaining into the
  // other in a .catch(): requestDevice() only runs with the click's "transient activation" still
  // live, which is already borderline for the first call (native chooser render + the time the
  // user spends looking at it) - by the time a .catch() fires for a *second* call, that
  // activation has reliably expired, so Chrome rejects it with a SecurityError regardless of
  // what the first call's outcome was. Each call here is only ever invoked straight from a real
  // click handler (connect() itself, or the toast button below) so it always gets a fresh one.
  const runConnectAttempt = useCallback(
    async (unfiltered: boolean) => {
      setStatus((s) => ({ ...s, connecting: true }));
      autoReconnectRetryDoneRef.current = false;
      setIssue(null);
      // The chooser opens right away; the app's own attempt is cancelled meanwhile.
      setAutoReconnectDeviceName('');
      const tookOver = takeOver();
      let picked = false;
      try {
        const dev = await requestDevice({ unfiltered });
        picked = true;
        await tookOver;
        setAutoReconnectDeviceName(knownDevicesRef.current[dev.id] || dev.name || '');
        await connectWithDevice(dev);
      } catch (e) {
        const msg = e instanceof Error ? e.message : String(e);
        pushLog('Connect error: ' + msg);
        setStatus((s) => ({ ...s, connecting: false }));
        cleanup();
        // Chosen "Cancel" in the picker, or nothing matched the filters - a deliberate user
        // decision, never an error. Offer the broader search when there is one left. A lamp
        // that was picked but couldn't be connected already shows as the connection issue.
        const noSelection = e instanceof DOMException && e.name === 'NotFoundError';
        if (noSelection && !unfiltered) {
          notify.info(tRef.current('ble.noneChosen', 'No lamp chosen. Not in the list?'), {
            id: 'ble-none-chosen',
            duration: 10000,
            // A real tap, so the browser lets the second search open its chooser too.
            action: { label: tRef.current('ble.showAll', 'Show all devices'), onClick: () => runConnectAttempt(true) },
          });
        } else if (!noSelection && !picked) {
          notify.failed(tRef.current('ble.searchFailed', "Couldn't start the Bluetooth search."));
        }
      }
    },
    [cleanup, connectWithDevice, pushLog, takeOver],
  );

  const connect = useCallback(async () => {
    if (!navigator.bluetooth) {
      pushLog('Web Bluetooth not available');
      setIssue({ kind: 'unsupported' });
      return;
    }
    await runConnectAttempt(false);
  }, [pushLog, runConnectAttempt]);

  // Android app: next try at getting the wanted lamp back, after the next delay in line.
  const scheduleReconnect = useCallback(() => {
    clearTimeout(reconnectTimerRef.current);
    if (!NATIVE_APP || !wantedIdRef.current || !autoReconnectRef.current) return;
    const n = reconnectAttemptRef.current;
    if (n >= RECONNECT_DELAYS_MS.length) {
      pushLog('Reconnect: giving up for now');
      setAutoReconnectState('failed');
      return;
    }
    const id = wantedIdRef.current;
    setAutoReconnectDeviceName(knownDevicesRef.current[id] || knownBtNamesRef.current[id] || 'Quarzlampe');
    setAutoReconnectState('connecting');
    reconnectTimerRef.current = setTimeout(() => reconnectFnRef.current(), RECONNECT_DELAYS_MS[n]);
  }, [pushLog]);

  const reconnectWanted = useCallback(async () => {
    clearTimeout(reconnectTimerRef.current);
    const id = wantedIdRef.current;
    if (!NATIVE_APP || !id || !autoReconnectRef.current || !navigator.bluetooth?.getDevices) return;
    // In the background: wait - coming back to the app starts a fresh round.
    if (document.visibilityState !== 'visible') return;
    if (deviceRef.current?.gatt?.connected) return;
    if (connectingRef.current && Date.now() - connectingSinceRef.current < CONNECTING_STUCK_MS) return;
    const dev = (await navigator.bluetooth.getDevices()).find((d) => d.id === id);
    if (!dev) return;
    reconnectAttemptRef.current += 1;
    pushLog(`Reconnect attempt ${reconnectAttemptRef.current}`);
    setAutoReconnectDeviceName(knownDevicesRef.current[id] || dev.name || 'Quarzlampe');
    setAutoReconnectState('connecting');
    setStatus((s) => ({ ...s, connecting: true }));
    try {
      await inBackground(dev, connectWithDevice(dev, true));
    } catch {
      /* logged by connectWithDevice */
    }
    if (!cmdCharRef.current && wantedIdRef.current === id) scheduleReconnect();
  }, [connectWithDevice, inBackground, pushLog, scheduleReconnect]);
  reconnectFnRef.current = () => {
    reconnectWanted().catch(() => undefined);
  };

  // Every way a link can end - the lamp dropping it, a failed status handshake, Bluetooth
  // switched off - lands here as connected -> false. A deliberate disconnect has already
  // cleared wantedIdRef, so it stays down.
  useEffect(() => {
    if (!status.connected && wantedIdRef.current) scheduleReconnect();
  }, [status.connected, scheduleReconnect]);

  useEffect(() => {
    if (!NATIVE_APP) return;
    const onVisible = () => {
      if (document.visibilityState !== 'visible' || !wantedIdRef.current || deviceRef.current?.gatt?.connected) return;
      reconnectAttemptRef.current = 0;
      reconnectFnRef.current();
    };
    document.addEventListener('visibilitychange', onVisible);
    return () => {
      document.removeEventListener('visibilitychange', onVisible);
      clearTimeout(reconnectTimerRef.current);
    };
  }, []);

  /** A disconnect the user asked for: no reconnecting afterwards. */
  const disconnect = useCallback(() => {
    takeOver().catch(() => undefined);
    setIssue(null);
    cleanup();
  }, [cleanup, takeOver]);

  const tryReconnectLast = useCallback(async () => {
    if (!navigator.bluetooth || !navigator.bluetooth.getDevices) return;
    // A `?bleId=` in the URL is an explicit connect intent (e.g. a per-lamp
    // bookmark), so honor it even when auto-reconnect is disabled. It takes
    // precedence over the last-used device. Without one, fall back to the
    // normal last-device reconnect, which only runs when auto-reconnect is on.
    const urlBleId = new URLSearchParams(window.location.search).get('bleId');
    const allowAuto = autoReconnectRef.current;
    if (!urlBleId && !allowAuto) return;
    const lastId = lastDeviceIdRef.current;
    let matchId: string | null = null;
    try {
      const devices = await navigator.bluetooth.getDevices();
      const byId = (id: string | null) => (id ? devices.find((d) => d.id === id) : undefined);
      const match =
        byId(urlBleId) ||
        (allowAuto ? byId(lastId) : undefined) ||
        (allowAuto && !urlBleId && !lastId && !autoConnectAnyDisabledRef.current
          ? devices.find((d) => d.name)
          : undefined);
      if (match) {
        matchId = match.id;
        const friendly = (match.id && knownDevicesRef.current[match.id]) || match.name || 'Quarzlampe';
        setAutoReconnectDeviceName(friendly);
        setAutoReconnectState('connecting');
        setStatus((s) => ({ ...s, connecting: true }));
        autoReconnectRetryDoneRef.current = false;
        await inBackground(match, connectWithDevice(match, true));
        setAutoReconnectState('idle');
      }
    } catch (e) {
      const msg = e instanceof Error ? e.message : String(e);
      pushLog('Auto-reconnect failed: ' + msg);
      if (NATIVE_APP && matchId && !/cancel|abort/i.test(msg)) {
        // Not in reach yet (or still booting): keep trying for a while.
        wantedIdRef.current = matchId;
        reconnectAttemptRef.current = 0;
        scheduleReconnect();
        return;
      }
      setAutoReconnectState('failed');
    }
  }, [connectWithDevice, inBackground, pushLog, scheduleReconnect, setStatus]);

  // Lets the connect overlay offer a specific remembered device as its own
  // button, connecting directly without the native chooser - same
  // getDevices()-by-id lookup tryReconnectLast() uses for its own match.
  const connectKnownDevice = useCallback(
    async (id: string) => {
      if (!navigator.bluetooth?.getDevices) return;
      setIssue(null);
      setStatus((s) => ({ ...s, connecting: true }));
      await takeOver();
      try {
        const devices = await navigator.bluetooth.getDevices();
        const btName = knownBtNamesRef.current[id] || knownDevicesRef.current[id];
        // The browser may have dropped this id's permission and know the same lamp
        // under a new one - find it by its advertised name; failing that, ask for
        // that one lamp (this runs from the user's tap, so the chooser may open).
        let dev = devices.find((d) => d.id === id) || (btName ? devices.find((d) => d.name === btName) : undefined);
        if (!dev && btName) {
          setStatus((s) => ({ ...s, connecting: true }));
          dev = await requestDevice({ name: btName });
        }
        if (!dev) {
          setIssue({ kind: 'gone', id, name: knownDevicesRef.current[id] });
          setStatus((s) => ({ ...s, connecting: false }));
          return;
        }
        if (dev.id !== id) rememberDevice(dev, new Set(devices.map((d) => d.id)));
        setAutoReconnectDeviceName(knownDevicesRef.current[dev.id] || dev.name || '');
        setStatus((s) => ({ ...s, connecting: true }));
        autoReconnectRetryDoneRef.current = false;
        await connectWithDevice(dev);
      } catch (e) {
        const msg = e instanceof Error ? e.message : String(e);
        pushLog('Connect error: ' + msg);
        setStatus((s) => ({ ...s, connecting: false }));
      }
    },
    [connectWithDevice, pushLog, rememberDevice, setStatus, takeOver],
  );

  // Once at startup: drop remembered entries the browser no longer knows when
  // the same lamp is also remembered under an id it does know (the duplicates
  // left by a re-grant before this was handled).
  useEffect(() => {
    if (!navigator.bluetooth?.getDevices) return;
    navigator.bluetooth
      .getDevices()
      .then((devices) => {
        const live = new Set(devices.map((d) => d.id));
        devices.forEach((d) => {
          if (d.id && knownDevicesRef.current[d.id]) rememberDevice(d, live);
        });
      })
      .catch(() => undefined);
  }, [rememberDevice]);

  useEffect(() => {
    return () => {
      cleanup();
    };
  }, [cleanup]);

  useEffect(() => {
    // Delay auto-reconnect so it doesn't kick off a gatt.connect() during
    // React StrictMode's mount→unmount→mount churn: the unmount cleanup would
    // disconnect the in-flight connect and surface a spurious NetworkError.
    // The timer is cancelled on unmount, so only the settled mount reconnects.
    const t = setTimeout(() => {
      tryReconnectLast();
    }, 600);
    return () => clearTimeout(t);
  }, [tryReconnectLast]);

  return useMemo(
    () => ({
      status,
      log,
      liveLog,
      setLiveLog,
      setLog,
      filterParsed,
      setFilterParsed,
      autoReconnect,
      setAutoReconnect,
      autoReconnectState,
      autoReconnectDeviceName,
      issue,
      pairPending,
      knownDevices,
      renameDevice,
      forgetDevice,
      connect,
      connectKnownDevice,
      disconnect,
      refreshStatus,
      sendCmd,
      sendCmdReliable,
      sendCmdReliableSilent,
      sendOtaData: hasOtaData ? sendOtaData : null,
    }),
    [
      hasOtaData,
      sendOtaData,
      autoReconnect,
      autoReconnectState,
      autoReconnectDeviceName,
      issue,
      pairPending,
      disconnect,
      connect,
      connectKnownDevice,
      filterParsed,
      forgetDevice,
      knownDevices,
      liveLog,
      log,
      refreshStatus,
      renameDevice,
      sendCmd,
      sendCmdReliable,
      sendCmdReliableSilent,
      setAutoReconnect,
      setFilterParsed,
      setLiveLog,
      setLog,
      status,
    ],
  );
}
