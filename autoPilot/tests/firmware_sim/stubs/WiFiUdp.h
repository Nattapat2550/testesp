#pragma once
#include "WiFi.h"
#include <deque>
extern std::deque<std::string> g_udpQueue;
extern bool g_udpBound;
struct WiFiUDP {
  std::string cur; size_t pos = 0;
  uint8_t begin(uint16_t port) { g_udpBound = (port == 8765); return 1; }
  void stop() { g_udpBound = false; }
  int parsePacket() {
    if (!g_udpBound || g_udpQueue.empty()) return 0;
    cur = g_udpQueue.front(); g_udpQueue.pop_front(); pos = 0; return (int)cur.size();
  }
  int read(char* b, size_t n) { size_t k = std::min(n, cur.size() - pos); memcpy(b, cur.data() + pos, k); pos += k; return (int)k; }
  int read() { return pos < cur.size() ? (unsigned char)cur[pos++] : -1; }
  int available() { return (int)(cur.size() - pos); }
};
