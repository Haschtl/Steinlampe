#pragma once

#include "lamp_config.h"

#if ENABLE_ZIGBEE

/**
 * @brief Bring up Zigbee as a HA Dimmable Light (device id 0x0101) End
 * Device: on/off + brightness only, joining an existing network (not
 * forming/routing one). Call once from main.cpp's setup().
 *
 * No physical ESP32-C6 board exists to test this on yet (see the plan this
 * came from) - build-verified only. Spawns its own FreeRTOS task (the SDK's
 * own pattern - esp_zb_stack_main_loop() never returns), so unlike
 * meshSetup() there's no per-tick poll function needed from loop().
 */
void zigbeeSetup();

#endif
