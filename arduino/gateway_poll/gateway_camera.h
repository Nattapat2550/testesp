#pragma once

#include <TestEspCamera.h>
#include <time.h>
#include <sys/time.h>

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

static bool receiveImage(uint64_t tag, const char* requestId, String& json, const Packet& command, uint32_t robotBoot) {
  if (!json.reserve(MaxBase64 + 384)) return false;
  json = "{\"img\":\"";
  for (unsigned i = 0; i < 4096 && uart.available(); ++i) uart.read();
  char id[TagSize + 1];
  formatTag(tag, id);
  uart.printf("SNAP %s\n", id);
  const uint32_t started = millis();
  CameraReply reply(tag);
  JsonDocument metadata;
  bool firstPayload = true;
  while (millis() - started < CameraTimeoutMs) {
    for (unsigned i = 0; i < 384 && uart.available(); ++i) {
      const char c = uart.read();
      switch (reply.input(c)) {
        case InvalidImage: return false;
        case Complete: {
          String suffix;
          serializeJson(metadata, suffix);
          suffix.remove(0, 1);
          return !firstPayload && json.concat("\",") && json.concat(suffix);
        }
        case Payload:
          if (firstPayload) {
            firstPayload = false;
            timeval captured;
            if (gettimeofday(&captured, nullptr) != 0 || captured.tv_sec < 1700000000) return false;
            metadata["ts"] = static_cast<int64_t>(captured.tv_sec);
            metadata["captured_ms"] = static_cast<int64_t>(captured.tv_sec) * 1000 + captured.tv_usec / 1000;
            metadata["capture_id"] = id;
            metadata["request_id"] = requestId;
            if (command.session) {
              const auto snap = gatewayRadio::latest();
              const uint32_t now = millis();
              const auto& robot = snap.robot;
              if (!gatewayRadio::robotFresh(snap, now) || robot.boot != robotBoot ||
                  robot.session != command.session || (robot.flags & Moving)) return false;
              if (robot.flags & First) {
                JsonObject range = metadata["range"].to<JsonObject>();
                range["cm"] = robot.a;
                range["stamp"] = robot.sampleAt;
                range["age_ms"] = now - snap.robotAt + (robot.stamp - robot.sampleAt) + 30;
              }
            }
          }
          if (!json.concat(c)) return false;
          break;
        case Skip: break;
      }
    }
    delay(1);
  }
  return false;
}

enum CaptureResult { ImageUnavailable, UploadUnconfirmed, Uploaded };

static CaptureResult captureAndUpload(FirebaseClient& firebase, uint32_t boot, const char* requestId,
                                      const Packet& command, uint32_t robotBoot) {
  const uint64_t id = (static_cast<uint64_t>(boot) << 32) | increment(nextCapture);
  String image;
  const bool valid = receiveImage(id, requestId, image, command, robotBoot);
  if (!valid) return ImageUnavailable;
  // One atomic update keeps img and ts from ever describing different frames.
  const bool uploaded = uploadValidatedImage(valid, [&]() {
    return firebase.request("PUT", "/camera/latest", image);
  });
  return uploaded ? Uploaded : UploadUnconfirmed;
}
}  // namespace gatewayCamera
