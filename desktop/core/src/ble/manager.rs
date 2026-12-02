//! Scans for lamps and owns the set of spawned per-lamp actors
//! (`lamp_actor.rs`). Lives in the daemon process - see PLAN.md's "Decisions
//! already made" note on why BLE ownership moved there instead of the
//! console.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;
use std::time::Duration;

use anyhow::Context;
use btleplug::api::{Central, CentralEvent, CentralState, Manager as _, Peripheral as _, ScanFilter};
use btleplug::platform::{Adapter, Manager, Peripheral, PeripheralId};
use futures::StreamExt;
use tokio::sync::{broadcast, mpsc, watch, Mutex};
use tokio::task::JoinHandle;

use crate::ipc::server::DaemonState;

use crate::ble::lamp_actor::{run_lamp_actor, LampCommand};
use crate::ble::uuids;
use crate::config::{self, KnownLamp};
use crate::state::LampState;

/// A lamp seen during a scan, not yet connected. The underlying
/// `Peripheral` handle is intentionally not exposed here - it isn't
/// meaningful outside this process (the daemon, in the two-process
/// architecture), so callers across the IPC boundary only ever see
/// `lamp_key`/`name`; `LampManager` keeps its own cache to resolve a later
/// `connect_by_key` back to the real handle.
pub struct DiscoveredLamp {
    pub lamp_key: String,
    pub name: String,
}

pub struct LampHandle {
    pub name: String,
    pub cmd_tx: mpsc::UnboundedSender<LampCommand>,
    pub state_rx: watch::Receiver<LampState>,
    join: JoinHandle<()>,
}

/// Everything a scan needs, cheap to clone - taken from `LampManager::
/// scanner()` under `DaemonState`'s lock, then used *without* it (see
/// `scan_for_lamps`).
#[derive(Clone)]
pub struct Scanner {
    adapter: Adapter,
    events: broadcast::Sender<CentralEvent>,
}

/// Room for a burst of advertisement updates between two polls of a
/// subscriber; a subscriber that still falls behind just skips ahead
/// (see the `Lagged` handling in `scan_for_lamps`).
const EVENT_BUFFER: usize = 1024;

pub struct LampManager {
    adapter: Adapter,
    /// The adapter's one `events()` stream, fanned out to every interested
    /// task. Subscribed once for the daemon's lifetime instead of per scan:
    /// on Linux, dropping an `events()` stream sometimes panics inside
    /// `bluez-async`'s cleanup task ("No match with that id found").
    events: broadcast::Sender<CentralEvent>,
    lamps: HashMap<String, LampHandle>,
    /// Peripherals found by scans (`record_scanned`), keyed by lamp_key, so
    /// `connect_by_key` (driven by an IPC request that only carries the
    /// key) can look the real handle back up.
    scanned: HashMap<String, Peripheral>,
    /// Every lamp ever successfully connected to, by key -> name, loaded
    /// from `config::load_known_lamps()` at startup and persisted again on
    /// every new one - so the console can still list a lamp as "known" the
    /// moment the daemon restarts, before any scan has run and even if the
    /// lamp never comes back into range this session. Deliberately *not*
    /// used to widen `app::spawn_auto_reconnect_loop`'s background-scan set
    /// (which stays scoped to rule/visualizer-relevant lamps on purpose,
    /// see its own doc comment) - this is purely about what the console
    /// *shows*, not what the daemon actively goes looking for.
    known: HashMap<String, String>,
    /// Whether the OS's own Bluetooth adapter is currently powered on -
    /// `None` until the first real answer comes in (see
    /// `spawn_bluetooth_adapter_watch` below, which owns writing this).
    /// Distinct from any per-lamp `ConnectionState`: this is "can BLE work
    /// at all right now", not "is a specific lamp reachable" - the console
    /// surfaces it as its own banner rather than folding it into every
    /// lamp's own status.
    bluetooth_powered: Option<bool>,
}

impl LampManager {
    pub async fn new() -> anyhow::Result<Self> {
        let manager = Manager::new().await?;
        let adapter = manager
            .adapters()
            .await?
            .into_iter()
            .next()
            .context("no Bluetooth adapter found")?;
        let known = config::load_known_lamps()
            .unwrap_or_else(|e| {
                eprintln!("[ble] failed to load known_lamps.toml, starting with none: {e}");
                Vec::new()
            })
            .into_iter()
            .map(|k| (k.lamp_key, k.name))
            .collect();
        let (events, _) = broadcast::channel(EVENT_BUFFER);
        let mut stream = adapter.events().await.context("failed to subscribe to BLE adapter events")?;
        let fanout = events.clone();
        tokio::spawn(async move {
            while let Some(event) = stream.next().await {
                // Err just means nobody is listening right now - fine.
                let _ = fanout.send(event);
            }
        });
        Ok(Self { adapter, events, lamps: HashMap::new(), scanned: HashMap::new(), known, bluetooth_powered: None })
    }

    /// A handle for running `scan_for_lamps` without holding this
    /// manager (and so `DaemonState`'s lock) for the scan's duration.
    pub fn scanner(&self) -> Scanner {
        Scanner { adapter: self.adapter.clone(), events: self.events.clone() }
    }

    pub fn bluetooth_powered(&self) -> Option<bool> {
        self.bluetooth_powered
    }

    pub fn set_bluetooth_powered(&mut self, powered: Option<bool>) {
        self.bluetooth_powered = powered;
    }

    /// Records a lamp as known (if it isn't already, under this exact
    /// name) and persists the updated list. Called every time a connect
    /// succeeds, not just the first time - a renamed lamp (via `name
    /// <text>`, reported back the next time it's connected to) should
    /// update the stored name too, not get stuck with whatever it was
    /// first seen as.
    fn remember(&mut self, lamp_key: &str, name: &str) {
        if self.known.get(lamp_key).map(String::as_str) == Some(name) {
            return;
        }
        self.known.insert(lamp_key.to_string(), name.to_string());
        let list: Vec<KnownLamp> =
            self.known.iter().map(|(k, n)| KnownLamp { lamp_key: k.clone(), name: n.clone() }).collect();
        if let Err(e) = config::save_known_lamps(&list) {
            eprintln!("[ble] failed to persist known_lamps.toml: {e}");
        }
    }

    /// Known lamps with no live handle right now - i.e. the ones the
    /// console should still list, just with no live state, since
    /// `lamps()` alone would otherwise make it look like nothing was ever
    /// paired at all until the next successful scan+connect.
    pub fn known_but_not_live(&self) -> impl Iterator<Item = (&String, &String)> {
        self.known.iter().filter(|(k, _)| !self.lamps.contains_key(k.as_str()))
    }

    /// Remembers peripherals found by `scan_for_lamps` so a later
    /// `connect_by_key` (from an IPC request that only carries the key)
    /// can resolve them back to the real handle. Returns the lamps as
    /// callers outside this module see them.
    pub fn record_scanned(&mut self, found: Vec<(Peripheral, DiscoveredLamp)>) -> Vec<DiscoveredLamp> {
        found
            .into_iter()
            .map(|(p, lamp)| {
                self.scanned.insert(lamp.lamp_key.clone(), p);
                lamp
            })
            .collect()
    }

    /// Spawns a lamp actor for a lamp found by a previous scan and
    /// starts it connecting. Replacing an existing entry for the same
    /// `lamp_key` shuts the old actor down first.
    pub fn connect_by_key(&mut self, lamp_key: &str, name: String) -> anyhow::Result<watch::Receiver<LampState>> {
        let peripheral = self
            .scanned
            .get(lamp_key)
            .cloned()
            .context("lamp not seen in the most recent scan - scan again")?;

        if let Some(old) = self.lamps.remove(lamp_key) {
            let _ = old.cmd_tx.send(LampCommand::Shutdown);
        }

        self.remember(lamp_key, &name);

        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let (state_tx, state_rx) = watch::channel(LampState::default());
        let join = tokio::spawn(run_lamp_actor(peripheral, cmd_rx, state_tx));

        self.lamps.insert(
            lamp_key.to_string(),
            LampHandle { name, cmd_tx, state_rx: state_rx.clone(), join },
        );
        Ok(state_rx)
    }

    pub fn send(&self, lamp_key: &str, cmd: LampCommand) -> bool {
        self.lamps.get(lamp_key).is_some_and(|h| h.cmd_tx.send(cmd).is_ok())
    }

    pub fn lamps(&self) -> impl Iterator<Item = (&String, &LampHandle)> {
        self.lamps.iter()
    }

    pub async fn shutdown_all(&mut self) {
        for (_, handle) in self.lamps.drain() {
            let _ = handle.cmd_tx.send(LampCommand::Shutdown);
            let _ = handle.join.await;
        }
    }
}

/// Serializes scans against each other - two overlapping ones (the
/// console's and the auto-reconnect loop's) would otherwise share one
/// adapter-wide discovery session and stop it under each other's feet.
/// Separate from `DaemonState`'s lock on purpose: holding *that* for a
/// whole scan froze the tray menu and delayed every rule and IPC request
/// for the scan's duration.
static SCAN_LOCK: Mutex<()> = Mutex::const_new(());

/// Scans for lamps for at most `scan_time`, without needing `LampManager`
/// (and so without holding `DaemonState`'s lock - take a `Scanner` via
/// `LampManager::scanner`, then hand the result to
/// `LampManager::record_scanned`).
///
/// Filtered on `uuids::ADVERTISED` - our own service *and* the two Mesh
/// services, since a lamp that joined a mesh as a Node advertises only
/// Mesh Proxy, never our service UUID. (An earlier filter on our service
/// alone missed a real lamp - back then the firmware only put that UUID
/// in the scan response, fixed 2026-11-28.) Matches are re-checked here
/// too, since not every backend filters strictly.
///
/// Event-driven, and only devices actually heard during this scan count
/// (an RSSI is required - `peripherals()`, and on BlueZ even `events()`'s
/// first burst, also report everything the OS still has cached from
/// earlier, in range or not), and with `stop_when_found`
/// the scan ends as soon as every listed lamp has shown up instead of
/// always running the full `scan_time`.
pub async fn scan_for_lamps(
    scanner: &Scanner,
    scan_time: Duration,
    stop_when_found: Option<&HashSet<String>>,
) -> anyhow::Result<Vec<(Peripheral, DiscoveredLamp)>> {
    let _scan_guard = SCAN_LOCK.lock().await;
    let adapter = &scanner.adapter;

    // Subscribed before starting the scan so no early advertisement is missed.
    let mut events = scanner.events.subscribe();
    adapter
        .start_scan(ScanFilter { services: uuids::ADVERTISED.to_vec() })
        .await
        .context("failed to start BLE scan")?;

    let deadline = tokio::time::Instant::now() + scan_time;
    let mut found: HashMap<PeripheralId, (Peripheral, DiscoveredLamp)> = HashMap::new();
    loop {
        let event = match tokio::time::timeout_at(deadline, events.recv()).await {
            Ok(Ok(event)) => event,
            Ok(Err(broadcast::error::RecvError::Lagged(_))) => continue,
            Ok(Err(broadcast::error::RecvError::Closed)) | Err(_) => break,
        };
        let id = match event {
            CentralEvent::DeviceDiscovered(id)
            | CentralEvent::DeviceUpdated(id)
            | CentralEvent::ServicesAdvertisement { id, .. } => id,
            _ => continue,
        };
        if found.contains_key(&id) {
            continue;
        }
        // Not yet a lamp (or its name hasn't arrived yet - the full name can
        // come in a later scan response): a later event for the same id
        // re-checks it.
        let Ok(peripheral) = adapter.peripheral(&id).await else { continue };
        let Ok(Some(props)) = peripheral.properties().await else { continue };
        // Actually heard right now, not just remembered: btleplug's BlueZ
        // backend synthesizes a "discovered" event for every device BlueZ
        // still has cached the moment `events()` is subscribed, in range
        // or not. BlueZ only carries an RSSI while a discovery is really
        // receiving the device (and clears it when discovery stops); the
        // Windows/macOS backends set it from each live advertisement.
        if props.rssi.is_none() {
            continue;
        }
        if !props.services.iter().any(|s| uuids::ADVERTISED.contains(s)) {
            continue;
        }
        let Some(name) = props.local_name else { continue };
        let lamp_key = format!("{:?}", peripheral.id());
        found.insert(id, (peripheral, DiscoveredLamp { lamp_key, name }));

        if let Some(wanted) = stop_when_found
            && wanted.iter().all(|k| found.values().any(|(_, l)| &l.lamp_key == k))
        {
            break;
        }
    }
    adapter.stop_scan().await.ok();
    Ok(found.into_values().collect())
}

/// Keeps `DaemonState`'s `bluetooth_powered` in sync with the OS's own
/// Bluetooth adapter power state. Lives here (not in `app`) because
/// `btleplug` is only ever a dependency of this crate - `app` orchestrates
/// but never touches `btleplug` types directly, same as everywhere else in
/// this daemon. Cross-platform (unlike the D-Bus-based watches `app` runs
/// alongside this one): `Central::adapter_state`/`events()` are part of
/// `btleplug`'s common API, not a Linux-only backend detail.
///
/// Queries once immediately (so the console doesn't sit at "unknown" for a
/// whole scan cycle on a fresh daemon), then follows `CentralEvent::
/// StateUpdate` on `LampManager`'s shared event fan-out for as long as the
/// daemon runs. If the adapter is pulled
/// out mid-session (or the backend's event stream itself errors), this task
/// just ends - `bluetooth_powered` keeps showing its last known value
/// rather than silently flipping back to "on" by going unanswered forever.
pub async fn spawn_bluetooth_adapter_watch(state: Arc<Mutex<DaemonState>>) {
    let (adapter, mut events) = {
        let guard = state.lock().await;
        (guard.manager.adapter.clone(), guard.manager.events.subscribe())
    };

    match adapter.adapter_state().await {
        Ok(initial) => {
            state.lock().await.manager.set_bluetooth_powered(Some(initial == CentralState::PoweredOn));
        }
        Err(e) => eprintln!("[bluetooth] could not read initial adapter state: {e}"),
    }

    tokio::spawn(async move {
        loop {
            match events.recv().await {
                Ok(CentralEvent::StateUpdate(new_state)) => {
                    state.lock().await.manager.set_bluetooth_powered(Some(new_state == CentralState::PoweredOn));
                }
                Ok(_) => {}
                // Missed some events in a burst - the power state is the
                // one that matters, so re-read it rather than guess.
                Err(broadcast::error::RecvError::Lagged(_)) => {
                    if let Ok(now) = adapter.adapter_state().await {
                        state.lock().await.manager.set_bluetooth_powered(Some(now == CentralState::PoweredOn));
                    }
                }
                Err(broadcast::error::RecvError::Closed) => return,
            }
        }
    });
}
