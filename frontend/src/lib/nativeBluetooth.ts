/**
 * Web Bluetooth on top of Android's native BLE stack, for the Android app.
 *
 * The app's whole BLE layer (hooks/bleClient.ts, hooks/useBle.tsx) is written against
 * navigator.bluetooth. An Android WebView has no Web Bluetooth at all, so in the app this
 * module installs a navigator.bluetooth that covers exactly the subset those two files use,
 * implemented with @capacitor-community/bluetooth-le. Nothing else has to know.
 *
 * Why the app bothers: in Chrome a lamp's device id is a per-site permission token that
 * Chrome can drop and re-issue under a new id, and getDevices()+gatt.connect() can only
 * reach a lamp Chrome happens to have seen recently. Natively the id is the lamp's own,
 * fixed public MAC address, and Android connects to it (and to the bond it holds for it)
 * directly - so a remembered lamp stays reachable without the chooser.
 */
import { BleClient, type BleDevice, type RequestBleDeviceOptions } from '@capacitor-community/bluetooth-le';
import { LampBridge } from './lampBridge';

const STORE_KEY = 'ql-native-ble-devices';
const CONNECT_TIMEOUT_MS = 15000;
const BOND_TIMEOUT_MS = 30000;
// Android often fails a connect right away with a generic GATT error (status 133 & co.)
// that a second try a moment later gets through - try that before reporting failure.
const CONNECT_TRIES = 3;
const CONNECT_RETRY_DELAY_MS = 700;
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

// The plugin runs every call - for every lamp, and the device chooser too - through one
// global queue, so a background connect attempt (up to CONNECT_TIMEOUT_MS) held up the
// chooser and any connect the user asked for. Instead: one queue per lamp for its GATT
// operations (Android takes one at a time per device), nothing queued in front of the
// chooser, and connect/disconnect never queued, so a cancelled connect can't block the next.
const lampQueues = new Map<string, Promise<unknown>>();
function perLamp<T>(id: string, op: () => Promise<T>): Promise<T> {
  const run = (lampQueues.get(id) ?? Promise.resolve()).then(op, op);
  lampQueues.set(
    id,
    run.catch(() => undefined),
  );
  return run;
}

type Remembered = Record<string, string>; // id (MAC) -> advertised name

const loadRemembered = (): Remembered => {
  try {
    return JSON.parse(localStorage.getItem(STORE_KEY) || '{}') as Remembered;
  } catch {
    return {};
  }
};
const saveRemembered = (r: Remembered) => localStorage.setItem(STORE_KEY, JSON.stringify(r));

const norm = (uuid: BluetoothServiceUUID | BluetoothCharacteristicUUID): string => {
  const s = String(uuid).toLowerCase();
  // Web Bluetooth also accepts 16-bit aliases as numbers/short hex - expand those.
  if (/^[0-9a-f]{4}$/.test(s)) return `0000${s}-0000-1000-8000-00805f9b34fb`;
  if (typeof uuid === 'number') return `0000${uuid.toString(16).padStart(4, '0')}-0000-1000-8000-00805f9b34fb`;
  return s;
};

const toDataView = (data: BufferSource): DataView => {
  if (data instanceof DataView) return data;
  if (ArrayBuffer.isView(data)) return new DataView(data.buffer, data.byteOffset, data.byteLength);
  return new DataView(data as ArrayBuffer);
};

const notFound = (msg: string) => new DOMException(msg, 'NotFoundError');
const CANCELLED = new Error('cancelled');
const networkError = (msg: string) => new DOMException(msg, 'NetworkError');

let initPromise: Promise<void> | null = null;
function ensureReady(): Promise<void> {
  if (!initPromise) {
    initPromise = (async () => {
      // neverForLocation: the app only looks for lamps, it never derives a location from
      // scans, so Android 12+ doesn't need to ask for the location permission at all.
      await BleClient.initialize({ androidNeverForLocation: true });
    })().catch((e) => {
      initPromise = null;
      throw e;
    });
  }
  return initPromise.then(async () => {
    if (!(await BleClient.isEnabled())) {
      try {
        await BleClient.requestEnable();
      } catch {
        /* the check below reports it */
      }
      if (!(await BleClient.isEnabled())) throw networkError('Bluetooth ist ausgeschaltet.');
    }
  });
}

class NativeCharacteristic extends EventTarget {
  value: DataView | null = null;
  private notifying = false;

  constructor(
    readonly service: NativeService,
    readonly uuid: string,
  ) {
    super();
  }

  private get deviceId() {
    return this.service.device.id;
  }

  async readValue(): Promise<DataView> {
    const v = await perLamp(this.deviceId, () => BleClient.read(this.deviceId, this.service.uuid, this.uuid));
    this.value = v;
    return v;
  }

  async writeValueWithResponse(data: BufferSource): Promise<void> {
    await perLamp(this.deviceId, () => BleClient.write(this.deviceId, this.service.uuid, this.uuid, toDataView(data)));
  }

  async writeValueWithoutResponse(data: BufferSource): Promise<void> {
    await perLamp(this.deviceId, () =>
      BleClient.writeWithoutResponse(this.deviceId, this.service.uuid, this.uuid, toDataView(data)),
    );
  }

  async writeValue(data: BufferSource): Promise<void> {
    return this.writeValueWithResponse(data);
  }

  async startNotifications(): Promise<this> {
    if (this.notifying) return this;
    await perLamp(this.deviceId, () =>
      BleClient.startNotifications(this.deviceId, this.service.uuid, this.uuid, (v) => {
        this.value = v;
        this.dispatchEvent(new Event('characteristicvaluechanged'));
      }),
    );
    this.notifying = true;
    return this;
  }

  async stopNotifications(): Promise<this> {
    if (!this.notifying) return this;
    this.notifying = false;
    await perLamp(this.deviceId, () => BleClient.stopNotifications(this.deviceId, this.service.uuid, this.uuid)).catch(
      () => undefined,
    );
    return this;
  }

  /** The link went away - Android drops its subscriptions with it. */
  reset() {
    this.notifying = false;
  }
}

class NativeService {
  readonly isPrimary = true;
  private chars = new Map<string, NativeCharacteristic>();

  constructor(
    readonly device: NativeDevice,
    readonly uuid: string,
    private readonly charUuids: string[],
  ) {}

  async getCharacteristic(uuid: BluetoothCharacteristicUUID): Promise<NativeCharacteristic> {
    const id = norm(uuid);
    if (!this.charUuids.includes(id)) throw notFound(`No characteristic ${id} in service ${this.uuid}.`);
    let c = this.chars.get(id);
    if (!c) {
      c = new NativeCharacteristic(this, id);
      this.chars.set(id, c);
    }
    return c;
  }

  async getCharacteristics(): Promise<NativeCharacteristic[]> {
    return Promise.all(this.charUuids.map((u) => this.getCharacteristic(u)));
  }

  resetAll() {
    this.chars.forEach((c) => c.reset());
  }
}

class NativeGattServer {
  connected = false;
  private services: Map<string, NativeService> | null = null;
  private connecting: Promise<this> | null = null;
  private disconnecting: Promise<void> | null = null;
  /** Cancels the connect in progress (see disconnect()). */
  private abort: ((e: Error) => void) | null = null;

  constructor(readonly device: NativeDevice) {}

  connect(): Promise<this> {
    if (this.connected && !this.disconnecting) return Promise.resolve(this);
    if (this.connecting) return this.connecting;
    this.connecting = (async () => {
      // disconnect() then connect() right away (a fresh session): let the old link end first.
      if (this.disconnecting) await this.disconnecting;
      await ensureReady();
      const id = this.device.id;
      const aborted = new Promise<never>((_, reject) => {
        this.abort = reject;
      });
      aborted.catch(() => undefined);
      for (let attempt = 1; ; attempt++) {
        // Not queued: a new connect replaces one that was cancelled but is still pending natively.
        const link = BleClient.connect(id, () => this.onLinkLost(), { timeout: CONNECT_TIMEOUT_MS });
        try {
          await Promise.race([link, aborted]);
          break;
        } catch (e) {
          if (e === CANCELLED) {
            // Should the stack still finish connecting after all, don't leave that link up.
            link.then(() => BleClient.disconnect(id)).catch(() => undefined);
            throw networkError('Connection attempt cancelled.');
          }
          const msg = e instanceof Error ? e.message : String(e);
          // A timeout means the lamp isn't answering at all - trying again won't help.
          if (attempt >= CONNECT_TRIES || /timeout/i.test(msg)) throw networkError(msg);
          console.warn(`[native BLE] connect attempt ${attempt} failed (${msg}), retrying`);
          await sleep(CONNECT_RETRY_DELAY_MS);
        }
      }
      this.abort = null;
      this.connected = true;
      // The lamp's characteristics require an encrypted link. Android would also start
      // pairing on its own on the first refused access, but bonding up front makes the
      // order deterministic, and the bond is what lets later connects go straight through.
      try {
        if (!(await perLamp(id, () => BleClient.isBonded(id))))
          await perLamp(id, () => BleClient.createBond(id, { timeout: BOND_TIMEOUT_MS }));
      } catch (e) {
        console.warn('[native BLE] bonding failed, continuing (Android retries on first access)', e);
      }
      let svcs;
      try {
        svcs = await perLamp(id, () => BleClient.getServices(id));
      } catch (e) {
        this.disconnect();
        throw networkError(e instanceof Error ? e.message : String(e));
      }
      // The lamp dropped the link while bonding (e.g. it refused an untrusted phone).
      if (!this.connected) throw networkError('GATT Server is disconnected.');
      // Known to the app's widgets, tiles, notifications etc. from now on.
      LampBridge.rememberLamp({ id, name: this.device.name }).catch(() => undefined);
      this.services = new Map(
        svcs.map((s) => {
          const su = norm(s.uuid);
          return [su, new NativeService(this.device, su, s.characteristics.map((c) => norm(c.uuid)))];
        }),
      );
      return this;
    })().finally(() => {
      this.connecting = null;
      this.abort = null;
    });
    return this.connecting;
  }

  disconnect(): void {
    // Still connecting: cancel that (Web Bluetooth does the same - connect() rejects).
    if (this.abort && !this.connected) {
      this.abort(CANCELLED);
      this.abort = null;
      BleClient.disconnect(this.device.id).catch(() => undefined);
      return;
    }
    if (!this.connected || this.disconnecting) return;
    this.disconnecting = BleClient.disconnect(this.device.id)
      .catch(() => undefined)
      // Normally reported through the disconnect callback already; this covers a link that
      // was gone before the call.
      .then(() => this.onLinkLost())
      .finally(() => {
        this.disconnecting = null;
      });
  }

  private onLinkLost() {
    if (!this.connected) return;
    this.connected = false;
    this.services?.forEach((s) => s.resetAll());
    this.services = null;
    this.device.dispatchEvent(new Event('gattserverdisconnected'));
  }

  async getPrimaryService(uuid: BluetoothServiceUUID): Promise<NativeService> {
    if (!this.connected || !this.services) throw networkError('GATT Server is disconnected.');
    const s = this.services.get(norm(uuid));
    if (!s) throw notFound(`No service ${norm(uuid)}.`);
    return s;
  }

  async getPrimaryServices(): Promise<NativeService[]> {
    if (!this.connected || !this.services) throw networkError('GATT Server is disconnected.');
    return [...this.services.values()];
  }
}

class NativeDevice extends EventTarget {
  readonly gatt: NativeGattServer;

  constructor(
    readonly id: string,
    public name: string | undefined,
  ) {
    super();
    this.gatt = new NativeGattServer(this);
  }

  async forget(): Promise<void> {
    this.gatt.disconnect();
    const r = loadRemembered();
    delete r[this.id];
    saveRemembered(r);
    devices.delete(this.id);
    LampBridge.forgetLamp({ id: this.id }).catch(() => undefined);
  }
}

// One object per lamp for the whole session, like Chrome: the same id always yields the
// same device, so listeners and the connected state stay attached to it.
const devices = new Map<string, NativeDevice>();
function deviceFor(id: string, name?: string): NativeDevice {
  let d = devices.get(id);
  if (!d) {
    d = new NativeDevice(id, name);
    devices.set(id, d);
  } else if (name) {
    d.name = name;
  }
  return d;
}

function remember(d: BleDevice) {
  const r = loadRemembered();
  r[d.deviceId] = d.name || r[d.deviceId] || '';
  saveRemembered(r);
}

type Filter = { services?: BluetoothServiceUUID[]; name?: string; namePrefix?: string };

const nativeBluetooth = {
  async getAvailability() {
    try {
      await ensureReady();
      return true;
    } catch {
      return false;
    }
  },

  async requestDevice(opts: { filters?: Filter[]; acceptAllDevices?: boolean; optionalServices?: BluetoothServiceUUID[] }) {
    await ensureReady();
    const req: RequestBleDeviceOptions = {
      optionalServices: (opts.optionalServices || []).map(norm),
    };
    if (!opts.acceptAllDevices) {
      const filters = opts.filters || [];
      // Android matches a device if it fits ANY of these, same as a Web Bluetooth filter list.
      const services = filters.flatMap((f) => (f.services || []).map(norm));
      if (services.length) req.services = services;
      const name = filters.find((f) => f.name)?.name;
      if (name) req.name = name;
      const namePrefix = filters.find((f) => f.namePrefix)?.namePrefix;
      if (namePrefix) req.namePrefix = namePrefix;
    }
    let picked: BleDevice;
    try {
      picked = await BleClient.requestDevice(req);
    } catch (e) {
      const msg = e instanceof Error ? e.message : String(e);
      // Cancelled / nothing found: what Web Bluetooth reports as NotFoundError, which the
      // UI treats as "no selection" (and offers the unfiltered search), not as a failure.
      if (/cancel|no device/i.test(msg)) throw notFound(msg);
      throw e;
    }
    remember(picked);
    return deviceFor(picked.deviceId, picked.name);
  },

  async getDevices() {
    return Object.entries(loadRemembered()).map(([id, name]) => deviceFor(id, name || undefined));
  },
};

export function installNativeBluetooth() {
  BleClient.disableQueue(); // see perLamp()
  Object.defineProperty(navigator, 'bluetooth', {
    value: nativeBluetooth,
    configurable: true,
  });
}
