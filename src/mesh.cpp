// BLE Mesh integration (feat/ble-mesh Step 3): Bluetooth NLC Basic
// Lightness Controller (BLC) profile. Builds directly on the proven
// provisioning/Config Server/Health Server/Generic OnOff Server/Vendor
// Model pattern from spikes/ble-mesh/src/main.cpp, extended with the two
// models the NLC BLC profile actually mandates beyond that: Light Lightness
// Server (+ its required Setup Server) and Light LC Server (+ its Setup
// Server) - the real occupancy/ambient-light-reactive state machine. The
// Mesh component owns the state bindings between these (Generic OnOff <->
// Light Lightness <-> Light LC) internally per spec - this file only reacts
// to the fully-resolved state_change events and reflects them onto the real
// lamp, it never needs to keep the mesh-side states in sync with each other
// itself.
#include "lamp_config.h"

#if ENABLE_BLE_MESH

#include "lamp_mesh.h"
#include "cmdqueue.h"
#include "comms.h"
#include "lamp_state.h"
#include "print.h"
#include "persistence.h"
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h> // esp_restart() - see meshResetTick()
#include <nvs.h>        // meshResetIdentity() wipes the mesh stack's NVS namespace

extern "C"
{
#include "esp_ble_mesh_common_api.h"
#include "esp_ble_mesh_config_model_api.h"
#include "esp_ble_mesh_health_model_api.h"
#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_generic_model_api.h"
#include "esp_ble_mesh_lighting_model_api.h"
#include "esp_ble_mesh_networking_api.h"
#include "esp_ble_mesh_provisioning_api.h"
#include "host/ble_att.h" // ble_att_set_preferred_mtu() - see meshSetup()'s own comment
#if ENABLE_BLE_MESH_PROVISIONER
#include "esp_ble_mesh_local_data_operation_api.h" // esp_ble_mesh_get_primary_element_address()
#endif
}

// customModelCallback() below enqueues onto the shared command queue
// (cmdqueue.h) rather than calling handleCommand() directly - this callback
// runs on ESP-BLE-MESH's own internal task, which doesn't have the stack
// headroom handleCommand() needs (see cmdqueue.h for the proven crash this
// avoids).

#if ENABLE_BLE_MESH_PROVISIONER
// This lamp's own network identity once it can provision others - external
// linkage so persistence.cpp can load/save them directly (same pattern as
// quickMask/gestureBindings elsewhere in this codebase). Re-applied to
// esp_ble_mesh on every boot by meshApplyLocalIdentity() if meshHasLocalKeys
// is true (loaded from NVS before meshSetup() runs).
uint8_t meshLocalNetKey[16] = {0};
uint8_t meshLocalAppKey[16] = {0};
bool meshHasLocalKeys = false;
// Set once meshSetup() enabled the Node provisioning bearer this boot (a
// lamp without its own network identity) - see the SET_PRIMARY_ELEM_ADDR
// step for why releasing it unconditionally broke restore.
#endif
bool meshNodeBearerEnabled = false;

namespace
{
constexpr const char *TAG = "mesh";

// Real per-device identity instead of the spike's hardcoded test array -
// otherwise every lamp running this firmware would advertise the exact same
// UUID and a provisioner couldn't tell them apart. Byte 0 is a fixed marker
// (purely so a packet capture/log is recognizable as ours at a glance);
// bytes 1-6 are this chip's own base MAC, which is already guaranteed
// unique per device (same source main.cpp's ensureBaseMac() relies on); the
// rest stay zero.
uint8_t devUuid[16] = {0};

// Set once esp_ble_mesh_init() actually succeeds (meshSetup(), called
// asynchronously from bleOnSync() once NimBLE's host task syncs - well
// after boot). meshRoleText() checks this before calling any
// esp_ble_mesh_node_*()/provisioner_*() query: calling those before mesh
// itself is initialized hits an uncreated internal recursive mutex and
// logs "BLE_MESH: Lock/Unlock, no recursive mutex" on every single early
// STATUS| print (confirmed on real hardware - printStatusCore() runs once
// right at boot, long before meshSetup() does).
bool meshInitDone = false;

esp_ble_mesh_prov_t provision = {
    .uuid = devUuid,
    .output_size = 0,
    .output_actions = 0,
    .input_size = 0,
    .input_actions = 0,
#if CONFIG_BLE_MESH_PROVISIONER
    // Required whenever the Provisioner role is compiled into the build
    // (CONFIG_BLE_MESH_PROVISIONER is set unconditionally in
    // sdkconfig.defaults, regardless of our own ENABLE_BLE_MESH_PROVISIONER
    // app flag) - this is the address/identity THIS device uses when IT
    // acts as a provisioner, not its identity as a node. prov_unicast_addr
    // here is a placeholder only: meshNetworkCreate() (mesh_provisioner.h)
    // overrides it at runtime via esp_ble_mesh_provisioner_set_primary_elem_addr()
    // once this lamp's real address (self-chosen for the first lamp, or its
    // own already-provisioned node address for every other lamp) is known -
    // it can't be known yet here, since esp_ble_mesh_init() runs before
    // this device has necessarily been provisioned as a node at all.
    .prov_uuid = devUuid,
    .prov_unicast_addr = 0x0001,
#endif
};

esp_ble_mesh_cfg_srv_t configServer = {
    .net_transmit = ESP_BLE_MESH_TRANSMIT(2, 20),
    .relay = ESP_BLE_MESH_RELAY_DISABLED,
    .relay_retransmit = ESP_BLE_MESH_TRANSMIT(2, 20),
    .beacon = ESP_BLE_MESH_BEACON_ENABLED,
    // Without this, the node stops being reachable via Proxy ~60s after
    // provisioning (its Node Identity advertising window expires and it
    // has no subnet to keep advertising on) - confirmed on real hardware
    // during the spike.
    .gatt_proxy = ESP_BLE_MESH_GATT_PROXY_ENABLED,
    .default_ttl = 7,
};

// Health Server is mandatory on the primary element per the Mesh spec
// (every node needs one) - and needs at least one self-test ID or model
// init fails outright for every model on the node, not just this one
// (confirmed on real hardware during the spike: "Model init failed (err
// -22)" cascading across the whole composition). One dummy ID is enough to
// be spec-valid without actually implementing a real self-test.
constexpr uint8_t healthTestIds[] = {0x00};
// Borrowed Espressif company ID (0x02E5) - see VENDOR_COMPANY_ID below and
// composition.cid further down, same reasoning: a real product needs its
// own assigned Bluetooth SIG company ID, not required to get this far.
constexpr uint16_t COMPANY_ID = 0x02E5;
esp_ble_mesh_health_srv_t healthServer = {
    .health_test = {
        .id_count = 1,
        .test_ids = healthTestIds,
        .company_id = COMPANY_ID,
    },
};
ESP_BLE_MESH_MODEL_PUB_DEFINE(healthPub, 2 + 1, ROLE_NODE);

// ---------- Generic OnOff Server ----------
// 2+1 (just the opcode + present_onoff byte) was too small on real hardware:
// esp_ble_mesh_server_model_update_state()'s own Generic OnOff Status publish
// always reserves room for the optional target_onoff/remaining_time fields
// too, even when unused - confirmed via "Too small publication msg size 3,
// model id 0x1000" flooding the log on every periodic publish attempt.
// Matches Espressif's own example sizing (aligenie_demo's onoff_pub_0/1/2).
ESP_BLE_MESH_MODEL_PUB_DEFINE(onoffPub, 2 + 3, ROLE_NODE);
esp_ble_mesh_gen_onoff_srv_t onoffServer = {
    .rsp_ctrl = {
        .get_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
        .set_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
    },
};

// ---------- Light Lightness Server/Setup Server ----------
// Both models are required together on the same element per spec (Setup
// Server extends Server) - ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_SRV and
// ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_SETUP_SRV below, sharing this one
// state struct.
esp_ble_mesh_light_lightness_state_t lightnessState = {
    .lightness_actual = 0,
    .lightness_default = 0,
    .lightness_range_min = 1,
    .lightness_range_max = 65535,
};
// 2+3 was too small for the same reason as onoffPub above ("Too small
// publication msg size 5, model id 0x1300") - Light Lightness Status always
// reserves room for present+target+remaining_time. Matches Espressif's own
// aligenie_demo example sizing (lightness_pub).
ESP_BLE_MESH_MODEL_PUB_DEFINE(lightnessPub, 2 + 5, ROLE_NODE);
esp_ble_mesh_light_lightness_srv_t lightnessServer = {
    .rsp_ctrl = {
        .get_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
        .set_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
    },
    .state = &lightnessState,
};
ESP_BLE_MESH_MODEL_PUB_DEFINE(lightnessSetupPub, 2 + 3, ROLE_NODE);
esp_ble_mesh_light_lightness_setup_srv_t lightnessSetupServer = {
    .rsp_ctrl = {
        .get_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
        .set_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
    },
    .state = &lightnessState,
};

// ---------- Light LC Server/Setup Server ----------
// The actual NLC occupancy/ambient-light-reactive state machine - fully
// implemented inside the esp_ble_mesh component (PI regulator, fade
// timing, the whole Light LC state machine), not a stub we have to drive
// ourselves. We only supply the Property defaults below (NLC's own
// recommended starting point - a real install would tune these per
// fixture/room) and react to the resolved on/off output.
esp_ble_mesh_light_control_t lightControl = {
    .prop_state = {
        .time_occupancy_delay = 0,
        .time_fade_on = 0,
        .time_run_on = 5000,
        .time_fade = 0,
        .time_prolong = 5000,
        .time_fade_standby_auto = 0,
        .time_fade_standby_manual = 0,
        .lightness_on = 65535,
        .lightness_prolong = 16384,
        .lightness_standby = 0,
        .ambient_luxlevel_on = 0,
        .ambient_luxlevel_prolong = 0,
        .ambient_luxlevel_standby = 0,
        .regulator_kiu = 250.0f,
        .regulator_kid = 25.0f,
        .regulator_kpu = 80.0f,
        .regulator_kpd = 80.0f,
        .regulator_accuracy = 2,
        .set_occupancy_to_1_delay = 0,
    },
};
ESP_BLE_MESH_MODEL_PUB_DEFINE(lcPub, 2 + 9, ROLE_NODE);
esp_ble_mesh_light_lc_srv_t lcServer = {
    .rsp_ctrl = {
        .get_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
        .set_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
    },
    .lc = &lightControl,
};
ESP_BLE_MESH_MODEL_PUB_DEFINE(lcSetupPub, 2 + 9, ROLE_NODE);
esp_ble_mesh_light_lc_setup_srv_t lcSetupServer = {
    .rsp_ctrl = {
        .get_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
        .set_auto_rsp = ESP_BLE_MESH_SERVER_AUTO_RSP,
    },
    .lc = &lightControl,
};

// ---------- Generic OnOff Client / Light Lightness Client ----------
// Lets this node send standard Set messages to OTHER nodes (any address the
// caller chooses - group or unicast, there's no device/group picker in this
// firmware, addresses are configured by hand via nRF Mesh) - the mesh-action
// side of the generalized input-gesture mapping (gestures.cpp). Different
// model IDs than the Server models above (0x1001/0x1301 vs. 0x1000/0x1300),
// so both coexist fine on the same element. Each needs its own AppKey bound
// once via nRF Mesh's Model App Bind before meshSendOnOff()/meshSendLightness()
// below can actually send anything - see their own guard checks.
esp_ble_mesh_client_t onoffClient{};
ESP_BLE_MESH_MODEL_PUB_DEFINE(onoffCliPub, 2 + 3, ROLE_NODE);
esp_ble_mesh_client_t lightnessClient{};
ESP_BLE_MESH_MODEL_PUB_DEFINE(lightnessCliPub, 2 + 3, ROLE_NODE);

#if ENABLE_BLE_MESH_PROVISIONER
// ---------- Config Client ----------
// Lets this node SEND Config messages (AppKey Add/Model App Bind/
// Subscription Add) to other nodes it provisions itself - required
// alongside the Provisioner role (self-provisioning plan), confirmed from
// Espressif's own fast_prov_client example: Config Server alone (already
// present above for the Node role) only lets this device be *configured*,
// not configure others. No pub context - Config Client never publishes.
esp_ble_mesh_client_t configClient{};
#endif

uint16_t lightnessFromPercent(float pct)
{
    return (uint16_t)constrain(pct * 65535.0f / 100.0f, 0.0f, 65535.0f);
}

float percentFromLightness(uint16_t lightness)
{
    return (lightness * 100.0f) / 65535.0f;
}

esp_ble_mesh_model_t rootModels[] = {
    ESP_BLE_MESH_MODEL_CFG_SRV(&configServer),
    ESP_BLE_MESH_MODEL_HEALTH_SRV(&healthServer, &healthPub),
    ESP_BLE_MESH_MODEL_GEN_ONOFF_SRV(&onoffPub, &onoffServer),
    ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_SRV(&lightnessPub, &lightnessServer),
    ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_SETUP_SRV(&lightnessSetupPub, &lightnessSetupServer),
    ESP_BLE_MESH_MODEL_LIGHT_LC_SRV(&lcPub, &lcServer),
    ESP_BLE_MESH_MODEL_LIGHT_LC_SETUP_SRV(&lcSetupPub, &lcSetupServer),
    ESP_BLE_MESH_MODEL_GEN_ONOFF_CLI(&onoffCliPub, &onoffClient),
    ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_CLI(&lightnessCliPub, &lightnessClient),
#if ENABLE_BLE_MESH_PROVISIONER
    ESP_BLE_MESH_MODEL_CFG_CLI(&configClient),
#endif
};

// Vendor Model: one receive-only opcode carrying a raw text command, same
// syntax as every other transport in comms.cpp (USB/BT-Serial/BLE
// command characteristic/BLE-MIDI). Lets one lamp's switch/poti input - via
// a Mesh group publish, configured once per lamp through a provisioner app
// - drive other lamps using our own command language, not just generic
// on/off. No publish needed (receive-only), so nullptr for pub/user_data.
constexpr uint32_t VENDOR_OP_CMD = ESP_BLE_MESH_MODEL_OP_3(0x01, COMPANY_ID);
// Ask/reply - see meshAsk(): a command whose output goes back to the sender.
constexpr uint32_t VENDOR_OP_ASK = ESP_BLE_MESH_MODEL_OP_3(0x02, COMPANY_ID);
constexpr uint32_t VENDOR_OP_REPLY = ESP_BLE_MESH_MODEL_OP_3(0x03, COMPANY_ID);

esp_ble_mesh_model_op_t vendorOps[] = {
    ESP_BLE_MESH_MODEL_OP(VENDOR_OP_CMD, 0),
    ESP_BLE_MESH_MODEL_OP(VENDOR_OP_ASK, 0),
    ESP_BLE_MESH_MODEL_OP(VENDOR_OP_REPLY, 0),
    ESP_BLE_MESH_MODEL_OP_END,
};

esp_ble_mesh_model_t vendorModels[] = {
    ESP_BLE_MESH_VENDOR_MODEL(COMPANY_ID, 0x0001, vendorOps, NULL, NULL),
};

esp_ble_mesh_elem_t elements[] = {
    ESP_BLE_MESH_ELEMENT(0, rootModels, vendorModels),
};

esp_ble_mesh_comp_t composition = {
    .cid = COMPANY_ID,
    .element_count = 1,
    .elements = elements,
};

#if ENABLE_BLE_MESH_PROVISIONER
// Defined further down (with the rest of the self-provisioning logic) -
// forward-declared here since provisioningCallback() needs them and
// appears earlier in the file.
void recordDiscovered(const uint8_t uuid[16], const esp_ble_mesh_bd_addr_t addr,
                       esp_ble_mesh_addr_type_t addrType, int8_t rssi);
void beginNodeConfig(uint16_t targetAddr);
void scheduleRosterSync(uint32_t delayMs); // lamp list distribution, see rosterTick()
constexpr uint32_t ROSTER_BOOT_SYNC_DELAY_MS = 10000;

// ---------- Local network identity setup (Provisioner role choice) ----------
// meshNetworkCreate()/the boot-time local-key restore both need the exact
// same sequence: release the Node bearer, enable the Provisioner bearer,
// then overwrite the auto-created primary NetKey with our chosen value.
// Every one of those esp_ble_mesh_provisioner_*()/node_prov_disable() calls
// just queues work on another task (btc_transfer_context) and returns
// before it's actually done - firing them back-to-back with no wait, as
// this code originally did, is a real, confirmed-on-hardware race (an
// early boot occasionally hit "Invalid address"/"Failed to init prov
// info"/"NetKey 0x0000 not found" - see memory:
// mesh-self-provisioning-bugs-and-nrf-export). This state machine instead
// waits for each step's own *_COMP_EVT (handled in provisioningCallback()
// below) before firing the next call, mirroring the node-configuration
// state machine (ProvStep/onConfigStepResult()) defined further down.
enum NetSetupStep : uint8_t
{
    NET_SETUP_IDLE = 0,
    NET_SETUP_AWAIT_ADDR,
    NET_SETUP_AWAIT_NODE_DISABLE,
    NET_SETUP_AWAIT_PROV_ENABLE,
    NET_SETUP_AWAIT_NETKEY_UPDATE,
    // AppKey add is the terminal step - it already has its own event
    // handler (ADD_LOCAL_APP_KEY_COMP_EVT below), shared with every other
    // path that adds the local AppKey, so no separate "await" state here.
};
NetSetupStep netSetupStep = NET_SETUP_IDLE;
uint32_t netSetupDueMs = 0;
constexpr uint32_t NET_SETUP_STEP_TIMEOUT_MS = 4000;

void failNetworkSetup(const String &reason)
{
    sendFeedback(String(F("[Mesh] Network identity setup failed: ")) + reason);
    netSetupStep = NET_SETUP_IDLE;
}

// One provisioning attempt in flight (meshProvisionAdd() -> link open ->
// PROVISIONER_PROV_COMPLETE_EVT -> link close). Without tracking this, a
// link that closed early (device out of reach, timeout, protocol failure)
// produced no feedback at all and the app could only run into its own 30s
// timeout. PROV_COMPLETE fires before the (successful) link close, so
// "closed while not completed" == failed.
bool provLinkPending = false;
bool provLinkCompleted = false;

const __FlashStringHelper *provCloseReasonText(uint8_t reason)
{
    // Mesh Profile 5.3.1.3.3 Link Close reasons
    switch (reason)
    {
    case 0x01:
        return F("the lamp didn't answer in time");
    case 0x02:
        return F("the lamp rejected or broke off provisioning");
    default:
        return F("link closed");
    }
}
#endif

void provisioningCallback(esp_ble_mesh_prov_cb_event_t event, esp_ble_mesh_prov_cb_param_t *param)
{
    switch (event)
    {
    case ESP_BLE_MESH_PROV_REGISTER_COMP_EVT:
        ESP_LOGI(TAG, "mesh stack initialized, err=%d", param->prov_register_comp.err_code);
        break;
    case ESP_BLE_MESH_NODE_PROV_ENABLE_COMP_EVT:
        ESP_LOGI(TAG, "provisioning enabled, err=%d", param->node_prov_enable_comp.err_code);
        break;
    // Node side of being provisioned by another lamp - logged so a stalled
    // "add to mesh" can be told apart on the receiving lamp too ("nothing
    // arrived" vs. "link opened, then broke off").
    case ESP_BLE_MESH_NODE_PROV_LINK_OPEN_EVT:
        sendFeedback(F("[Mesh] Another lamp is adding this one to its mesh..."));
        break;
    case ESP_BLE_MESH_NODE_PROV_LINK_CLOSE_EVT:
        ESP_LOGI(TAG, "node provisioning link closed, reason=%d", param->node_prov_link_close.reason);
        break;
    case ESP_BLE_MESH_NODE_PROV_COMPLETE_EVT:
        ESP_LOGI(TAG, "provisioning complete - node is now part of a mesh");
        sendFeedback(F("[Mesh] Provisioned"));
        break;
    case ESP_BLE_MESH_NODE_PROV_RESET_EVT:
        ESP_LOGI(TAG, "node reset - unprovisioned again");
        sendFeedback(F("[Mesh] Reset to unprovisioned"));
        break;
#if ENABLE_BLE_MESH_PROVISIONER
    case ESP_BLE_MESH_PROVISIONER_SET_PRIMARY_ELEM_ADDR_COMP_EVT:
        if (netSetupStep == NET_SETUP_AWAIT_ADDR)
        {
            if (param->provisioner_set_primary_elem_addr_comp.err_code != 0)
            {
                failNetworkSetup(String(F("set address rc=")) + String(param->provisioner_set_primary_elem_addr_comp.err_code));
                break;
            }
            // Only release the Node bearer if this boot actually enabled it.
            // bt_mesh_prov_disable() also erases the stored "mesh/role" from
            // NVS, and provisioner_prov_enable() only re-stores it when the
            // in-RAM role is NONE - on a lamp already restored as
            // Provisioner it isn't, so running this on every boot left the
            // role erased: every second boot restored nothing (no keys, no
            // node table/device keys, no sequence number - members then
            // dropped our messages as replays), the boot after that
            // restored everything again.
            if (!meshNodeBearerEnabled)
            {
                netSetupStep = NET_SETUP_AWAIT_PROV_ENABLE;
                netSetupDueMs = millis() + NET_SETUP_STEP_TIMEOUT_MS;
                esp_ble_mesh_provisioner_prov_enable((esp_ble_mesh_prov_bearer_t)ESP_BLE_MESH_PROV_ADV);
                break;
            }
            netSetupStep = NET_SETUP_AWAIT_NODE_DISABLE;
            netSetupDueMs = millis() + NET_SETUP_STEP_TIMEOUT_MS;
            esp_ble_mesh_node_prov_disable((esp_ble_mesh_prov_bearer_t)(ESP_BLE_MESH_PROV_ADV | ESP_BLE_MESH_PROV_GATT));
        }
        break;
    case ESP_BLE_MESH_NODE_PROV_DISABLE_COMP_EVT:
        if (netSetupStep == NET_SETUP_AWAIT_NODE_DISABLE)
        {
            // bt_mesh_prov_disable() only actually clears the stored Node
            // role while this lamp isn't genuinely provisioned yet - see
            // meshNetworkCreate()'s own doc comment. A nonzero err_code
            // here means that precondition didn't hold (e.g. this exact
            // lamp was itself joined to someone else's network already).
            if (param->node_prov_disable_comp.err_code != 0 &&
                param->node_prov_disable_comp.err_code != -EALREADY)
            {
                failNetworkSetup(String(F("release Node role rc=")) + String(param->node_prov_disable_comp.err_code));
                break;
            }
            meshNodeBearerEnabled = false;
            netSetupStep = NET_SETUP_AWAIT_PROV_ENABLE;
            netSetupDueMs = millis() + NET_SETUP_STEP_TIMEOUT_MS;
            esp_ble_mesh_provisioner_prov_enable((esp_ble_mesh_prov_bearer_t)ESP_BLE_MESH_PROV_ADV);
        }
        break;
    case ESP_BLE_MESH_PROVISIONER_PROV_ENABLE_COMP_EVT:
        ESP_LOGI(TAG, "provisioner enable, err=%d", param->provisioner_prov_enable_comp.err_code);
        if (netSetupStep == NET_SETUP_AWAIT_PROV_ENABLE)
        {
            // -EALREADY = already running (any lamp that already had a
            // network identity restores the Provisioner at boot) - exactly
            // the state this step wants, not a failure. Treating it as one
            // made every "join existing mesh" on such a lamp fail.
            if (param->provisioner_prov_enable_comp.err_code != 0 &&
                param->provisioner_prov_enable_comp.err_code != -EALREADY)
            {
                failNetworkSetup(String(F("enable Provisioner rc=")) + String(param->provisioner_prov_enable_comp.err_code));
                break;
            }
            netSetupStep = NET_SETUP_AWAIT_NETKEY_UPDATE;
            netSetupDueMs = millis() + NET_SETUP_STEP_TIMEOUT_MS;
            esp_ble_mesh_provisioner_update_local_net_key(meshLocalNetKey, 0);
        }
        break;
    case ESP_BLE_MESH_PROVISIONER_UPDATE_LOCAL_NET_KEY_COMP_EVT:
        if (netSetupStep == NET_SETUP_AWAIT_NETKEY_UPDATE)
        {
            if (param->provisioner_update_net_key_comp.err_code != 0)
            {
                failNetworkSetup(String(F("update NetKey rc=")) + String(param->provisioner_update_net_key_comp.err_code));
                break;
            }
            // Done waiting ourselves - AppKey add has its own event handler
            // below (shared with every other local-AppKey-add path), which
            // takes it from here (Model App Bind + the final "ready"/
            // "failed" feedback).
            netSetupStep = NET_SETUP_IDLE;
            esp_ble_mesh_provisioner_add_local_app_key(meshLocalAppKey, 0, 0);
        }
        break;
    case ESP_BLE_MESH_PROVISIONER_PROV_DISABLE_COMP_EVT:
        ESP_LOGI(TAG, "provisioner disable, err=%d", param->provisioner_prov_disable_comp.err_code);
        break;
    case ESP_BLE_MESH_PROVISIONER_RECV_UNPROV_ADV_PKT_EVT:
        recordDiscovered(param->provisioner_recv_unprov_adv_pkt.dev_uuid,
                          param->provisioner_recv_unprov_adv_pkt.addr,
                          param->provisioner_recv_unprov_adv_pkt.addr_type,
                          param->provisioner_recv_unprov_adv_pkt.rssi);
        break;
    case ESP_BLE_MESH_PROVISIONER_ADD_UNPROV_DEV_COMP_EVT:
        // esp_ble_mesh_provisioner_add_unprov_dev() only queues the request -
        // its real result (e.g. no unicast address left) arrives here.
        if (provLinkPending && param->provisioner_add_unprov_dev_comp.err_code != 0)
        {
            provLinkPending = false;
            sendFeedback(String(F("[Mesh] Provisioning start failed: ")) +
                         String(param->provisioner_add_unprov_dev_comp.err_code));
        }
        break;
    case ESP_BLE_MESH_PROVISIONER_PROV_LINK_OPEN_EVT:
        if (provLinkPending)
            sendFeedback(F("[Mesh] Provisioning: connected to the lamp"));
        break;
    case ESP_BLE_MESH_PROVISIONER_PROV_LINK_CLOSE_EVT:
        ESP_LOGI(TAG, "provisioner link closed, reason=%d", param->provisioner_prov_link_close.reason);
        if (provLinkPending && !provLinkCompleted)
            sendFeedback(String(F("[Mesh] Provisioning failed: ")) +
                         provCloseReasonText(param->provisioner_prov_link_close.reason));
        provLinkPending = false;
        break;
    case ESP_BLE_MESH_PROVISIONER_PROV_COMPLETE_EVT:
        ESP_LOGI(TAG, "provisioner: node 0x%04x joined", param->provisioner_prov_complete.unicast_addr);
        provLinkCompleted = true;
        beginNodeConfig(param->provisioner_prov_complete.unicast_addr);
        break;
    case ESP_BLE_MESH_PROVISIONER_ADD_LOCAL_APP_KEY_COMP_EVT:
        if (param->provisioner_add_app_key_comp.err_code == 0)
        {
            uint16_t myAddr = esp_ble_mesh_get_primary_element_address();
            esp_ble_mesh_provisioner_bind_app_key_to_local_model(
                myAddr, 0, ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV, ESP_BLE_MESH_CID_NVAL);
            esp_ble_mesh_provisioner_bind_app_key_to_local_model(
                myAddr, 0, ESP_BLE_MESH_MODEL_ID_LIGHT_LIGHTNESS_SRV, ESP_BLE_MESH_CID_NVAL);
            esp_ble_mesh_provisioner_bind_app_key_to_local_model(
                myAddr, 0, ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_CLI, ESP_BLE_MESH_CID_NVAL);
            esp_ble_mesh_provisioner_bind_app_key_to_local_model(
                myAddr, 0, ESP_BLE_MESH_MODEL_ID_LIGHT_LIGHTNESS_CLI, ESP_BLE_MESH_CID_NVAL);
            // Our Vendor Model is how "mesh cmd" (e.g. the home screen's
            // per-lamp pattern picker) reaches other lamps - without this
            // bind meshSendCommand() refused with "bind it via nRF Mesh
            // first" on every self-made Provisioner.
            esp_ble_mesh_provisioner_bind_app_key_to_local_model(
                myAddr, 0, 0x0001, COMPANY_ID);
            sendFeedback(F("[Mesh] Network identity ready"));
            scheduleRosterSync(ROSTER_BOOT_SYNC_DELAY_MS);
        }
        else
        {
            sendFeedback(String(F("[Mesh] Add local AppKey failed: ")) +
                         String(param->provisioner_add_app_key_comp.err_code));
        }
        break;
#endif
    default:
        ESP_LOGI(TAG, "prov event %d", event);
        break;
    }
}

// Composition Data Get/Status is a pure GET - the Config Server model
// answers it internally without ever surfacing an app-level event, so this
// can't confirm whether it arrived or what was sent back. Only state-
// changing config ops (AppKey Add, Model App Bind, Subscription Add, ...)
// reach here at all, discriminated via ctx.recv_op - added purely as a
// real-hardware diagnostic for the "nRF Mesh shows no models / can't add
// an app key" report, to see whether these messages even reach the node.
// A member binds its own *Client* models (plus our Vendor Model) to the
// AppKey it was given, so it can send on/off, brightness and our text
// commands to other lamps by itself - e.g. its switch/gesture mapped to
// "mesh on <addr>" - without needing the Provisioner around. Done locally
// on the member rather than only via Config messages from the Provisioner:
// that also covers lamps that joined before this existed (on their next
// boot, see meshSetup()) and members added by any other Provisioner app.
// Binding an already-bound model just fails harmlessly.
void selfBindSendingModels(uint16_t appIdx)
{
    if (!esp_ble_mesh_node_is_provisioned())
        return;
    uint16_t elem = esp_ble_mesh_get_primary_element_address();
    esp_ble_mesh_node_bind_app_key_to_local_model(elem, ESP_BLE_MESH_CID_NVAL,
                                                  ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_CLI, appIdx);
    esp_ble_mesh_node_bind_app_key_to_local_model(elem, ESP_BLE_MESH_CID_NVAL,
                                                  ESP_BLE_MESH_MODEL_ID_LIGHT_LIGHTNESS_CLI, appIdx);
    esp_ble_mesh_node_bind_app_key_to_local_model(elem, COMPANY_ID, 0x0001, appIdx);
}

void configServerCallback(esp_ble_mesh_cfg_server_cb_event_t event, esp_ble_mesh_cfg_server_cb_param_t *param)
{
    if (event != ESP_BLE_MESH_CFG_SERVER_STATE_CHANGE_EVT)
        return;
    ESP_LOGI(TAG, "config server state change, recv_op=0x%04x, src=0x%04x",
             param->ctx.recv_op, param->ctx.addr);
    if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD)
    {
        ESP_LOGI(TAG, "AppKey Add: net_idx=0x%04x app_idx=0x%04x",
                 param->value.state_change.appkey_add.net_idx,
                 param->value.state_change.appkey_add.app_idx);
        selfBindSendingModels(param->value.state_change.appkey_add.app_idx);
    }
}

void genericServerCallback(esp_ble_mesh_generic_server_cb_event_t event, esp_ble_mesh_generic_server_cb_param_t *param)
{
    if (event != ESP_BLE_MESH_GENERIC_SERVER_STATE_CHANGE_EVT)
        return;
    if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET ||
        param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET_UNACK)
    {
        bool on = param->value.state_change.onoff_set.onoff != 0;
        setLampEnabled(on, "mesh onoff", false);
        sendFeedback(String(F("[Mesh] Generic OnOff -> ")) + (on ? F("ON") : F("OFF")));
    }
}

void lightingServerCallback(esp_ble_mesh_lighting_server_cb_event_t event, esp_ble_mesh_lighting_server_cb_param_t *param)
{
    if (event != ESP_BLE_MESH_LIGHTING_SERVER_STATE_CHANGE_EVT)
        return;
    if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET ||
        param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET_UNACK)
    {
        // Actual state (0..65535) is the mesh-wide standard range for Light
        // Lightness - map directly onto our own 0..100% brightness scale.
        uint16_t lightness = param->value.state_change.lightness_set.lightness;
        float pct = percentFromLightness(lightness);
        // The Mesh Model spec binds Light Lightness Actual <-> Generic
        // OnOff (lightness > 0 implies OnOff = on, 0 implies off);
        // esp_ble_mesh is supposed to re-derive and fire a matching Generic
        // OnOff state_change for genericServerCallback() to pick up, but
        // that wasn't observed reaching the real lamp here - confirmed live
        // via Home Assistant's SIG Mesh plugin: turning off (lightness ->
        // 0, which also visually dims to black on its own) then back on
        // (lightness -> nonzero only, no separate Generic OnOff Set seen)
        // left the lamp dark, because setBrightnessPercent() alone can't
        // un-gate main.cpp's `lampEnabled ? ... : 0.0f` output gate. Enforce
        // the binding explicitly instead of depending on the stack for it.
        bool shouldBeOn = lightness > 0;
        if (shouldBeOn != lampEnabled)
            setLampEnabled(shouldBeOn, "mesh lightness", shouldBeOn);
        setBrightnessPercent(pct, false, false, false);
        sendFeedback(String(F("[Mesh] Lightness -> ")) + fmtF(pct, 1) + F("%"));
    }
    else if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_LIGHT_LC_LIGHT_ONOFF_SET ||
             param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_LIGHT_LC_LIGHT_ONOFF_SET_UNACK)
    {
        // The Light LC state machine's own resolved on/off output (occupancy
        // timeout, fade-to-standby, etc. already applied internally) -
        // distinct from a direct Generic OnOff Set.
        bool on = param->value.state_change.lc_light_onoff_set.onoff != 0;
        setLampEnabled(on, "mesh lc", false);
        sendFeedback(String(F("[Mesh] LC OnOff -> ")) + (on ? F("ON") : F("OFF")));
    }
}

// meshSendOnOff()/meshSendLightness() send the _UNACK opcode variants
// (fire-and-forget, no response expected) - these callbacks only exist for
// diagnostics (e.g. a bad AppKey/address shows up as a timeout here) and
// future ack-based sends, not required for the UNACK sends to work today.
void genericClientCallback(esp_ble_mesh_generic_client_cb_event_t event, esp_ble_mesh_generic_client_cb_param_t *param)
{
    if (event == ESP_BLE_MESH_GENERIC_CLIENT_TIMEOUT_EVT)
        ESP_LOGW(TAG, "generic client timeout, opcode=0x%04x", param->params->opcode);
}

void lightingClientCallback(esp_ble_mesh_light_client_cb_event_t event, esp_ble_mesh_light_client_cb_param_t *param)
{
    if (event == ESP_BLE_MESH_LIGHT_CLIENT_TIMEOUT_EVT)
        ESP_LOGW(TAG, "lighting client timeout, opcode=0x%04x", param->params->opcode);
}

// Vendor models don't get their own typed callback like the Generic/Lighting
// Server models do - esp_ble_mesh_register_custom_model_callback() is the
// one entry point for every vendor model's traffic, dispatched by opcode.
void customModelCallback(esp_ble_mesh_model_cb_event_t event, esp_ble_mesh_model_cb_param_t *param)
{
    // meshSendCommand() only learns about queueing; the real send result
    // (no route, missing key, ...) arrives here asynchronously.
    if (event == ESP_BLE_MESH_MODEL_SEND_COMP_EVT)
    {
        if (param->model_send_comp.err_code &&
            (param->model_send_comp.opcode == VENDOR_OP_CMD || param->model_send_comp.opcode == VENDOR_OP_ASK ||
             param->model_send_comp.opcode == VENDOR_OP_REPLY))
            sendFeedback(String(F("[Mesh] cmd send to 0x")) + String(param->model_send_comp.ctx->addr, HEX) +
                         F(" failed: ") + String(param->model_send_comp.err_code));
        return;
    }
    if (event != ESP_BLE_MESH_MODEL_OPERATION_EVT)
        return;
    const uint32_t op = param->model_operation.opcode;
    const uint8_t *msg = param->model_operation.msg;
    const uint16_t len = param->model_operation.length;
    const uint16_t src = param->model_operation.ctx->addr;
    if (op == VENDOR_OP_ASK)
    {
        // "<id> <command>" - runs on the loop task, output goes back to src.
        uint16_t sp = 0;
        while (sp < len && msg[sp] != ' ')
            ++sp;
        if (sp == 0 || sp >= len)
            return;
        uint8_t id = 0;
        for (uint16_t i = 0; i < sp; ++i)
            id = (uint8_t)(id * 10 + (msg[i] - '0'));
        enqueueMeshAsk(src, id, msg + sp + 1, len - sp - 1);
        return;
    }
    if (op == VENDOR_OP_REPLY)
    {
        enqueueMeshReply(src, msg, len);
        return;
    }
    if (op != VENDOR_OP_CMD)
        return;
    enqueueCommandBytes(CmdSource::Mesh, param->model_operation.msg, param->model_operation.length);
}

#if ENABLE_BLE_MESH_PROVISIONER
// ---------- Self-provisioning (Provisioner role) ----------
// This lamp provisioning another one, start to finish, start to finish:
// mesh provision scan -> RECV_UNPROV_ADV_PKT_EVT (recordDiscovered()) ->
// mesh provision add <n> -> PROVISIONER_PROV_COMPLETE_EVT
// (beginNodeConfig()) -> Config AppKey Add -> Model App Bind (OnOff Server)
// -> Model App Bind (Lightness Server) -> optional Subscription Add ->
// addKnownNode(). Exactly one node configuration in flight at a time
// (provStep != PROV_STEP_IDLE guards this), matching the one-active-
// provisioning-session design that also protects the single NimBLE scan
// slot (see meshProvisioningSessionIsActive()/presence_ble.cpp).

struct DiscoveredDev
{
    uint8_t uuid[16];
    esp_ble_mesh_bd_addr_t addr;
    esp_ble_mesh_addr_type_t addrType;
    int8_t rssi;
};
constexpr uint8_t MAX_DISCOVERED = 8;
DiscoveredDev discovered[MAX_DISCOVERED];
uint8_t discoveredCount = 0;

void recordDiscovered(const uint8_t uuid[16], const esp_ble_mesh_bd_addr_t addr,
                       esp_ble_mesh_addr_type_t addrType, int8_t rssi)
{
    for (uint8_t i = 0; i < discoveredCount; ++i)
        if (memcmp(discovered[i].uuid, uuid, 16) == 0)
        {
            discovered[i].rssi = rssi; // refresh RSSI on repeat sightings
            return;
        }
    if (discoveredCount >= MAX_DISCOVERED)
        return;
    DiscoveredDev &d = discovered[discoveredCount++];
    memcpy(d.uuid, uuid, 16);
    memcpy(d.addr, addr, sizeof(d.addr));
    d.addrType = addrType;
    d.rssi = rssi;
}

enum ProvStep : uint8_t
{
    PROV_STEP_IDLE = 0,
    PROV_STEP_APPKEY_ADD,
    PROV_STEP_BIND_ONOFF,
    PROV_STEP_BIND_LIGHTNESS,
    PROV_STEP_BIND_VENDOR,
    PROV_STEP_BIND_ONOFF_CLI,
    PROV_STEP_BIND_LIGHTNESS_CLI,
    PROV_STEP_SUB_ADD,
};
ProvStep provStep = PROV_STEP_IDLE;
uint16_t provTargetAddr = 0;
uint16_t provTargetGroup = 0;
uint8_t provTargetUuid[16] = {0};

// Starts (or restarts, on every boot that has local keys) the local
// network-identity setup state machine - see its enum/globals/
// failNetworkSetup() forward-declared near provisioningCallback() above,
// for why this needs to be event-driven rather than firing every
// esp_ble_mesh_provisioner_*() call back-to-back. meshLocalNetKey/
// meshLocalAppKey must already hold the values to apply before calling
// this.
void beginNetworkSetup()
{
    if (netSetupStep != NET_SETUP_IDLE)
    {
        failNetworkSetup(F("another setup was already running - retry"));
        return;
    }
    uint16_t myAddr = esp_ble_mesh_get_primary_element_address();
    if (myAddr == 0)
        myAddr = 1; // not yet a provisioned node - this lamp is the network root
    netSetupStep = NET_SETUP_AWAIT_ADDR;
    netSetupDueMs = millis() + NET_SETUP_STEP_TIMEOUT_MS;
    esp_ble_mesh_provisioner_set_primary_elem_addr(myAddr);
}

bool scanSessionActive = false;
uint32_t scanSessionDueMs = 0;

constexpr uint8_t MAX_KNOWN_NODES = 16;
constexpr uint8_t MAX_NODE_NAME_LEN = 16;
struct KnownNode
{
    uint16_t addr;
    uint32_t uuidShort; // uuidShortOf() (MAC tail), display only; 0 = unknown
    // User-facing label (frontend's device list) - empty until the user
    // renames it via `mesh rename`/the UI; falls back to the raw address
    // client-side. Aggregate-initializing a KnownNode with just {addr,
    // uuidShort} (as addKnownNode() does) zero-fills this per C++ rules, so
    // it's always a valid empty C-string by default.
    char name[MAX_NODE_NAME_LEN + 1];
};
KnownNode knownNodes[MAX_KNOWN_NODES];
uint8_t knownNodeCount = 0;

// Display ID of a lamp: the last three bytes of its MAC (devUuid is
// 0xDD + the 6-byte MAC, see meshSetup()). The first four UUID bytes used
// before were 0xDD + the manufacturer prefix - identical for every lamp,
// so the scan list showed the same "uuid dd3c6105" for all of them.
uint32_t uuidShortOf(const uint8_t uuid[16])
{
    return ((uint32_t)uuid[4] << 16) | ((uint32_t)uuid[5] << 8) | uuid[6];
}

String shortIdHex(uint32_t id)
{
    char buf[7];
    snprintf(buf, sizeof(buf), "%06lx", (unsigned long)(id & 0xFFFFFF));
    return String(buf);
}

void addKnownNode(uint16_t addr, const uint8_t uuid[16])
{
    for (uint8_t i = 0; i < knownNodeCount; ++i)
        if (knownNodes[i].addr == addr)
            return;
    if (knownNodeCount >= MAX_KNOWN_NODES)
        return;
    knownNodes[knownNodeCount++] = {addr, uuidShortOf(uuid)};
}

bool removeKnownNodeByAddr(uint16_t addr)
{
    for (uint8_t i = 0; i < knownNodeCount; ++i)
    {
        if (knownNodes[i].addr == addr)
        {
            for (uint8_t j = i; j + 1 < knownNodeCount; ++j)
                knownNodes[j] = knownNodes[j + 1];
            knownNodeCount--;
            return true;
        }
    }
    return false;
}

String sanitizeNodeName(const String &rawName)
{
    String name = rawName;
    name.replace(';', ' ');
    name.replace(':', ' ');
    name.replace('\n', ' ');
    name.trim();
    return name;
}

bool renameKnownNodeByAddr(uint16_t addr, const String &rawName)
{
    // Strip the CSV/log delimiters a name could otherwise break (same
    // sanitize-at-the-boundary approach as gestureBindingsToCsv() rather
    // than escaping them later in every consumer).
    String name = sanitizeNodeName(rawName);
    for (uint8_t i = 0; i < knownNodeCount; ++i)
    {
        if (knownNodes[i].addr != addr)
            continue;
        strncpy(knownNodes[i].name, name.c_str(), MAX_NODE_NAME_LEN);
        knownNodes[i].name[MAX_NODE_NAME_LEN] = '\0';
        return true;
    }
    return false;
}

// ---------- Lamp list distribution (manager -> every member) ----------
// Only the managing lamp learns addresses/names (it adds the lamps), so a
// member's list was empty: no names in its gesture targets, no mesh lamps on
// its Home page. The manager now broadcasts every entry (itself included)
// as a "mesh peer <addr> <id> <name>" text command to the all-nodes address
// via the Vendor Model; members upsert it into the same knownNodes[] list.
// Sent after a lamp was added/renamed/forgotten and once after every boot
// (heals members that missed a broadcast - segmented group messages are
// unacknowledged). One entry per message, paced, so a long list doesn't
// flood the mesh.
constexpr uint32_t ROSTER_SEND_INTERVAL_MS = 400;
int rosterSendNext = -1; // -1 idle; 0 = own entry; i = knownNodes[i - 1]
uint32_t rosterSendDueMs = 0;
// Member side: ask the manager for the list once after boot, so a member
// that was off or freshly updated during the manager's broadcast doesn't
// have to wait for the manager's next reboot.
constexpr uint32_t ROSTER_REQUEST_DELAY_MS = 8000;
uint32_t rosterRequestDueMs = 0; // 0 = nothing pending

// Fills in an ID dropped as stale (see meshSetKnownNodesFromCsv()) from the
// stack's own node table, which keeps the full UUID - manager only.
void recoverNodeId(KnownNode &n)
{
    if (n.uuidShort != 0)
        return;
    if (const esp_ble_mesh_node_t *sn = esp_ble_mesh_provisioner_get_node_with_addr(n.addr))
        n.uuidShort = uuidShortOf(sn->dev_uuid);
}

void scheduleRosterSync(uint32_t delayMs)
{
    if (!meshHasLocalKeys)
        return; // only the manager distributes
    rosterSendNext = 0;
    rosterSendDueMs = millis() + delayMs;
}

String peerLine(uint16_t addr, uint32_t id, const String &name)
{
    return String(F("mesh peer 0x")) + String(addr, HEX) + ' ' + shortIdHex(id) + ' ' + name;
}

void rosterTick()
{
    if (rosterRequestDueMs != 0 && (int32_t)(millis() - rosterRequestDueMs) >= 0)
    {
        rosterRequestDueMs = 0;
        if (vendorModels[0].keys[0] != ESP_BLE_MESH_KEY_UNUSED)
            meshSendCommand(0xFFFF, F("mesh peer request"));
    }
    if (rosterSendNext < 0 || (int32_t)(millis() - rosterSendDueMs) < 0)
        return;
    rosterSendDueMs = millis() + ROSTER_SEND_INTERVAL_MS;
    if (provStep != PROV_STEP_IDLE)
        return; // don't compete with a node configuration in flight
    String line;
    if (rosterSendNext == 0)
    {
        line = peerLine(esp_ble_mesh_get_primary_element_address(), uuidShortOf(devUuid),
                        sanitizeNodeName(getBleName()).substring(0, MAX_NODE_NAME_LEN));
    }
    else if (rosterSendNext <= knownNodeCount)
    {
        KnownNode &n = knownNodes[rosterSendNext - 1];
        recoverNodeId(n);
        line = peerLine(n.addr, n.uuidShort, n.name);
    }
    else
    {
        rosterSendNext = -1;
        return;
    }
    meshSendCommand(0xFFFF, line);
    rosterSendNext++;
}

void failProvisioning(const String &reason)
{
    sendFeedback(String(F("[Mesh] Provisioning 0x")) + String(provTargetAddr, HEX) + F(" failed: ") + reason);
    provStep = PROV_STEP_IDLE;
}

// Config messages (AppKey Add/Model App Bind/Subscription Add) are
// encrypted with the target's Device Key, not an AppKey - ctx.app_idx here
// is unused by the stack for Config opcodes specifically, but every
// official example (e.g. provisioner/main.c's example_ble_mesh_set_msg_common())
// fills it in anyway, so this mirrors that rather than leaving it
// meaningfully undefined.
void sendConfigMessage(uint32_t opcode, esp_ble_mesh_cfg_client_set_state_t &set)
{
    esp_ble_mesh_client_common_param_t params{};
    params.opcode = opcode;
    params.model = configClient.model;
    params.ctx.net_idx = 0;
    params.ctx.app_idx = 0;
    params.ctx.addr = provTargetAddr;
    params.ctx.send_ttl = ESP_BLE_MESH_TTL_DEFAULT;
    params.msg_timeout = 0;

    esp_err_t err = esp_ble_mesh_config_client_set_state(&params, &set);
    if (err != ESP_OK)
        failProvisioning(String(F("send rc=")) + String(err));
}

void beginNodeConfig(uint16_t targetAddr)
{
    provStep = PROV_STEP_APPKEY_ADD;
    provTargetAddr = targetAddr;

    esp_ble_mesh_cfg_client_set_state_t set{};
    set.app_key_add.net_idx = 0;
    set.app_key_add.app_idx = 0;
    memcpy(set.app_key_add.app_key, meshLocalAppKey, 16);
    sendConfigMessage(ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, set);
}

void bindModel(uint16_t modelId, uint16_t companyId = ESP_BLE_MESH_CID_NVAL)
{
    esp_ble_mesh_cfg_client_set_state_t set{};
    set.model_app_bind.element_addr = provTargetAddr;
    set.model_app_bind.model_app_idx = 0;
    set.model_app_bind.model_id = modelId;
    set.model_app_bind.company_id = companyId;
    sendConfigMessage(ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND, set);
}

void subscribeModel(uint16_t modelId, uint16_t group)
{
    esp_ble_mesh_cfg_client_set_state_t set{};
    set.model_sub_add.element_addr = provTargetAddr;
    set.model_sub_add.sub_addr = group;
    set.model_sub_add.model_id = modelId;
    set.model_sub_add.company_id = ESP_BLE_MESH_CID_NVAL;
    sendConfigMessage(ESP_BLE_MESH_MODEL_OP_MODEL_SUB_ADD, set);
}

// Advances the node-configuration state machine once the previous step's
// response/timeout arrives (configClientCallback() below calls this).
void onConfigStepResult(uint32_t opcode, bool success)
{
    if (!success)
    {
        failProvisioning(String(F("step ")) + String((int)provStep) + F(" (opcode 0x") + String(opcode, HEX) + F(") no response"));
        return;
    }
    switch (provStep)
    {
    case PROV_STEP_APPKEY_ADD:
        provStep = PROV_STEP_BIND_ONOFF;
        bindModel(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV);
        break;
    case PROV_STEP_BIND_ONOFF:
        provStep = PROV_STEP_BIND_LIGHTNESS;
        bindModel(ESP_BLE_MESH_MODEL_ID_LIGHT_LIGHTNESS_SRV);
        break;
    case PROV_STEP_BIND_LIGHTNESS:
        // Binds the target's Vendor Model too, so a self-provisioned node
        // can receive meshSendCommand()/"mesh cmd" out of the box - mirrors
        // the OnOff/Lightness Server binds above rather than requiring a
        // separate manual nRF Mesh step just for this one model, the same
        // way those two already don't.
        provStep = PROV_STEP_BIND_VENDOR;
        bindModel(0x0001, COMPANY_ID);
        break;
    case PROV_STEP_BIND_VENDOR:
        // The member's own Client models too, so it can SEND on/off and
        // brightness to other lamps (e.g. a gesture mapped to "mesh on
        // <addr>") without this Provisioner - before, only the Server side
        // was bound and a member could only ever be controlled, never
        // control. (The Vendor Model bound above already covers both
        // directions for our own text commands.)
        provStep = PROV_STEP_BIND_ONOFF_CLI;
        bindModel(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_CLI);
        break;
    case PROV_STEP_BIND_ONOFF_CLI:
        provStep = PROV_STEP_BIND_LIGHTNESS_CLI;
        bindModel(ESP_BLE_MESH_MODEL_ID_LIGHT_LIGHTNESS_CLI);
        break;
    case PROV_STEP_BIND_LIGHTNESS_CLI:
        if (provTargetGroup != 0)
        {
            provStep = PROV_STEP_SUB_ADD;
            subscribeModel(ESP_BLE_MESH_MODEL_ID_GEN_ONOFF_SRV, provTargetGroup);
            break;
        }
        // fall through - no group requested, done
    case PROV_STEP_SUB_ADD:
        addKnownNode(provTargetAddr, provTargetUuid);
        sendFeedback(String(F("[Mesh] Provisioned + configured 0x")) + String(provTargetAddr, HEX));
        provStep = PROV_STEP_IDLE;
        scheduleRosterSync(1000); // new lamp gets the list, the others its entry
        break;
    default:
        break;
    }
}

void configClientCallback(esp_ble_mesh_cfg_client_cb_event_t event, esp_ble_mesh_cfg_client_cb_param_t *param)
{
    if (provStep == PROV_STEP_IDLE)
        return;
    uint32_t opcode = param->params->opcode;
    if (event == ESP_BLE_MESH_CFG_CLIENT_SET_STATE_EVT)
    {
        // Status byte of the node's reply (0 = success; e.g. 0x02 = Invalid
        // Model) - logged, not acted on, so a re-run over already-configured
        // state still completes.
        uint8_t st = opcode == ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND ? param->status_cb.model_app_status.status
                     : opcode == ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD  ? param->status_cb.appkey_status.status
                                                                     : 0;
        ESP_LOGI(TAG, "config step %d op 0x%04lx -> status 0x%02x", (int)provStep, (unsigned long)opcode, st);
        onConfigStepResult(opcode, true);
    }
    else if (event == ESP_BLE_MESH_CFG_CLIENT_TIMEOUT_EVT)
        onConfigStepResult(opcode, false);
}
#endif // ENABLE_BLE_MESH_PROVISIONER

} // namespace

void meshSetup()
{
    devUuid[0] = 0xDD;
    esp_efuse_mac_get_default(devUuid + 1);

    esp_err_t err = esp_ble_mesh_init(&provision, &composition);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ble_mesh_init failed: %d", err);
        return;
    }
    meshInitDone = true;
    // esp_ble_mesh_init() -> bt_mesh_gatt_init() (esp_ble_mesh/core/
    // nimble_host/adapter.c) unconditionally calls
    // ble_att_set_preferred_mtu(BLE_MESH_GATT_DEF_MTU_SIZE) - which is
    // literally 23 (adapter.h), the bare BLE minimum, chosen there for
    // the Provisioning/Proxy GATT bearer's own interop reasons. That
    // preference is a single global NimBLE host setting, not scoped to
    // Mesh's own connections - it silently overwrote our own
    // ble_att_set_preferred_mtu(517) call in startBle() (comms.cpp),
    // which runs earlier (before this async mesh init completes), so
    // every connection on this device - including our own custom GATT
    // service's, no mesh traffic involved - was stuck unable to ever
    // negotiate above 23 regardless of what the central asked for.
    // Confirmed this was the actual root cause (not a Chrome/Android
    // limitation) by reading esp_ble_mesh's own init code directly after
    // observing MTU=23 on every connection all session. Re-assert our own
    // preference now that Mesh's init has finished clobbering it.
    ble_att_set_preferred_mtu(517);
    // esp_ble_mesh_init() -> bt_mesh_proxy_server_init() unconditionally
    // overwrites its own internal `device_name` buffer (esp_ble_mesh/core/
    // proxy_server.c) to the hardcoded "ESP-BLE-MESH" - confirmed on real
    // hardware as the lamp showing up as "ESP-BLE-MESH" instead of its own
    // name in a SIG Mesh provisioner app and in this project's own web app.
    // An earlier attempt "fixed" this via ble_svc_gap_device_name_set(),
    // which only changes the NimBLE GAP service's Device Name
    // characteristic - that's a completely separate piece of state from
    // proxy_server.c's own static buffer, which is what both its
    // unprovisioned PB-GATT advertising (gatt_prov_adv_create) AND its
    // post-provisioning Proxy advertising (gatt_proxy_adv_create) actually
    // read from when building the "Complete Local Name" AD field most
    // scanners/pickers show - so that fix had no effect at all. The real
    // setter for that buffer is bt_mesh_set_device_name(), exposed
    // publicly as esp_ble_mesh_set_unprovisioned_device_name() despite its
    // name (the API doc scopes it to the unprovisioned/PB-GATT case, but
    // the implementation is the same single buffer both advertising paths
    // share - verified by reading proxy_server.c directly).
    // Only fails on a too-long name (ESP_BLE_MESH_DEVICE_NAME_MAX_LEN, ~29
    // bytes) - setBleName() itself has no upper bound, so this is reachable
    // with a long custom name. Log rather than ESP_ERROR_CHECK: leaving the
    // lamp advertising as "ESP-BLE-MESH" is the pre-existing (bad) behavior
    // this call is fixing, not a reason to abort boot over a name the user
    // typed.
    esp_err_t nameErr = esp_ble_mesh_set_unprovisioned_device_name(getBleName().c_str());
    if (nameErr != ESP_OK)
        ESP_LOGW(TAG, "esp_ble_mesh_set_unprovisioned_device_name failed: %d (name too long?)", nameErr);
    ESP_ERROR_CHECK(esp_ble_mesh_register_prov_callback(provisioningCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_config_server_callback(configServerCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_generic_server_callback(genericServerCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_lighting_server_callback(lightingServerCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_custom_model_callback(customModelCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_generic_client_callback(genericClientCallback));
    ESP_ERROR_CHECK(esp_ble_mesh_register_light_client_callback(lightingClientCallback));
#if ENABLE_BLE_MESH_PROVISIONER
    ESP_ERROR_CHECK(esp_ble_mesh_register_config_client_callback(configClientCallback));
    // Loaded from NVS (persistence.cpp) before meshSetup() runs - re-apply
    // on every boot, same idempotent path meshNetworkCreate() itself uses.
    if (meshHasLocalKeys)
    {
        // Release the Node role and re-apply this lamp's chosen Provisioner
        // identity, event-driven (see beginNetworkSetup()'s own doc comment
        // for why this can't just fire every esp_ble_mesh_provisioner_*()
        // call back-to-back). A Provisioner lamp never re-enables the Node
        // bearer below - it chose its role for good the moment
        // meshNetworkCreate() first ran.
        beginNetworkSetup();
        Serial.println(F("[Mesh] Provisioner role restored."));
        return;
    }
#endif
#if ENABLE_BLE_MESH_PROVISIONER
    if (esp_ble_mesh_node_is_provisioned())
        rosterRequestDueMs = millis() + ROSTER_REQUEST_DELAY_MS;
#endif
    // Already a member with an AppKey (restored from NVS): make sure its
    // sending models are bound too - see selfBindSendingModels().
    if (esp_ble_mesh_node_is_provisioned() && onoffClient.model &&
        onoffClient.model->keys[0] == ESP_BLE_MESH_KEY_UNUSED && onoffServer.model &&
        onoffServer.model->keys[0] != ESP_BLE_MESH_KEY_UNUSED)
        selfBindSendingModels(onoffServer.model->keys[0]);
    err = esp_ble_mesh_node_prov_enable((esp_ble_mesh_prov_bearer_t)(ESP_BLE_MESH_PROV_ADV | ESP_BLE_MESH_PROV_GATT));
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ble_mesh_node_prov_enable failed: %d", err);
        return;
    }
    meshNodeBearerEnabled = true;
    Serial.println(F("[Mesh] Provisioning aktiv."));
}

void meshSendOnOff(uint16_t addr, bool on)
{
    if (!onoffClient.model || onoffClient.model->keys[0] == ESP_BLE_MESH_KEY_UNUSED)
    {
        sendFeedback(F("[Mesh] Generic OnOff Client has no AppKey bound - bind it via nRF Mesh first"));
        return;
    }
    static uint8_t tid = 0;
    esp_ble_mesh_client_common_param_t params{};
    params.opcode = ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET_UNACK;
    params.model = onoffClient.model;
    params.ctx.net_idx = 0; // single-subnet simplification, same as elsewhere in this file
    params.ctx.app_idx = onoffClient.model->keys[0];
    params.ctx.addr = addr;
    params.ctx.send_ttl = ESP_BLE_MESH_TTL_DEFAULT;
    params.msg_timeout = 0;

    esp_ble_mesh_generic_client_set_state_t set{};
    set.onoff_set.op_en = false;
    set.onoff_set.onoff = on ? 1 : 0;
    set.onoff_set.tid = tid++;

    esp_err_t err = esp_ble_mesh_generic_client_set_state(&params, &set);
    if (err != ESP_OK)
        sendFeedback(String(F("[Mesh] OnOff send to 0x")) + String(addr, HEX) + F(" failed: ") + String(err));
}

void meshSendLightness(uint16_t addr, float percent)
{
    if (!lightnessClient.model || lightnessClient.model->keys[0] == ESP_BLE_MESH_KEY_UNUSED)
    {
        sendFeedback(F("[Mesh] Light Lightness Client has no AppKey bound - bind it via nRF Mesh first"));
        return;
    }
    static uint8_t tid = 0;
    esp_ble_mesh_client_common_param_t params{};
    params.opcode = ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET_UNACK;
    params.model = lightnessClient.model;
    params.ctx.net_idx = 0;
    params.ctx.app_idx = lightnessClient.model->keys[0];
    params.ctx.addr = addr;
    params.ctx.send_ttl = ESP_BLE_MESH_TTL_DEFAULT;
    params.msg_timeout = 0;

    esp_ble_mesh_light_client_set_state_t set{};
    set.lightness_set.op_en = false;
    set.lightness_set.lightness = lightnessFromPercent(percent);
    set.lightness_set.tid = tid++;

    esp_err_t err = esp_ble_mesh_light_client_set_state(&params, &set);
    if (err != ESP_OK)
        sendFeedback(String(F("[Mesh] Lightness send to 0x")) + String(addr, HEX) + F(" failed: ") + String(err));
}

namespace
{
// Max text per vendor message: CONFIG_BLE_MESH_TX_SEG_MAX=32 segments x 12
// bytes = 384, minus the 4-byte TransMIC and 3-byte vendor opcode.
constexpr size_t MAX_VENDOR_PAYLOAD = 370;

bool sendVendor(uint16_t addr, uint32_t opcode, const String &payload)
{
    if (vendorModels[0].keys[0] == ESP_BLE_MESH_KEY_UNUSED)
    {
        sendFeedback(F("[Mesh] Vendor Model has no AppKey bound - bind it via nRF Mesh first"));
        return false;
    }
    if (payload.length() > MAX_VENDOR_PAYLOAD)
    {
        sendFeedback(String(F("[Mesh] message too long (")) + payload.length() + F(" bytes)"));
        return false;
    }
    // Our vendor model is a server model (no bt_mesh_client_t user data), so
    // esp_ble_mesh_client_model_send_msg() rejects it asynchronously with
    // "Invalid client user data" - the server send is a plain access-layer
    // send to ctx.addr and needs no client state.
    esp_ble_mesh_msg_ctx_t ctx{};
    ctx.net_idx = 0; // single-subnet simplification, same as elsewhere in this file
    ctx.app_idx = vendorModels[0].keys[0];
    ctx.addr = addr;
    ctx.send_ttl = ESP_BLE_MESH_TTL_DEFAULT;
    esp_err_t err = esp_ble_mesh_server_model_send_msg(&vendorModels[0], &ctx, opcode,
                                                       (uint16_t)payload.length(), (uint8_t *)payload.c_str());
    if (err != ESP_OK)
    {
        sendFeedback(String(F("[Mesh] send to 0x")) + String(addr, HEX) + F(" failed: ") + String(err));
        return false;
    }
    return true;
}

// ---------- Ask/reply: any command over the mesh, output back to the asker ----------
// "mesh ask <addr> <command>" sends VENDOR_OP_ASK "<id> <command>". The
// target runs the command like any other (cmdqueue, replyTo set) while
// sendFeedback() lines are captured, then sends them back to the asker as
// VENDOR_OP_REPLY "<id> <i>/<n> <text>" chunks (unicast, so the lower
// transport acknowledges/retransmits segments). Chunks can arrive out of
// order, hence the index; the asker reassembles and prints each line as
// "MESHREPLY|0x<src>|<line>", then "MESHREPLY_END|0x<src>|<id>". Asking the
// all-nodes address gets one reply per lamp, the asker's own included.
constexpr size_t REPLY_MAX = 1400;  // captured output per ask
constexpr size_t REPLY_CHUNK = 340; // + "<id> <i>/<n> " header < MAX_VENDOR_PAYLOAD
constexpr uint8_t MAX_REPLY_CHUNKS = (REPLY_MAX + 8 + REPLY_CHUNK - 1) / REPLY_CHUNK;
constexpr uint32_t REPLY_ASSEMBLY_TIMEOUT_MS = 8000;

uint16_t replyTarget = 0; // != 0 only while answering an ask
uint8_t replyIdCur = 0;
TaskHandle_t replyTask = nullptr;
String replyBuf;
bool replyTruncated = false;
uint8_t askCounter = 0;

struct ReplyAssembly
{
    bool used;
    uint16_t src;
    uint8_t id;
    uint8_t n;
    uint8_t gotMask;
    uint32_t startMs;
    String parts[MAX_REPLY_CHUNKS];
};
constexpr uint8_t MAX_REPLY_ASSEMBLIES = 6;
ReplyAssembly assemblies[MAX_REPLY_ASSEMBLIES];

void emitAssembly(ReplyAssembly &a, bool complete)
{
    String prefix = String(F("MESHREPLY|0x")) + String(a.src, HEX) + '|';
    String all;
    for (uint8_t i = 0; i < a.n; ++i)
        all += a.parts[i];
    int start = 0;
    while (start < (int)all.length())
    {
        int nl = all.indexOf('\n', start);
        if (nl < 0)
            nl = all.length();
        if (nl > start)
            sendFeedback(prefix + all.substring(start, nl), true);
        start = nl + 1;
    }
    sendFeedback(String(F("MESHREPLY_END|0x")) + String(a.src, HEX) + '|' + String(a.id) +
                     (complete ? F("") : F("|incomplete")),
                 true);
    for (uint8_t i = 0; i < MAX_REPLY_CHUNKS; ++i)
        a.parts[i] = String();
    a.used = false;
}

void replyAssemblyTick()
{
    for (auto &a : assemblies)
        if (a.used && (int32_t)(millis() - a.startMs) >= (int32_t)REPLY_ASSEMBLY_TIMEOUT_MS)
            emitAssembly(a, false);
}
} // namespace

void meshSendCommand(uint16_t addr, const String &text)
{
    sendVendor(addr, VENDOR_OP_CMD, text);
}

bool meshAsk(uint16_t addr, const String &command)
{
    if (++askCounter == 0)
        askCounter = 1;
    if (!sendVendor(addr, VENDOR_OP_ASK, String(askCounter) + ' ' + command))
        return false;
    // The id lets a client match the MESHREPLY_END line(s) to this ask.
    sendFeedback(String(F("MESHASK|0x")) + String(addr, HEX) + '|' + String(askCounter), true);
    return true;
}

void meshReplyBegin(uint16_t replyTo, uint8_t id)
{
    static bool reserved = false;
    if (!reserved)
    {
        replyBuf.reserve(REPLY_MAX + 16);
        reserved = true;
    }
    replyBuf = String();
    replyBuf.reserve(REPLY_MAX + 16);
    replyTruncated = false;
    replyIdCur = id;
    replyTask = xTaskGetCurrentTaskHandle();
    replyTarget = replyTo;
}

void meshReplyCapture(const String &line)
{
    // Only lines produced by the command being answered - sendFeedback() is
    // also called from other tasks (BLE/mesh callbacks).
    if (replyTarget == 0 || xTaskGetCurrentTaskHandle() != replyTask)
        return;
    if (replyBuf.length() + line.length() + 1 > REPLY_MAX)
    {
        replyTruncated = true;
        return;
    }
    replyBuf += line;
    replyBuf += '\n';
}

void meshReplyEnd()
{
    uint16_t to = replyTarget;
    replyTarget = 0; // stop capturing before sending (send errors call sendFeedback)
    if (to == 0)
        return;
    if (replyBuf.isEmpty())
        replyBuf = F("OK\n"); // so the asker knows the command arrived
    if (replyTruncated)
        replyBuf += F("...\n");
    uint8_t n = (replyBuf.length() + REPLY_CHUNK - 1) / REPLY_CHUNK;
    if (n > MAX_REPLY_CHUNKS)
        n = MAX_REPLY_CHUNKS;
    for (uint8_t i = 0; i < n; ++i)
    {
        String payload = String(replyIdCur) + ' ' + String(i + 1) + '/' + String(n) + ' ' +
                         replyBuf.substring(i * REPLY_CHUNK, (i + 1) * REPLY_CHUNK);
        sendVendor(to, VENDOR_OP_REPLY, payload);
    }
    replyBuf = String();
}

// One VENDOR_OP_REPLY chunk, already moved to the loop task via cmdqueue.
void meshHandleReplyChunk(uint16_t src, const uint8_t *data, size_t len)
{
    String s;
    s.reserve(len);
    for (size_t i = 0; i < len; ++i)
        s += (char)data[i];
    int sp1 = s.indexOf(' ');
    int slash = s.indexOf('/', sp1 + 1);
    int sp2 = slash > 0 ? s.indexOf(' ', slash + 1) : -1;
    if (sp1 <= 0 || slash <= 0)
        return;
    uint8_t id = (uint8_t)s.substring(0, sp1).toInt();
    int idx = s.substring(sp1 + 1, slash).toInt();
    int n = s.substring(slash + 1, sp2 > 0 ? sp2 : s.length()).toInt();
    if (n < 1 || n > MAX_REPLY_CHUNKS || idx < 1 || idx > n)
        return;
    ReplyAssembly *a = nullptr;
    for (auto &x : assemblies)
        if (x.used && x.src == src && x.id == id)
            a = &x;
    if (!a)
    {
        for (auto &x : assemblies)
            if (!x.used)
            {
                a = &x;
                break;
            }
        if (!a)
            return; // too many replies in flight - drop
        a->used = true;
        a->src = src;
        a->id = id;
        a->n = n;
        a->gotMask = 0;
        a->startMs = millis();
    }
    a->parts[idx - 1] = sp2 > 0 ? s.substring(sp2 + 1) : String();
    a->gotMask |= (uint8_t)(1u << (idx - 1));
    if (a->gotMask == (uint8_t)((1u << a->n) - 1))
        emitAssembly(*a, true);
}

// Our Generic OnOff/Light Lightness Servers are otherwise receive-only (see
// this file's own top-of-file comment): they drive the real lamp from
// incoming mesh Set messages, but never the other way - a poti/switch-driven
// local change never reaches their own state, so a provisioner's Get reads
// stale data and no Status is published even if a Publish Address is
// configured. Call this right after such a local change (not from every
// setLampEnabled()/setBrightnessPercent() call site - pattern/ramp ticks
// would otherwise spam the mesh with a Status on every frame) to push the
// real state in, which also publishes it if a Publish Address is set.
// lightness 0 for "off" rather than the stale last brightness, matching the
// same Lightness<->OnOff binding enforced on the receive side above.
void meshPublishLocalState()
{
    if (onoffServer.model)
    {
        esp_ble_mesh_server_state_value_t value{};
        value.gen_onoff.onoff = lampEnabled ? 1 : 0;
        esp_ble_mesh_server_model_update_state(onoffServer.model, ESP_BLE_MESH_GENERIC_ONOFF_STATE, &value);
    }
    if (lightnessServer.model)
    {
        esp_ble_mesh_server_state_value_t value{};
        value.light_lightness_actual.lightness = lampEnabled ? lightnessFromPercent(masterBrightness * 100.0f) : 0;
        esp_ble_mesh_server_model_update_state(lightnessServer.model, ESP_BLE_MESH_LIGHT_LIGHTNESS_ACTUAL_STATE, &value);
    }
}

String meshShortIdText()
{
    // Same derivation as uuidShortOf() (provisioner-only helper): last 3
    // bytes of the MAC part of devUuid.
    char buf[7];
    snprintf(buf, sizeof(buf), "%02x%02x%02x", devUuid[4], devUuid[5], devUuid[6]);
    return String(buf);
}

String meshRoleText()
{
    if (!meshInitDone)
        return F("none");
#if ENABLE_BLE_MESH_PROVISIONER
    if (meshHasLocalKeys)
        return F("provisioner");
#endif
    if (esp_ble_mesh_node_is_provisioned())
        return F("node");
    return F("none");
}

// Restart pending after meshResetIdentity() - see meshResetTick().
static uint32_t meshResetRestartDueMs = 0;

String meshResetIdentity()
{
    // esp_ble_mesh_node_local_reset() (used here before) only resets a
    // provisioned *Node* - on a Provisioner lamp bt_mesh_node_reset() logs
    // "Not provisioned" and does nothing, so the stack's persisted role
    // stayed "Provisioner": after the reboot it came back up as one, the
    // Node bearer never started, and the lamp never showed up in another
    // lamp's scan - while this function still reported success and our own
    // status said role=none. Confirmed on hardware 2026-11-29 (quarzlampe:
    // no Mesh Provisioning advertising at all after "reset").
    //
    // Instead, wipe the stack's whole persisted state (its NVS namespace:
    // role, keys, IV index, sequence number, node list) and restart, so it
    // boots exactly like a never-used lamp. Restart is deferred briefly so
    // this reply still reaches a connected app.
    nvs_handle_t handle;
    esp_err_t err = nvs_open("mesh_core", NVS_READWRITE, &handle);
    if (err == ESP_OK)
    {
        err = nvs_erase_all(handle);
        if (err == ESP_OK)
            err = nvs_commit(handle);
        nvs_close(handle);
    }
    else if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        err = ESP_OK; // nothing persisted yet - already factory-fresh
    }
    if (err != ESP_OK)
        return String(F("[Mesh] Reset failed: ")) + String(err);
#if ENABLE_BLE_MESH_PROVISIONER
    meshHasLocalKeys = false;
    memset(meshLocalNetKey, 0, sizeof(meshLocalNetKey));
    memset(meshLocalAppKey, 0, sizeof(meshLocalAppKey));
    knownNodeCount = 0;
    saveSettings();
    flushSettingsNow();
#endif
    meshResetRestartDueMs = millis() + 1500;
    if (meshResetRestartDueMs == 0)
        meshResetRestartDueMs = 1;
    return F("[Mesh] Reset to factory-fresh (unprovisioned, no role) - restarting");
}

void meshResetTick()
{
    if (meshResetRestartDueMs != 0 && (int32_t)(millis() - meshResetRestartDueMs) >= 0)
        esp_restart();
}

#if ENABLE_BLE_MESH_PROVISIONER
bool meshHasNetworkIdentity()
{
    return meshHasLocalKeys;
}

bool meshProvisioningSessionIsActive()
{
    return scanSessionActive;
}

void meshNetworkCreate(const uint8_t *netKey, const uint8_t *appKey)
{
    if (netKey)
        memcpy(meshLocalNetKey, netKey, 16);
    else
        esp_fill_random(meshLocalNetKey, 16);
    if (appKey)
        memcpy(meshLocalAppKey, appKey, 16);
    else
        esp_fill_random(meshLocalAppKey, 16);
    meshHasLocalKeys = true;
    saveSettings();

    String netHex, appHex;
    for (uint8_t i = 0; i < 16; ++i)
    {
        if (meshLocalNetKey[i] < 0x10)
            netHex += '0';
        netHex += String(meshLocalNetKey[i], HEX);
        if (meshLocalAppKey[i] < 0x10)
            appHex += '0';
        appHex += String(meshLocalAppKey[i], HEX);
    }
    // Printed unconditionally and immediately, before the (now
    // event-driven, see beginNetworkSetup()) actual setup even starts -
    // these are the values that got saved either way, and "[Mesh] Network
    // identity ready"/"setup failed" follows asynchronously once the mesh
    // stack actually confirms them.
    sendFeedback(String(F("[Mesh] Network identity: net=")) + netHex + F(" app=") + appHex +
                 F(" - run the same 'mesh network create <net> <app>' on another lamp to let it provision too"));
    beginNetworkSetup();
}

void meshProvisionScanStart(uint32_t seconds)
{
    if (!meshHasLocalKeys)
    {
        sendFeedback(F("[Mesh] Run 'mesh network create' first"));
        return;
    }
    if (scanSessionActive)
    {
        sendFeedback(F("[Mesh] Scan already running"));
        return;
    }
    // No ble_gap_disc_active() check here: Mesh's own adapter keeps NimBLE's
    // single discovery slot permanently busy (ble_gap_disc(..., BLE_HS_FOREVER)
    // for relaying/receiving), so that check refused every scan on every
    // Mesh-enabled lamp. Unprovisioned-device beacons arrive through that
    // same Mesh scan - prov_enable only turns their handling on - and the
    // periodic presence scan already stands down while a session is active
    // (meshProvisioningSessionIsActive() in presence_ble.cpp).
    discoveredCount = 0;
    esp_err_t err = esp_ble_mesh_provisioner_prov_enable((esp_ble_mesh_prov_bearer_t)ESP_BLE_MESH_PROV_ADV);
    if (err != ESP_OK)
    {
        sendFeedback(String(F("[Mesh] Provisioner enable failed: ")) + String(err));
        return;
    }
    scanSessionActive = true;
    scanSessionDueMs = millis() + seconds * 1000UL;
    sendFeedback(String(F("[Mesh] Scanning for ")) + String(seconds) + F("s - 'mesh provision list' to see results"));
}

void meshProvisionScanStop()
{
    if (!scanSessionActive)
        return;
    // Deliberately NOT esp_ble_mesh_provisioner_prov_disable(): with PB-ADV
    // as the only bearer that disables the Provisioner completely, and
    // bt_mesh_provisioner_disable() then calls bt_mesh_scan_disable() - this
    // lamp stopped hearing the mesh at all after every scan session, until
    // its next reboot. The Provisioner stays enabled from network setup on;
    // without a UUID match configured it only *reports* unprovisioned
    // devices (recordDiscovered()), it never provisions one on its own, so
    // a "session" is just the window the UI collects that list in.
    scanSessionActive = false;
    sendFeedback(F("[Mesh] Scan stopped"));
}

void meshProvisionTick()
{
    if (scanSessionActive && (int32_t)(millis() - scanSessionDueMs) >= 0)
        meshProvisionScanStop();
    // beginNetworkSetup()'s state machine normally advances purely from
    // provisioningCallback()'s *_COMP_EVT handlers - this is just the
    // backstop for a completion event that never arrives at all (a stuck
    // step would otherwise block every future "mesh network create"/boot
    // restore forever, since netSetupStep would never return to IDLE).
    if (netSetupStep != NET_SETUP_IDLE && (int32_t)(millis() - netSetupDueMs) >= 0)
        failNetworkSetup(F("timed out waiting for the mesh stack"));
    rosterTick();
    replyAssemblyTick();
}

// Count-in-header + one fixed-shape "DEV ..."/"NODE ..." line per item -
// deliberately the same shape whether the list is empty or not (no separate
// "No devices found" text), so the frontend (frontend/src/lib/meshProtocol.ts)
// can parse this with one regex instead of two, by waiting for the header
// line on the shared log/notify stream and then reading exactly as many
// follow-on lines as the header's count says. Still perfectly readable as a
// plain log line by a human in the Log tab.
String meshProvisionListText()
{
    String out = String(F("[Mesh] Discovered (")) + String(discoveredCount) + F("):");
    for (uint8_t i = 0; i < discoveredCount; ++i)
    {
        out += F("\n  DEV idx=");
        out += String(i + 1);
        out += F(" uuid=");
        out += shortIdHex(uuidShortOf(discovered[i].uuid));
        out += F(" rssi=");
        out += String(discovered[i].rssi);
    }
    return out;
}

bool meshProvisionAdd(uint8_t index, uint16_t group)
{
    if (index == 0 || index > discoveredCount)
    {
        sendFeedback(F("[Mesh] No such discovered device"));
        return false;
    }
    if (provStep != PROV_STEP_IDLE)
    {
        sendFeedback(F("[Mesh] A provisioning session is already in progress"));
        return false;
    }
    DiscoveredDev &d = discovered[index - 1];
    memcpy(provTargetUuid, d.uuid, 16);
    provTargetGroup = group;

    esp_ble_mesh_unprov_dev_add_t add{};
    memcpy(add.addr, d.addr, sizeof(add.addr));
    add.addr_type = d.addrType;
    memcpy(add.uuid, d.uuid, 16);
    add.oob_info = 0;
    add.bearer = (esp_ble_mesh_prov_bearer_t)ESP_BLE_MESH_PROV_ADV;
    esp_err_t err = esp_ble_mesh_provisioner_add_unprov_dev(
        &add, (esp_ble_mesh_dev_add_flag_t)(ADD_DEV_START_PROV_NOW_FLAG | ADD_DEV_RM_AFTER_PROV_FLAG));
    if (err != ESP_OK)
    {
        sendFeedback(String(F("[Mesh] Provisioning start failed: ")) + String(err));
        return false;
    }
    provLinkPending = true;
    provLinkCompleted = false;
    sendFeedback(F("[Mesh] Provisioning..."));
    return true;
}

bool meshProvisionReconfig(uint16_t addr)
{
    if (provStep != PROV_STEP_IDLE)
    {
        sendFeedback(F("[Mesh] A provisioning session is already in progress"));
        return false;
    }
    if (!esp_ble_mesh_provisioner_get_node_with_addr(addr))
    {
        sendFeedback(String(F("[Mesh] Provisioning 0x")) + String(addr, HEX) + F(" failed: not a member of this mesh"));
        return false;
    }
    // Same chain as after a fresh provisioning; config messages to an
    // existing node just succeed again (AppKey already present, models
    // already bound) and the new steps get applied. addKnownNode() at the
    // end is a no-op for an address already on the list.
    provTargetGroup = 0;
    memset(provTargetUuid, 0, sizeof(provTargetUuid));
    sendFeedback(String(F("[Mesh] Reconfiguring 0x")) + String(addr, HEX) + F("..."));
    beginNodeConfig(addr);
    return true;
}

bool meshProvisionRemove(uint16_t addr)
{
    // esp_ble_mesh_provisioner_delete_dev() (the obvious-looking API) only
    // covers the pre-provisioning queue/an in-progress provisioning link,
    // confirmed from its own doc comment ("delete device from queue, and
    // reset current provisioning link") - not an already-provisioned mesh
    // member. Actually kicking an already-provisioned node out requires
    // sending it a Node Reset Config message and handling its response,
    // which is a real feature on its own, not implemented here - this is
    // local bookkeeping only ("stop tracking this address in `mesh nodes`"),
    // the node itself is untouched and still fully provisioned.
    bool removed = removeKnownNodeByAddr(addr);
    saveSettings();
    if (removed && meshHasLocalKeys)
        meshSendCommand(0xFFFF, String(F("mesh peer forget 0x")) + String(addr, HEX));
    sendFeedback(removed ? String(F("[Mesh] Forgot 0x")) + String(addr, HEX) + F(" (node itself not reset)")
                          : String(F("[Mesh] 0x")) + String(addr, HEX) + F(" wasn't in the known-nodes list"));
    return removed;
}

// Receiving side of the lamp list distribution (see rosterTick()).
// Ignored on the manager - its own list is the source of truth, and it
// hears its own broadcasts back.
bool meshPeerUpsert(uint16_t addr, uint32_t id, const String &rawName)
{
    if (meshHasLocalKeys || addr == 0 || addr == esp_ble_mesh_get_primary_element_address())
        return false;
    String name = sanitizeNodeName(rawName).substring(0, MAX_NODE_NAME_LEN);
    KnownNode *n = nullptr;
    for (uint8_t i = 0; i < knownNodeCount; ++i)
        if (knownNodes[i].addr == addr)
            n = &knownNodes[i];
    if (!n)
    {
        if (knownNodeCount >= MAX_KNOWN_NODES)
            return false;
        n = &knownNodes[knownNodeCount++];
        *n = {addr, id};
    }
    else if (n->uuidShort == id && name == n->name)
    {
        return false; // unchanged - no flash write
    }
    n->uuidShort = id;
    strncpy(n->name, name.c_str(), MAX_NODE_NAME_LEN);
    n->name[MAX_NODE_NAME_LEN] = '\0';
    saveSettings();
    ESP_LOGI(TAG, "lamp list: 0x%04x = %s", addr, n->name);
    return true;
}

void meshPeerRequest()
{
    if (meshHasLocalKeys)
        scheduleRosterSync(500);
}

bool meshPeerForget(uint16_t addr)
{
    if (meshHasLocalKeys || !removeKnownNodeByAddr(addr))
        return false;
    saveSettings();
    return true;
}

bool meshRenameNode(uint16_t addr, const String &name)
{
    bool ok = renameKnownNodeByAddr(addr, name);
    if (ok)
    {
        saveSettings();
        sendFeedback(String(F("[Mesh] Renamed 0x")) + String(addr, HEX) + F(" to ") + name);
        scheduleRosterSync(500);
    }
    else
    {
        sendFeedback(String(F("[Mesh] 0x")) + String(addr, HEX) + F(" not known"));
    }
    return ok;
}

uint8_t meshKnownNodeCount()
{
    return knownNodeCount;
}

// Same count-in-header shape as meshProvisionListText() above, for the same
// reason - one line per node, "NODE addr=0x.. uuid=.. name=.." (name= is
// just empty, not omitted, when unset, so the field is always in the same
// position for the frontend's regex).
String meshKnownNodesText()
{
    String out = String(F("[Mesh] Known nodes (")) + String(knownNodeCount) + F("):");
    for (uint8_t i = 0; i < knownNodeCount; ++i)
    {
        recoverNodeId(knownNodes[i]);
        out += F("\n  NODE addr=0x");
        out += String(knownNodes[i].addr, HEX);
        out += F(" uuid=");
        out += shortIdHex(knownNodes[i].uuidShort);
        out += F(" name=");
        out += knownNodes[i].name;
    }
    // The stack's own provisioned-node table (holds each node's device key,
    // needed to configure it - e.g. "mesh provision reconfig"). Normally the
    // same addresses as above; a lamp listed above but missing here can
    // still be controlled, just no longer configured. Not "NODE" lines, so
    // the frontend's parser ignores them.
    const esp_ble_mesh_node_t **table = esp_ble_mesh_provisioner_get_node_table_entry();
    out += F("\n  Mesh stack nodes (");
    out += String(esp_ble_mesh_provisioner_get_prov_node_count());
    out += F("):");
    for (int i = 0; table && i < CONFIG_BLE_MESH_MAX_PROV_NODES; ++i)
    {
        if (!table[i])
            continue;
        out += F("\n  STACK addr=0x");
        out += String(table[i]->unicast_addr, HEX);
        out += F(" uuid=");
        out += shortIdHex(uuidShortOf(table[i]->dev_uuid));
    }
    return out;
}

// <addr>:<uuidShort>:<name>;... - same semicolon-separated, no-spaces
// convention as gestureBindingsToCsv(), for the same reason (drops into
// importConfig()'s space-tokenizer unmodified). `name` can't itself contain
// ';'/':'/newline - renameKnownNodeByAddr() strips those at the point a name
// is set, not here, so this never has to re-sanitize or escape anything.
String meshKnownNodesCsv()
{
    String out;
    for (uint8_t i = 0; i < knownNodeCount; ++i)
    {
        if (!out.isEmpty())
            out += ';';
        out += String(knownNodes[i].addr, HEX);
        out += ':';
        out += shortIdHex(knownNodes[i].uuidShort);
        out += ':';
        out += knownNodes[i].name;
    }
    return out;
}

void meshSetKnownNodesFromCsv(const String &csv)
{
    knownNodeCount = 0;
    if (csv.isEmpty())
        return;
    int start = 0;
    int len = csv.length();
    while (start < len && knownNodeCount < MAX_KNOWN_NODES)
    {
        int end = csv.indexOf(';', start);
        if (end < 0)
            end = len;
        String entry = csv.substring(start, end);
        start = end + 1;
        int c1 = entry.indexOf(':');
        if (c1 > 0)
        {
            // Tolerates both the current 3-field format and the pre-naming
            // 2-field one (addr:uuidShort, no trailing :name) already
            // persisted in NVS on real hardware from before this change -
            // those entries just come back with an empty name.
            int c2 = entry.indexOf(':', c1 + 1);
            KnownNode &n = knownNodes[knownNodeCount++];
            n.addr = (uint16_t)strtoul(entry.substring(0, c1).c_str(), nullptr, 16);
            n.uuidShort = (uint32_t)strtoul(entry.substring(c1 + 1, c2 > 0 ? c2 : entry.length()).c_str(), nullptr, 16);
            // Entries saved before uuidShortOf() switched to the MAC tail
            // hold 0xDD + the manufacturer prefix (same for every lamp) -
            // the real ID was never stored, so show none rather than a
            // wrong one. 0x3c6105 is that prefix once re-saved masked.
            if (n.uuidShort > 0xFFFFFF || n.uuidShort == 0x3c6105)
                n.uuidShort = 0;
            n.name[0] = '\0';
            if (c2 > 0)
            {
                String name = entry.substring(c2 + 1);
                strncpy(n.name, name.c_str(), MAX_NODE_NAME_LEN);
                n.name[MAX_NODE_NAME_LEN] = '\0';
            }
        }
    }
}

static String hexBytes16(const uint8_t bytes[16])
{
    String out;
    out.reserve(32);
    for (uint8_t i = 0; i < 16; ++i)
    {
        if (bytes[i] < 0x10)
            out += '0';
        out += String(bytes[i], HEX);
    }
    return out;
}

String meshKeysText()
{
    if (!meshHasLocalKeys)
        return F("[Mesh] No network identity yet - run 'mesh network create' first");
    return String(F("[Mesh] Keys: net=")) + hexBytes16(meshLocalNetKey) + F(" app=") + hexBytes16(meshLocalAppKey);
}

String meshExportNrfJson()
{
    if (!meshHasLocalKeys)
        return F("[Mesh] No network identity yet - run 'mesh network create' first");

    String out;
    out.reserve(512 + (size_t)knownNodeCount * 220);
    out += F("{\"meshName\":\"Quarzlampe Mesh\",");
    out += F("\"netKeys\":[{\"name\":\"NetKey\",\"index\":0,\"key\":\"");
    out += hexBytes16(meshLocalNetKey);
    out += F("\",\"phase\":0}],");
    out += F("\"appKeys\":[{\"name\":\"AppKey\",\"index\":0,\"key\":\"");
    out += hexBytes16(meshLocalAppKey);
    out += F("\",\"boundNetKey\":0}],");
    out += F("\"ivIndex\":0,");
    // Our own provisioner identity, with just its own address (1) reserved -
    // deliberately NOT the whole low/high range a new provisioner (e.g. the
    // importing app) might want for itself.
    out += F("\"provisioners\":[{\"UUID\":\"");
    out += hexBytes16(devUuid);
    out += F("\",\"allocatedUnicastRange\":[{\"lowAddress\":\"0001\",\"highAddress\":\"0001\"}]}],");
    out += F("\"nodes\":[");
    bool first = true;
    for (uint8_t i = 0; i < knownNodeCount; ++i)
    {
        esp_ble_mesh_node_t *node = esp_ble_mesh_provisioner_get_node_with_addr(knownNodes[i].addr);
        if (!node)
            continue; // stale bookkeeping entry (e.g. node removed from the stack's own table) - skip it rather than emit fake data
        if (!first)
            out += ',';
        first = false;
        char addrHex[5];
        snprintf(addrHex, sizeof(addrHex), "%04x", knownNodes[i].addr);
        out += F("{\"UUID\":\"");
        out += hexBytes16(node->dev_uuid);
        out += F("\",\"name\":\"");
        out += knownNodes[i].name[0] ? String(knownNodes[i].name) : (String(F("Lamp 0x")) + addrHex);
        out += F("\",\"deviceKey\":\"");
        out += hexBytes16(node->dev_key);
        out += F("\",\"unicastAddress\":\"");
        out += addrHex;
        // Deliberately no "bind" array on either model below - this lamp
        // doesn't track per-node AppKey-bind confirmation yet (see
        // meshExportNrfJson()'s own doc comment in lamp_mesh.h), so every
        // imported node correctly shows up as "not configured" and the
        // importing app does its own (idempotent) Model App Bind instead of
        // this export claiming a binding state it hasn't verified.
        out += F("\",\"elements\":[{\"index\":0,\"models\":["
                  "{\"modelId\":\"1000\"},{\"modelId\":\"1300\"}]}]}");
    }
    out += F("]}");
    return out;
}
#endif // ENABLE_BLE_MESH_PROVISIONER

#endif // ENABLE_BLE_MESH
