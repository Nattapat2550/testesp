#pragma once

#include <stdint.h>

// Copy to secrets.h. Use the gateway's printed Wi-Fi station MAC.
// An all-zero MAC or key keeps ESP-NOW disabled.
constexpr uint8_t GATEWAY_MAC[6] = {};
constexpr uint8_t ESPNOW_PMK[16] = {};
constexpr uint8_t ESPNOW_LMK[16] = {};
constexpr uint8_t ROBOT_AP_CHANNEL = 1;  // Set to the gateway router's fixed 2.4 GHz channel.
constexpr char ROBOT_WIFI_SSID[] = "";   // Optional: the same 2.4 GHz network as the gateway.
constexpr char ROBOT_WIFI_PASSWORD[] = "";
constexpr uint32_t ROBOT_REMOTE_DRIVE_MS = 3000;  // Set to your previous Firebase drive timeout.
