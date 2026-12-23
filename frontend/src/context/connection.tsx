import { createContext, ReactNode, useContext, useMemo, useState } from 'react';
import { useBle, type ConnectionIssue } from '@/hooks/useBle';
import { useSerial } from '@/hooks/useSerial';

type TransportType = 'ble' | 'serial' | null;

type ConnectionContextValue = {
  transport: TransportType;
  setTransport: (t: TransportType) => void;
  deviceName: string;
  log: { ts: number; line: string }[];
  liveLog: boolean;
  setLiveLog: (v: boolean) => void;
  setLog: (v: { ts: number; line: string }[]) => void;
  filterParsed: boolean;
  setFilterParsed: (v: boolean) => void;
  autoReconnect: boolean;
  setAutoReconnect: (v: boolean) => void;
  devLogVisible: boolean;
  setDevLogVisible: (v: boolean) => void;
  autoReconnectState: 'idle' | 'connecting' | 'failed';
  autoReconnectDeviceName: string;
  issue: ConnectionIssue | null;
  pairPending: boolean;
  knownDevices: Record<string, string>;
  forgetDevice: (id: string) => void;
  renameDevice: (id: string, name: string) => void;
  knownSerials: Record<string, string>;
  forgetSerial: (id: string) => void;
  renameSerial: (id: string, name: string) => void;
  status: ReturnType<typeof useBle>['status'];
  connect: () => Promise<void>;
  connectBle: () => Promise<void>;
  connectSerial: () => Promise<void>;
  connectKnownBleDevice: (id: string) => Promise<void>;
  disconnect: () => void;
  sendCmd: (cmd: string) => Promise<void>;
  sendCmdReliable: (cmd: string) => Promise<void>;
  sendCmdReliableSilent: (cmd: string) => Promise<void>;
  /** Binary OTA data channel - null over serial or on firmware without it. */
  sendOtaData: ((bytes: Uint8Array) => Promise<void>) | null;
  refreshStatus: () => Promise<void>;
};

const ConnectionContext = createContext<ConnectionContextValue | null>(null);

export function ConnectionProvider({ children }: { children: ReactNode }) {
  const ble = useBle();
  const serial = useSerial();
  const [transport, setTransportState] = useState<TransportType>(() => {
    if (new URLSearchParams(window.location.search).has('bleId')) return 'ble';
    const cached = localStorage.getItem('ql-last-transport');
    return cached === 'ble' || cached === 'serial' ? (cached as TransportType) : null;
  });

  const setTransport = (t: TransportType) => {
    setTransportState(t);
    if (t) localStorage.setItem('ql-last-transport', t);
  };

  // Dev-only log overlay, off by default - moved out of the main UI into a Settings
  // toggle so it doesn't take up footer space for everyday use.
  const [devLogVisible, setDevLogVisibleState] = useState<boolean>(
    () => localStorage.getItem('ql-dev-log-visible') === 'true',
  );
  const setDevLogVisible = (v: boolean) => {
    setDevLogVisibleState(v);
    localStorage.setItem('ql-dev-log-visible', v ? 'true' : 'false');
  };

  const value = useMemo<ConnectionContextValue>(() => {
    const active = transport === 'serial' ? serial : ble;
    const deviceName = active.status.deviceName || localStorage.getItem('ql-last-device-name') || '';
    return {
      transport,
      setTransport,
      deviceName,
      log: active.log,
      liveLog: active.liveLog,
      setLiveLog: active.setLiveLog,
      setLog: active.setLog,
      filterParsed: active.filterParsed,
      setFilterParsed: active.setFilterParsed,
      autoReconnect: ble.autoReconnect,
      setAutoReconnect: ble.setAutoReconnect,
      devLogVisible,
      setDevLogVisible,
      autoReconnectState: ble.autoReconnectState,
      autoReconnectDeviceName: ble.autoReconnectDeviceName,
      issue: transport === 'serial' ? null : ble.issue,
      pairPending: ble.pairPending,
      knownDevices: ble.knownDevices,
      forgetDevice: ble.forgetDevice,
      renameDevice: ble.renameDevice,
      knownSerials: serial.knownSerials ?? {},
      forgetSerial: serial.forgetSerial ?? (() => undefined),
      renameSerial: serial.renameSerial ?? (() => undefined),
      status: active.status,
      connect: async () => {
        if (transport === 'serial') {
          await serial.connect();
          setTransport('serial');
          localStorage.setItem('ql-last-transport', 'serial');
        } else {
          await ble.connect();
          setTransport('ble');
          if (ble.status.deviceName) localStorage.setItem('ql-last-device-name', ble.status.deviceName);
          localStorage.setItem('ql-last-transport', 'ble');
        }
      },
      connectBle: async () => {
        await ble.connect();
        setTransport('ble');
        if (ble.status.deviceName) localStorage.setItem('ql-last-device-name', ble.status.deviceName);
        localStorage.setItem('ql-last-transport', 'ble');
      },
      connectSerial: async () => {
        await serial.connect();
        setTransport('serial');
        localStorage.setItem('ql-last-transport', 'serial');
      },
      connectKnownBleDevice: async (id: string) => {
        await ble.connectKnownDevice(id);
        setTransport('ble');
        if (ble.status.deviceName) localStorage.setItem('ql-last-device-name', ble.status.deviceName);
        localStorage.setItem('ql-last-transport', 'ble');
      },
      disconnect: () => {
        if (transport === 'serial') serial.disconnect();
        else ble.disconnect();
        setTransport(null);
        localStorage.removeItem('ql-last-transport');
      },
      sendCmd: active.sendCmd,
      sendCmdReliable: active.sendCmdReliable,
      sendCmdReliableSilent: active.sendCmdReliableSilent,
      sendOtaData: active.sendOtaData,
      refreshStatus: active.refreshStatus,
    };
  }, [ble, serial, transport, devLogVisible]);

  return <ConnectionContext.Provider value={value}>{children}</ConnectionContext.Provider>;
}

export function useConnection() {
  const ctx = useContext(ConnectionContext);
  if (!ctx) throw new Error('useConnection must be used within ConnectionProvider');
  return ctx;
}
