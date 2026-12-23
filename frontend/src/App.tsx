import { Suspense, useCallback, useEffect, useRef, useState } from 'react';
import { Link, useRouterState } from '@tanstack/react-router';
import { Button } from '@/components/ui/button';
import { Input } from '@/components/ui/input';
import { Bluetooth, Check, Copy, Filter, Hand, HelpCircle, Home, Loader2, LogOut, Radio, Send, Settings, Trash2, Wand2, Wrench, Sliders } from 'lucide-react';
import { X } from 'lucide-react';
import { Notifier, notify, useFlash } from './lib/notify';
import { ConnectionLine } from './components/ConnectionLine';
import { AnimatePresence, motion } from 'framer-motion';
import { useConnection } from './context/connection';
import { Trans, useI18n } from './i18n';
import { AnimatedOutlet } from './components/PageTransition';
import { androidUpdateAvailable, isAndroidApp, runAndroidUpdate } from './lib/appUpdate';
import { LampBridge } from './lib/lampBridge';

const NAV_INACTIVE_CLASS =
  'border-border text-text hover:border-accent hover:text-accent bg-panel/10 hover:bg-panel/60 focus-visible:bg-panel/70';
const NAV_ACTIVE_CLASS =
  'border-accent text-accent bg-panel hover:bg-panel/70 focus-visible:bg-panel/80 bg-accent/10 ring-1 ring-accent';

export function RootLayout() {
  const { t } = useI18n();
  const {
    status,
    deviceName,
    log,
    liveLog,
    setLiveLog,
    filterParsed,
    setFilterParsed,
    connectBle,
    connectKnownBleDevice,
    knownDevices,
    autoReconnectState,
    autoReconnectDeviceName,
    issue,
    pairPending,
    disconnect,
    refreshStatus,
    sendCmd,
    setLog,
    devLogVisible,
  } = useConnection();
  const pathname = useRouterState({ select: (s) => s.location.pathname });
  const [logOpen, setLogOpen] = useState(false);
  const [commandInput, setCommandInput] = useState('');
  const [commandHistory, setCommandHistory] = useState<string[]>([]);
  const [showConnectOverlay, setShowConnectOverlay] = useState(true);
  const [pendingCfg, setPendingCfg] = useState<string | null>(null);
  const [updateVersion, setUpdateVersion] = useState<string | null>(null);
  const [logCopied, flashLogCopied] = useFlash();
  const connectingTo = status.connecting || autoReconnectState === 'connecting' ? autoReconnectDeviceName || '' : null;
  const retryIssue = (i: NonNullable<typeof issue>) => {
    if (i.id && knownDevices[i.id]) connectKnownBleDevice(i.id);
    else setShowConnectOverlay(true);
  };
  // The lamp's own confirmation window (BLE_PAIR_TIMEOUT_MS in the firmware).
  const [pairLeft, setPairLeft] = useState(20);
  useEffect(() => {
    if (!pairPending) return;
    const until = Date.now() + 20000;
    setPairLeft(20);
    const iv = setInterval(() => setPairLeft(Math.max(0, Math.ceil((until - Date.now()) / 1000))), 500);
    return () => clearInterval(iv);
  }, [pairPending]);

  const iconHref = `${import.meta.env.BASE_URL}icon-lamp.svg`;
  const headerTitle =
    status.connected && (status.deviceName || deviceName)
      ? (() => {
          const n = status.deviceName || deviceName;
          if (!n) return 'Quarzlampe';
          const lower = n.toLowerCase();
          const uuidLike = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(n.trim());
          if (n.trim().startsWith('{') || lower.includes('bluetoothserviceclassid') || uuidLike) return 'Quarzlampe';
          return n;
        })()
      : status.connected
        ? 'Quarzlampe'
        : t('status.notConnected', 'Not connected');
  const logLines = log.slice(-150);
  const logRef = useRef<HTMLDivElement | null>(null);
  const lastStatusAge = status.lastStatusAt ? Date.now() - status.lastStatusAt : null;
  const isStale = status.connected && lastStatusAge !== null && lastStatusAge > 25000; // 25s without update
  const [lastPulseTs, setLastPulseTs] = useState<number | null>(null);
  const lastPulseRef = useRef<number>(0);

  useEffect(() => {
    if (!status.connected) setShowConnectOverlay(true);
  }, [status.connected]);

  // Android app: widgets, tiles etc. show the lamps under the names given here.
  useEffect(() => {
    if (!isAndroidApp()) return;
    LampBridge.setLampNames({ names: knownDevices }).catch(() => undefined);
  }, [knownDevices]);

  // Android app: offer a newer version once per start; it updates itself in place.
  useEffect(() => {
    if (!isAndroidApp()) return;
    androidUpdateAvailable().then((newer) => {
      if (newer && localStorage.getItem('ql-update-dismissed') !== newer) setUpdateVersion(newer);
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  useEffect(() => {
    const prefersDark = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches;
    const fallback = prefersDark ? 'fancy' : 'fancy-light';
    const theme = localStorage.getItem('ql-theme') || fallback;
    document.body.setAttribute('data-theme', theme);
  }, []);

  useEffect(() => {
    const params = new URLSearchParams(window.location.search);
    const cfg = params.get('cfg');
    if (cfg) {
      try {
        setPendingCfg(decodeURIComponent(cfg));
      } catch {
        setPendingCfg(cfg);
      }
    }
  }, []);

  // The "stale" indicator above no longer needs its own polling effect -
  // the firmware now pushes an unconditional HEARTBEAT| line every ~8s on
  // its own (comms.cpp's pollCommunications(), see print.cpp's
  // printHeartbeat()), parsed in status.ts purely to bump lastStatusAt.
  // Used to call refreshStatus() (the full "status raw" round-trip,
  // ~400-600 bytes / 20-30 indicate chunks at the 23-byte BLE MTU) here
  // every 10s for the *entire* connected session - by far the biggest
  // recurring BLE cost in normal idle use. See memory: web app heartbeat
  // was full status fetch.

  useEffect(() => {
    if (status.connected) setShowConnectOverlay(false);
  }, [status.connected]);

  useEffect(() => {
    if (status.lastStatusAt) {
      const now = Date.now();
      if (now - lastPulseRef.current > 1500) {
        lastPulseRef.current = now;
        setLastPulseTs(now);
      }
    }
  }, [status.lastStatusAt]);

  useEffect(() => {
    if (liveLog && logRef.current) {
      logRef.current.scrollTop = logRef.current.scrollHeight;
    }
  }, [logLines.length, liveLog]);

  const handleCommandSend = useCallback(
    (val: string) => {
      const trimmed = val.trim();
      if (!trimmed) return;
      sendCmd(trimmed);
      setCommandHistory((prev) => [...prev.slice(-99), trimmed]);
      // History position stays at "end" after send; next ArrowUp starts from latest
      setCommandInput('');
    },
    [sendCmd],
  );
  const clearPendingCfg = useCallback(() => {
    const url = new URL(window.location.href);
    url.searchParams.delete('cfg');
    window.history.replaceState({}, '', url.toString());
    setPendingCfg(null);
  }, []);

  const applyPendingCfg = useCallback(() => {
    if (!pendingCfg) return;
    sendCmd(pendingCfg).catch((e) => console.warn(e));
    clearPendingCfg();
  }, [clearPendingCfg, pendingCfg, sendCmd]);

  const tabs = [
    { to: '/' as const, label: t('nav.home', 'Home'), icon: <Home className="h-4 w-4" />, exact: true },
    { to: '/actions' as const, label: t('nav.actions', 'Extras'), icon: <Wand2 className="h-4 w-4" /> },
    { to: '/filters' as const, label: t('nav.filters', 'Filters'), icon: <Sliders className="h-4 w-4" /> },
    { to: '/advanced' as const, label: t('nav.hardware', 'Hardware'), icon: <Wrench className="h-4 w-4" /> },
    { to: '/settings' as const, label: t('nav.settings', 'Settings'), icon: <Settings className="h-4 w-4" /> },
    { to: '/help' as const, label: t('nav.help', 'Help'), icon: <HelpCircle className="h-4 w-4" /> },
  ];

  return (
    <>
      <div className="min-h-screen bg-bg text-text">
        {pendingCfg && (
          <div className="fixed bottom-4 right-4 z-50 flex items-center gap-2 rounded-full border border-border bg-panel/90 px-3 py-2 shadow-lg backdrop-blur">
            <Button size="sm" variant="primary" onClick={applyPendingCfg}>
              <Send className="mr-1 h-4 w-4" /> {t("btn.applyLink", "Apply settings")}
            </Button>
            <button
              type="button"
              className="rounded-full p-1 text-muted hover:text-text"
              onClick={clearPendingCfg}
              aria-label={t("btn.close", "Close")}
            >
              <X className="h-4 w-4" />
            </button>
          </div>
        )}
        <AnimatePresence>
          {showConnectOverlay && !status.connected && (
            <motion.div
              key="connect-overlay"
              initial={{ opacity: 0 }}
              animate={{ opacity: 1 }}
              exit={{ opacity: 0 }}
              className="fixed inset-0 z-50 flex items-center justify-center bg-black/60 backdrop-blur-md px-3"
            >
              <motion.div
                initial={{ scale: 0.9, opacity: 0 }}
                animate={{ scale: 1, opacity: 1 }}
                exit={{ scale: 0.95, opacity: 0 }}
                transition={{ duration: 0.3, ease: "easeOut" }}
                className="w-full max-w-lg rounded-3xl border border-border/80 bg-panel/90 p-6 shadow-2xl"
              >
                <h2 className="mb-4 text-center text-2xl font-semibold text-text drop-shadow">
                  <Trans k="title.app">Quarzlampe</Trans>
                </h2>
                <p className={`text-center text-muted text-sm ${connectingTo !== null || issue ? 'mb-2' : 'mb-6'}`}>
                  {t('connect.intro', 'Connect, or skip to look around the app.')}
                </p>
                <ConnectionLine
                  issue={issue}
                  connectingTo={connectingTo}
                  onRetry={(i) => {
                    if (i.id && knownDevices[i.id]) {
                      setShowConnectOverlay(false);
                      connectKnownBleDevice(i.id);
                    }
                  }}
                  onSearch={() => {
                    setShowConnectOverlay(false);
                    connectBle();
                  }}
                  className="mb-4 justify-center"
                />
                {Object.keys(knownDevices || {}).length > 0 && (
                  <div className="mb-5 flex flex-col gap-2">
                    {Object.entries(knownDevices).map(([id, name]) => (
                      <Button
                        key={id}
                        variant="secondary"
                        className="h-12 justify-start text-base"
                        onClick={() => {
                          setShowConnectOverlay(false);
                          connectKnownBleDevice(id);
                        }}
                      >
                        <Bluetooth className="mr-2 h-5 w-5 shrink-0" />
                        <span className="truncate">{name}</span>
                      </Button>
                    ))}
                  </div>
                )}
                <div className="grid gap-3">
                  <Button
                    size="md"
                    variant="primary"
                    className="h-16 text-base"
                    onClick={() => {
                      setShowConnectOverlay(false);
                      connectBle();
                    }}
                  >
                    <Bluetooth className="mr-2 h-6 w-6" /> BLE verbinden
                  </Button>
                </div>
                <div className="mt-6 text-center">
                  <Button
                    variant="ghost"
                    onClick={() => setShowConnectOverlay(false)}
                  >
                    Skip
                  </Button>
                </div>
              </motion.div>
            </motion.div>
          )}
        </AnimatePresence>
        <AnimatePresence>
          {status.connected && !status.statusReady && (
            <motion.div
              key="status-loading-overlay"
              initial={{ opacity: 0 }}
              animate={{ opacity: 1 }}
              exit={{ opacity: 0 }}
              className="fixed inset-0 z-50 flex items-center justify-center bg-black/60 backdrop-blur-md px-3"
            >
              <motion.div
                initial={{ scale: 0.9, opacity: 0 }}
                animate={{ scale: 1, opacity: 1 }}
                exit={{ scale: 0.95, opacity: 0 }}
                transition={{ duration: 0.3, ease: "easeOut" }}
                className="flex flex-col items-center gap-3 rounded-3xl border border-border/80 bg-panel/90 p-6 shadow-2xl"
              >
                {pairPending ? (
                  <>
                    <Hand className="h-8 w-8 text-accent" />
                    <p className="text-base font-semibold text-text">{t('pair.title', 'Confirm at the lamp')}</p>
                    <p className="max-w-xs text-center text-sm text-muted">
                      {t('pair.body', 'Flip the switch on the lamp once or turn its knob a little - then it remembers this device.')}
                    </p>
                    <p className="text-xs tabular-nums text-muted">
                      {pairLeft > 0
                        ? t('pair.left', '{s} s left').replace('{s}', String(pairLeft))
                        : t('pair.expired', 'Time is up - connect again to retry.')}
                    </p>
                  </>
                ) : (
                  <>
                    <Loader2 className="h-8 w-8 animate-spin text-accent" />
                    <p className="text-sm text-muted">{t('status.loadingState', 'Loading lamp status…')}</p>
                  </>
                )}
                <Button
                  variant="ghost"
                  size="sm"
                  onClick={() => {
                    disconnect();
                    setShowConnectOverlay(true);
                  }}
                >
                  Skip
                </Button>
              </motion.div>
            </motion.div>
          )}
        </AnimatePresence>
        <header className="sticky top-0 z-10 bg-header backdrop-blur-sm px-4 py-3 shadow-lg shadow-black/20">
          <div className="mx-auto flex max-w-6xl flex-col gap-3">
            <div className="flex flex-wrap items-center gap-3">
              <img
                src={iconHref}
                alt="Lamp Icon"
                className="h-10 w-10 rounded-lg border border-border bg-panel p-1.5"
              />
              <div className="flex flex-1 flex-col">
                <h1 className="text-xl font-semibold tracking-wide">
                  {headerTitle}
                </h1>
                {!status.connected && (
                  <ConnectionLine issue={issue} connectingTo={connectingTo} onRetry={retryIssue} onSearch={connectBle} />
                )}
              </div>
              <div className="flex flex-wrap items-center gap-2">
                {status.connected ? (
                  <Button onClick={disconnect} title={t("btn.disconnect", "Disconnect")}>
                    <LogOut className="sm:mr-1 h-4 w-4" />
                    <span className="hidden sm:inline">{t("btn.disconnect", "Disconnect")}</span>
                  </Button>
                ) : (
                  <Button
                    variant="primary"
                    onClick={() => {
                      // Remembered lamps first (the same picker as at startup); the search
                      // for a new one is one more tap from there.
                      if (Object.keys(knownDevices || {}).length > 0) setShowConnectOverlay(true);
                      else connectBle();
                    }}
                    disabled={status.connecting && Object.keys(knownDevices || {}).length === 0}
                  >
                    <Bluetooth className="mr-1 h-4 w-4" /> BLE
                  </Button>
                )}
              </div>
            </div>

            {updateVersion && (
              <div className="flex items-center gap-3 rounded-lg border border-accent/40 bg-accent/10 px-3 py-2 text-sm">
                <span className="min-w-0 flex-1">{t('app.updateAvailable', 'A new version of the app is available.')}</span>
                <button
                  type="button"
                  className="shrink-0 font-semibold text-accent hover:underline"
                  onClick={() => {
                    setUpdateVersion(null);
                    runAndroidUpdate(t);
                  }}
                >
                  {t('app.updateNow', 'Update')}
                </button>
                <button
                  type="button"
                  className="shrink-0 text-muted hover:text-text"
                  title={t('btn.later', 'Later')}
                  onClick={() => {
                    localStorage.setItem('ql-update-dismissed', updateVersion);
                    setUpdateVersion(null);
                  }}
                >
                  <X className="h-4 w-4" />
                </button>
              </div>
            )}

            <div className="flex flex-wrap items-center gap-2">
              {tabs.map((tab) => (
                <Link
                  key={tab.to}
                  to={tab.to}
                  activeOptions={tab.exact ? { exact: true } : undefined}
                  className="btn flex items-center gap-2"
                  inactiveProps={{ className: NAV_INACTIVE_CLASS }}
                  activeProps={{ className: NAV_ACTIVE_CLASS }}
                >
                  {tab.icon}
                  <span className="hidden sm:inline">{tab.label}</span>
                </Link>
              ))}
              {/* <div className="flex items-center gap-2">
                 <Button
  variant="ghost"
  size="sm"
  style={{
    borderRadius:"50%"
  }}
  className="rounded-full p-2 h-9 w-9 justify-center"
  onClick={refreshStatus}
>
   <span
                    className={`inline-flex h-3 w-3 rounded-full ${
                      status.patternCount > 0 &&
                      status.brightness !== undefined &&
                      status.rampOnMs !== undefined &&
                      status.rampOffMs !== undefined &&
                      status.customLen !== undefined &&
                      status.customStepMs !== undefined
                        ? "bg-sky-300 shadow-[0_0_12px_rgba(125,211,252,0.7)]"
                        : "bg-slate-500/60"
                    }`}
                    title="Settings loaded"
                  />
                </Button>
              </div> */}
            </div>
          </div>
        </header>

        <main className={`relative mx-auto max-w-6xl px-4 py-4 ${devLogVisible ? 'pb-32' : 'pb-8'}`}>
          {/* Route components are code-split (router.tsx's lazyRouteComponent) - this
              catches the brief loading state for whichever chunk hasn't been fetched yet. */}
          <Suspense
            fallback={
              <div className="flex items-center justify-center py-20 text-muted">
                <Loader2 className="h-6 w-6 animate-spin" />
              </div>
            }
          >
            <AnimatedOutlet />
          </Suspense>
          <motion.div
            key={`${pathname}-glow`}
            className="pointer-events-none absolute -inset-10 -z-10 hidden md:block"
            initial={{ opacity: 0, scale: 0.9, rotate: -2 }}
            animate={{
              opacity: 0.75,
              scale: 1,
              rotate: 0,
              transition: { duration: 0.8, ease: "easeOut" },
            }}
            exit={{
              opacity: 0,
              scale: 0.95,
              rotate: 1,
              transition: { duration: 0.35 },
            }}
            style={{
              background:
                "radial-gradient(65% 45% at 50% 35%, rgba(var(--accent-rgb),0.22), transparent 60%)," +
                "radial-gradient(40% 35% at 25% 65%, rgba(130,200,255,0.12), transparent 65%)," +
                "radial-gradient(35% 30% at 75% 70%, rgba(255,180,120,0.12), transparent 70%)",
              filter: "blur(46px)",
            }}
          />
          <motion.div
            key={`${pathname}-facet`}
            className="pointer-events-none absolute -inset-12 -z-20 hidden md:block"
            initial={{ opacity: 0, scale: 1 }}
            animate={{
              opacity: 0.35,
              scale: 1,
              transition: { duration: 1.1, ease: "easeOut" },
            }}
            exit={{ opacity: 0, transition: { duration: 0.4 } }}
            style={{
              background:
                "conic-gradient(from 120deg at 50% 40%, rgba(255,255,255,0.08), rgba(var(--accent-rgb),0.05), rgba(255,200,150,0.06), rgba(0,0,0,0.04), rgba(255,255,255,0.08))",
              mixBlendMode: "screen",
              filter: "blur(30px)",
            }}
          />
        </main>

        {devLogVisible && (
        <footer className="sticky bottom-0 z-20 border-t border-border/60 backdrop-blur-sm relative">
          <div
            className="pointer-events-none absolute -top-3 inset-x-0 h-4 bg-gradient-to-t from-bg/0 via-bg/0 to-transparent"
            aria-hidden
          />
          <div className="mx-auto max-w-6xl px-4 py-2">
            <div
              role="button"
              tabIndex={0}
              onClick={() => setLogOpen((v) => !v)}
              onKeyDown={(e) => {
                if (e.key === "Enter" || e.key === " ") {
                  e.preventDefault();
                  setLogOpen((v) => !v);
                }
              }}
              className="flex w-full cursor-pointer items-center justify-between rounded-lg border border-border bg-panel px-3 py-2 text-left hover:border-accent"
            >
              <div className="flex items-center gap-2">
                <span className="font-semibold">
                  <Trans k="title.log">Log</Trans>
                </span>
                {log.length > 0 && (
                  <span className="text-xs text-muted">
                    ({log.length} {t("log.lines", "lines")})
                  </span>
                )}
              </div>
              <div className="flex items-center gap-2 text-xs text-muted">
                <span>
                  {status.connected
                    ? !status.statusReady
                      ? t("status.loadingData", "Verbinde…")
                      : isStale
                        ? `${t("status.connected", "Connected")} (no status)`
                        : t("status.connected", "Connected")
                    : t("status.disconnected", "Not connected")}
                </span>
                <span>•</span>
                <button
                  type="button"
                  className="relative inline-flex h-7 w-7 items-center justify-center rounded-full border border-border/70 bg-panel/60 text-xs font-semibold overflow-hidden"
                  title={
                    status.lastStatusAt
                      ? new Date(status.lastStatusAt).toLocaleTimeString()
                      : t("status.last", "Last status")
                  }
                  onClick={(e) => {e.stopPropagation();e.preventDefault();refreshStatus()}}
                >
                  <span className="sr-only">Status</span>
                  <span
                    className={`absolute inset-[6px] rounded-full ${
                      status.connected
                        ? !status.statusReady
                          ? "bg-yellow-500/40 animate-pulse"
                          : isStale
                            ? "bg-amber-500/40"
                            : "bg-green-500/40"
                        : status.connecting
                        ? "bg-yellow-500/30"
                        : "bg-red-500/30"
                    }`}
                  />
                  <span className="absolute inset-0 rounded-full bg-accent/10 blur" />
                  {lastPulseTs && lastStatusAge !== null && Date.now() - lastPulseTs < 1200 && (
                    <span className="absolute inset-0 animate-ping rounded-full bg-accent/35 blur-sm" />
                  )}
                </button>
              </div>
            </div>

            {logOpen && (
              <div className="mt-2 space-y-2">
                <div className="flex items-center gap-1">
                  <button
                    type="button"
                    title={liveLog ? t('log.liveOn', 'Live log: on') : t('log.liveOff', 'Live log: off')}
                    onClick={() => setLiveLog(!liveLog)}
                    className={`inline-flex h-7 w-7 items-center justify-center rounded-md border transition ${
                      liveLog ? 'border-accent bg-accent/15 text-accent' : 'border-border/70 text-muted hover:text-text'
                    }`}
                  >
                    <Radio className="h-3.5 w-3.5" />
                  </button>
                  <button
                    type="button"
                    title={filterParsed ? t('log.filterOn', 'Filter status lines: on') : t('log.filterOff', 'Filter status lines: off')}
                    onClick={() => setFilterParsed(!filterParsed)}
                    className={`inline-flex h-7 w-7 items-center justify-center rounded-md border transition ${
                      filterParsed ? 'border-accent bg-accent/15 text-accent' : 'border-border/70 text-muted hover:text-text'
                    }`}
                  >
                    <Filter className="h-3.5 w-3.5" />
                  </button>
                  <div className="mx-1 h-5 w-px bg-border/70" aria-hidden />
                  <Button size="sm" variant="ghost" title={t('btn.clear', 'Clear')} onClick={() => setLog([])}>
                    <Trash2 className="h-3.5 w-3.5" />
                  </Button>
                  <Button
                    size="sm"
                    variant="ghost"
                    title={t('btn.copy', 'Copy')}
                    onClick={async () => {
                      const text = log
                        .map((l) => `${new Date(l.ts).toLocaleTimeString([], { hour12: false })} ${l.line}`)
                        .join('\n');
                      try {
                        await navigator.clipboard.writeText(text);
                        flashLogCopied();
                      } catch {
                        notify.failed(t('log.copyFailed', "Couldn't copy the log."));
                      }
                    }}
                  >
                    {logCopied ? <Check className="h-3.5 w-3.5 text-accent" /> : <Copy className="h-3.5 w-3.5" />}
                  </Button>
                </div>
                <div
                  ref={logRef}
                  className="max-h-64 overflow-y-auto rounded-lg border border-border bg-bg p-3 font-mono text-sm text-accent space-y-1 shadow-inner"
                >
                  {logLines.length === 0 && (
                    <p className="text-muted">Waiting for connection…</p>
                  )}
                  {logLines.map((l, idx) => (
                    <div
                      key={`${l.ts}-${idx}`}
                      className="flex items-start gap-2 border-b border-border/40 pb-1 last:border-b-0 last:pb-0"
                    >
                      <span className="rounded bg-[#10172a] px-2 py-0.5 text-[11px] text-muted">
                        {new Date(l.ts).toLocaleTimeString([], {
                          hour12: false,
                        })}
                      </span>
                      <span className="text-accent whitespace-pre-wrap">
                        {l.line}
                      </span>
                    </div>
                  ))}
                </div>
                <div className="flex items-stretch overflow-hidden rounded-md border border-border">
                  <Input
                    className="w-full border-none"
                    placeholder={t("input.command", "Type command")}
                    value={commandInput}
                    onChange={(e) => setCommandInput(e.target.value)}
                    onKeyDown={(e) => {
                      if (e.key === "Enter") {
                        e.preventDefault();
                        handleCommandSend(commandInput);
                      } else if (e.key === "ArrowUp") {
                        e.preventDefault();
                        // up: walk backward through history
                        setCommandInput((current) => {
                          const idx = commandHistory.lastIndexOf(current);
                          const startIdx =
                            idx >= 0 ? idx - 1 : commandHistory.length - 1;
                          const nextIdx = Math.max(startIdx, 0);
                          return commandHistory[nextIdx] ?? current;
                        });
                      } else if (e.key === "ArrowDown") {
                        e.preventDefault();
                        // down: walk forward; if past the end, clear
                        const idx = commandHistory.indexOf(commandInput);
                        const nextIdx =
                          idx >= 0 ? idx + 1 : commandHistory.length;
                        setCommandInput(commandHistory[nextIdx] ?? "");
                      }
                    }}
                  />
                  <Button
                    variant="primary"
                    size="sm"
                    className="rounded-none border-l border-border"
                    onClick={() => handleCommandSend(commandInput)}
                  >
                    <Send className="h-4 w-4" />
                  </Button>
                </div>
              </div>
            )}
          </div>
        </footer>
        )}
        <Notifier />
      </div>
    </>
  );
}
