/*
  Quarzlampe – Pattern-Demo ohne Touch-Elektroden

  - spielt mehrere PWM-Muster nacheinander ab (Steinlampe-Demo)
  - globale Helligkeit sowie Musterwahl können später über beliebige Eingaben erfolgen
    (aktuell via Serieller Konsole / optional BLE / BT-Serial)
  - alter Metall-Kippschalter (GPIO32) schaltet EIN/AUS; kurzer Aus->Ein-Impuls blättert Modi
  - der Metallhebel wirkt zusätzlich als Touch-Elektrode (GPIO27/T7) zum Dimmen bei langem Berühren
*/

#include "lamp_config.h"

#include <Arduino.h>
#include <math.h>
#include <vector>
#include <ctype.h>
#include <esp_system.h>
#include <esp_mac.h> // esp_efuse_mac_get_default/esp_base_mac_addr_set - arduino-esp32 3.x no longer pulls this in transitively

#include "comms.h"
#include "filters.h"
#include "lamp_state.h"
#include "patterns.h"
#include "lamp_settings.h"
#include "utils.h"
#include "persistence.h"
#include "print.h"
#include "pinout.h"
#include "lightSensor.h"
#include "microphone.h"
#include "inputs.h"
#include "ota.h"
#include "presence_ble.h"
#include "presence_radar.h"
#include "quickmode.h"
#include "sleepwake.h"
#include "notifications.h"
#include "pattern.h"
#include "demo.h"
#if ENABLE_BLE_MESH_PROVISIONER
#include "lamp_mesh.h"
#endif
#if ENABLE_ZIGBEE
#include "lamp_zigbee.h"
#endif

#include <esp_sleep.h>

bool ensureBaseMac()
{
#if defined(ARDUINO_ARCH_ESP32)
  uint8_t mac[6] = {0};
  esp_err_t err = esp_efuse_mac_get_default(mac);
  if (err == ESP_OK)
    return true;
  // fallback: locally administered MAC derived from chip ID + random byte
  uint32_t chip = (uint32_t)ESP.getEfuseMac();
  mac[0] = 0x02; // locally administered unicast
  mac[1] = 0x00;
  mac[2] = (chip >> 16) & 0xFF;
  mac[3] = (chip >> 8) & 0xFF;
  mac[4] = chip & 0xFF;
  mac[5] = (uint8_t)(esp_random() & 0xFF);
  esp_base_mac_addr_set(mac);
  return false;
#else
  return true;
#endif
}

/**
 * @brief Drive the active animation (wake fade or pattern) and auto-cycle.
 */
void updatePatternEngine()
{
  uint32_t now = millis();
  if (wakeFadeActive)
  {
    lastActivityMs = now;
    // Presence tracking is suspended for the duration of a wake fade (the
    // detection/grace logic below is skipped entirely via the `return`s in
    // this branch) - reset it here so it starts clean once the fade ends,
    // rather than resuming with a stale pre-fade snapshot.
    presenceBleDetected = false;
    presenceBlePrevConnected = false;
    presenceBleGraceDeadline = 0;
    if (!lampEnabled)
    {
      wakeFadeActive = false;
      wakeSoftCancel = false;
      return;
    }
    uint32_t elapsedWake = now - wakeStartMs;
    float progress = (wakeDurationMs > 0) ? clamp01((float)elapsedWake / (float)wakeDurationMs) : 1.0f;
    float eased = progress * progress * (3.0f - 2.0f * progress);
    float level = clamp01(Settings::WAKE_START_LEVEL + (wakeTargetLevel - Settings::WAKE_START_LEVEL) * eased);
    applyPwmLevel(level);
    if (progress >= 1.0f)
    {
      wakeFadeActive = false;
      wakeSoftCancel = false;
      patternStartMs = now;
      sendFeedback(F("[Wake] Fade abgeschlossen."));
    }
    return;
  }

  // PresenceBLE polling with occasional scan
  bool anyClient = btHasClient();
  if (bleActive())
  {
    anyClient = true;
    if (lastBleAddr.length() == 0)
      lastBleAddr = getLastBleAddr();
  }
  if (presenceBleEnabled && presenceBleHasDevices())
  {
    uint32_t nowMs = millis();
    bool wasDetected = presenceBleDetected;
    bool detected = false;

    // Connected client counts if it matches one of the targets
    if (anyClient && lastBleAddr.length() > 0 && presenceBleIsTarget(lastBleAddr))
    {
      detected = true;
      lastPresenceBleSeenMs = nowMs;
    }

    // fall back to legacy single addr for BT serial if we ever capture it
    if (!detected && anyClient && presenceBleAddr.length() > 0 && presenceBleIsTarget(presenceBleAddr))
    {
      detected = true;
      lastPresenceBleSeenMs = nowMs;
    }

    // occasionally try to spot the target via scan
    const uint32_t SCAN_INTERVAL_MS = 25000;
    if (!detected && nowMs - lastPresenceBleScanMs >= SCAN_INTERVAL_MS)
    {
      lastPresenceBleScanMs = nowMs;
      if (presenceBleScanOnce())
      {
        detected = true;
      }
    }

    if (lastPresenceBleSeenMs > 0 && (nowMs - lastPresenceBleSeenMs) <= presenceBleGraceMs)
      detected = true;

    if (detected)
    {
      presenceBleGraceDeadline = 0;
      presenceBlePrevConnected = true;
      if (!presenceBleDetected)
        sendFeedback(F("[PresenceBLE] detected"));
      presenceBleDetected = true;
      // Deliberately NOT re-stamping `lastPresenceBleSeenMs` here: a real detection (direct BLE
      // match above, or presenceBleScanOnce()) already stamps it at its own point. Re-stamping it
      // unconditionally here - including when `detected` is only true because of the "seen
      // recently" grace check a few lines up - made that check perpetually true (every tick kept
      // pushing its own deadline back out by a full `presenceBleGraceMs`), so presence got stuck
      // "detected" forever after the very first sighting and auto-off below never actually fired.
      if (lampEnabled)
        presenceBleLastOffByPresence = false;
      if (presenceBleAutoOn && presenceBleLastOffByPresence && !lampEnabled &&
          (presenceBleAlwaysOverride || hardwareWantsOn()))
      {
        setLampEnabled(true, "presence_ble connect");
        presenceBleLastOffByPresence = false;
        sendFeedback(F("[PresenceBLE] Detected -> Lamp ON"));
      }
    }
    else if (presenceBleGraceDeadline == 0 && (presenceBlePrevConnected || lastPresenceBleSeenMs > 0))
    {
      presenceBleGraceDeadline = nowMs + presenceBleGraceMs;
      sendFeedback(String(F("[PresenceBLE] No device -> pending OFF in ")) + String(presenceBleGraceMs) + F("ms"));
      presenceBleDetected = false;
    }
    else if (!detected && wasDetected)
    {
      presenceBleDetected = false;
      sendFeedback(F("[PresenceBLE] no device detected"));
    }
  }

  if (presenceBleGraceDeadline > 0 && millis() >= presenceBleGraceDeadline)
  {
    presenceBleGraceDeadline = 0;
    if (presenceBleAutoOff && lampEnabled)
    {
      // Do not force off if hardware (switch/poti) currently wants the lamp on, unless overridden.
      if (hardwareWantsOn() && !presenceBleAlwaysOverride)
      {
        sendFeedback(F("[PresenceBLE] Grace timeout ignored (hardware ON)"));
      }
      else
      {
        setLampEnabled(false, "presence_ble grace");
        presenceBleLastOffByPresence = true;
        sendFeedback(F("[PresenceBLE] Grace timeout -> Lamp OFF"));
        return;
      }
    }
  }

  // idle-off timer
  // switchDebouncedState stays false forever when no toggle/Power button is
  // configured, so this check is a no-op in that case - no #if guard needed.
  if (idleOffMs > 0 && lampEnabled && !rampActive && !switchDebouncedState)
  {
    if (now - lastActivityMs >= idleOffMs)
    {
      setLampEnabled(false, "idleoff");
      // setLampEnabled() just cleared this for its own transition; re-assert
      // it so the check below knows this particular "off" was the idle timer,
      // not a manual one, and can wake the lamp again on the next activity.
      idleOffActive = true;
      idleOffAtMs = lastActivityMs;
      sendFeedback(F("[IdleOff] Timer -> Lamp OFF"));
    }
  }

  // Wake the lamp back up once genuinely new activity arrives (BLE/BT/USB
  // command, poti/switch/touch/push interaction, music trigger - anything
  // that bumps lastActivityMs). idleOffAtMs snapshots the value lastActivityMs
  // held right when the idle timer fired, so a later, different value means
  // something real happened since - not just this check re-running.
  if (idleOffActive && lastActivityMs != idleOffAtMs)
  {
    setLampEnabled(true, "idleoff-wake");
    sendFeedback(F("[IdleOff] Activity -> Lamp ON"));
  }

  if (sleepFadeActive)
  {
    lastActivityMs = now;
    uint32_t elapsedSleep = now - sleepStartMs;
    float progress = sleepDurationMs > 0 ? clamp01((float)elapsedSleep / (float)sleepDurationMs) : 1.0f;
    float level = sleepStartLevel * (1.0f - progress);
    applyPwmLevel(level);
    if (progress >= 1.0f)
    {
      sleepFadeActive = false;
      // skipRamp=true: the fade to 0 already happened above, manually, via
      // applyPwmLevel() - it never touched outputScale/masterBrightness at
      // all. Without skipRamp, setLampEnabled() starts a *second*, fully
      // redundant ramp-to-0 using whatever outputScale was before the sleep
      // fade even started (likely ~1.0, i.e. "fully on") as its start
      // point, so lampEnabled wouldn't actually become false until that
      // whole extra ramp finishes too - and poti/"on" both gate on
      // `!lampEnabled` (see inputs.cpp's updatePoti() and the plain "on"
      // command in command.cpp), so anything that left lampEnabled stuck
      // true in that window would make the lamp unrecoverable without a
      // reboot. skipRamp finalizes the off state immediately instead.
      setLampEnabled(false, "sleep done", true);
      sendFeedback(F("[Sleep] Fade abgeschlossen."));
    }
    return;
  }

  // If lamp is off and no pending ramps/notifications, force output to 0 and clear filters.
  if (!lampEnabled && !notifyActive && !rampActive && !wakeFadeActive && !sleepFadeActive)
  {
    patternFilteredLevel = 0.0f;
    patternFilterLastMs = 0;
    applyPwmLevel(0.0f);
    return;
  }

  const Pattern &p = PATTERNS[currentPattern];
  uint32_t elapsed = now - patternStartMs;
  uint32_t scaledElapsed = (uint32_t)((float)elapsed * patternSpeedScale);
  float relative = clamp01(p.evaluate(scaledElapsed));
#if ENABLE_RD03
  if (p.react && radarEnabled && isPatternReactive(currentPattern))
  {
    PatternSensorState sensors{radarPresent, radarDistanceCm, radarSpeedCmS, radarTargetCount};
    relative = clamp01(p.react(relative, scaledElapsed, sensors));
  }
#endif
  if (patternInvert)
    relative = 1.0f - relative;
  float span = patternMarginHigh - patternMarginLow;
  if (span < 0.0f)
    span = 0.0f;
  float adjusted = patternMarginLow + clamp01(relative) * span;
  if (adjusted < 0.0f)
    adjusted = 0.0f;
  if (adjusted > 1.0f)
    adjusted = 1.0f;
  relative = adjusted;
  float combined = lampEnabled ? relative * masterBrightness * ambientScale * outputScale : 0.0f;
#if ENABLE_RD03
  combined *= radarVelocityScale;
  if (!p.react)
    combined *= radarReactiveScale; // bespoke patterns handle their own reaction above instead
#endif

  // Notifications: ignore pattern; use brightness+ambient only with a floor.
  if (notifyActive && !notifySeq.empty())
  {
    uint32_t dtStage = now - notifyStageStartMs;
    uint32_t stageDur = notifySeq[notifyIdx];
    if (dtStage >= stageDur)
    {
      notifyIdx++;
      if (notifyIdx >= notifySeq.size())
      {
        notifyActive = false;
        if (notifyPrevLampOn)
        {
          setLampEnabled(true, "notify done");
        }
        else
        {
          // setLampEnabled(false, "notify done");
          forceLampOff("notify done");
        }
        notifyRestoreLamp = false;
      }
      else
      {
        notifyStageStartMs = now;
      }
    }
    if (notifyActive)
    {
      // Start from brightness * ambient, with a minimum brightness to stay visible.
      float base = masterBrightness;
      if (base < notifyMinBrightness)
        base = notifyMinBrightness;
      base *= ambientScale;

      bool onPhase = (notifyIdx % 2 == 0);
      float scale = notifyInvert ? (onPhase ? 0.0f : 1.0f) : (onPhase ? 1.0f : 0.0f);
      if (notifyFadeMs > 0)
      {
        uint32_t dt = now - notifyStageStartMs;
        uint32_t dur = notifySeq[notifyIdx];
        float s = 1.0f;
        if (dt < notifyFadeMs)
          s = (float)dt / (float)notifyFadeMs;
        else if (dt > dur - notifyFadeMs)
          s = (float)(dur - dt) / (float)notifyFadeMs;
        if (s < 0.0f)
          s = 0.0f;
        if (s > 1.0f)
          s = 1.0f;
        if (notifyInvert)
          scale = onPhase ? (1.0f - s) : s;
        else
          scale = onPhase ? s : (1.0f - s);
      }
      combined = base * scale;
    }
  }

#if ENABLE_MUSIC_MODE
  if (musicEnabled && !notifyActive)
    combined *= musicModScale;
#endif
  if (patternFadeEnabled)
  {
    if (patternFilterLastMs == 0)
    {
      patternFilteredLevel = combined;
      patternFilterLastMs = now;
    }
    uint32_t dt = now - patternFilterLastMs;
    patternFilterLastMs = now;
    float base = (float)(rampDurationMs > 0 ? rampDurationMs : 1);
    float alpha = clamp01((float)dt / (base * patternFadeStrength));
    patternFilteredLevel += (combined - patternFilteredLevel) * alpha;
    float out = filtersApply(patternFilteredLevel, now);
    applyPwmLevel(out);
  }
  else
  {
    patternFilteredLevel = combined;
    patternFilterLastMs = now;
    float out = filtersApply(combined, now);
    applyPwmLevel(out);
  }

  uint32_t durEff = p.durationMs > 0 ? (uint32_t)((float)p.durationMs / patternSpeedScale) : 0;
  if (demoActive)
  {
    if (demoList.empty())
    {
      demoActive = false;
    }
    else if (now - demoLastSwitchMs >= demoDwellMs)
    {
      demoIndex = (demoIndex + 1) % demoList.size();
      demoLastSwitchMs = now;
      applyQuickMode(demoList[demoIndex]);
    }
  }

  if (!demoActive && autoCycle && durEff > 0 && elapsed >= durEff)
  {
    setPattern((currentPattern + 1) % PATTERN_COUNT, true, false);
  }
}



/**
 * @brief Enter light sleep briefly when lamp is idle to save power.
 */
void maybeLightSleep()
{
#if !ENABLE_BLE
  if (lampEnabled || wakeFadeActive || sleepFadeActive || rampActive)
    return;
  esp_sleep_enable_timer_wakeup(200000); // 200 ms
#if ENABLE_BUTTONS
  // ESP32 ext0 wakeup is single-pin, so only the first toggle/Power button can
  // wake the chip; additional toggle buttons won't wake it from light sleep.
  const ButtonConfig *wakeBtn = firstPowerToggleButton();
  if (wakeBtn)
    esp_sleep_enable_ext0_wakeup((gpio_num_t)wakeBtn->pin, wakeBtn->activeLow ? 0 : 1);
#endif
  esp_light_sleep_start();
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
#if ENABLE_BUTTONS
  if (wakeBtn)
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
#endif
#endif
}

// ---------- Setup / Loop ----------
/**
 * @brief Arduino setup hook: configure IO, restore state, start comms.
 */
void setup()
{
  pinMode(PIN_OUTPUT, OUTPUT);
#if ENABLE_ANALOG_OUTPUT
  dacWrite(PIN_OUTPUT, OFF_RAW); // explicit off for analog driver
#else
  digitalWrite(PIN_OUTPUT, LOW); // keep LED off during init
#endif

  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println(F("Quarzlampe PWM-Demo"));
  ensureBaseMac();
  // Allow secure-boot window via switch or poti
#if ENABLE_BUTTONS || ENABLE_POTI
  bootStartMs = millis();
  secureBootToggleCount = 0;
  secureBootLatched = false;
  secureBootWindowClosed = false;
  startupHoldActive = true;
#endif

#if ENABLE_BUTTONS
  initButtonPins();
#endif
#if ENABLE_TOUCH_DIM
  calibrateTouchBaseline();
#endif

#if ENABLE_LIGHT_SENSOR || ENABLE_POTI || ENABLE_MUSIC_MODE || ENABLE_EXT_INPUT
  analogReadResolution(12);
#endif
// arduino-esp32 3.x: analogSetPinAttenuation() only *reconfigures* a pin
// that's already registered as an ADC channel - that registration itself
// only happens lazily, inside analogRead()'s own first-call path
// (esp32-hal-adc.c's __analogRead(), via perimanGetPinBus(...,
// ESP32_BUS_TYPE_ADC_ONESHOT) == NULL -> __analogInit()). Calling
// analogSetPinAttenuation() before the pin's very first analogRead() is
// therefore always a silent no-op ("Pin is not configured as analog
// channel" at boot, attenuation request dropped) - true under 2.x too, but
// masked there since analogRead() itself defaulted to 11dB already. A dummy
// analogRead() forces that lazy registration before the real attenuation
// override, so it actually takes effect.
#if ENABLE_LIGHT_SENSOR
  pinMode(Settings::LIGHT_PIN, INPUT);
  analogRead(Settings::LIGHT_PIN);
  analogSetPinAttenuation(Settings::LIGHT_PIN, ADC_11db);
#endif
#if ENABLE_POTI
  pinMode(PIN_POTI, INPUT);
  analogRead(PIN_POTI);
  analogSetPinAttenuation(PIN_POTI, ADC_11db);
#endif
#if ENABLE_EXT_INPUT
  if (extInputAnalog)
  {
    pinMode(Settings::EXT_INPUT_PIN, INPUT);
    analogRead(Settings::EXT_INPUT_PIN);
    analogSetPinAttenuation(Settings::EXT_INPUT_PIN, ADC_11db);
  }
  else
  {
    pinMode(Settings::EXT_INPUT_PIN, Settings::EXT_INPUT_ACTIVE_LOW ? INPUT_PULLUP : INPUT);
  }
#endif
#if ENABLE_MUSIC_MODE
  pinMode(Settings::MUSIC_PIN, INPUT);
  analogRead(Settings::MUSIC_PIN);
  analogSetPinAttenuation(Settings::MUSIC_PIN, ADC_11db);
#endif
#if ENABLE_RD03
  radarSetup();
#endif

  loadSettings();
  trustSetBootMs(millis());

#if !ENABLE_ANALOG_OUTPUT
  ledcAttach(PIN_OUTPUT, LEDC_FREQ, LEDC_RES); // arduino-esp32 3.x: replaces ledcSetup()+ledcAttachPin()
  ledcWrite(PIN_OUTPUT, OFF_RAW);              // explicit off at startup
#else
  dacWrite(PIN_OUTPUT, OFF_RAW);
#endif
  patternStartMs = millis();

  announcePattern(true);
  printHelp(true);
  printStatusAll(true);
  // Force printSensorsStructured()/queueLiveState()'s own one-time internal
  // buffer reservations to happen here too, in this safe, early,
  // single-threaded setup context - same reasoning as the updateBleStatus()
  // prewarm call in startBle(). Neither of these runs anywhere else during
  // boot (printSensorsStructured only from the "sensors" command;
  // queueLiveState only from loop()), so without this their one-time
  // reserve() would otherwise land on whatever live command/poti-update
  // happens to trigger them first post-boot - exactly the deferred-timing
  // pattern that reproduced the TLSF heap corruption on real hardware.
  // force=false on both: feedbackArmed is still false this early, so
  // sendFeedback() no-ops and nothing is actually printed/sent.
  printSensorsStructured(false);
  queueLiveState(false);
  setupCommunications();
  updatePatternEngine();

#if ENABLE_ZIGBEE
  zigbeeSetup();
#endif

#if ENABLE_BUTTONS
  initButtons();
#endif
}

/**
 * @brief Arduino loop hook: process inputs and refresh PWM output.
 */
void loop()
{
  if (startupHoldActive)
  {
    uint32_t now = millis();
    processStartupSwitch();
    if ((now - bootStartMs) < SECURE_BOOT_WINDOW_MS && startupHoldActive)
    {
      if (lampEnabled)
        setLampEnabled(false, "startup-hold");
#if ENABLE_ANALOG_OUTPUT
      dacWrite(PIN_OUTPUT, OFF_RAW);
#else
      ledcWrite(PIN_OUTPUT, OFF_RAW);
#endif
      delay(10);
      return;
    }
    startupHoldActive = false;
    secureBootWindowClosed = true;
    // The hold above force-disables the lamp regardless of the switch/poti position. Once the
    // window closes (by timeout or by completing the toggle gesture), resync to whatever the
    // hardware actually indicates now - otherwise a lamp powered on with the switch already ON
    // stays dark, since switchDebouncedState never changes (no edge) to re-trigger it.
    setLampEnabled(hardwareWantsOn(), "secure-boot window closed");
  }
  pollCommunications();
#if ENABLE_BLE_MESH_PROVISIONER
  meshProvisionTick();
#endif
#if ENABLE_BLE_MESH
  meshResetTick();
#endif
#if ENABLE_BUTTONS
  updateButtons();
#endif
#if ENABLE_TOUCH_DIM
  updateTouchBrightness();
#endif
  updateBrightnessRamp();
  updatePatternEngine();
  updateLightSensor();
#if ENABLE_POTI
  updatePoti();
#endif
#if ENABLE_MUSIC_MODE
  updateMusicSensor();
#endif
#if ENABLE_EXT_INPUT
  updateExternalInput();
#endif
#if ENABLE_RD03
  updateRadar();
#endif
#if ENABLE_OTA
  otaLoop();
#endif
  flushLiveState();
  flushSettingsIfDue();
  maybeLightSleep();
  delay(10);
}
