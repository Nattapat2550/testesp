#include <Arduino.h>
#include <esp_camera.h>
#include <mbedtls/base64.h>
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#include <TestEspCamera.h>

using namespace testesp;

static bool cameraReady;
static char command[5 + TagSize + 1];
static size_t commandSize;
static bool discardLine;
static uint32_t commandStarted;

static bool beginCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = 5;
  config.pin_d1 = 18;
  config.pin_d2 = 19;
  config.pin_d3 = 21;
  config.pin_d4 = 36;
  config.pin_d5 = 39;
  config.pin_d6 = 34;
  config.pin_d7 = 35;
  config.pin_xclk = 0;
  config.pin_pclk = 22;
  config.pin_vsync = 25;
  config.pin_href = 23;
  config.pin_sccb_sda = 26;
  config.pin_sccb_scl = 27;
  config.pin_pwdn = 32;
  config.pin_reset = -1;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 16;
  const bool psram = psramFound();
  config.fb_count = psram ? 2 : 1;
  config.fb_location = psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  config.grab_mode = psram ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;
  return esp_camera_init(&config) == ESP_OK;
}

static bool writeBounded(const uint8_t* data, size_t size, uint32_t started) {
  while (size && millis() - started < CameraTimeoutMs) {
    const int spaces = Serial.availableForWrite();
    if (spaces <= 0) { delay(1); continue; }
    const size_t count = size < static_cast<size_t>(spaces) ? size : spaces;
    const size_t written = Serial.write(data, count);
    if (!written) { delay(1); continue; }
    data += written;
    size -= written;
  }
  return size == 0;
}

static bool writeText(const char* s, uint32_t started) {
  return writeBounded(reinterpret_cast<const uint8_t*>(s), strlen(s), started);
}

static void failCapture(uint64_t id, const char* reason, uint32_t started) {
  char tag[TagSize + 1];
  formatTag(id, tag);
  writeText("\nERR:", started);
  writeText(tag, started);
  writeText(":", started);
  writeText(reason, started);
  writeText("\n", started);
}

static void capture(uint64_t id) {
  const uint32_t started = millis();
  if (!cameraReady) cameraReady = beginCamera();
  if (!cameraReady) { failCapture(id, "INIT", started); return; }

  // The driver has its own bounded frame-get wait. Discard the queued frame without PSRAM.
  camera_fb_t* frame = esp_camera_fb_get();
  if (frame && !psramFound()) {
    esp_camera_fb_return(frame);
    frame = millis() - started < CameraTimeoutMs ? esp_camera_fb_get() : nullptr;
  }
  if (!frame) {
    esp_camera_deinit();
    cameraReady = false;
    failCapture(id, "CAPTURE", started);
    return;
  }
  if (frame->format != PIXFORMAT_JPEG || !validJpeg(frame->buf, frame->len)) {
    esp_camera_fb_return(frame);
    failCapture(id, "JPEG", started);
    return;
  }
  char tag[TagSize + 1];
  formatTag(id, tag);
  bool ok = writeText("\nIMG:", started);
  if (id) ok = ok && writeText(tag, started) && writeText(":", started);
  // Encode in chunks so capture does not need a second image allocation.
  uint8_t encoded[257];
  for (size_t at = 0; ok && at < frame->len; at += 192) {
    const size_t count = frame->len - at < 192 ? frame->len - at : 192;
    size_t written = 0;
    ok = mbedtls_base64_encode(encoded, sizeof(encoded), &written, frame->buf + at, count) == 0 &&
         writeBounded(encoded, written, started);
  }
  esp_camera_fb_return(frame);
  if (ok) writeText("\n", started);
}

void setup() {
  Serial.begin(CameraBaud, SERIAL_8N1, 3, 1);  // AI-Thinker U0R / U0T.
  cameraReady = beginCamera();
}

void loop() {
  if (commandSize && millis() - commandStarted > 500) discardLine = true;
  for (unsigned read = 0; read < 64 && Serial.available(); ++read) {
    const int c = Serial.read();
    if (c == '\n') {
      if (!discardLine) {
        uint64_t id;
        if (commandSize == 4 && memcmp(command, "SNAP", 4) == 0) capture(0);
        if (commandSize == 5 + TagSize && memcmp(command, "SNAP ", 5) == 0 &&
            parseTag(command + 5, id)) capture(id);
      }
      commandSize = 0;
      discardLine = false;
    } else if (c != '\r' && !discardLine) {
      if (commandSize == 0) commandStarted = millis();
      if (commandSize == sizeof(command)) discardLine = true;
      else command[commandSize++] = c;
    }
  }
  delay(1);
}
