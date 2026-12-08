#pragma once
// Host stand-in for the ESP-NOW helper: the test plays the gateway.
#include <TestEspProtocol.h>
#include <freertos/queue.h>
#include <freertos/task.h>
namespace testesp {
template <class Receive>
inline bool radioStart(const uint8_t*, const uint8_t*, const uint8_t*, Receive) { return true; }
inline bool radioSend(const uint8_t*, const Packet&) { return true; }
inline uint32_t bootId() { return 7; }
}
inline void esp_now_deinit() {}
