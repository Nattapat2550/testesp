#pragma once

#include <stdint.h>

// Copy to secrets.h and fill in locally. Use the robot's Wi-Fi station MAC.
constexpr uint8_t ROBOT_MAC[6] = {};
constexpr uint8_t ESPNOW_PMK[16] = {};
constexpr uint8_t ESPNOW_LMK[16] = {};
constexpr char GATEWAY_WIFI_SSID[] = "";
constexpr char GATEWAY_WIFI_PASSWORD[] = "";
constexpr char FIREBASE_DB_URL[] = "";
constexpr char FIREBASE_API_KEY[] = "";
constexpr char FIREBASE_EMAIL[] = "";
constexpr char FIREBASE_PASSWORD[] = "";
constexpr char FIREBASE_ROOT_CA[] = "";  // PEM CA trust bundle for Google Firebase endpoints.
// To use the fallback UART speed, define TESTESP_CAMERA_BAUD 115200 on both boards.
