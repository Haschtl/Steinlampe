import { defineConfig } from 'vite';
import { fileURLToPath, URL } from 'node:url';
import react from '@vitejs/plugin-react';

export default defineConfig({
  base: './',
  define: {
    // Android app build number (CI's commit count) - lets the app tell whether a newer
    // APK has been published. 0 in local builds, which never offer an update.
    __APP_VERSION_CODE__: JSON.stringify(Number(process.env.QL_VERSION_CODE || 0)),
  },
  plugins: [react()],
  resolve: {
    alias: {
      '@': fileURLToPath(new URL('./src', import.meta.url)),
    },
  },
  server: {
    port: 5173,
  },
});
