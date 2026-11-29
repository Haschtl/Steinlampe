#include "cmdqueue.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

namespace
{
  // Commands arrive at human/MIDI-performance rate, not per-tick - 16 slots
  // is generous headroom for a burst (a fast MIDI run, a profile import
  // racing a status poll) without costing meaningful RAM (each slot is just
  // a CommandEvent: enum + pointer + length, not the payload itself).
  constexpr UBaseType_t QUEUE_DEPTH = 16;
  QueueHandle_t cmdQueue = nullptr;

  // Shared by enqueueCommandLine()/enqueueCommandBytes(): copies `len` bytes
  // into a fresh heap buffer and sends it. Frees and logs on overflow -
  // should never actually happen at QUEUE_DEPTH=16.
  void enqueueRaw(CmdSource source, const uint8_t *bytes, size_t len, uint16_t replyTo = 0, uint8_t replyId = 0)
  {
    if (!cmdQueue)
      return;
    uint8_t *copy = new uint8_t[len];
    if (len > 0)
      memcpy(copy, bytes, len);
    CommandEvent evt{source, copy, (uint16_t)len, replyTo, replyId};
    if (xQueueSend(cmdQueue, &evt, 0) != pdTRUE)
    {
      delete[] copy;
      Serial.println(F("[CmdQueue] full, dropping command"));
    }
  }
}

void initCommandQueue()
{
  if (!cmdQueue)
    cmdQueue = xQueueCreate(QUEUE_DEPTH, sizeof(CommandEvent));
}

void enqueueCommandLine(CmdSource source, const String &line)
{
  enqueueRaw(source, (const uint8_t *)line.c_str(), line.length());
}

void enqueueCommandBytes(CmdSource source, const uint8_t *data, size_t len)
{
  enqueueRaw(source, data, len);
}

void enqueueMeshAsk(uint16_t replyTo, uint8_t replyId, const uint8_t *data, size_t len)
{
  enqueueRaw(CmdSource::Mesh, data, len, replyTo, replyId);
}

void enqueueMeshReply(uint16_t src, const uint8_t *data, size_t len)
{
  enqueueRaw(CmdSource::MeshReply, data, len, src, 0);
}

bool popCommandEvent(CommandEvent &out)
{
  if (!cmdQueue)
    return false;
  return xQueueReceive(cmdQueue, &out, 0) == pdTRUE;
}
