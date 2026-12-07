#pragma once

#include <Arduino.h>
#include <esp_idf_version.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "TestEspProtocol.h"

namespace testesp {

inline uint32_t bootId() {
  uint32_t value;
  do { value = esp_random(); } while (!value);
  return value;
}

inline bool radioConfigured(const uint8_t (&mac)[6], const uint8_t (&pmk)[16], const uint8_t (&lmk)[16]) {
  bool macSet = false, pmkSet = false, lmkSet = false;
  for (uint8_t value : mac) macSet |= value != 0;
  for (uint8_t value : pmk) pmkSet |= value != 0;
  for (uint8_t value : lmk) lmkSet |= value != 0;
  return macSet && !(mac[0] & 1) && pmkSet && lmkSet;
}

inline bool radioStart(const uint8_t (&mac)[6], const uint8_t (&pmk)[16], const uint8_t (&lmk)[16],
                       esp_now_recv_cb_t receive) {
  if (!radioConfigured(mac, pmk, lmk) || esp_now_init() != ESP_OK) return false;
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  memcpy(peer.lmk, lmk, 16);
  peer.ifidx = WIFI_IF_STA;
  peer.channel = 0;  // Track the interface's current Wi-Fi channel.
  peer.encrypt = true;
  if (esp_now_set_pmk(pmk) == ESP_OK && esp_now_add_peer(&peer) == ESP_OK &&
      esp_now_register_recv_cb(receive) == ESP_OK) return true;
  esp_now_deinit();
  return false;
}

inline bool radioSend(const uint8_t (&mac)[6], const Packet& packet) {
  uint8_t bytes[WireSize];
  encode(packet, bytes);
  return esp_now_send(mac, bytes, sizeof(bytes)) == ESP_OK;
}

}  // namespace testesp
