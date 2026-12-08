#pragma once
#include <Arduino.h>
#define WL_CONNECTED 3
#define WL_DISCONNECTED 6
#define WIFI_AP_STA 3
#define WIFI_STA 1
#define WIFI_SCAN_FAILED (-2)
#define WIFI_SCAN_RUNNING (-1)
struct IPAddress {
  uint32_t v = 0;
  IPAddress() {}
  IPAddress(int a, int b, int c, int d) : v((a << 24) | (b << 16) | (c << 8) | d) {}
  String toString() const { char b[20]; snprintf(b, sizeof b, "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255); return String(b); }
  bool operator==(const IPAddress& o) const { return v == o.v; }
  bool operator!=(const IPAddress& o) const { return v != o.v; }
};
extern bool g_wifiUp;
struct SimWiFi {
  int status() { return g_wifiUp ? WL_CONNECTED : WL_DISCONNECTED; }
  int RSSI(int = 0) { return -55; }
  String SSID(int) { return String("lab"); }
  int scanNetworks(bool = false) { return 0; }
  int scanComplete() { return 0; }
  void scanDelete() {}
  String macAddress() { return String("00:00:00:00:00:00"); }
  int channel(int = 0) { return 1; }
  void setSleep(bool) {}
  void setAutoReconnect(bool) {}
  void persistent(bool) {}
  void mode(int) {}
  void softAP(const char*, const char* = nullptr, int = 1) {}
  IPAddress softAPIP() { return IPAddress(192, 168, 4, 1); }
  IPAddress localIP() { return g_wifiUp ? IPAddress(192, 168, 1, 51) : IPAddress(); }
  void disconnect() {}
  void begin(const char*, const char*) {}
};
extern SimWiFi WiFi;
