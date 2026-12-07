#pragma once
// Shared globals + helpers for running the real sketch on the host.
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Wire.h>
#include <Adafruit_PWMServoDriver.h>
#include <HTTPClient.h>
#include <vector>
#include <string>
#include <functional>

unsigned long g_ms = 0;
long long g_epochBase = 0;
float g_simDistCm = NAN;
bool g_wifiUp = false;
bool g_udpBound = false;
std::deque<std::string> g_udpQueue;
int g_pcaOff[16];
JVal g_fbRoot;
unsigned long g_httpLatencyMs = 0;
int g_httpCount = 0;
std::vector<std::string> g_httpLog;
bool g_fbFail = false;
int g_pushSeq = 0;
void (*g_beforeHttp)() = nullptr;
void (*g_afterHttp)() = nullptr;
SimSerial Serial;
TwoWire Wire, Wire1;
SimWiFi WiFi;
SimEsp ESP;
