#include "comms.h"

#include "cmdqueue.h"
#include "ota.h"
#include "lamp_config.h"
#include "lamp_settings.h"
#include "print.h"
#include <vector>
#include <deque>
#include <algorithm>
#if ENABLE_BT_SERIAL && ENABLE_BT_MIDI
#include "midi_bt.h"
#endif
#if ENABLE_BLE && ENABLE_BLE_MIDI
#include "midi_ble.h"
#endif
#if ENABLE_BLE_MESH
#include "lamp_mesh.h"
#endif

#if ENABLE_BT_SERIAL
#include <BluetoothSerial.h>
#include <esp_spp_api.h>
#endif

#if ENABLE_BLE
// Native ESP-IDF NimBLE host API, not the NimBLE-Arduino C++ wrapper -
// switched because esp_ble_mesh (see spikes/ble-mesh/) needs to be the sole
// owner of ble_svc_gap_init()/ble_svc_gatt_init() on the shared host;
// NimBLE-Arduino calls those itself too, with no coordination between the
// two, which crashed in a boot loop on real hardware when both were present
// in one image (documented in spikes/ble-mesh/README.md's "Decision gate").
// This is the same native API that spike's Mesh node already uses.
#include "esp32-hal-bt.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "host/ble_hs_id.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"
// Host-based privacy internals (resolving list + peer device records) - see
// blePrivacyHeal(). Forced on for classic ESP32 by esp_nimble_cfg.h; other
// chips (e.g. on_air's S3) resolve addresses in the controller instead, and
// the private header only closes its extern "C" block when it's enabled.
#if MYNEWT_VAL(BLE_HOST_BASED_PRIVACY)
#define QL_HOST_PRIVACY 1
#include "host/../../src/ble_hs_resolv_priv.h"
extern "C" {
void ble_hs_lock_nested(void);
void ble_hs_unlock_nested(void);
int ble_hs_pvcy_add_entry(const uint8_t *addr, uint8_t addr_type, const uint8_t *irk);
}
#else
#define QL_HOST_PRIVACY 0
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// Not actually declared by ble_store_config.h (only read/write/delete are) -
// Espressif's own bleprph example forward-declares it the same way.
extern "C" void ble_store_config_init(void);
#endif

#if ENABLE_BLE_MESH
// esp_ble_mesh's own coexistence hook (see startBle()'s call site for why) -
// not declared in any public esp_ble_mesh header, same situation as
// ble_store_config_init() above.
extern "C" void bt_mesh_gatts_svcs_add(void);
#endif

/**
 * @file comms.cpp
 * @brief Implements USB, Bluetooth Serial, and BLE command handling.
 */

// Provided by main.cpp to route parsed command strings.
void handleCommand(const String &line);
void saveSettings();

// Trusted device storage (shared across helpers)
static std::vector<String> trustedBle;
static std::vector<String> trustedBt;
static uint32_t trustBootMs = 0;
static const uint32_t TRUST_GRACE_MS = Settings::BT_TRUST_GRACE_MS;
static const size_t TRUST_MAX = 12;

static bool feedbackArmed = !Settings::FEEDBACK_NEEDS_HANDSHAKE;
static String bleName = Settings::BLE_NAME_DEFAULT;
static String btName = Settings::BT_NAME_DEFAULT;
// Set once nimble_port_init() actually runs (startBle(), below) - before
// that, ble_hs_synced() dereferences host state that doesn't exist yet.
// Confirmed on real hardware: loadSettings() now calls setBleName() to
// restore a persisted name, which runs well before setupCommunications()/
// startBle() - without this guard that's an immediate boot-loop
// LoadProhibited crash, not a graceful "not synced yet" false.
static bool bleHostInitDone = false;
static uint32_t bootMsComm = 0;
static uint32_t lastBtActivityMs = 0;
#if ENABLE_PAIR_GESTURE_CONFIRM
static bool btPairPending = false;
static uint32_t btPairStartMs = 0;
static String btPendingAddr;
static const uint32_t BT_PAIR_TIMEOUT_MS = 20000;
#if ENABLE_BLE
// BLE's equivalent of the above: a physical-gesture fallback for a genuinely
// new (now bonded, but not yet trusted) device outside the trust grace
// window, so first-time pairing doesn't require rebooting the lamp to reopen
// that window. Reached from the GAP event callback's ENC_CHANGE handling
// once a connection has bonded but its identity address isn't on the trust
// list - see comms.cpp. Same 20s budget as BT-Classic's gesture window, same
// confirmation mechanism (confirmPendingPairing, called from the switch/poti
// handlers), same "commands are gated until confirmed" posture - deliberately
// no light/blink feedback, only text.
static bool blePairPending = false;
static uint32_t blePairStartMs = 0;
static String blePendingAddr;
static uint16_t blePendingConnId = 0;
static const uint32_t BLE_PAIR_TIMEOUT_MS = 20000;
#endif
#endif
// Line buffers
static String bufferUsb;
#if ENABLE_BT_SERIAL
static uint32_t btSleepAfterBootMs = Settings::BT_SLEEP_AFTER_BOOT_MS;
static uint32_t btSleepAfterBleMs = Settings::BT_SLEEP_AFTER_BLE_MS;
static String bufferBt;
static String lastSppAddr;
BluetoothSerial serialBt;
static bool btSerialActive = false;
static bool btSerialDisabled = false;
#endif

inline bool feedbackAllowed()
{
  return !Settings::FEEDBACK_NEEDS_HANDSHAKE || feedbackArmed;
}
inline void armFeedback() { feedbackArmed = true; }

String normalizeAddr(const String &in)
{
  String a = in;
  a.trim();
  a.toUpperCase();
  a.replace("-", ":");
  // ensure colon separated
  return a;
}

bool addrEqual(const String &a, const String &b) { return normalizeAddr(a) == normalizeAddr(b); }

bool listContains(const std::vector<String> &list, const String &addr)
{
  const String norm = normalizeAddr(addr);
  return std::any_of(list.begin(), list.end(), [&](const String &v)
                     { return v.equalsIgnoreCase(norm); });
}

bool addToList(std::vector<String> &list, const String &addr)
{
  String norm = normalizeAddr(addr);
  if (norm.isEmpty())
    return false;
  if (listContains(list, norm))
    return false;
  if (list.size() >= TRUST_MAX)
    list.erase(list.begin()); // drop oldest
  list.push_back(norm);
  return true;
}

bool removeFromList(std::vector<String> &list, const String &addr)
{
  String norm = normalizeAddr(addr);
  auto it = std::remove_if(list.begin(), list.end(), [&](const String &v)
                           { return v.equalsIgnoreCase(norm); });
  if (it != list.end())
  {
    list.erase(it, list.end());
    return true;
  }
  return false;
}

String joinList(const std::vector<String> &list)
{
  String out;
  for (size_t i = 0; i < list.size(); ++i)
  {
    out += list[i];
    if (i + 1 < list.size())
      out += ',';
  }
  return out;
}

void parseList(const String &csv, std::vector<String> &out)
{
  out.clear();
  int start = 0;
  while (start < csv.length())
  {
    int comma = csv.indexOf(',', start);
    if (comma < 0)
      comma = csv.length();
    String part = csv.substring(start, comma);
    part.trim();
    if (!part.isEmpty())
    {
      addToList(out, part);
    }
    start = comma + 1;
  }
}

bool withinGrace()
{
  if (TRUST_GRACE_MS==0)
    return true;
  return (millis() - trustBootMs) < TRUST_GRACE_MS;
}

bool allowBleAddr(const String &addr)
{
  if (addr.isEmpty())
    return withinGrace(); // no MAC? allow only during grace
  if (withinGrace())
    return true;
  return listContains(trustedBle, addr);
}

bool allowBtAddr(const String &addr)
{
  if (addr.isEmpty())
    return withinGrace(); // no MAC? allow only during grace
  if (withinGrace())
    return true;
  return listContains(trustedBt, addr);
}

// Shared by USB and BT-Serial. Sized to comfortably fit an "ota chunk <base64>" command
// (Serial/USB OTA chunks are up to 4096 raw bytes -> ~5464 base64 chars, see
// frontend/src/lib/ota.ts) on top of normal short commands.
static const size_t LINE_BUFFER_MAX = 5600;

/**
 * @brief Append a character to the line buffer and enqueue full commands for
 * drainCommandQueue() to dispatch - see cmdqueue.h for why this doesn't call
 * handleCommand() directly anymore.
 */
void processInputChar(String &buffer, char c, CmdSource source)
{
  if (c == '\r')
    return;
  if (c == '\n')
  {
    buffer.trim();
    if (!buffer.isEmpty())
    {
      armFeedback();
      enqueueCommandLine(source, buffer);
    }
    buffer = "";
  }
  else if (buffer.length() < LINE_BUFFER_MAX)
  {
    buffer += c;
  }
}

/**
 * @brief Pop and dispatch everything currently queued in cmdqueue - the one
 * place handleCommand() is actually called from (always on this task, see
 * cmdqueue.h). Mirrors each source's pre-queue behavior exactly: Serial/BLE
 * already called armFeedback() in processInputChar() above before enqueuing;
 * Mesh/MIDI-BLE/microphone never did (matches their old direct-call sites).
 */
void drainCommandQueue()
{
  CommandEvent evt;
  while (popCommandEvent(evt))
  {
    switch (evt.source)
    {
    case CmdSource::Serial:
    case CmdSource::Ble:
    case CmdSource::Mesh:
    case CmdSource::Microphone:
    {
      String line;
      line.reserve(evt.len);
      for (uint16_t i = 0; i < evt.len; i++)
        line += (char)evt.data[i];
#if ENABLE_BLE_MESH
      if (evt.replyTo != 0)
      {
        meshReplyBegin(evt.replyTo, evt.replyId);
        handleCommand(line);
        meshReplyEnd();
        break;
      }
#endif
      handleCommand(line);
      break;
    }
    case CmdSource::MeshReply:
#if ENABLE_BLE_MESH
      meshHandleReplyChunk(evt.replyTo, evt.data, evt.len);
#endif
      break;
    case CmdSource::MidiBle:
#if ENABLE_BLE && ENABLE_BLE_MIDI
      handleMidiMessage(evt.data, evt.len);
#endif
      break;
    }
    delete[] evt.data;
  }
}

#if ENABLE_BLE
static void startBleAdvertising(); // fwd decl, used by setBleName()
static int bleGapEvent(struct ble_gap_event *event, void *arg); // fwd decl, used by startBleAdvertising()

// Whether our own classic, connectable GATT advertising should be running
// right now. Without Mesh, always yes - the original behavior. With Mesh:
// only a provisioned mesh *Node* gets a working connectable path from
// Mesh's own Proxy advertising - everything else (no mesh identity yet, or
// a self-made Provisioner) needs this instead, since bt_mesh_is_provisioned()
// is tied to Node role specifically and never becomes true for a
// Provisioner-only lamp. See startBleAdvertising()'s own comment for the
// hardware-confirmed story and how coexistence with Mesh actually works.
#if ENABLE_BLE_MESH
static bool bleShouldAdvertiseClassic() { return meshRoleText() != "node"; }
#else
static bool bleShouldAdvertiseClassic() { return true; }
#endif
#endif

void setBleName(const String &name)
{
#if ENABLE_BLE
  if (name.length() >= 2)
  {
    bleName = name;
    // Live rename of advertisement can be flaky; store for next restart
    // either way. Only worth restarting advertising immediately when it's
    // actually our own classic advertisement running right now - see
    // bleShouldAdvertiseClassic()'s own comment. bleHostInitDone guards
    // ble_hs_synced() itself from running before nimble_port_init() has -
    // see its own declaration comment.
    if (bleHostInitDone && bleShouldAdvertiseClassic() && ble_hs_synced())
    {
      ble_gap_adv_stop();
      startBleAdvertising();
    }
  }
#else
  (void)name;
#endif
}

void setBtName(const String &name)
{
#if ENABLE_BT_SERIAL
  if (name.length() < 2)
    return;
  btName = name;
  if (serialBt.hasClient())
    serialBt.disconnect();
  serialBt.end();
  serialBt.begin(btName);
#else
  (void)name;
#endif
}

String getBleName() { return bleName; }
String getBtName() { return btName; }

#if ENABLE_BT_SERIAL

static void powerOffBtSerial(const char *reason)
{
  if (btSerialDisabled)
    return;
#if ENABLE_BT_SERIAL
  if (serialBt.hasClient())
    serialBt.disconnect();
  serialBt.end();
  btSerialActive = false;
#endif
  btSerialDisabled = true;
  if (feedbackAllowed())
  {
    Serial.print(F("[BT] Serial disabled"));
    if (reason && reason[0])
    {
      Serial.print(F(" ("));
      Serial.print(reason);
      Serial.print(F(")"));
    }
    Serial.println();
  }
}

String formatMac(const uint8_t bda[6])
{
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
  return String(buf);
}

void sppCallbackLocal(esp_spp_cb_event_t event, esp_spp_cb_param_t *param)
{
  switch (event)
  {
  case ESP_SPP_SRV_OPEN_EVT:
    if (param)
    {
      lastSppAddr = formatMac(param->srv_open.rem_bda);
      bool known = listContains(trustedBt, lastSppAddr);
      if (!known)
      {
        if (!allowBtAddr(lastSppAddr))
        {
          if (feedbackAllowed())
            Serial.println(F("[BT] Rejected unknown device"));
          esp_spp_disconnect(param->srv_open.handle);
          return;
        }
#if ENABLE_PAIR_GESTURE_CONFIRM
        btPairPending = true;
        btPairStartMs = millis();
        btPendingAddr = lastSppAddr;
        if (feedbackAllowed())
          sendFeedback(String(F("[BT] Pair request ")) + lastSppAddr + F(" – confirm via switch or poti"));
#else
        known = true;
#endif
      }
      else
      {
#if ENABLE_PAIR_GESTURE_CONFIRM
        btPairPending = false;
        btPendingAddr = "";
#endif
      }
      // Always allow the connection attempt; commands are gated until confirmed.
      lastBtActivityMs = millis();
      if (addToList(trustedBt, lastSppAddr) && feedbackAllowed())
        saveSettings();
      if (known && feedbackAllowed())
      {
        Serial.print(F("[BT] Client connected: "));
        Serial.println(lastSppAddr);
        sendFeedback(String(F("[BT] Client connected ")) + lastSppAddr);
      }
    }
    else
    {
      lastBtActivityMs = millis();
      if (feedbackAllowed())
        Serial.println(F("[BT] Client connected"));
    }
    break;
  case ESP_SPP_CLOSE_EVT:
    if (param)
    {
      String addr = lastSppAddr;
      if (feedbackAllowed())
      {
        Serial.print(F("[BT] Client disconnected: "));
        Serial.println(addr);
        sendFeedback(String(F("[BT] Client disconnected ")) + addr);
      }
    }
    else
    {
      if (feedbackAllowed())
        Serial.println(F("[BT] Client disconnected"));
    }
#if ENABLE_PAIR_GESTURE_CONFIRM
    btPairPending = false;
    btPendingAddr = "";
#endif
    break;
  default:
    break;
  }
}
#endif

#if ENABLE_BLE
uint16_t bleCommandCharHandle = 0;
uint16_t bleStatusCharHandle = 0;
bool bleClientConnected = false;
// Most recent BLE client address
String bleLastAddr;
static std::deque<String> bleNotifyQueue;
static String bleNotifyCurrent;
static size_t bleNotifyOffset = 0;
static uint32_t bleLastNotifyMs = 0;
// Set right after a chunk is handed to ble_gatts_indicate_custom(), cleared
// only once BLE_GAP_EVENT_NOTIFY_TX reports the *final* outcome (status != 0:
// BLE_HS_EDONE once the peer's confirmation arrives, or BLE_HS_ETIMEOUT/an
// error if it never does) - see that event's own handler in bleGapEvent()
// for why this exists: ble_gatts_indicate_custom() does NOT itself refuse or
// queue a second indicate while a previous one to the same connection is
// still unconfirmed (verified by reading nimble/.../ble_gattc.c directly -
// it only has a debug-only assert for that case, a no-op in a release
// build), so without this flag flushBleNotification() was firing a new
// indicate every BLE_NOTIFY_INTERVAL_MS regardless of whether the previous
// one was ever acknowledged - the exact "send and hope" pattern switching to
// INDICATE was meant to get away from in the first place.
static volatile bool bleIndicatePending = false;
static uint32_t bleIndicatePendingSinceMs = 0;
// How many connections the current chunk was actually sent to, and how many
// of those have confirmed it so far - bleIndicatePending now only clears
// once every one of them has (or the timeout below gives up on the rest).
// Multi-client fix 2026-11-28: quarzlampeBleNotifyTxEvent() used to clear
// bleIndicatePending on ANY connection's confirmation, with no idea which
// one - so with 2+ simultaneous clients, the fastest one's ack let the next
// chunk ship to EVERYONE, including a slower client that hadn't confirmed
// the previous one yet. Confirmed live with two simultaneous BLE clients
// (desktop app showing stale state while a second, faster client - the web
// app - kept the shared pacing moving). Counting acks instead of tracking
// which connHandle acked avoids needing a connHandle in the NOTIFY_TX event
// forwarded from Mesh's own gap_event_cb() (scripts/patch_mesh_notify_tx.py)
// - that event's signature doesn't carry one today, and patching an
// already-idempotent build-time source patch to add one is a lot of
// moving parts for what a simple counter already solves.
static uint8_t bleIndicateSentCount = 0;
static uint8_t bleIndicateAckCount = 0;
// Safety net, not the normal path: if a client disconnects (or anything else
// goes wrong) between an indicate being sent and its confirmation event,
// nothing would ever clear bleIndicatePending otherwise, permanently
// stalling every future status update. NimBLE's own indicate confirmation
// timeout is much longer than this is ever expected to matter in practice.
static constexpr uint32_t BLE_INDICATE_PENDING_TIMEOUT_MS = 3000;

extern "C" void quarzlampeBleNotifyTxEvent(uint16_t attr_handle, int status, uint8_t indication);

// Called from two places: (a) bleGapEvent() below, for a connection that came
// in through our OWN ble_gap_adv_start() call; (b) scripts/patch_mesh_notify_tx.py's
// patch into esp_ble_mesh's own gap_event_cb() (core/nimble_host/adapter.c),
// for a connection that came in through Mesh's own advertising instead -
// which is every real phone connection once Mesh is active, since mesh's own
// gap_event_cb() owns that connection's GAP events entirely and BLE_GAP_EVENT_
// NOTIFY_TX never reaches ours at all otherwise (same reasoning as
// authorizeBleConn()'s comment, and the same gap the ENC_CHANGE bond-cleanup
// patch already had to work around - found the hard way when this exact
// event turned out to be the one still missing it, after a live device test
// showed every single indicate chunk falling back to bleIndicatePending's
// safety timeout instead of ever seeing a real confirmation).
extern "C" void quarzlampeBleNotifyTxEvent(uint16_t attr_handle, int status, uint8_t indication)
{
  // status==0 only means "the ATT PDU was sent", not a confirmation - see
  // bleIndicatePending's own comment. Only the later, final-outcome event
  // (BLE_HS_EDONE/BLE_HS_ETIMEOUT/an error, all nonzero) should clear it.
  // Doesn't know *which* connHandle this is for (see bleIndicateSentCount's
  // comment) - counts instead, and only actually clears bleIndicatePending
  // once every connection the current chunk was sent to has confirmed.
  if (indication && attr_handle == bleStatusCharHandle && status != 0)
  {
    bleIndicateAckCount++;
    if (bleIndicateAckCount >= bleIndicateSentCount)
    {
      bleIndicatePending = false;
    }
  }
}

static SemaphoreHandle_t bleNotifyMutex = nullptr;
static constexpr size_t BLE_NOTIFY_QUEUE_MAX = 64;
static constexpr uint32_t BLE_NOTIFY_INTERVAL_MS = 8;
// Comfortably under the web/desktop clients' own "stale connection"
// thresholds (25s in useBle.tsx's isStale) even accounting for BLE
// indicate-chunking delay under load.
static constexpr uint32_t BLE_HEARTBEAT_INTERVAL_MS = 8000;
// Follows CONFIG_BT_NIMBLE_MAX_CONNECTIONS (sdkconfig.defaults: 6). Keeps us
// from re-arming advertising once the controller can't accept another link.
static constexpr uint8_t BLE_MAX_CONCURRENT_CLIENTS = CONFIG_BT_NIMBLE_MAX_CONNECTIONS;
// Tracks connected conn_handles - the native API has no single "list all
// connected peers" helper the way NimBLEServer::getPeerDevices() did.
static std::vector<uint16_t> bleConnHandles;
// When the most recent link was registered - see bleMayBePairing().
static uint32_t bleLastConnectMs = 0;

extern "C" void quarzlampeBleDisconnectEvent(uint16_t connHandle);
static void resetBleCommandBuffer(); // fwd decl, defined near bufferBle/bleRxPending below

// Called from scripts/patch_mesh_notify_tx.py's patch into esp_ble_mesh's
// own gap_event_cb() (core/nimble_host/adapter.c), for a connection that
// came in through Mesh's own advertising - same reasoning as
// quarzlampeBleNotifyTxEvent()'s own comment, and the counterpart to
// authorizeBleConn()'s lazy bleConnHandles registration: that covers a
// mesh-routed connection becoming notify/indicate-capable (any GATT access
// triggers it), this is what stops tracking it once it's gone, since there
// is no equivalent lazy hook for "a client just disconnected" the way there
// is for "a client just did something".
extern "C" void quarzlampeBleDisconnectEvent(uint16_t connHandle)
{
  auto it = std::find(bleConnHandles.begin(), bleConnHandles.end(), connHandle);
  if (it != bleConnHandles.end())
    bleConnHandles.erase(it);
  bleClientConnected = !bleConnHandles.empty();
  resetBleCommandBuffer();
}

// Parses one of our settings.h UUID strings ("d94d86d7-...") into a native
// ble_uuid128_t at runtime, rather than hand-transcribing reversed byte
// arrays for BLE_UUID128_INIT (error-prone, and would duplicate the UUID
// strings that already live in settings.h as the single source of truth).
static ble_uuid128_t uuid128FromString(const char *str)
{
  uint8_t display[16];
  int bi = 0;
  for (int i = 0; str[i] != '\0' && bi < 16;)
  {
    if (str[i] == '-')
    {
      i++;
      continue;
    }
    char hex[3] = {str[i], str[i + 1], '\0'};
    display[bi++] = (uint8_t)strtol(hex, nullptr, 16);
    i += 2;
  }
  ble_uuid128_t u{};
  u.u.type = BLE_UUID_TYPE_128;
  // BLE_UUID128_INIT-style storage is byte-reversed (little-endian) relative
  // to the human-readable/display order parsed above.
  for (int i = 0; i < 16; i++)
    u.value[i] = display[15 - i];
  return u;
}

// NimBLEAddress::toString()'s equivalent: ble_addr_t.val[] is stored
// little-endian on the wire; standard MAC notation displays it reversed.
String bleAddrToString(const ble_addr_t &a)
{
  char buf[18];
  snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
           a.val[5], a.val[4], a.val[3], a.val[2], a.val[1], a.val[0]);
  return String(buf);
}

static void queueBleNotification(const String &line)
{
  if (!bleNotifyMutex)
    return;

  String payload = line;
  payload += '\n';
  if (xSemaphoreTake(bleNotifyMutex, pdMS_TO_TICKS(20)) != pdTRUE)
    return;

  if (line.startsWith(F("STATE|")))
  {
    for (auto it = bleNotifyQueue.begin(); it != bleNotifyQueue.end();)
    {
      if (it->startsWith(F("STATE|")))
        it = bleNotifyQueue.erase(it);
      else
        ++it;
    }
  }
  while (bleNotifyQueue.size() >= BLE_NOTIFY_QUEUE_MAX)
    bleNotifyQueue.pop_front();
  bleNotifyQueue.push_back(payload);
  xSemaphoreGive(bleNotifyMutex);
}

// Notification/indication targets are only links that are already
// encrypted. Everything sendFeedback() emits (status, trust list, ...) goes
// out through flushBleNotification(), and bleConnHandles is registered at
// BLE_GAP_EVENT_CONNECT - so before this check, a peer that never paired at
// all received all of it, and a peer mid-pairing got ATT indications
// interleaved with its SMP handshake (seen on hardware 2026-11-29: a
// HEARTBEAT indicate between Pairing Random and DHKey Check).
// bleConnHandles itself deliberately keeps tracking every live link,
// encrypted or not: the advertising backstop in pollCommunications() uses
// it as its "is anyone connected (possibly still pairing)?" guard.
static bool bleLinkEncrypted(uint16_t connHandle)
{
  struct ble_gap_conn_desc desc;
  return ble_gap_conn_find(connHandle, &desc) == 0 && desc.sec_state.encrypted;
}

// A link that isn't encrypted yet, and came up recently enough that it may still be in
// its pairing exchange (the SM procedure times out after 30 s). The advertising backstop
// in pollCommunications() holds off only then - not for the whole lifetime of every link.
[[maybe_unused]] static bool bleMayBePairing()
{
  if (millis() - bleLastConnectMs > 35000)
    return false;
  for (uint16_t connHandle : bleConnHandles)
    if (!bleLinkEncrypted(connHandle))
      return true;
  return false;
}

static void flushBleNotification()
{
  bool anyEncrypted = false;
  for (uint16_t connHandle : bleConnHandles)
  {
    if (bleLinkEncrypted(connHandle))
    {
      anyEncrypted = true;
      break;
    }
  }
  if (!bleClientConnected || !bleStatusCharHandle || !anyEncrypted)
  {
    bleNotifyCurrent = "";
    bleNotifyOffset = 0;
    bleIndicatePending = false;
    bleIndicateSentCount = 0;
    bleIndicateAckCount = 0;
    if (bleNotifyMutex && xSemaphoreTake(bleNotifyMutex, 0) == pdTRUE)
    {
      bleNotifyQueue.clear();
      xSemaphoreGive(bleNotifyMutex);
    }
    return;
  }

  uint32_t now = millis();
  if (bleIndicatePending)
  {
    if ((now - bleIndicatePendingSinceMs) < BLE_INDICATE_PENDING_TIMEOUT_MS)
      return;
    // Timed out waiting for a confirmation that's never coming (see the
    // flag's own comment) - give up on it and let the next chunk go out
    // rather than stay stuck forever.
    bleIndicatePending = false;
  }
  if ((now - bleLastNotifyMs) < BLE_NOTIFY_INTERVAL_MS)
    return;

  if (bleNotifyCurrent.isEmpty())
  {
    if (!bleNotifyMutex || xSemaphoreTake(bleNotifyMutex, 0) != pdTRUE)
      return;
    if (!bleNotifyQueue.empty())
    {
      bleNotifyCurrent = bleNotifyQueue.front();
      bleNotifyQueue.pop_front();
      bleNotifyOffset = 0;
    }
    xSemaphoreGive(bleNotifyMutex);
    if (bleNotifyCurrent.isEmpty())
      return;
  }

  size_t chunkSize = 20;
  if (!bleConnHandles.empty())
  {
    chunkSize = 514;
    for (uint16_t connHandle : bleConnHandles)
    {
      if (!bleLinkEncrypted(connHandle))
        continue;
      uint16_t mtu = ble_att_mtu(connHandle);
      size_t peerChunkSize = mtu > 3 ? (size_t)mtu - 3 : 20;
      if (peerChunkSize < chunkSize)
        chunkSize = peerChunkSize;
    }
  }

  size_t remaining = bleNotifyCurrent.length() - bleNotifyOffset;
  size_t length = remaining < chunkSize ? remaining : chunkSize;
  const uint8_t *data = reinterpret_cast<const uint8_t *>(bleNotifyCurrent.c_str() + bleNotifyOffset);
  // ble_gatts_indicate_custom() consumes the mbuf regardless of outcome and
  // returns a status - only advance past this chunk on success, same
  // retry-on-congestion reasoning as the old NimBLECharacteristic::notify()
  // return-value check this replaces. Unlike that old comment used to claim,
  // this call does NOT itself refuse (or queue) a second indicate while a
  // previous one to the same connection is still unconfirmed - verified by
  // reading nimble/.../ble_gattc.c directly, it only has a debug-only
  // assert for that case. bleIndicatePending (set below, cleared by
  // BLE_GAP_EVENT_NOTIFY_TX in bleGapEvent()) is what actually waits for the
  // peer's confirmation before this function is even called again.
  uint8_t sentCount = 0;
  for (uint16_t connHandle : bleConnHandles)
  {
    if (!bleLinkEncrypted(connHandle))
      continue;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, length);
    if (om && ble_gatts_indicate_custom(connHandle, bleStatusCharHandle, om) == 0)
      sentCount++;
  }
  bleLastNotifyMs = now;
  if (sentCount == 0)
    return;
  bleIndicateSentCount = sentCount;
  bleIndicateAckCount = 0;
  bleIndicatePending = true;
  bleIndicatePendingSinceMs = now;
  bleNotifyOffset += length;

  if (bleNotifyOffset >= bleNotifyCurrent.length())
  {
    bleNotifyCurrent = "";
    bleNotifyOffset = 0;
  }
}

// Finds the bond matching addr (if any) among NimBLE's own bond store and
// deletes it. Separate from the trustedBle list: that's our app-level "is
// this device allowed to talk to us" decision, while a bond is the BLE
// stack's own encryption keys for a peer. Used so revoking a device (forget,
// a never-confirmed pairing timing out, or an outright rejection) also drops
// its crypto keys instead of leaving a "ghost" bond the stack would happily
// re-encrypt against later despite the device no longer being trusted.
static constexpr int BLE_MAX_BONDS = 16;

static bool deleteBleBondByAddr(const String &addr)
{
  ble_addr_t peers[BLE_MAX_BONDS];
  int count = 0;
  ble_store_util_bonded_peers(peers, &count, BLE_MAX_BONDS);
  for (int i = 0; i < count; ++i)
  {
    if (addrEqual(bleAddrToString(peers[i]), addr))
      return ble_store_util_delete_peer(&peers[i]) == 0;
  }
  return false;
}

String trustGetBleBondsCsv()
{
  ble_addr_t peers[BLE_MAX_BONDS];
  int count = 0;
  ble_store_util_bonded_peers(peers, &count, BLE_MAX_BONDS);
  String csv;
  for (int i = 0; i < count; ++i)
  {
    if (csv.length() > 0)
      csv += ",";
    // bleAddrToString() formats with lowercase hex (%02x) - normalize to
    // match trustGetBleCsv()/trustGetBtCsv()'s uppercase convention
    // (normalizeAddr() upcases), so "trust" output doesn't show what looks
    // like the same device twice under different-case addresses when it's
    // really just this report's own raw address vs. the other two reports'
    // already-normalized ones.
    csv += normalizeAddr(bleAddrToString(peers[i]));
  }
  return csv;
}

// ---------- Host-based privacy: keep phones with rotating addresses recognizable ----------
// Phones connect with a resolvable private address (RPA) that rotates about
// every 15 minutes. With host-based privacy (forced on for classic ESP32) the
// NimBLE host maps it to the bonded identity using two in-RAM tables: the
// resolving list (RL) and the "peer device records". If either lacks a bonded
// peer, its RPA stays unresolved, the LTK lookup misses and the phone can't
// re-encrypt - "Connection attempt failed" until the lamp reboots, while
// devices with a fixed address (a PC) keep working.
// Known way to lose them: a host reset/re-sync clears both tables
// (ble_hs_pvcy_set_our_irk() -> ble_hs_resolv_list_clear_all()) but only the
// RL is restored from the bond store (ble_hs_misc_restore_irks()); peer
// records are loaded from NVS at boot only. And a peer record without an RL
// entry gets deleted on the next connection ("RPA resolvable but RL doesn't
// exist"). blePrivacyHeal() rebuilds missing entries from the bond store -
// after every re-sync and once a minute - and counts what it had to repair,
// so "ble privacy" shows whether (and why) it happened.
static uint32_t bleHostResets = 0;
static int bleLastResetReason = 0;
static uint32_t bleSyncs = 0;
static uint32_t blePrivacyRlRepairs = 0;
static uint32_t blePrivacyRecRepairs = 0;
static uint32_t blePrivacyLastRepairMs = 0;

#if QL_HOST_PRIVACY
static void swapIrk(uint8_t *dst, const uint8_t *src)
{
  for (int i = 0; i < 16; ++i)
    dst[i] = src[15 - i];
}

// Returns the number of entries repaired.
static int blePrivacyHeal()
{
  if (!bleHostInitDone || !ble_hs_synced())
    return 0;
  ble_addr_t peers[BLE_MAX_BONDS];
  int count = 0;
  ble_store_util_bonded_peers(peers, &count, BLE_MAX_BONDS);
  int repaired = 0;
  for (int i = 0; i < count; ++i)
  {
    struct ble_store_key_sec key = {};
    key.peer_addr = peers[i];
    struct ble_store_value_sec sec = {};
    if (ble_store_read_peer_sec(&key, &sec) != 0 || !sec.irk_present)
      continue;
    // RL first: a peer record without an RL entry gets deleted on use.
    ble_hs_lock_nested();
    bool rlMissing = ble_hs_resolv_list_find(sec.peer_addr.val) == nullptr;
    ble_hs_unlock_nested();
    if (rlMissing && ble_hs_pvcy_add_entry(sec.peer_addr.val, sec.peer_addr.type, sec.irk) == 0)
    {
      ++blePrivacyRlRepairs;
      ++repaired;
    }
    ble_hs_lock_nested();
    if (ble_rpa_find_peer_dev_rec(sec.peer_addr.val) == nullptr &&
        ble_rpa_resolv_add_peer_rec(sec.peer_addr.val) == 0)
    {
      struct ble_hs_dev_records *rec = ble_rpa_find_peer_dev_rec(sec.peer_addr.val);
      if (rec)
      {
        // Same layout ble_sm.c writes after pairing: byte-swapped IRK.
        swapIrk(rec->peer_sec.irk, sec.irk);
        rec->peer_sec.irk_present = 1;
        rec->peer_sec.peer_addr = sec.peer_addr;
        ++blePrivacyRecRepairs;
        ++repaired;
      }
    }
    ble_hs_unlock_nested();
  }
  if (repaired > 0)
  {
    blePrivacyLastRepairMs = millis();
    Serial.print(F("[BLE] Privacy tables repaired: "));
    Serial.println(repaired);
  }
  return repaired;
}
#else
static int blePrivacyHeal() { return 0; } // controller-based resolution, nothing to keep in sync
#endif

String blePrivacyReport()
{
  String out = String(F("[BLE] privacy: host_resets=")) + bleHostResets + F(" last_reason=") + bleLastResetReason +
               F(" syncs=") + bleSyncs + F(" repairs_rl=") + blePrivacyRlRepairs + F(" repairs_rec=") +
               blePrivacyRecRepairs;
  if (blePrivacyLastRepairMs)
    out += String(F(" last_repair_s_ago=")) + ((millis() - blePrivacyLastRepairMs) / 1000);
#if !QL_HOST_PRIVACY
  out += F(" (host-based privacy off on this chip - the controller resolves addresses)");
  return out;
#else
  if (!bleHostInitDone || !ble_hs_synced())
    return out;
  ble_addr_t peers[BLE_MAX_BONDS];
  int count = 0;
  ble_store_util_bonded_peers(peers, &count, BLE_MAX_BONDS);
  for (int i = 0; i < count; ++i)
  {
    struct ble_store_key_sec key = {};
    key.peer_addr = peers[i];
    struct ble_store_value_sec sec = {};
    bool haveSec = ble_store_read_peer_sec(&key, &sec) == 0;
    ble_hs_lock_nested();
    bool inRl = ble_hs_resolv_list_find(peers[i].val) != nullptr;
    bool hasRec = ble_rpa_find_peer_dev_rec(peers[i].val) != nullptr;
    ble_hs_unlock_nested();
    out += String(F("\n  BOND ")) + normalizeAddr(bleAddrToString(peers[i])) + F(" type=") + peers[i].type +
           F(" irk=") + (haveSec && sec.irk_present ? 1 : 0) + F(" rl=") + (inRl ? 1 : 0) + F(" rec=") +
           (hasRec ? 1 : 0);
  }
  ble_hs_lock_nested();
  int nrec = ble_rpa_get_num_peer_dev_records();
  out += String(F("\n  peer_records=")) + nrec;
  ble_hs_unlock_nested();
  return out;
#endif
}

#endif // ENABLE_BLE (reopened below)

// "mem": heap + NimBLE buffer pool, for sizing decisions (see the msys
// block counts in sdkconfig.defaults) and spotting exhaustion/leaks.
// OTA link tuning: while firmware is streaming in, ask the central for short
// connection intervals (7.5-15 ms, ~10x more write round trips per second)
// and a 6 s supervision timeout. The latter matters most: erasing a flash
// sector can stall the lamp for hundreds of ms, and BlueZ's default 420 ms
// supervision timeout then dropped the link mid-update (reproducibly at
// ~18% of the image on desk_lamp). Back to relaxed values afterwards.
void bleSetOtaLinkParams(bool ota)
{
#if ENABLE_BLE
  if (!bleHostInitDone || !ble_hs_synced())
    return;
  struct ble_gap_upd_params p = {};
  p.itvl_min = ota ? 6 : 24;            // x1.25 ms
  p.itvl_max = ota ? 12 : 40;
  p.latency = 0;
  p.supervision_timeout = ota ? 600 : 400; // x10 ms
  for (uint16_t h : bleConnHandles)
  {
    int rc = ble_gap_update_params(h, &p);
    if (rc != 0)
      Serial.printf("[BLE] conn param update conn=%u rc=%d\n", h, rc);
  }
#else
  (void)ota;
#endif
}

String memReport()
{
  String out = String(F("MEM|heap_free=")) + heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) +
               F("|heap_min=") + heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) +
               F("|heap_largest=") + heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#if ENABLE_BLE
  out += String(F("|msys_free=")) + os_msys_num_free() + '/' + os_msys_count();
#endif
  return out;
}

#if ENABLE_BLE
bool trustClearBleBonds()
{
  ble_addr_t peers[BLE_MAX_BONDS];
  int count = 0;
  ble_store_util_bonded_peers(peers, &count, BLE_MAX_BONDS);
  if (count == 0)
    return false;
  for (int i = 0; i < count; ++i)
    ble_store_util_delete_peer(&peers[i]);
  return true;
}

// Persists across GATT writes so a command split across two "Write Without Response" PDUs
// (no trailing '\n' in the first one) is reassembled instead of being dispatched truncated.
// Only ever touched from the main loop (see pollCommunications) - never from the access callback.
static String bufferBle;
// A command normally ends at '\n'. Simple writers (e.g. a Tasker BLE-write
// plugin sending "on") don't send one - after this much quiet the buffered
// bytes count as a complete command. Our app/desktop client always send '\n';
// a command they split across several writes arrives within milliseconds.
static constexpr uint32_t BLE_LINE_IDLE_MS = 400;
static uint32_t bleRxLastMs = 0;

// Raw bytes handed off from the GATT access callback to the main loop. That
// callback runs on the NimBLE host task, which has a small internal stack;
// handleCommand() is a large dispatcher that used to run directly from the
// old Bluedroid onWrite() callback and could overflow a small callback
// stack (reproduced on ESP32-S3: "Guru Meditation Error ... Stack canary
// watchpoint triggered", reliably right after a few quick commands). The
// access callback now only ever appends bytes here; pollCommunications()
// drains this into bufferBle and dispatches on the main loop's much larger
// stack instead.
static String bleRxPending;
static SemaphoreHandle_t bleRxMutex = nullptr;

// bufferBle/bleRxPending are global, not per-connection - a command left
// half-written (no trailing '\n' yet) when a link drops used to sit there
// until the NEXT connection's first write arrived, silently prepending
// stale bytes onto it and corrupting that first command (confirmed live:
// "status raw" came back "Unbekanntes Kommando" after a previous session
// left a fragment behind, then worked immediately on the very next write
// once the buffer was clean). Called from both disconnect paths - our own
// BLE_GAP_EVENT_DISCONNECT and quarzlampeBleDisconnectEvent() (Mesh-routed
// connections never reach the former at all) - see memory: status protocol
// redesign's "always need a second connect" follow-up.
static void resetBleCommandBuffer()
{
  bufferBle = "";
  if (bleRxMutex && xSemaphoreTake(bleRxMutex, pdMS_TO_TICKS(20)) == pdTRUE)
  {
    bleRxPending = "";
    xSemaphoreGive(bleRxMutex);
  }
}

static ble_uuid128_t bleServiceUuid;
static ble_uuid128_t bleCommandCharUuid;
static ble_uuid128_t bleOtaDataCharUuid;
static ble_uuid128_t bleStatusCharUuid;

// Decides whether `connHandle` is currently authorized to issue commands,
// lazily starting (or keeping alive) the physical-gesture pairing flow for
// a not-yet-trusted peer if needed. Side-effects global trust state
// (trustedBle/blePairPending/etc) but never terminates or blocks the
// connection itself by rejecting a write - `pollCommunications()`'s
// existing `if (blePairPending) continue;` is what actually discards
// buffered command bytes while a confirmation is outstanding; this
// function's job is just to make sure that flag gets set, and the trust
// list updated once confirmed, regardless of *how* the request got here.
//
// Called from two places: (a) BLE_GAP_EVENT_ENC_CHANGE, for a connection
// that came in through our OWN ble_gap_adv_start() call in
// startBleAdvertising() - comms.cpp owns that connection's GAP events, so
// this fires the moment encryption completes; (b) lazily, from this GATT
// access callback itself, for a connection that came in through someone
// ELSE's advertising instead (BLE Mesh's own ble_gap_adv_start() call, once
// Mesh is active - mesh's own gap_event_cb owns that connection's GAP
// events, ours never fires for it at all, so this is the only place trust
// ever gets decided for it). Idempotent either way - re-derives the
// allow/deny outcome from current trust-list/pending state every call
// rather than caching a verdict, so calling it once per incoming write is
// safe and cheap.
static bool authorizeBleConn(uint16_t connHandle)
{
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(connHandle, &desc) != 0)
    return false;
  // bleConnHandles/bleClientConnected are read by sendFeedback()/
  // flushBleNotification() to decide whether there's anyone to notify/
  // indicate at all - but they're ONLY ever written from comms.cpp's own
  // BLE_GAP_EVENT_CONNECT/DISCONNECT, which (like ENC_CHANGE and
  // NOTIFY_TX above) never fires for a connection that came in through
  // Mesh's own advertising. Found live (2026-11-26) after the NOTIFY_TX
  // forwarding fix alone still left BLE delivery completely dead for a
  // real phone: bleClientConnected was permanently false for every
  // mesh-routed connection, so sendFeedback() never even queued anything
  // in the first place - every earlier "it partially works" observation
  // this session was actually the frontend's separate plain-GATT-read
  // fallback in refreshStatus(), which doesn't depend on this at all, not
  // genuine notify/indicate delivery. Registering it here means any live,
  // encrypted GATT access (which every command write triggers) is enough
  // to mark the connection as notify/indicate-capable, regardless of which
  // advertiser brought it in. The disconnect side still needs the mesh
  // adapter.c patch (see quarzlampeBleDisconnectEvent()) since there's no
  // equivalent lazy hook for "a client just went away".
  if (std::find(bleConnHandles.begin(), bleConnHandles.end(), connHandle) == bleConnHandles.end())
  {
    bleConnHandles.push_back(connHandle);
    bleLastConnectMs = millis();
    bleClientConnected = true;
  }
  // Belt-and-suspenders: BLE_GATT_CHR_F_WRITE_ENC on the characteristic
  // itself already makes the ATT server refuse this access callback from
  // ever running at all on an unencrypted link.
  if (!desc.sec_state.encrypted)
    return false;

  String addr = bleAddrToString(desc.peer_id_addr);
  bleLastAddr = addr;

  if (allowBleAddr(addr))
  {
    lastBtActivityMs = millis();
    if (addToList(trustedBle, addr))
      saveSettings();
    return true;
  }

#if ENABLE_PAIR_GESTURE_CONFIRM
  if (!(blePairPending && blePendingConnId == connHandle))
  {
    blePairPending = true;
    blePairStartMs = millis();
    blePendingAddr = addr;
    blePendingConnId = connHandle;
    lastBtActivityMs = millis();
    // Structured marker (force=true) so a connected client can tell
    // "deliberately holding you pending a physical gesture" apart from a
    // generic status-snapshot timeout and wait this out instead of giving
    // up and reconnecting (which would just restart this same 20s window
    // from zero on the firmware side).
    sendFeedback(String(F("BLE_PAIR_PENDING|")) + addr, true);
    if (feedbackAllowed())
      sendFeedback(String(F("[BLE] Pair request ")) + addr + F(" – confirm via switch or poti"));
  }
#else
  if (feedbackAllowed())
  {
    Serial.print(F("[BLE] Rejecting unknown "));
    Serial.println(addr);
  }
  // A real (encrypted) bond now exists for this address even though we're
  // not authorizing it - drop the keys too, not just the connection, so it
  // can't silently re-encrypt against them later.
  deleteBleBondByAddr(addr);
  ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
#endif
  return false;
}

static int bleCommandAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
  (void)attr_handle;
  (void)arg;
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR)
    return 0;
  // Refuse - don't just log - a write from a connection that isn't trusted.
  // The verdict used to be ignored here: an unknown device could pair (Just
  // Works needs no confirmation), write one command, and have it executed
  // before authorizeBleConn()'s disconnect took effect.
  if (!authorizeBleConn(conn_handle))
    return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
  uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
  if (len == 0)
    return 0;
  lastBtActivityMs = millis();
  // Stack buffer, not heap - this runs on the host task for every single
  // write. 600 comfortably covers any single ATT write at our 517-byte
  // preferred MTU (minus ATT op/handle overhead); a command spanning
  // multiple writes is reassembled in bleRxPending/bufferBle regardless.
  uint8_t buf[600];
  uint16_t copyLen = len < sizeof(buf) ? len : (uint16_t)sizeof(buf);
  if (os_mbuf_copydata(ctxt->om, 0, copyLen, buf) != 0)
    return 0;
  if (!bleRxMutex || xSemaphoreTake(bleRxMutex, pdMS_TO_TICKS(20)) != pdTRUE)
    return 0;
  if (bleRxPending.length() < LINE_BUFFER_MAX)
  {
    size_t room = LINE_BUFFER_MAX - bleRxPending.length();
    size_t n = copyLen < room ? copyLen : room;
    for (size_t i = 0; i < n; i++)
      bleRxPending += (char)buf[i];
  }
  xSemaphoreGive(bleRxMutex);
  return 0;
}

// Backs the status characteristic's READ access - its current value is
// whatever updateBleStatus() last set. Notifications (the primary way
// clients actually receive status) go through flushBleNotification()
// instead; this is only hit on an explicit GATT read.
static String bleStatusReadValue;

static int bleStatusAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
  (void)conn_handle;
  (void)attr_handle;
  (void)arg;
  if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR)
    return 0;
  int rc = os_mbuf_append(ctxt->om, bleStatusReadValue.c_str(), bleStatusReadValue.length());
  return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

#if ENABLE_OTA
// Raw firmware bytes during an OTA session ("ota begin" / "ota end" stay on
// the command characteristic). Write WITH response on purpose: the bytes go
// straight to flash in this callback before the ATT response is sent, so the
// client can never get ahead of the lamp - natural flow control, and no way
// to exhaust the small NimBLE buffer pool the way pipelining large text
// writes did. Binary (no base64) at full MTU: roughly 8x fewer round trips
// than the old 180-byte "ota chunk <base64>" commands.
static uint16_t bleOtaDataCharHandle = 0;

static int bleOtaDataAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
  (void)attr_handle;
  (void)arg;
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR)
    return 0;
  if (!authorizeBleConn(conn_handle))
  {
    Serial.println(F("[OTA] data write refused: connection not authorized"));
    return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
  }
  static uint8_t buf[600]; // host task only - one write at a time
  uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
  if (len > sizeof(buf))
  {
    Serial.printf("[OTA] data write refused: %u bytes too long\n", len);
    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  }
  if (os_mbuf_copydata(ctxt->om, 0, len, buf) != 0)
  {
    Serial.println(F("[OTA] data write refused: mbuf copy failed"));
    return BLE_ATT_ERR_UNLIKELY;
  }
  lastBtActivityMs = millis();
  if (!otaWriteBinary(buf, len))
  {
    Serial.printf("[OTA] data write refused: session not active or flash write failed (%u bytes at %u)\n", len,
                  (unsigned)otaReceivedSize);
    return BLE_ATT_ERR_UNLIKELY;
  }
  return 0;
}
#endif

static struct ble_gatt_chr_def bleSvcChars[] = {
    {
        .uuid = &bleCommandCharUuid.u,
        .access_cb = bleCommandAccessCb,
        // _ENC on both characteristics: belt-and-suspenders alongside the GAP
        // event callback's explicit ble_gap_security_initiate() call. That
        // call forces pairing the instant a link comes up, but it's still an
        // async handshake - without _ENC here, a write arriving in the
        // (normally brief) window before it completes would reach
        // bleRxPending, and from there handleCommand(), over a still-
        // unencrypted link. With _ENC, the stack itself refuses GATT access
        // until the link is actually encrypted, regardless of that timing.
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
        .val_handle = &bleCommandCharHandle,
    },
    {
        .uuid = &bleStatusCharUuid.u,
        .access_cb = bleStatusAccessCb,
        // INDICATE, not NOTIFY: a plain GATT notification has zero delivery
        // guarantee at the ATT layer - the host only confirms it handed the
        // packet to the link layer, never that the peer actually received
        // it. That's survivable for a single short packet, but a long
        // multi-page status snapshot at the default (and, per observed
        // real-world behavior, often never renegotiated-larger) 23-byte ATT
        // MTU needs ~20-35 fragments per STATUS/STATUS1/STATUS2 line -
        // confirmed on a real device (2026-11-26) that those long lines
        // never arrive at all while the much shorter STATUS_END line
        // reliably does, exactly the pattern you'd expect if any single
        // fragment among many gets silently dropped over the air. INDICATE
        // requires the peer to ack each packet before the next one goes
        // out, which both paces transmission and gives the link layer an
        // actual chance to retry a dropped packet instead of silently
        // moving on. flushBleNotification() already only advances past a
        // chunk when the send call itself reports success, so the natural
        // "ack not back yet -> retry the same chunk" behavior this needs is
        // already in place; this project has already hit the same
        // "unacknowledged BLE operation silently drops data" failure mode
        // once before, on the command-write side (writeValueWithoutResponse
        // on Android - see ProfileSlotsCard.tsx's sendCmdReliable usage).
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_INDICATE,
        .val_handle = &bleStatusCharHandle,
    },
#if ENABLE_OTA
    {
        // Appended last so the command/status handles stay where bonded
        // phones' GATT caches expect them.
        .uuid = &bleOtaDataCharUuid.u,
        .access_cb = bleOtaDataAccessCb,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
        .val_handle = &bleOtaDataCharHandle,
    },
#endif
    {0},
};

static struct ble_gatt_svc_def bleGattSvcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &bleServiceUuid.u,
        .characteristics = bleSvcChars,
    },
    {0},
};

// Classic, connectable GATT advertising for this lamp's own command/
// status service. Originally only ever called when ENABLE_BLE_MESH was
// off, on the assumption Mesh permanently needs the chip's one NimBLE
// advertising slot for its own connectable advertising once active - WRONG
// for any lamp that isn't a provisioned mesh *Node* specifically (found
// 2026-11-27, hardware-confirmed: a self-made Provisioner lamp never gets
// Mesh's own connectable Proxy advertising at all, since
// bt_mesh_is_provisioned() checks Node-role state, not "has local
// Provisioner keys" - it was left with zero connectable BLE path, only
// its own brief, non-connectable Secure Network Beacon traffic every
// ~10-20s, which a scanner can see but never connect to).
//
// Now runs whenever bleShouldAdvertiseClassic() says so, coexisting with
// Mesh's use of the same single slot: Mesh force-steals it via its own
// ble_gap_adv_stop() call whenever its periodic beacon/relay traffic needs
// it (esp_ble_mesh's nimble_host/adapter.c retries its own
// ble_gap_adv_start() on BLE_HS_EALREADY by calling ble_gap_adv_stop()
// first) - confirmed by reading NimBLE's own ble_gap_adv_stop_no_lock()
// that this does NOT fire our BLE_GAP_EVENT_ADV_COMPLETE callback, so
// event-driven re-arming alone (the four call sites below) can silently
// stay off forever after Mesh's first steal. pollCommunications() backstops
// this with a cheap periodic re-check instead - this function's own
// ble_gap_adv_active() guard below makes repeated calls free once already
// running. Our own GATT characteristics stay registered and reachable
// either way - Mesh's advertisement (for a provisioned Node) or this
// function's (everything else) is just what gets a central connected in
// the first place; see authorizeBleConn()'s comment for how trust/pairing
// is handled either way.
static void startBleAdvertising()
{
  if (ble_gap_adv_active())
    return;

  // Our 128-bit SERVICE UUID now goes in the *primary* ADV payload, not
  // just the scan response - found 2026-11-28, hardware-confirmed: Web
  // Bluetooth's filtered requestDevice() (what the frontend's "BLE
  // verbinden" button uses) never found a never-before-paired lamp,
  // because at least one real OS Bluetooth stack (BlueZ/Linux) never
  // surfaces a scan-response-only UUID for filter matching at all - a
  // 25s/229-sighting live scan of a freshly-unbonded lamp never showed the
  // UUID once. An already-bonded lamp "worked" regardless, since the OS
  // matches its cached GATT service list instead of anything live - which
  // is exactly why nobody noticed this for a long time: every lamp anyone
  // actually used had already been bonded before this placement existed
  // (git blame: it predates Mesh entirely, going back to the
  // NimBLE-Arduino -> native ESP-IDF NimBLE migration).
  //
  // The real constraint this runs into: the legacy ADV payload is capped
  // at 31 bytes total, and a 128-bit UUID AD structure alone is 18 of
  // them. flags(3) + UUID(18) leaves only 10 bytes - room for an 8-char
  // name at most. So the name here gets shortened (BLE_HS_ADV_TYPE_INCOMP_NAME)
  // rather than omitted when it doesn't fit; the scan response below still
  // carries the *complete* name whenever there's room for it, for any
  // client that does solicit it. appearance/preferred-connection-interval
  // (cosmetic hints, unused anywhere in this project's own app) are
  // dropped entirely rather than fought over - the byte budget doesn't
  // allow for much more than UUID + name twice over.
  static constexpr size_t kLegacyAdvMaxBytes = 31;
  static constexpr size_t kAdHeaderBytes = 2; // every AD structure's own length+type bytes
  static constexpr size_t kFlagsAdBytes = kAdHeaderBytes + 1;
  static constexpr size_t kUuid128AdBytes = kAdHeaderBytes + 16;

  struct ble_hs_adv_fields fields = {};
  fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  fields.uuids128 = &bleServiceUuid;
  fields.num_uuids128 = 1;
  fields.uuids128_is_complete = 1;
  fields.name = (const uint8_t *)bleName.c_str();
  const size_t primaryNameBudget = kLegacyAdvMaxBytes - kFlagsAdBytes - kUuid128AdBytes;
  const size_t primaryNameMaxChars = primaryNameBudget > kAdHeaderBytes ? primaryNameBudget - kAdHeaderBytes : 0;
  if (bleName.length() <= primaryNameMaxChars)
  {
    fields.name_len = bleName.length();
    fields.name_is_complete = 1;
  }
  else
  {
    fields.name_len = primaryNameMaxChars;
    fields.name_is_complete = 0;
  }
  ble_gap_adv_set_fields(&fields);

  // Scan response: this project's own MIDI service UUID (if enabled - a
  // second 128-bit UUID, matching this project's custom MIDI-over-BLE
  // feature, not used for any requestDevice() filter so it never needed to
  // move into the primary payload) plus the complete name, whenever both
  // actually fit in the same 31-byte budget - computed the same
  // budget-first way as the primary payload above, rather than assumed, so
  // a long name with MIDI enabled just quietly loses the complete-name
  // copy here instead of silently failing the whole scan response (that
  // failure mode is real and was never checked for before - see
  // ble_hs_adv.c's own BLE_HS_EMSGSIZE return on overflow).
  struct ble_hs_adv_fields rspFields = {};
  static ble_uuid128_t midiRspUuid;
  size_t rspUsedBytes = 0;
#if ENABLE_BLE_MIDI
  extern ble_uuid128_t midiServiceUuid; // defined in midi_ble.cpp
  midiRspUuid = midiServiceUuid;
  rspFields.uuids128 = &midiRspUuid;
  rspFields.num_uuids128 = 1;
  rspFields.uuids128_is_complete = 1;
  rspUsedBytes += kUuid128AdBytes;
#endif
  const size_t rspNameBudget = rspUsedBytes < kLegacyAdvMaxBytes ? kLegacyAdvMaxBytes - rspUsedBytes : 0;
  const size_t rspNameMaxChars = rspNameBudget > kAdHeaderBytes ? rspNameBudget - kAdHeaderBytes : 0;
  if (bleName.length() <= rspNameMaxChars)
  {
    rspFields.name = (const uint8_t *)bleName.c_str();
    rspFields.name_len = bleName.length();
    rspFields.name_is_complete = 1;
  }
  ble_gap_adv_rsp_set_fields(&rspFields);

  struct ble_gap_adv_params advParams = {};
  advParams.conn_mode = BLE_GAP_CONN_MODE_UND;
  advParams.disc_mode = BLE_GAP_DISC_MODE_GEN;
  ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &advParams, bleGapEvent, NULL);
}

// A peer we already hold a bond for has started pairing from scratch: it
// lost its keys (phone reset, "forget device", or the identity-type bug
// scripts/patch_nimble_rl_identity_type.py fixes, which made phones drop
// their bond). NimBLE's answer to anything but BLE_GAP_REPEAT_PAIRING_RETRY
// is to silently ignore the Pairing Request - such a device could then
// never pair again until someone wiped the lamp's bonds by hand. The old
// bond gets dropped so the new pairing can run (by the caller - see
// below). The trust-list entry deliberately stays: pairing-gesture
// confirmation is off by default (ENABLE_PAIR_GESTURE_CONFIRM 0), so
// revoking it (tried 2026-11-29) meant a phone that merely lost its keys
// was locked out until the next lamp reboot's grace window. Trade-off,
// accepted: someone claiming a trusted device's public address could
// re-pair as it - the same behavior Mesh's own repeat-pairing handler
// always had.
static void bleLogRepeatPairing(const ble_addr_t &peerIdAddr)
{
  if (feedbackAllowed())
  {
    Serial.print(F("[BLE] Erneute Kopplung von "));
    Serial.print(bleAddrToString(peerIdAddr));
    Serial.println(F(" - alte Kopplung verworfen"));
  }
}

// Same, for a connection that came in through Mesh's own advertising -
// forwarded from the vendored mesh adapter's BLE_GAP_EVENT_REPEAT_PAIRING
// handler (scripts/patch_mesh_repeat_pairing.py), which deletes the bond
// itself right after this returns and then answers RETRY.
extern "C" void quarzlampeBleRepeatPairingEvent(const ble_addr_t *peerIdAddr)
{
  if (peerIdAddr)
    bleLogRepeatPairing(*peerIdAddr);
}

static int bleGapEvent(struct ble_gap_event *event, void *arg)
{
  (void)arg;
  switch (event->type)
  {
  case BLE_GAP_EVENT_CONNECT:
  {
    if (event->connect.status == 0)
    {
      struct ble_gap_conn_desc desc;
      if (ble_gap_conn_find(event->connect.conn_handle, &desc) != 0)
        break;
      bleConnHandles.push_back(event->connect.conn_handle);
      bleLastConnectMs = millis();
      String addr = bleAddrToString(desc.peer_ota_addr);
      bleLastAddr = addr;
      bleClientConnected = true;
      lastBtActivityMs = millis();
      if (feedbackAllowed())
      {
        // Over-the-air address + type and the identity it resolved to (if
        // any) - a peer connecting with its public address vs. a private
        // one behaves differently enough during pairing to matter when
        // reading a log (see scripts/patch_nimble_smp_trace.py).
        Serial.print(F("[BLE] Verbindung (ungesichert): "));
        Serial.print(addr);
        Serial.print(F(" (ota_type="));
        Serial.print(desc.peer_ota_addr.type);
        Serial.print(F(" id="));
        Serial.print(desc.peer_id_addr.type);
        Serial.print(':');
        Serial.print(bleAddrToString(desc.peer_id_addr));
        Serial.println(')');
      }
      int secRc = ble_gap_security_initiate(event->connect.conn_handle);
      if (secRc != 0)
      {
        if (feedbackAllowed())
        {
          Serial.print(F("[BLE] Security-Request fehlgeschlagen, rc="));
          Serial.println(secRc);
        }
        ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
      }
    }
    else
    {
      // Connection attempt itself failed - the controller stops advertising
      // regardless, re-arm it if it's still our job to be advertising at
      // all - see bleShouldAdvertiseClassic()'s comment.
      if (bleShouldAdvertiseClassic())
        startBleAdvertising();
    }
    break;
  }
  case BLE_GAP_EVENT_DISCONNECT:
  {
    uint16_t connHandle = event->disconnect.conn.conn_handle;
    auto it = std::find(bleConnHandles.begin(), bleConnHandles.end(), connHandle);
    if (it != bleConnHandles.end())
      bleConnHandles.erase(it);
    bleClientConnected = !bleConnHandles.empty();
    String addr = bleAddrToString(event->disconnect.conn.peer_id_addr);
    if (feedbackAllowed())
    {
      Serial.print(F("[BLE] Getrennt: "));
      Serial.print(addr);
      // HCI reasons arrive as 0x2xx (BLE_HS_ERR_HCI_BASE + code): 0x208 =
      // supervision timeout, 0x213 = remote user terminated, 0x216 = local host.
      Serial.printf(" (reason=0x%x)\n", event->disconnect.reason);
    }
    bleLastAddr = addr;
    resetBleCommandBuffer();
#if ENABLE_PAIR_GESTURE_CONFIRM
    // A device that disconnected (or was dropped - see the pairing-timeout
    // check in pollCommunications()) while waiting on the physical-gesture
    // confirmation never got to prove itself - forget it on both counts
    // instead of leaving a confirmed-nowhere bond sitting in the store.
    if (blePairPending && connHandle == blePendingConnId)
    {
      deleteBleBondByAddr(addr);
      blePairPending = false;
      blePendingAddr = "";
    }
#endif
    if (bleShouldAdvertiseClassic())
      startBleAdvertising();
    break;
  }
  case BLE_GAP_EVENT_ENC_CHANGE:
  {
    // Fires once pairing/encryption (triggered by our own
    // ble_gap_security_initiate() call above) has run its course, success
    // or failure. Only relevant for a connection that came in through our
    // OWN ble_gap_adv_start() call - one that came in through someone
    // else's advertising (BLE Mesh's, once active) never reaches this
    // callback at all, since mesh's own gap_event_cb owns it instead; see
    // authorizeBleConn()'s comment for how that path gets covered.
    uint16_t connHandle = event->enc_change.conn_handle;
    if (event->enc_change.status != 0)
    {
      if (feedbackAllowed())
      {
        Serial.print(F("[BLE] Pairing/Verschlüsselung fehlgeschlagen, status="));
        Serial.println(event->enc_change.status);
      }
      ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
      break;
    }
    if (authorizeBleConn(connHandle))
    {
      if (feedbackAllowed())
      {
        Serial.print(F("[BLE] Verbunden (gesichert): "));
        Serial.println(bleLastAddr);
      }
      // The controller stops connectable advertising once a central
      // connects; re-arm it here (bounded by CONFIG_BT_NIMBLE_MAX_CONNECTIONS,
      // default 3) so additional trusted devices can still find and connect
      // to the lamp while this one stays connected.
      if (bleShouldAdvertiseClassic() && (int)bleConnHandles.size() < BLE_MAX_CONCURRENT_CLIENTS)
        startBleAdvertising();
    }
    // Not yet authorized: authorizeBleConn() already started (or kept
    // alive) the physical-gesture pending-confirm flow, or rejected and
    // terminated the connection outright if ENABLE_PAIR_GESTURE_CONFIRM is off -
    // either way, nothing else to do here.
    break;
  }
  case BLE_GAP_EVENT_NOTIFY_TX:
    // Only reaches here for a connection that came in through our OWN
    // startBleAdvertising() - see quarzlampeBleNotifyTxEvent()'s own comment
    // for the mesh-routed case (every real phone connection, once Mesh is
    // active) and why that one needs a patch into the vendored mesh adapter
    // instead of just this handler.
    quarzlampeBleNotifyTxEvent(event->notify_tx.attr_handle, event->notify_tx.status, event->notify_tx.indication);
    break;
  case BLE_GAP_EVENT_ADV_COMPLETE:
    if (bleShouldAdvertiseClassic())
      startBleAdvertising();
    break;
  case BLE_GAP_EVENT_REPEAT_PAIRING:
  {
    // See bleLogRepeatPairing(). Must delete exactly the bond
    // NimBLE found - same identity key it looked it up with - because it
    // re-checks and asks again in a loop for as long as this answers
    // RETRY; if the delete fails, ignoring this one request is the only
    // answer that can't hang the host task.
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) != 0)
      return BLE_GAP_REPEAT_PAIRING_IGNORE;
    if (ble_store_util_delete_peer(&desc.peer_id_addr) != 0)
      return BLE_GAP_REPEAT_PAIRING_IGNORE;
    bleLogRepeatPairing(desc.peer_id_addr);
    return BLE_GAP_REPEAT_PAIRING_RETRY;
  }
  default:
    break;
  }
  return 0;
}

static void bleHostTask(void *param)
{
  (void)param;
  nimble_port_run();
  nimble_port_freertos_deinit();
}

static void bleOnReset(int reason)
{
  ++bleHostResets;
  bleLastResetReason = reason;
  if (feedbackAllowed())
  {
    Serial.print(F("[BLE] Host reset, reason="));
    Serial.println(reason);
  }
}

static uint32_t blePrivacyHealDueMs = 0;

static void bleOnSync()
{
  ++bleSyncs;
  // After a host reset the peer records are gone (see blePrivacyHeal()) -
  // rebuild them right away, from the loop task.
  blePrivacyHealDueMs = millis() + 1000;
  // Ensures a usable address is set up (classic ESP32 always has a factory
  // public BT MAC, so this is normally a no-op) before advertising, same
  // ordering as Espressif's own NimBLE examples.
  ble_hs_util_ensure_addr(0);
  // Force updateBleStatus()'s own one-time internal buffer reservation to
  // happen right here, in this safe, early, single-threaded context - not
  // lazily deferred to whenever the first real status print happens to run
  // post-boot. That deferred-until-first-real-use timing was itself part of
  // a real-hardware heap corruption bug fixed earlier (see git history).
  updateBleStatus("");
#if ENABLE_BLE_MESH
  // esp_ble_mesh's own GATT services (Provisioning + Proxy) were already
  // queued via bt_mesh_gatts_svcs_add() in startBle(), before the NimBLE
  // host's single automatic ble_gatts_start() call fired - see the
  // QUARZLAMPE_MESH_GATT_COEX patch note in platformio.ini for why
  // bt_mesh_gatt_init() (called from here, via meshSetup()) no longer
  // calls ble_gatts_start() a second time. Safe to call synchronously.
  meshSetup();
  // Classic advertising coexists with Mesh now - see
  // bleShouldAdvertiseClassic()'s and startBleAdvertising()'s own comments
  // for why this is needed and how the coexistence works.
  if (bleShouldAdvertiseClassic())
  {
    startBleAdvertising();
    Serial.println(F("[BLE] Werbung aktiv (klassisch, neben Mesh)."));
  }
#else
  startBleAdvertising();
  Serial.println(F("[BLE] Werbung aktiv. Über BLE-Kommandos steuerbar."));
#endif
}

/**
 * @brief Configure and advertise the BLE service.
 */
void startBle()
{
  // Confirmed on real hardware: without this, Arduino's own early startup
  // releases the Classic-BT controller memory before nimble_port_init()
  // gets a chance to use it. esp32-hal-bt.c has a strong, non-weak
  // btInUse() -> true on classic ESP32 that's supposed to prevent exactly
  // that release - but only if the linker actually pulls that translation
  // unit in, which nothing else here references. Calling btStarted() (a
  // plain status check, return value unused) just forces that link - the
  // same workaround NimBLE-Arduino's own NimBLEDevice::init() used, and the
  // one spikes/ble-mesh/'s native Mesh node already confirmed necessary.
  btStarted();

  ESP_ERROR_CHECK(nimble_port_init());
  bleHostInitDone = true;

  ble_hs_cfg.reset_cb = bleOnReset;
  ble_hs_cfg.sync_cb = bleOnSync;
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  // Real pairing/bonding: bonding+LE-Secure-Connections, no MITM protection,
  // "Just Works" (no PIN/passkey - neither side has a display or keypad).
  // This only gets encryption and a stable, resolvable identity address for
  // the trust decision in the ENC_CHANGE handler above - it does NOT by
  // itself decide whether a device is *authorized*. Just Works pairing can
  // be initiated by any nearby device with zero human-visible confirmation,
  // so the actual authorization gate (trust grace window / physical
  // switch-or-poti gesture, same as before) still happens after bonding
  // completes, not instead of it.
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_mitm = 0;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
  ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

  ble_att_set_preferred_mtu(517);

#if ENABLE_BLE_MESH
  // esp_ble_mesh's Provisioning + Proxy GATT services must be queued into
  // NimBLE's pending-services array before the host's single automatic
  // ble_gatts_start() call fires (triggered the moment the host task below
  // starts running) - exactly mirroring Espressif's own NimBLE+Mesh
  // coexistence example (ble_mesh_example_init.c). bt_mesh_gatts_svcs_add()
  // also calls ble_svc_gap_init()/ble_svc_gatt_init() for us, so we must
  // not call them a second time here. Normally that function (and the
  // no-op bt_mesh_gatt_init() it enables) only exists under
  // CONFIG_BLE_MESH_USE_BLE_50, which needs BLE-5.0-capable hardware we
  // don't have on classic ESP32 - see the QUARZLAMPE_MESH_GATT_COEX patch
  // in platformio.ini that widens that guard. Without this, mesh's own
  // later bt_mesh_gatt_init() (called from meshSetup(), after sync) would
  // call ble_gatts_start() a second time and corrupt the attribute table
  // the host's first automatic call already built for our own services
  // (the exact ble_uuid_cmp/NULL-ha_uuid crash seen on real hardware).
  bt_mesh_gatts_svcs_add();
#else
  ble_svc_gap_init();
  ble_svc_gatt_init();
#endif
  // NVS-backed persistent bond storage - replaces NimBLEDevice's own
  // automatic bond persistence.
  ble_store_config_init();

  bleServiceUuid = uuid128FromString(Settings::BLE_SERVICE_UUID);
  bleCommandCharUuid = uuid128FromString(Settings::BLE_COMMAND_CHAR_UUID);
  bleStatusCharUuid = uuid128FromString(Settings::BLE_STATUS_CHAR_UUID);
  bleOtaDataCharUuid = uuid128FromString(Settings::BLE_OTA_DATA_CHAR_UUID);

  int rc = ble_gatts_count_cfg(bleGattSvcs);
  ESP_ERROR_CHECK(rc == 0 ? ESP_OK : ESP_FAIL);
  rc = ble_gatts_add_svcs(bleGattSvcs);
  ESP_ERROR_CHECK(rc == 0 ? ESP_OK : ESP_FAIL);

#if ENABLE_BLE_MIDI
  setupBleMidi();
#endif

  ble_svc_gap_device_name_set(bleName.c_str());
  // Deliberately NOT calling ble_gatts_start() here: the host calls it
  // itself (ble_hs_sync() -> ble_hs_start() -> ble_gatts_start()) once it
  // syncs with the controller, confirmed in Espressif's own bleprph example
  // (which never calls it either). Calling it a second time here corrupted
  // the attribute table on real hardware - ble_att_svr_free_start_mem()
  // from the host's own internal call freed and recalloc'd the same memory
  // our explicit call had just registered 19 attributes into, and the
  // stale ble_att_svr_list head (never reset) ended up aliasing the fresh
  // mempool's own internal free-block chain, crashing on the next lookup.

  nimble_port_freertos_init(bleHostTask);
}
#endif

#if ENABLE_BT_SERIAL
/**
 * @brief Initialize the optional Bluetooth SPP serial port.
 */
void startBtSerial()
{
  if (!serialBt.begin(btName))
  {
    Serial.println(F("[BT] Classic Serial konnte nicht gestartet werden."));
  }
  else
  {
    Serial.print(F("[BT] Classic Serial aktiv als '"));
    Serial.print(btName);
    Serial.println(F("'"));
    serialBt.register_callback([](esp_spp_cb_event_t event, esp_spp_cb_param_t *param)
                              { sppCallbackLocal(event, param); });
    btSerialActive = true;
  }
}
#endif

#if ENABLE_BT_SERIAL
void setBtSleepAfterBootMs(uint32_t ms) { btSleepAfterBootMs = ms; }
void setBtSleepAfterBleMs(uint32_t ms) { btSleepAfterBleMs = ms; }
uint32_t getBtSleepAfterBootMs() { return btSleepAfterBootMs; }
uint32_t getBtSleepAfterBleMs() { return btSleepAfterBleMs; }
#endif

void trustSetBootMs(uint32_t ms) { trustBootMs = ms; }

void trustSetLists(const String &bleCsv, const String &btCsv)
{
  parseList(bleCsv, trustedBle);
  parseList(btCsv, trustedBt);
}

String trustGetBleCsv() { return joinList(trustedBle); }
String trustGetBtCsv() { return joinList(trustedBt); }

bool trustAddBle(const String &addr, bool persist)
{
  if (addToList(trustedBle, addr))
  {
    if (persist)
      saveSettings();
    return true;
  }
  return false;
}
bool trustAddBt(const String &addr, bool persist)
{
  if (addToList(trustedBt, addr))
  {
    if (persist)
      saveSettings();
    return true;
  }
  return false;
}

bool trustRemoveBle(const String &addr, bool persist)
{
#if ENABLE_BLE
  // "Forget" should mean forget - drop the crypto bond along with the
  // app-level trust entry, so the device can't silently re-encrypt against
  // keys we otherwise no longer consider it trusted with.
  deleteBleBondByAddr(addr);
#endif
  if (removeFromList(trustedBle, addr))
  {
    if (persist)
      saveSettings();
    return true;
  }
  return false;
}
bool trustRemoveBt(const String &addr, bool persist)
{
  if (removeFromList(trustedBt, addr))
  {
    if (persist)
      saveSettings();
    return true;
  }
  return false;
}


/**
 * @brief Confirms whichever pending pairing (BT-Classic and/or BLE) is
 * currently waiting on a physical gesture - called from the switch/poti
 * handlers. Both are checked independently (not an if/else-if chain) since
 * a BT device and a BLE device could plausibly be pending confirmation at
 * the same time.
 */
void confirmPendingPairing(const char *reason)
{
  (void)reason; // unused if neither sub-block below is compiled in
#if ENABLE_PAIR_GESTURE_CONFIRM
#if ENABLE_BT_SERIAL
  if (btPairPending)
  {
    if (!serialBt.hasClient())
    {
      btPairPending = false;
      btPendingAddr = "";
    }
    else
    {
      btPairPending = false;
      btPairStartMs = 0;
      if (btPendingAddr.length() > 0)
      {
        trustAddBt(btPendingAddr);
        lastSppAddr = btPendingAddr;
      }
      btPendingAddr = "";
      if (feedbackAllowed())
      {
        String msg = F("[BT] Pair confirmed");
        if (reason && reason[0])
        {
          msg += F(" (");
          msg += reason;
          msg += F(")");
        }
        sendFeedback(msg);
      }
      lastBtActivityMs = millis();
    }
  }
#endif
#if ENABLE_BLE
  if (blePairPending)
  {
    blePairPending = false;
    blePairStartMs = 0;
    if (blePendingAddr.length() > 0)
    {
      trustAddBle(blePendingAddr);
      bleLastAddr = blePendingAddr;
    }
    blePendingAddr = "";
    if (feedbackAllowed())
    {
      String msg = F("[BLE] Pair confirmed");
      if (reason && reason[0])
      {
        msg += F(" (");
        msg += reason;
        msg += F(")");
      }
      sendFeedback(msg);
    }
    lastBtActivityMs = millis();
  }
#endif
#endif
}

void trustListFeedback()
{
  sendFeedback(String(F("[Trust] BLE: ")) + trustGetBleCsv());
  sendFeedback(String(F("[Trust] BT : ")) + trustGetBtCsv());
#if ENABLE_BLE
  sendFeedback(String(F("[Trust] BLE bonds: ")) + trustGetBleBondsCsv());
#endif
}



void setupCommunications()
{
  initCommandQueue();
#if ENABLE_BLE
  if (!bleNotifyMutex)
    bleNotifyMutex = xSemaphoreCreateMutex();
  if (!bleRxMutex)
    bleRxMutex = xSemaphoreCreateMutex();
#endif
#if ENABLE_BT_SERIAL
  startBtSerial();
#endif
#if ENABLE_BLE
  startBle();
#else
  if (feedbackAllowed())
    Serial.println(F("[BLE] deaktiviert (ENABLE_BLE=0)."));
#endif
  bootMsComm = millis();
  lastBtActivityMs = bootMsComm;
}

#if ENABLE_BT_SERIAL
// Auto sleep for Classic BT serial after inactivity/timeout
static void maybeSleepBtSerial(uint32_t nowMs)
{
  if (!btSerialActive || btSerialDisabled)
    return;
  bool bootTimeout = (btSleepAfterBootMs > 0) && (nowMs - bootMsComm >= btSleepAfterBootMs);
  bool inactivityTimeout = (btSleepAfterBleMs > 0) && (lastBtActivityMs > 0) && (nowMs - lastBtActivityMs >= btSleepAfterBleMs);
  if (bootTimeout || inactivityTimeout)
    powerOffBtSerial(bootTimeout ? "boot timeout" : "idle timeout");
}
#endif

/**
 * @brief Poll all enabled transports for incoming bytes and feed line parser.
 */
void pollCommunications()
{
#if ENABLE_BLE
  if (blePrivacyHealDueMs != 0 && (int32_t)(millis() - blePrivacyHealDueMs) >= 0)
  {
    blePrivacyHealDueMs = millis() + 60000; // then once a minute
    blePrivacyHeal();
  }
#endif
  while (Serial.available())
  {
    char c = (char)Serial.read();
    processInputChar(bufferUsb, c, CmdSource::Serial);
  }

#if ENABLE_BT_SERIAL
  maybeSleepBtSerial(millis());
#if ENABLE_PAIR_GESTURE_CONFIRM
  if (btPairPending && btPairStartMs > 0 && (millis() - btPairStartMs) > BT_PAIR_TIMEOUT_MS)
  {
    if (feedbackAllowed())
      sendFeedback(F("[BT] Pair request timed out"));
    if (serialBt.hasClient())
      serialBt.disconnect();
    btPairPending = false;
    btPendingAddr = "";
  }
#endif
  if (serialBt.hasClient())
  {
    while (serialBt.available())
    {
      lastBtActivityMs = millis();
      char c = (char)serialBt.read();
#if ENABLE_BT_MIDI
      processBtMidiByte((uint8_t)c);
#endif
#if ENABLE_PAIR_GESTURE_CONFIRM
      if (btPairPending)
        continue; // commands are gated until pairing is confirmed
#endif
      // BT-Classic is disabled in every current build (ENABLE_BT_SERIAL=0) -
      // CmdSource::Serial is a placeholder here, not a real "BtSerial"
      // source (none exists, see cmdqueue.h); fine since this is unreachable.
      processInputChar(bufferBt, c, CmdSource::Serial);
    }
  }
#endif
#if ENABLE_BLE
#if ENABLE_BLE_MESH
  // Mesh can silently steal the one shared NimBLE adv slot for its own
  // periodic beacon/relay traffic without ever telling us - see
  // startBleAdvertising()'s own comment. This backstops the event-driven
  // re-arms in bleGapEvent() by reclaiming the slot within one poll of
  // Mesh's brief use of the radio actually ending, instead of relying on
  // an ADV_COMPLETE callback that may never fire.
  //
  // Found on real hardware 2026-11-28: skip this while a connection may still
  // be pairing (see bleMayBePairing()), not just when Mesh is mid-beacon.
  // Without that guard, this kept calling startBleAdvertising()
  // (ble_gap_adv_set_fields()+ble_gap_adv_start()) every 250ms even while a
  // just-connected real phone was still mid-SMP-pairing on that same
  // connection - queuing GAP housekeeping onto the same single NimBLE host
  // task that also has to process that pairing exchange's own rx/tx
  // callbacks, starving it badly enough that a real phone's pairing ran the
  // full 30s SM procedure timeout (BLE_SM_TIMEOUT_MS in ble_sm.c) and
  // failed with BLE_HS_ETIMEOUT. The existing event-driven call sites in
  // bleGapEvent() already only re-arm once pairing has actually finished
  // (or failed) on a given connection.
  //
  // 2026-12-23: it used to skip for as long as ANY connection existed. Then
  // one connected client (e.g. a PC that auto-connects the lamp's MIDI
  // service) made the lamp invisible to everyone else as soon as Mesh's
  // first beacon took the slot - verified: 0 advertising reports in 30 s
  // while connected, 79 after disconnecting. Phones then timed out
  // connecting to a remembered lamp. Connections that came in through
  // Mesh's own advertising never reach the ENC_CHANGE re-arm at all, so this
  // backstop is the only thing that brings classic advertising back for them.
  {
    static uint32_t lastClassicAdvCheckMs = 0;
    uint32_t nowMs = millis();
    if (nowMs - lastClassicAdvCheckMs >= 250)
    {
      lastClassicAdvCheckMs = nowMs;
      if (bleShouldAdvertiseClassic() && (int)bleConnHandles.size() < BLE_MAX_CONCURRENT_CLIENTS && !bleMayBePairing())
        startBleAdvertising();
    }
  }
#endif
  // Unconditional liveness ping - independent of ENABLE_BLE_MESH, and of
  // whether anything else actually changed (unlike STATE|, which only
  // fires on a real change). printHeartbeat()/sendFeedback() already no-op
  // when nothing is connected, so this is harmless to call unconditionally.
  {
    static uint32_t lastHeartbeatMs = 0;
    uint32_t nowMs = millis();
    if (nowMs - lastHeartbeatMs >= BLE_HEARTBEAT_INTERVAL_MS)
    {
      lastHeartbeatMs = nowMs;
      printHeartbeat(true);
    }
  }
#if ENABLE_PAIR_GESTURE_CONFIRM
  if (blePairPending && blePairStartMs > 0 && (millis() - blePairStartMs) > BLE_PAIR_TIMEOUT_MS)
  {
    if (feedbackAllowed())
      sendFeedback(F("[BLE] Pair request timed out"));
    // Never confirmed - forget the bond the security handshake already
    // created for it, same as the disconnect path for this case.
    deleteBleBondByAddr(blePendingAddr);
    ble_gap_terminate(blePendingConnId, BLE_ERR_REM_USER_CONN_TERM);
    blePairPending = false;
    blePendingAddr = "";
  }
#endif
  if (bleRxMutex && bleRxPending.length() && xSemaphoreTake(bleRxMutex, 0) == pdTRUE)
  {
    String chunk = bleRxPending;
    bleRxPending = "";
    xSemaphoreGive(bleRxMutex);
#if ENABLE_PAIR_GESTURE_CONFIRM
    if (blePairPending)
    {
      // Commands are gated until pairing is confirmed - matches
      // BT-Classic's equivalent "if (btPairPending) continue;" above: the
      // bytes are simply dropped rather than buffered for later.
    }
    else
#endif
    {
      for (size_t i = 0; i < chunk.length(); i++)
        processInputChar(bufferBle, chunk[i], CmdSource::Ble);
      bleRxLastMs = millis();
    }
  }
  if (bufferBle.length() && (millis() - bleRxLastMs) > BLE_LINE_IDLE_MS)
    processInputChar(bufferBle, '\n', CmdSource::Ble); // see BLE_LINE_IDLE_MS
  flushBleNotification();
#endif
  // Every producer for this tick (Serial/BLE above, plus any Mesh/BLE-MIDI/
  // microphone event that arrived between ticks) has enqueued by now -
  // dispatch it all here, on this task's large stack. See cmdqueue.h.
  drainCommandQueue();
}

/**
 * @brief Broadcast a single text line to Serial, BT Serial (if connected) and BLE notify.
 */
void sendFeedback(const String &line, const bool &force)
{
#if ENABLE_BLE_MESH
  meshReplyCapture(line); // no-op unless answering a mesh "ask"
#endif
  bool allow = feedbackAllowed();
  if (!allow && !force)
    return;

  Serial.println(line);
#if ENABLE_BT_SERIAL
  if ((allow || force) && serialBt.hasClient())
  {
    serialBt.println(line);
  }
#endif
#if ENABLE_BLE
  // Queue newline-delimited feedback and split it according to the negotiated
  // ATT MTU. The main loop drains the queue so the GATT access callback never
  // bursts large status snapshots into a single oversized notification.
  if ((allow || force) && bleClientConnected && bleStatusCharHandle)
    queueBleNotification(line);
#endif
}


/**
 * @brief Update BLE status characteristic (read + notify if connected).
 */
void updateBleStatus(const String &statusPayload)
{
#if ENABLE_BLE
  if (!bleStatusCharHandle)
    return;
  // Only refresh the readable characteristic value (with newline terminator).
  // Notification is handled by the preceding sendFeedback() of the same line,
  // so we avoid sending each status line twice.
  //
  // `payload` is function-static and reserved once, not a fresh local String
  // built via `statusPayload + "\n"` every call - that `operator+` always
  // allocates a brand-new temporary (StringSumHelper), which reproduced a
  // real TLSF heap corruption on real hardware (see git history around this
  // comment) when combined with print.cpp's own status-string builders.
  // 750: must cover whichever line print.cpp passes to updateBleStatus() is
  // longest, plus the appended '\n' - that's STATUS| (the core snapshot,
  // STATUS_END| retired 2026-11-28) or any of the per-page group lines
  // (RADAR|/FILTERS|/etc, see
  // memory: status protocol redesign), each reserve()'d 200-1260 in print.cpp
  // after discovering their OWN reserve() sizes had quietly fallen under the
  // real measured content for a while (420 vs. an actual 555 bytes, 450 vs.
  // 494, etc.) - trust a fresh byte count over any of these round numbers if
  // the field set grows again, this one included.
  static bool payloadReserved = false;
  if (!payloadReserved)
  {
    bleStatusReadValue.reserve(750);
    payloadReserved = true;
  }
  bleStatusReadValue = statusPayload;
  bleStatusReadValue += '\n';
#else
  (void)statusPayload;
#endif
}

/**
 * @return True if a BLE client is connected.
 */
bool bleActive()
{
#if ENABLE_BLE
  return bleClientConnected;
#else
  return false;
#endif
}

/**
 * @return True if a BT Serial client is connected.
 */
bool btHasClient()
{
#if ENABLE_BT_SERIAL
  return serialBt.hasClient();
#else
  return false;
#endif
}

/**
 * @return Last known BLE client MAC address (empty if none).
 */
String getLastBleAddr()
{
#if ENABLE_BLE
  return bleLastAddr;
#else
  return String();
#endif
}

String getBLEAddress(){
#if ENABLE_BLE
  if (!ble_hs_synced())
    return F("N/A");
  uint8_t addrVal[6];
  if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, addrVal, NULL) != 0)
    return F("N/A");
  ble_addr_t a{};
  a.type = BLE_ADDR_PUBLIC;
  memcpy(a.val, addrVal, 6);
  return bleAddrToString(a);
#else
  return F("N/A");
#endif
}
