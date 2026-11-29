#pragma once

/**
 * @file cmdqueue.h
 * @brief Single FreeRTOS queue every command source feeds into, drained and
 * dispatched from one place on the Arduino loop task.
 *
 * Why this exists: handleCommand() can use several KB of stack (the Arduino
 * loop task's stack was bumped to 16384 bytes after a reproduced overflow
 * while processing a single "status" command) and touches globals also read
 * every tick by updatePatternEngine(). Calling it directly from a foreign
 * RTOS task (NimBLE host task, ESP-BLE-MESH's own task - both with much
 * smaller stacks) previously reproduced a stack-overflow crash for the main
 * BLE command channel; that channel was fixed by only ever buffering raw
 * bytes from the foreign task and draining/dispatching on the loop task.
 * This generalizes that fix to every command source instead of re-deriving
 * it per-source.
 */

#include <Arduino.h>

enum class CmdSource : uint8_t
{
  Serial,
  Ble,
  Mesh,
  MidiBle,
  Microphone,
  MeshReply, // a VENDOR_OP_REPLY chunk; replyTo = the replying lamp
};

/** One queued command, payload heap-allocated by the producer. Ownership
 * transfers to whoever pops it - free with `delete[] data` once done. */
struct CommandEvent
{
  CmdSource source;
  uint8_t *data;
  uint16_t len;
  // Mesh "ask" requests only (else 0): the requesting lamp's address and
  // request id - the command's output is sent back there (see mesh.cpp's
  // meshReplyBegin()/meshReplyEnd()).
  uint16_t replyTo;
  uint8_t replyId;
};

/** Create the queue. Call once from setupCommunications(), before anything can enqueue. */
void initCommandQueue();

/** Enqueue a complete text command line (Serial/BLE/Mesh/Microphone sources). Copies `line`. */
void enqueueCommandLine(CmdSource source, const String &line);

/** Enqueue a raw byte payload (MIDI sources). Copies `len` bytes starting at `data`. */
void enqueueCommandBytes(CmdSource source, const uint8_t *data, size_t len);

/// A command from another mesh lamp that wants the output back.
void enqueueMeshAsk(uint16_t replyTo, uint8_t replyId, const uint8_t *data, size_t len);
void enqueueMeshReply(uint16_t src, const uint8_t *data, size_t len);

/** Pop one queued event, non-blocking. Caller owns `out.data` afterwards (delete[] it). */
bool popCommandEvent(CommandEvent &out);

/** Drain and dispatch everything currently queued. Call once per tick from pollCommunications(). */
void drainCommandQueue();
