#pragma once
// Minimal functional Arduino/ESP32 host emulation for firmware simulation tests.
#include <string>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <climits>
#include <cstdarg>
#include <deque>
#include <time.h>

#define PI 3.14159265358979f
#define PROGMEM
#define F(x) (x)
#define FPSTR(x) (x)
#define ESP_ARDUINO_VERSION_MAJOR 3
#define OUTPUT 1
#define INPUT 0
#define HIGH 1
#define LOW 0
#define ADC_11db 3
#define constrain(amt, low, high) ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)))

// ---------------- simulated clock ----------------
extern unsigned long g_ms;
extern long long g_epochBase;     // epoch seconds at g_ms == 0 (0 = NTP not synced)
inline unsigned long millis() { return g_ms; }
inline void delay(unsigned long ms) { g_ms += ms; }
inline void delayMicroseconds(unsigned) {}
inline time_t sim_time(time_t* t) {
  time_t v = g_epochBase ? (time_t)(g_epochBase + g_ms / 1000) : (time_t)(g_ms / 1000);
  if (t) *t = v;
  return v;
}
#define time(x) sim_time(x)
inline void configTime(long, int, const char*, const char*) {}

inline long map(long x, long a, long b, long c, long d) { return (x - a) * (d - c) / (b - a) + c; }

// ---------------- String (subset, std::string-backed, byte semantics like ESP32) ----------------
class String {
 public:
  std::string s;
  String() {}
  String(const char* c) : s(c ? c : "") {}
  String(const std::string& x) : s(x) {}
  String(char c) : s(1, c) {}
  String(int v) : s(std::to_string(v)) {}
  String(unsigned v) : s(std::to_string(v)) {}
  String(long v) : s(std::to_string(v)) {}
  String(unsigned long v) : s(std::to_string(v)) {}
  String(long long v) : s(std::to_string(v)) {}
  String(unsigned long long v) : s(std::to_string(v)) {}
  String(float v, unsigned d = 2) { fmt(v, d); }
  String(double v, unsigned d = 2) { fmt(v, d); }
  void fmt(double v, unsigned d) { char b[64]; snprintf(b, sizeof b, "%.*f", (int)d, v); s = b; }
  unsigned length() const { return (unsigned)s.size(); }
  const char* c_str() const { return s.c_str(); }
  char charAt(unsigned i) const { return i < s.size() ? s[i] : 0; }
  char operator[](unsigned i) const { return charAt(i); }
  int indexOf(const char* w, unsigned from = 0) const { auto p = s.find(w, from); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(const String& w, unsigned from = 0) const { return indexOf(w.c_str(), from); }
  int indexOf(char c, unsigned from = 0) const { auto p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  void toLowerCase() { for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 'a'; }
  void replace(const char* a, const char* b) {
    std::string A(a), B(b);
    if (A.empty()) return;
    size_t p = 0;
    while ((p = s.find(A, p)) != std::string::npos) { s.replace(p, A.size(), B); p += B.size(); }
  }
  void replace(const String& a, const String& b) { replace(a.c_str(), b.c_str()); }
  void remove(unsigned i) { if (i < s.size()) s.erase(i); }
  void remove(unsigned i, unsigned n) { if (i < s.size()) s.erase(i, n); }
  bool startsWith(const char* p) const { return s.rfind(p, 0) == 0; }
  bool startsWith(const String& p) const { return startsWith(p.c_str()); }
  bool endsWith(const char* p) const { size_t n = strlen(p); return s.size() >= n && s.compare(s.size() - n, n, p) == 0; }
  bool endsWith(const String& p) const { return endsWith(p.c_str()); }
  long toInt() const { return atol(s.c_str()); }
  float toFloat() const { return (float)atof(s.c_str()); }
  String substring(unsigned a) const { return a < s.size() ? String(s.substr(a)) : String(); }
  String substring(unsigned a, unsigned b) const { return a < s.size() ? String(s.substr(a, b > a ? b - a : 0)) : String(); }
  void trim() {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    s = a == std::string::npos ? "" : s.substr(a, b - a + 1);
  }
  String& operator+=(const String& o) { s += o.s; return *this; }
  String& operator+=(const char* o) { s += o; return *this; }
  String& operator+=(char c) { s += c; return *this; }
  bool concat(const String& o) { s += o.s; return true; }
  friend String operator+(const String& a, const String& b) { return String(a.s + b.s); }
  friend String operator+(const String& a, const char* b) { return String(a.s + b); }
  friend String operator+(const char* a, const String& b) { return String(std::string(a) + b.s); }
  friend String operator+(const String& a, char b) { return String(a.s + b); }
  bool operator==(const String& o) const { return s == o.s; }
  bool operator!=(const String& o) const { return s != o.s; }
  bool operator==(const char* o) const { return s == o; }
  bool operator!=(const char* o) const { return s != o; }
  bool operator<(const String& o) const { return s < o.s; }
};

// ---------------- Serial ----------------
struct SimSerial {
  std::deque<char> in;
  std::string out;
  bool echo = false;
  void begin(int) {}
  int available() { return (int)in.size(); }
  int read() { if (in.empty()) return -1; char c = in.front(); in.pop_front(); return (unsigned char)c; }
  void write_(const std::string& t) { out += t; if (echo) fputs(t.c_str(), stdout); }
  void printf(const char* f, ...) {
    char b[1024]; va_list ap; va_start(ap, f); vsnprintf(b, sizeof b, f, ap); va_end(ap); write_(b);
  }
  void print(const String& v) { write_(v.s); }
  void print(const char* v) { write_(v); }
  void print(char v) { write_(std::string(1, v)); }
  void print(int v) { write_(std::to_string(v)); }
  void print(unsigned v) { write_(std::to_string(v)); }
  void print(long v) { write_(std::to_string(v)); }
  void print(unsigned long v) { write_(std::to_string(v)); }
  void print(double v) { write_(std::to_string(v)); }
  template <class T> void print(const T& v) { print(v.toString()); }
  template <class T> void println(const T& v) { print(v); write_("\n"); }
  void println() { write_("\n"); }
};
extern SimSerial Serial;

// ---------------- GPIO / ADC / PWM ----------------
extern float g_simDistCm;   // NAN = no echo
inline void pinMode(int, int) {}
inline void digitalWrite(int, int) {}
inline int digitalRead(int) { return 0; }
inline int analogRead(int) { return 1000; }
inline void analogReadResolution(int) {}
inline void analogSetAttenuation(int) {}
inline unsigned long pulseIn(int, int, unsigned long) {
  if (std::isnan(g_simDistCm) || g_simDistCm <= 0) return 0;
  return (unsigned long)(g_simDistCm * 2.0f / 0.0343f);
}
inline bool ledcAttach(int, int, int) { return true; }
inline void ledcWrite(int, int) {}

struct SimEsp { unsigned getFreeHeap() { return 200000; } };
extern SimEsp ESP;
