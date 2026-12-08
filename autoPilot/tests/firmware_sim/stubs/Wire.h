#pragma once
#include <Arduino.h>
struct TwoWire {
  int left = 0;
  bool begin(int, int) { return true; }
  void beginTransmission(int) {}
  void write(int) {}
  int endTransmission(bool = true) { return 0; }
  int requestFrom(int, int n, int) { left = n; return n; }
  int read() { if (left > 0) left--; return 0; }
};
extern TwoWire Wire, Wire1;
