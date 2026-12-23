import { Capacitor, CapacitorHttp, registerPlugin, type PluginListenerHandle } from '@capacitor/core';
import { notify } from './notify';

/** Where CI publishes the Android app, next to the web app it is built from. */
export const ANDROID_APK_URL = 'https://licht.kellerbase.de/android/Quarzlampe.apk';
const ANDROID_VERSION_URL = 'https://licht.kellerbase.de/android/version.json';

/** Native side: frontend/android/app/src/main/java/de/kellerbase/quarzlampe/AppUpdatePlugin.java */
type AppUpdatePlugin = {
  getInfo(): Promise<{ versionCode: number; versionName: string; canInstall: boolean }>;
  openInstallPermissionSettings(): Promise<void>;
  downloadAndInstall(opts: { url: string }): Promise<void>;
  addListener(event: 'progress', cb: (e: { percent: number }) => void): Promise<PluginListenerHandle>;
};
const AppUpdate = registerPlugin<AppUpdatePlugin>('AppUpdate');

export const isAndroidApp = () => Capacitor.isNativePlatform() && Capacitor.getPlatform() === 'android';

export async function installedAndroidVersion() {
  return AppUpdate.getInfo();
}

/**
 * The published app's version, or null if it can't be reached. Goes through the native
 * HTTP client: the app's own pages are served from https://localhost, and a plain fetch
 * to licht.kellerbase.de would be blocked as cross-origin.
 */
export async function latestAndroidVersion(): Promise<{ versionCode: number; versionName: string } | null> {
  try {
    const res = await CapacitorHttp.get({ url: ANDROID_VERSION_URL, responseType: 'json' });
    if (res.status !== 200) return null;
    const data = typeof res.data === 'string' ? JSON.parse(res.data) : res.data;
    const versionCode = Number(data?.versionCode);
    return versionCode ? { versionCode, versionName: String(data?.versionName ?? versionCode) } : null;
  } catch {
    return null;
  }
}

/** The newer published version's name, or null when this app is current (or offline). */
export async function androidUpdateAvailable(): Promise<string | null> {
  const [installed, latest] = await Promise.all([installedAndroidVersion().catch(() => null), latestAndroidVersion()]);
  if (!installed || !latest) return null;
  return latest.versionCode > installed.versionCode ? latest.versionName : null;
}

type T = (key: string, fallback: string) => string;
const PROGRESS_TOAST = 'app-update-progress';

/**
 * Downloads the newest APK and opens Android's install dialog for it. The first time,
 * Android has to be told that this app may install updates - that opens the settings page
 * instead, and the user taps "update" again afterwards.
 */
export async function runAndroidUpdate(t: T): Promise<void> {
  const info = await AppUpdate.getInfo();
  if (!info.canInstall) {
    notify.info(
      t(
        'app.updateAllowInstall',
        'Allow Quarzlampe to install apps on the page that just opened, then come back and tap "Update" again.',
      ),
      { id: 'app-update-permission', duration: 0, action: { label: t('app.updateNow', 'Update'), onClick: () => runAndroidUpdate(t) } },
    );
    await AppUpdate.openInstallPermissionSettings();
    return;
  }
  notify.dismiss('app-update-permission');
  notify.info(t('app.updateDownloading', 'Downloading update...'), { id: PROGRESS_TOAST, duration: 0, progress: 0 });
  const sub = await AppUpdate.addListener('progress', ({ percent }) => {
    notify.update(PROGRESS_TOAST, { progress: Math.min(percent, 99) / 100 });
  });
  try {
    await AppUpdate.downloadAndInstall({ url: ANDROID_APK_URL });
    notify.dismiss(PROGRESS_TOAST);
  } catch (e) {
    console.warn('update failed', e);
    notify.failed(t('app.updateFailedPlain', "The update couldn't be downloaded."), {
      action: { label: t('btn.retry', 'Retry'), onClick: () => runAndroidUpdate(t) },
    });
  } finally {
    sub.remove();
  }
}
