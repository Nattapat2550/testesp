#pragma once
#include <Wire.h>
extern int g_pcaOff[16];
struct Adafruit_PWMServoDriver {
  Adafruit_PWMServoDriver(uint8_t, TwoWire&) {}
  void begin() {}
  void setPWMFreq(int) {}
  void setPWM(int ch, int, int off) { if (ch >= 0 && ch < 16) g_pcaOff[ch] = off; }
};
