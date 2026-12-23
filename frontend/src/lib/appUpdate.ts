import { CapacitorHttp } from '@capacitor/core';

/** Where CI publishes the Android app, next to the web app it is built from. */
export const ANDROID_APK_URL = 'https://licht.kellerbase.de/android/Quarzlampe.apk';
const ANDROID_VERSION_URL = 'https://licht.kellerbase.de/android/version.json';

/**
 * Android app only: whether a newer APK than this one has been published. Goes through
 * the native HTTP client - the app's own pages are served from https://localhost, and a
 * plain fetch to licht.kellerbase.de would be blocked as cross-origin.
 */
export async function newerAndroidVersionAvailable(): Promise<boolean> {
  if (!__APP_VERSION_CODE__) return false; // local build, no version to compare
  try {
    const res = await CapacitorHttp.get({ url: ANDROID_VERSION_URL, responseType: 'json' });
    if (res.status !== 200) return false;
    const data = typeof res.data === 'string' ? JSON.parse(res.data) : res.data;
    return Number(data?.versionCode) > __APP_VERSION_CODE__;
  } catch {
    return false; // offline - just ask again next start
  }
}
