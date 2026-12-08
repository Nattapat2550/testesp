#pragma once
#include "OneWire.h"
#define DEVICE_DISCONNECTED_C -127
struct DallasTemperature {
  DallasTemperature(OneWire*) {}
  void begin() {} void setWaitForConversion(bool) {} void requestTemperatures() {}
  float getTempCByIndex(int) { return 25.0f; } int getDeviceCount() { return 1; }
};
