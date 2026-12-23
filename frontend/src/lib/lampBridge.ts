import { Capacitor, registerPlugin, type PluginListenerHandle } from '@capacitor/core';

/** Per-lamp settings of the Android app's own features (tile, widget, notifications, alarm, Tasker/NFC). */
export type LampFeatures = {
  name: string;
  /** Quick settings tile slot 1-3, 0 = none. */
  tile?: number;
  /** Tasker & co. and NFC tags may control this lamp. */
  automation?: boolean;
  notify?: { enabled: boolean; apps: string[]; pattern: string };
  wake?: { enabled: boolean; leadMin: number; bri: number };
  /** On while a call is running, off again afterwards. */
  onAir?: boolean;
  state?: { on: boolean; bri: number; at: number };
};

export type LampBridgeConfig = { lastLamp?: string; lamps: Record<string, LampFeatures> };

export type AppEntry = { pkg: string; label: string; icon: string };

/** Native side: frontend/android/app/src/main/java/de/kellerbase/quarzlampe/LampBridgePlugin.java */
type LampBridgePlugin = {
  getConfig(): Promise<{ config: LampBridgeConfig }>;
  setConfig(opts: { config: LampBridgeConfig }): Promise<void>;
  rememberLamp(opts: { id: string; name?: string }): Promise<void>;
  setLampNames(opts: { names: Record<string, string> }): Promise<void>;
  forgetLamp(opts: { id: string }): Promise<void>;
  test(opts: { id: string; command: string }): Promise<void>;
  notificationAccess(): Promise<{ granted: boolean }>;
  openNotificationAccess(): Promise<void>;
  listApps(): Promise<{ apps: AppEntry[] }>;
  alarmInfo(): Promise<{ nextAlarm: number | null; exact: boolean; starts: Record<string, number> }>;
  openExactAlarmSettings(): Promise<void>;
  nfcStatus(): Promise<{ available: boolean; enabled: boolean }>;
  openNfcSettings(): Promise<void>;
  writeNfcTag(opts: { uri: string }): Promise<void>;
  cancelNfcWrite(): Promise<void>;
  addListener(event: 'nfcError', cb: (e: { error: string }) => void): Promise<PluginListenerHandle>;
};

export const LampBridge = registerPlugin<LampBridgePlugin>('LampBridge');

export const hasLampBridge = () => Capacitor.isNativePlatform() && Capacitor.getPlatform() === 'android';

/** Commands an NFC tag (or Tasker) may carry: quarzlampe://cmd?c=<command>&lamp=<id> */
export function nfcCommandUri(command: string, lampId: string): string {
  return `quarzlampe://cmd?c=${encodeURIComponent(command)}&lamp=${encodeURIComponent(lampId)}`;
}
