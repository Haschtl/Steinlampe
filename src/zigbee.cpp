// Zigbee (HA Dimmable Light, device id 0x0101: on/off + brightness only) -
// see the plan this came from for the full context, including the real,
// confirmed caveats: no physical ESP32-C6 board exists to test this on, and
// esp-zigbee-sdk ships no device-level convenience constructor for exactly
// 0x0101 (only 0x0100 on_off_light [no Level] and 0x0102
// color_dimmable_light [has Color] do) - the cluster list below is built
// manually from the lower-level per-cluster create()/add_*_cluster() calls
// instead.
#include "lamp_config.h"

#if ENABLE_ZIGBEE

#include "lamp_zigbee.h"
#include "comms.h"
#include "lamp_state.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

extern "C"
{
#include "esp_zigbee_core.h"
}

namespace
{
  constexpr uint8_t ZB_ENDPOINT = 1;

  // ZCL attribute writes land here (ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID) - the
  // only two clusters with contents implemented this pass, per the plan's
  // "brightness, on/off first, everything else custom later" scope. Calls
  // the exact same two lamp-state entry points src/mesh.cpp's Generic
  // OnOff/Light Lightness Server callbacks already use for the equivalent
  // Mesh case (setLampEnabled()/setBrightnessPercent()), so both protocols
  // drive the lamp identically.
  esp_err_t zbSetAttrHandler(const esp_zb_zcl_set_attr_value_message_t *message)
  {
    if (!message || message->info.dst_endpoint != ZB_ENDPOINT)
      return ESP_OK;

    if (message->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF &&
        message->attribute.id == ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID &&
        message->attribute.data.value)
    {
      bool on = *(bool *)message->attribute.data.value;
      setLampEnabled(on, "zigbee onoff", false);
    }
    else if (message->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL &&
             message->attribute.id == ESP_ZB_ZCL_ATTR_LEVEL_CONTROL_CURRENT_LEVEL_ID &&
             message->attribute.data.value)
    {
      // ZCL level is 0-254 (0xFE), not 0-255 - see the Level Control
      // cluster spec's Move/Set-to-Level semantics.
      uint8_t level = *(uint8_t *)message->attribute.data.value;
      float pct = (level * 100.0f) / 254.0f;
      setBrightnessPercent(pct, false, false, false);
    }
    return ESP_OK;
  }

  esp_err_t zbActionHandler(esp_zb_core_action_callback_id_t callback_id, const void *message)
  {
    if (callback_id == ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID)
      return zbSetAttrHandler((const esp_zb_zcl_set_attr_value_message_t *)message);
    return ESP_OK;
  }

  // The Zigbee stack's own commissioning/network-join progress - mirrors
  // the minimal flow every esp-zigbee-sdk HA example uses (not this
  // project's own invention): on first boot, kick off BDB network
  // steering (join an existing network); on later signals, just log.
  void onSteeringResult(esp_err_t status)
  {
    if (status == ESP_OK)
      sendFeedback(F("[Zigbee] Joined network"));
    else
      sendFeedback(String(F("[Zigbee] Steering failed, retrying: ")) + String((int)status));
    esp_zb_scheduler_alarm(
        [](uint8_t) { esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING); },
        0, 1000);
  }

  void zbTask(void *)
  {
    esp_zb_platform_config_t platform_cfg{};
    platform_cfg.radio_config.radio_mode = ZB_RADIO_MODE_NATIVE;
    platform_cfg.host_config.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE;
    ESP_ERROR_CHECK(esp_zb_platform_config(&platform_cfg));

    esp_zb_cfg_t zb_nwk_cfg{};
    zb_nwk_cfg.esp_zb_role = ESP_ZB_DEVICE_TYPE_ED; // joins an existing network, doesn't form/route one
    zb_nwk_cfg.install_code_policy = false;
    zb_nwk_cfg.nwk_cfg.zed_cfg.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN;
    zb_nwk_cfg.nwk_cfg.zed_cfg.keep_alive = 3000;
    esp_zb_init(&zb_nwk_cfg);

    // Mandatory clusters for HA Dimmable Light (0x0101): Basic, Identify,
    // Groups, Scenes, On/Off, Level Control - built manually (see this
    // file's top comment for why no device-level convenience call exists
    // for this exact device id). Only On/Off and Level Control have their
    // contents actually driven (zbSetAttrHandler above); the rest exist
    // because the spec requires the cluster to be present, not because
    // their contents matter yet.
    esp_zb_basic_cluster_cfg_t basicCfg = {
        ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        ESP_ZB_ZCL_BASIC_POWER_SOURCE_DEFAULT_VALUE,
    };
    esp_zb_identify_cluster_cfg_t identifyCfg = {ESP_ZB_ZCL_IDENTIFY_IDENTIFY_TIME_DEFAULT_VALUE};
    esp_zb_groups_cluster_cfg_t groupsCfg = {ESP_ZB_ZCL_GROUPS_NAME_SUPPORT_DEFAULT_VALUE};
    esp_zb_scenes_cluster_cfg_t scenesCfg = {
        ESP_ZB_ZCL_SCENES_SCENE_COUNT_DEFAULT_VALUE,
        ESP_ZB_ZCL_SCENES_CURRENT_SCENE_DEFAULT_VALUE,
        ESP_ZB_ZCL_SCENES_CURRENT_GROUP_DEFAULT_VALUE,
        (bool)ESP_ZB_ZCL_SCENES_SCENE_VALID_DEFAULT_VALUE,
        ESP_ZB_ZCL_SCENES_NAME_SUPPORT_DEFAULT_VALUE,
    };
    esp_zb_on_off_cluster_cfg_t onOffCfg = {ESP_ZB_ZCL_ON_OFF_ON_OFF_DEFAULT_VALUE};
    esp_zb_level_cluster_cfg_t levelCfg = {ESP_ZB_ZCL_LEVEL_CONTROL_CURRENT_LEVEL_DEFAULT_VALUE};

    esp_zb_cluster_list_t *clusterList = esp_zb_zcl_cluster_list_create();
    esp_zb_cluster_list_add_basic_cluster(clusterList, esp_zb_basic_cluster_create(&basicCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_identify_cluster(clusterList, esp_zb_identify_cluster_create(&identifyCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_groups_cluster(clusterList, esp_zb_groups_cluster_create(&groupsCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_scenes_cluster(clusterList, esp_zb_scenes_cluster_create(&scenesCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_on_off_cluster(clusterList, esp_zb_on_off_cluster_create(&onOffCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_level_cluster(clusterList, esp_zb_level_cluster_create(&levelCfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);

    esp_zb_ep_list_t *epList = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t epConfig = {
        ZB_ENDPOINT,
        ESP_ZB_AF_HA_PROFILE_ID,
        ESP_ZB_HA_DIMMABLE_LIGHT_DEVICE_ID,
        0,
    };
    esp_zb_ep_list_add_ep(epList, clusterList, epConfig);
    esp_zb_device_register(epList);

    esp_zb_core_action_handler_register(zbActionHandler);
    esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK);

    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop(); // never returns
  }
}

// Called by the Zigbee stack itself (declared, not registered via a
// callback-register call - esp-zigbee-sdk expects the application to
// define this symbol directly, same pattern every SDK example uses).
extern "C" void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_s)
{
  if (!signal_s)
    return;
  esp_zb_app_signal_type_t sigType = (esp_zb_app_signal_type_t)*signal_s->p_app_signal;
  switch (sigType)
  {
  case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
  case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
    break;
  case ESP_ZB_BDB_SIGNAL_STEERING:
    onSteeringResult(signal_s->esp_err_status);
    break;
  default:
    break;
  }
}

void zigbeeSetup()
{
  // The SDK's own stack task - esp_zb_stack_main_loop() never returns, so
  // this can't run on the Arduino loop task (unlike meshSetup(), which just
  // hooks into the already-running NimBLE host). 8KB: the examples this
  // mirrors use the same figure; unverified on real hardware whether it's
  // generous or tight for this exact cluster set.
  xTaskCreate(zbTask, "zigbee", 8192, nullptr, 5, nullptr);
}

#endif // ENABLE_ZIGBEE
