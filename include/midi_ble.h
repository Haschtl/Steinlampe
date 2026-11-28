#pragma once

#include "lamp_config.h"

#if ENABLE_BLE && ENABLE_BLE_MIDI

// Minimal BLE-MIDI (receive only). Registers its own GATT service on the
// shared NimBLE host comms.cpp's startBle() already brought up - call after
// that service's own ble_gatts_add_svcs(), before ble_gatts_start().
void setupBleMidi();

// Parses a raw BLE-MIDI packet and dispatches any mapped note/CC command.
// midiAccessCb() (NimBLE host task) only ever copies bytes and enqueues them
// (see cmdqueue.h) - this actually runs from drainCommandQueue() on the
// Arduino loop task instead.
void handleMidiMessage(const uint8_t *data, size_t len);

#endif
