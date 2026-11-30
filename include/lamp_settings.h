#pragma once

/**
 * @file settings.h
 * @brief Central configuration for user-tunable defaults and identifiers.
 */

#include <Arduino.h>

#include "pinout.h"

namespace Settings
{
// ---- Names / IDs ----
#if QUARZLAMPE
constexpr const char *BLE_NAME_DEFAULT = "Quarzlampe";
constexpr const char *BT_NAME_DEFAULT = "Quarzlampe-SPP";
#elif SCHREIBTISCHLAMPE
constexpr const char *BLE_NAME_DEFAULT = "Erleuchtung";
constexpr const char *BT_NAME_DEFAULT = "Erleuchtung-SPP";
#elif ON_AIR
constexpr const char *BLE_NAME_DEFAULT = "ON-AIR Lampe";
constexpr const char *BT_NAME_DEFAULT = "ON-AIR Lampe-SPP";
#else
constexpr const char *BLE_NAME_DEFAULT = "Superduperlampe";
constexpr const char *BT_NAME_DEFAULT = "Superduperlampe-SPP";
#endif
constexpr const char *BLE_SERVICE_UUID = "d94d86d7-1eaf-47a4-9d1e-7a90bf34e66b";
constexpr const char *BLE_COMMAND_CHAR_UUID = "4bb5047d-0d8b-4c5e-81cd-6fb5c0d1d1f7";
constexpr const char *BLE_STATUS_CHAR_UUID = "c5ad78b6-9b77-4a96-9a42-8e6e9a40c123"; ///< Read/Notify current status snapshot
constexpr const char *BLE_OTA_DATA_CHAR_UUID = "7c3e9f12-4a8b-4d61-b5e2-9f0a6c1d8e47"; ///< Write: raw firmware bytes during an OTA session

// ---- Defaults ----
constexpr float DEFAULT_BRIGHTNESS = 0.7f;     ///< Used on first boot if no NVS value
constexpr bool DEFAULT_AUTOCYCLE = false;       ///< Auto pattern cycling on first boot
constexpr uint32_t DEFAULT_WAKE_MS = 180000;    ///< Default wake fade duration (3 min)
constexpr uint32_t DEFAULT_SLEEP_MS = 900000;   ///< Default sleep fade duration (15 min)
constexpr uint32_t DEFAULT_RAMP_MS = 400;       ///< Default ramp duration for brightness changes
constexpr uint32_t DEFAULT_RAMP_ON_MS = 950;    ///< Default on-ramp
constexpr uint32_t DEFAULT_RAMP_OFF_MS = 2200;   ///< Default off-ramp
constexpr uint32_t DEFAULT_IDLE_OFF_MS = 0;     ///< 0 = disabled
constexpr uint8_t DEFAULT_RAMP_EASE_ON = 3;     ///< ease-out
constexpr uint8_t DEFAULT_RAMP_EASE_OFF = 3;    ///< ease-out
constexpr float DEFAULT_RAMP_POW_ON = 7.0f;     ///< easing power for on-ramp
constexpr float DEFAULT_RAMP_POW_OFF = 2.0f;    ///< easing power for off-ramp
constexpr float RAMP_AMBIENT_FACTOR_DEFAULT = 0.0f; ///< Extra ramp length per darkness (0 = off)
constexpr float PATTERN_MARGIN_LOW_DEFAULT = 0.0f;  ///< lower bound for pattern output
constexpr float PATTERN_MARGIN_HIGH_DEFAULT = 1.0f; ///< upper bound for pattern output
constexpr bool PATTERN_INVERT_DEFAULT = false;      ///< invert pattern output
#ifndef ENABLE_TOUCH_DIM
#define ENABLE_TOUCH_DIM 0
#endif
constexpr bool FILTER_IIR_DEFAULT = false;
constexpr float FILTER_IIR_ALPHA_DEFAULT = 0.2f;
constexpr bool FILTER_CLIP_DEFAULT = false;
constexpr float FILTER_CLIP_AMT_DEFAULT = 0.15f;
constexpr uint8_t FILTER_CLIP_CURVE_DEFAULT = 0; // 0=tanh,1=soft
constexpr bool FILTER_TREM_DEFAULT = false;
constexpr float FILTER_TREM_RATE_DEFAULT = 1.5f;
constexpr float FILTER_TREM_DEPTH_DEFAULT = 0.3f;
constexpr uint8_t FILTER_TREM_WAVE_DEFAULT = 0; // 0=sin,1=tri
constexpr bool FILTER_SPARK_DEFAULT = false;
constexpr float FILTER_SPARK_DENS_DEFAULT = 0.6f; // events per second
constexpr float FILTER_SPARK_INT_DEFAULT = 0.25f;
constexpr uint32_t FILTER_SPARK_DECAY_DEFAULT = 200; // ms
constexpr bool FILTER_COMP_DEFAULT = false;
constexpr float FILTER_COMP_THR_DEFAULT = 0.8f;
constexpr float FILTER_COMP_RATIO_DEFAULT = 3.0f;
constexpr uint32_t FILTER_COMP_ATTACK_DEFAULT = 20;
constexpr uint32_t FILTER_COMP_RELEASE_DEFAULT = 180;
constexpr bool FILTER_ENV_DEFAULT = false;
constexpr uint32_t FILTER_ENV_ATTACK_DEFAULT = 30;
constexpr uint32_t FILTER_ENV_RELEASE_DEFAULT = 120;
constexpr bool FILTER_FOLD_DEFAULT = false;
constexpr float FILTER_FOLD_AMT_DEFAULT = 0.2f;
constexpr bool FILTER_DELAY_DEFAULT = false;
constexpr uint32_t FILTER_DELAY_MS_DEFAULT = 180;
constexpr float FILTER_DELAY_FB_DEFAULT = 0.35f;
constexpr float FILTER_DELAY_MIX_DEFAULT = 0.3f;
constexpr float WAKE_START_LEVEL = 0.02f;      ///< Start level for wake fade
constexpr float WAKE_MIN_TARGET = 0.65f;       ///< Minimal target brightness for wake
constexpr bool PRESENCE_BLE_DEFAULT_ENABLED = false;///< Presence auto-off default state
constexpr uint32_t PRESENCE_BLE_GRACE_MS_DEFAULT = 3000; ///< Wait before presence-off triggers
constexpr int PRESENCE_BLE_RSSI_THRESHOLD_DEFAULT = -80; ///< Min RSSI (dBm) to count as present
constexpr bool PRESENCE_BLE_AUTO_ON_DEFAULT = true;  ///< Turn lamp on when presence returns (if presence turned it off)
constexpr bool PRESENCE_BLE_AUTO_OFF_DEFAULT = true; ///< Turn lamp off when last device leaves
constexpr bool PRESENCE_BLE_HW_OVERRIDE_DEFAULT = false; ///< false = only act while switch/poti agrees, true = always
constexpr bool TOUCH_DIM_DEFAULT_ENABLED = false;
constexpr uint32_t TOUCH_HOLD_MS_DEFAULT = 1000; ///< Default touch hold start (ms)
constexpr float TOUCH_DIM_STEP_DEFAULT = 0.005f; ///< Default step for touch-dimming per tick
constexpr float LIGHT_GAIN_DEFAULT = 1.0f;
constexpr float LIGHT_CLAMP_MIN_DEFAULT = 0.2f;
constexpr float LIGHT_CLAMP_MAX_DEFAULT = 1.0f;
constexpr float BRI_MIN_DEFAULT = 0.00f;
constexpr float BRI_MAX_DEFAULT = 1.00f;
constexpr float NOTIFY_MIN_BRI_DEFAULT = 0.10f; ///< Minimal brightness for notify pulses (0..1)
constexpr uint32_t CUSTOM_STEP_MS_DEFAULT = 800;///< default step time for custom pattern
// Require an incoming command before any feedback is printed/sent (set via -DREQUIRE_FEEDBACK_HANDSHAKE=1)
#ifndef REQUIRE_FEEDBACK_HANDSHAKE
#define REQUIRE_FEEDBACK_HANDSHAKE 1
#endif
constexpr bool FEEDBACK_NEEDS_HANDSHAKE = REQUIRE_FEEDBACK_HANDSHAKE;

#ifndef ENABLE_HELP_TEXT
#define ENABLE_HELP_TEXT 0
#endif

#ifndef ENABLE_FILTERS
#define ENABLE_FILTERS 1
#endif

#if ENABLE_EXT_INPUT
#ifndef EXT_INPUT_PIN_NUM
#define EXT_INPUT_PIN_NUM 33
#endif
constexpr int EXT_INPUT_PIN = EXT_INPUT_PIN_NUM; ///< GPIO for optional external input
constexpr bool EXT_INPUT_ANALOG_DEFAULT = true;  ///< true=analog brightness, false=digital on/off
constexpr bool EXT_INPUT_ACTIVE_LOW = true;      ///< for digital mode
constexpr uint32_t EXT_INPUT_SAMPLE_MS = 50;     ///< sample interval for analog
constexpr float EXT_INPUT_ALPHA = 0.2f;          ///< low-pass alpha for analog
constexpr float EXT_INPUT_DELTA = 0.02f;         ///< minimum change to apply brightness update
#endif

#if ENABLE_POTI
constexpr uint32_t POTI_SAMPLE_MS = 80;
constexpr uint8_t POTI_MEDIAN_SAMPLES = 5; ///< Odd-sized ADC burst used to reject outliers
constexpr float POTI_ALPHA = 0.25f;
constexpr float POTI_DELTA_MIN = 0.025f;
constexpr float POTI_OFF_THRESHOLD = 0.02f;
#ifndef POTI_INVERT_DEFAULT_VAL
#define POTI_INVERT_DEFAULT_VAL false
#endif
constexpr bool POTI_INVERT_DEFAULT = POTI_INVERT_DEFAULT_VAL;
constexpr float POTI_MIN_DEFAULT = 0.0f;   ///< normalized min after calibration (0..1)
constexpr float POTI_MAX_DEFAULT = 1.0f;   ///< normalized max after calibration (0..1)
constexpr uint8_t POTI_ROLE_DEFAULT = 0;   ///< 0=brightness, 1=mode-scan (see PotiRole in inputs.h)
/// Inert today - see CHANNEL_TARGET_ALL in pinout.h. Defaults to broadcast
/// since there is currently only one channel to broadcast to.
constexpr uint8_t POTI_TARGET_DEFAULT = CHANNEL_TARGET_ALL;
#endif

#if ENABLE_PUSH_BUTTON
constexpr uint32_t PUSH_DEBOUNCE_MS = 25;
constexpr uint32_t PUSH_DOUBLE_MS = 450;
constexpr uint32_t PUSH_HOLD_MS = 700;
constexpr uint32_t PUSH_BRI_STEP_MS = 180;
constexpr float PUSH_BRI_STEP = 0.05f;         ///< step in normalized brightness while holding
#endif

#if ENABLE_LIGHT_SENSOR
constexpr bool LIGHT_SENSOR_DEFAULT_ENABLED = false;
constexpr uint32_t LIGHT_SAMPLE_MS = 200;       ///< light sensor sample interval
constexpr float LIGHT_ALPHA = 0.1f;             ///< low-pass filter factor
constexpr int LIGHT_PIN = 35;                   ///< default ADC pin for ambient light
#endif

#if ENABLE_MUSIC_MODE
constexpr bool MUSIC_DEFAULT_ENABLED = false;
constexpr int MUSIC_PIN = 36;                   ///< default ADC pin for music mode
constexpr uint32_t MUSIC_SAMPLE_MS = 25;
constexpr float MUSIC_ALPHA = 0.25f;
constexpr float MUSIC_GAIN_DEFAULT = 1.0f;
constexpr bool CLAP_DEFAULT_ENABLED = false;
constexpr float CLAP_THRESHOLD_DEFAULT = 0.35f; ///< normalized 0..1
constexpr uint32_t CLAP_COOLDOWN_MS_DEFAULT = 800;
#endif

#if ENABLE_BT_SERIAL
// Auto-sleep timers for Classic BT serial (0 = disabled)
constexpr uint32_t BT_SLEEP_AFTER_BOOT_MS = 0; ///< Turn off BT-SERIAL after X ms from boot
constexpr uint32_t BT_SLEEP_AFTER_BLE_MS = 0;  ///< Turn off BT-SERIAL after X ms since last BLE/BT command (BLE stays on)
#endif

// PWM curve
constexpr float PWM_GAMMA_DEFAULT = 2.8f; ///< Gamma/curve to linearize perceived brightness

constexpr uint32_t BT_TRUST_GRACE_MS = 60000; // 1 minute open window

#if ENABLE_RD03
// RD-03/RD-03D mmWave radar presence (independent from PresenceBLE above)
constexpr bool RD03_DEFAULT_ENABLED = false;
constexpr float RD03_DIM_NEAR_CM_DEFAULT = 20.0f;  ///< distance mapped to full brightness
constexpr float RD03_DIM_FAR_CM_DEFAULT = 150.0f;  ///< distance mapped to min brightness
constexpr bool RD03_DIM_DEFAULT_ENABLED = false;
constexpr float RD03_MOTION_SPEED_THR_DEFAULT = 5.0f; ///< cm/s minimum to count as motion
constexpr uint32_t RD03_MOTION_HOLD_MS_DEFAULT = 5000; ///< keep lamp on this long after last motion
constexpr bool RD03_MOTION_ON_DEFAULT_ENABLED = false;
constexpr float RD03_OFF_DISTANCE_CM_DEFAULT = 300.0f; ///< beyond this, target counts as "left"
constexpr uint32_t RD03_OFF_GRACE_MS_DEFAULT = 5000;   ///< debounce before acting on "left"
constexpr bool RD03_OFF_DISTANCE_DEFAULT_ENABLED = false;
constexpr bool RD03_HW_OVERRIDE_DEFAULT = false; ///< false = only act while switch/poti agrees, true = always
constexpr float RD03_VELOCITY_FACTOR_DEFAULT = 1.0f; ///< brightness modifier at max velocity; 1 = disabled
#endif
} // namespace Settings
