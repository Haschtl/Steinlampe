import type { CapacitorConfig } from '@capacitor/cli';

// Android app: the same web app, bundled into the APK, with Bluetooth going through
// Android's native BLE stack instead of Web Bluetooth (see src/lib/nativeBluetooth.ts).
const config: CapacitorConfig = {
  appId: 'de.kellerbase.quarzlampe',
  appName: 'Quarzlampe',
  webDir: 'dist',
  backgroundColor: '#0b0f1a',
  plugins: {
    // Light status/navigation bar icons on the app's dark background.
    SystemBars: { style: 'DARK' },
  },
  android: {
    // OTA firmware files are fetched from the bundled assets; nothing needs cleartext.
    allowMixedContent: false,
  },
};

export default config;
