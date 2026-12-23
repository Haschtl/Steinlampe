import React from 'react';
import ReactDOM from 'react-dom/client';
import { RouterProvider } from '@tanstack/react-router';
import { router } from './router';
import './index.css';
import { I18nProvider } from './i18n';
import { ConnectionProvider } from './context/connection';
import { Capacitor } from '@capacitor/core';
import { installNativeBluetooth } from './lib/nativeBluetooth';

// Android app: Bluetooth goes through Android's own BLE stack (see nativeBluetooth.ts).
// Must happen before anything below touches navigator.bluetooth.
const isNativeApp = Capacitor.isNativePlatform();
if (isNativeApp) installNativeBluetooth();

// Set theme before React renders to avoid flicker
(() => {
  const prefersDark = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches;
  const fallback = prefersDark ? 'fancy' : 'fancy-light';
  const theme = localStorage.getItem('ql-theme') || fallback;
  document.body.setAttribute('data-theme', theme);
})();

ReactDOM.createRoot(document.getElementById('root') as HTMLElement).render(
  <React.StrictMode>
    <I18nProvider>
      <ConnectionProvider>
        <RouterProvider router={router} />
      </ConnectionProvider>
    </I18nProvider>
  </React.StrictMode>,
);

// Not in the Android app: its files ship inside the APK, and a service worker cache
// would keep serving the old ones after the app is updated.
if ('serviceWorker' in navigator && import.meta.env.PROD && !isNativeApp) {
  window.addEventListener('load', () => {
    navigator.serviceWorker.register('./sw.js').catch((err) => {
      console.warn('SW registration failed', err);
    });
  });
}
