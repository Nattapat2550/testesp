#pragma once

#include <TestEspCamera.h>
#include <time.h>

namespace gatewayCamera {
using namespace testesp;

constexpr int CameraRx = 16;
constexpr int CameraTx = 17;
static HardwareSerial uart(2);
static uint32_t nextCapture;

static void begin() {
  uart.setRxBufferSize(4096);
  uart.begin(CameraBaud, SERIAL_8N1, CameraRx, CameraTx);
}

static bool receiveImage(uint64_t tag, String& json, time_t& capturedAt) {
  if (!json.reserve(MaxBase64 + 48)) return false;
  json = "{\"img\":\"";
  for (unsigned i = 0; i < 4096 && uart.available(); ++i) uart.read();
  char id[TagSize + 1];
  formatTag(tag, id);
  uart.printf("SNAP %s\n", id);
  const uint32_t started = millis();
  CameraReply reply(tag);
  while (millis() - started < CameraTimeoutMs) {
    for (unsigned i = 0; i < 384 && uart.available(); ++i) {
      const char c = uart.read();
      switch (reply.input(c)) {
        case InvalidImage: return false;
        case Complete: {
          capturedAt = time(nullptr);
          char suffix[32];
          snprintf(suffix, sizeof(suffix), "\",\"ts\":%lld}", static_cast<long long>(capturedAt));
          return capturedAt >= 1700000000 && json.concat(suffix);
        }
        case Payload: if (!json.concat(c)) return false; break;
        case Skip: break;
      }
    }
    delay(1);
  }
  return false;
}

enum CaptureResult { ImageUnavailable, UploadUnconfirmed, Uploaded };

static CaptureResult captureAndUpload(FirebaseClient& firebase, uint32_t boot, time_t* takenAt = nullptr) {
  const uint64_t id = (static_cast<uint64_t>(boot) << 32) | increment(nextCapture);
  String image;
  time_t capturedAt = 0;
  const bool valid = receiveImage(id, image, capturedAt);
  if (!valid) return ImageUnavailable;
  if (takenAt) *takenAt = capturedAt;
  // One atomic update keeps img and ts from ever describing different frames.
  const bool uploaded = uploadValidatedImage(valid, [&]() {
    return firebase.request("PUT", "/camera/latest", image);
  });
  return uploaded ? Uploaded : UploadUnconfirmed;
}
}  // namespace gatewayCamera
