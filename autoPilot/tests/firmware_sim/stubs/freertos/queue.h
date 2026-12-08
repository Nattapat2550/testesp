#pragma once
#include "FreeRTOS.h"
#include <cstring>
#include <vector>
#include <deque>
struct SimQueue { size_t size; unsigned capacity; std::deque<std::vector<unsigned char>> items; };
typedef SimQueue* QueueHandle_t;
inline QueueHandle_t xQueueCreate(unsigned capacity, size_t size) { return new SimQueue{size, capacity, {}}; }
inline void vQueueDelete(QueueHandle_t q) { delete q; }
inline BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t) {
  if (q->items.size() >= q->capacity) return pdFALSE;
  const auto* bytes = static_cast<const unsigned char*>(item);
  q->items.emplace_back(bytes, bytes + q->size); return pdPASS;
}
inline BaseType_t xQueueOverwrite(QueueHandle_t q, const void* item) { q->items.clear(); return xQueueSend(q, item, 0); }
inline BaseType_t xQueueOverwriteFromISR(QueueHandle_t q, const void* item, BaseType_t*) { return xQueueOverwrite(q, item); }
inline BaseType_t xQueueReceive(QueueHandle_t q, void* item, TickType_t) {
  if (q->items.empty()) return pdFALSE;
  std::memcpy(item, q->items.front().data(), q->size); q->items.pop_front(); return pdTRUE;
}
inline BaseType_t xQueueReset(QueueHandle_t q) { q->items.clear(); return pdPASS; }
