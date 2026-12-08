#pragma once
// Camera side of auto pick. While the robot asks for a frame: take one picture, wait for
// vision_worker.py to describe that picture in /vision/result, then send the position back.
// Nothing here runs unless the robot is in auto pick mode.

namespace gatewayAuto {
using namespace testesp;

constexpr uint32_t VisionCommandHoldMs = 15000;

static uint32_t servedBoot, lastActive;
static uint8_t servedRequest;
static time_t takenAt;
static bool waiting, everActive;

// True while auto pick owns the robot, and shortly after. vision_worker.py's own drive
// commands ("cloud_vision") would cancel auto pick or move the robot again, so drop them.
static bool ownsRobot() {
  const auto snap = gatewayRadio::latest();
  const uint32_t now = millis();
  if (gatewayRadio::robotFresh(snap, now) && (snap.robot.flags & AutoActive)) {
    everActive = true;
    lastActive = now;
  }
  return everActive && now - lastActive < VisionCommandHoldMs;
}

static void service(FirebaseClient& firebase) {
  const auto snap = gatewayRadio::latest();
  if (!gatewayRadio::robotFresh(snap, millis()) || !(snap.robot.flags & WantFrame)) {
    waiting = false;
    return;
  }
  if (snap.robot.code != servedRequest || snap.robot.boot != servedBoot) {
    servedRequest = snap.robot.code;
    servedBoot = snap.robot.boot;
    waiting = gatewayCamera::captureAndUpload(firebase, gatewayRadio::boot, &takenAt) == gatewayCamera::Uploaded;
    return;  // Let queued commands (such as stop) run before waiting for the result.
  }
  if (!waiting) return;
  String text;
  if (!firebase.request("GET", "/vision/result", "", &text)) return;
  JsonDocument doc;
  if (deserializeJson(doc, text) || !doc.is<JsonObject>()) return;
  // vision_worker.py builds src_key as "<camera ts>:<size>:<tail>".
  char prefix[24];
  snprintf(prefix, sizeof(prefix), "%lld:", static_cast<long long>(takenAt));
  const char* source = doc["src_key"] | "";
  if (strncmp(source, prefix, strlen(prefix)) != 0) return;
  gatewayRadio::sendTarget(servedBoot, servedRequest, doc["found"] | false,
                           constrain(doc["cx"] | 0.0f, -1.0f, 1.0f), constrain(doc["cy"] | 0.0f, -1.0f, 1.0f));
  waiting = false;
}
}  // namespace gatewayAuto
