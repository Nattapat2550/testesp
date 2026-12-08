#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <time.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "gateway_config.example.h"
#endif
#include "gateway_radio.h"
#include "firebase_client.h"
#include "gateway_camera.h"

using namespace testesp;

static FirebaseClient firebase;
static Preferences journal;
static bool journalReady, wifiWasConnected;
static uint32_t lastPoll, lastPublish, lastLog, combinedSeq;
static bool publishStatus;

constexpr char CommandPath[] = "/commands/pending";
constexpr char AckPath[] = "/commands/last_ack";
constexpr char PickupAckPath[] = "/commands/pickup_ack";
constexpr char PickupSessionPath[] = "/pickup/session";
constexpr char LatestPath[] = "/telemetry/latest/robot_main";
constexpr char HistoryPath[] = "/telemetry/logs/robot_main";
constexpr char StatusPath[] = "/status/gateway";
constexpr uint32_t PollMs = 350;
constexpr uint32_t PublishMs = 4000;
constexpr uint32_t LogMs = 30000;
constexpr int64_t CommandAgeSeconds = 10;
constexpr int64_t StopAgeSeconds = 30;

enum ReceiptState : uint8_t {
  Claimed, Applied, InvalidAction, TooOld, RobotUnconfirmed, CameraInvalid, ImageUploadUnconfirmed,
  Settled, SessionInterrupted, SafetyRejected, AlreadyApplied
};
struct Receipt {
  char key[65];
  char action[25];
  int64_t completedAt;
  ReceiptState state;
};
static Receipt pending;
static bool outcomeSaved, ackPublished;
static int64_t lastStopAt;
static char urgentStopKey[sizeof(pending.key)];

static void publishPickupSession() {
  static String published;
  const auto snap = gatewayRadio::latest();
  String body = "null";
  if (gatewayRadio::robotFresh(snap, millis()) && snap.robot.target == gatewayRadio::boot && snap.robot.session) {
    char id[19];
    snprintf(id, sizeof(id), "\"%08lx%08lx\"", static_cast<unsigned long>(snap.robot.boot),
             static_cast<unsigned long>(snap.robot.session));
    body = id;
  }
  if (body != published && firebase.request("PUT", PickupSessionPath, body)) published = body;
}

static bool validKey(const char* key) {
  const size_t size = strlen(key);
  if (!size || size >= sizeof(pending.key)) return false;
  for (const char* p = key; *p; ++p) {
    if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
          (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return false;
  }
  return true;
}

static void restoreJournal() {
  journalReady = journal.begin("testesp-cmd", false);
  if (!journalReady || !journal.isKey("receipt")) return;
  if (journal.getBytesLength("receipt") != sizeof(pending) ||
      journal.getBytes("receipt", &pending, sizeof(pending)) != sizeof(pending) ||
      !memchr(pending.key, 0, sizeof(pending.key)) || !validKey(pending.key) ||
      !memchr(pending.action, 0, sizeof(pending.action)) || pending.state > AlreadyApplied) {
    journalReady = false;
    Serial.println("Command journal unreadable; command dispatch disabled");
    return;
  }
  outcomeSaved = pending.state != Claimed;
  if (!outcomeSaved) pending.state = RobotUnconfirmed;
}

static const char* receiptReason(ReceiptState state) {
  switch (state) {
    case InvalidAction: return "unknown or invalid action";
    case TooOld: return "command expired";
    case CameraInvalid: return "camera image unavailable or invalid";
    case ImageUploadUnconfirmed: return "camera upload not confirmed";
    case SessionInterrupted: return "pickup stopped or session ended";
    case SafetyRejected: return "pickup clearance or actuator phase invalid";
    case AlreadyApplied: return "pickup step already consumed or session ended";
    default: return "execution not confirmed";
  }
}

static bool freshCommand(int64_t timestamp, int64_t now, bool stop = false) {
  return timestamp > 0 && timestamp <= now + 2 && now - timestamp <= (stop ? StopAgeSeconds : CommandAgeSeconds);
}

static bool saveAndPublishReceipt(time_t now) {
  if (!outcomeSaved) {
    if (!pending.completedAt) pending.completedAt = now;
    outcomeSaved = journal.putBytes("receipt", &pending, sizeof(pending)) == sizeof(pending);
    if (!outcomeSaved) return false;
  }
  if (!ackPublished) {
    JsonDocument doc;
    doc["action"] = pending.action;
    const bool success = pending.state == Applied || pending.state == Settled;
    doc["status"] = pending.state == Settled ? "completed" : success ? "executed" : "rejected";
    if (!success) doc["reason"] = receiptReason(pending.state);
    doc["ts"] = pending.completedAt;
    doc["key"] = pending.key;
    String body;
    serializeJson(doc, body);
    const bool scoped = strncmp(pending.key, "p_", 2) == 0;
    // The legacy receipt and queue cleanup must still work if pickup permissions are missing.
    if (scoped) firebase.request("PUT", PickupAckPath, body);
    ackPublished = firebase.request("PUT", AckPath, body);
  }
  if (!ackPublished) return false;
  const String path = String(CommandPath) + "/" + pending.key;
  if (!firebase.request("DELETE", path.c_str(), "") || !journal.remove("receipt")) return false;
  pending = Receipt{};
  ackPublished = outcomeSaved = false;
  return true;
}

static bool parsePickupCommand(JsonVariantConst row, const char* key, Packet& packet, uint32_t& robotBoot) {
  const char* session = row["session"] | "";
  if (strlen(session) != 16 || strspn(session, "0123456789abcdef") != 16) return false;
  char bootHex[9] = {};
  memcpy(bootHex, session, 8);
  robotBoot = static_cast<uint32_t>(strtoul(bootHex, nullptr, 16));
  packet.session = static_cast<uint32_t>(strtoul(session + 8, nullptr, 16));
  packet.step = row["step"] | uint32_t(0);
  char expected[28];
  snprintf(expected, sizeof(expected), "p_%s_%08lx", session, static_cast<unsigned long>(packet.step));
  if (!robotBoot || strcmp(key, expected) != 0) return false;
  if (!row["a"].is<float>() || !row["b"].is<float>() || !row["c"].is<float>() || !row["sample_at"].is<uint32_t>()) {
    return false;
  }
  packet.a = row["a"].as<float>();
  packet.b = row["b"].as<float>();
  packet.c = row["c"].as<float>();
  packet.sampleAt = row["sample_at"].as<uint32_t>();
  return validPickupStep(packet);
}

static ReceiptState dispatchCommand(const Packet& packet, uint32_t robotBoot) {
  if (packet.code == Capture) {
    if (packet.session) {
      if (gatewayRadio::dispatch(packet, robotBoot) != Completed) return SessionInterrupted;
    } else {
      const auto snap = gatewayRadio::latest();
      if (gatewayRadio::robotFresh(snap, millis()) && snap.robot.session) return SessionInterrupted;
    }
    const auto result = gatewayCamera::captureAndUpload(firebase, gatewayRadio::boot, pending.key, packet, robotBoot);
    if (result == gatewayCamera::Uploaded) return packet.session ? Settled : Applied;
    return result == gatewayCamera::ImageUnavailable ? CameraInvalid : ImageUploadUnconfirmed;
  }
  switch (gatewayRadio::dispatch(packet, robotBoot)) {
    case Executed: return Applied;
    case Completed: return Settled;
    case Expired: return TooOld;
    case Interrupted: return SessionInterrupted;
    case Unsafe: return SafetyRejected;
    case Duplicate: return AlreadyApplied;
    default: return RobotUnconfirmed;
  }
}

static void pollUrgentStop() {
  // A failed receipt can defer ordinary queue work. A dashboard STOP may still revoke the node's session.
  String text;
  constexpr char Query[] = "orderBy=%22%24key%22&startAt=%22--%22&endAt=%22--%EF%A3%BF%22&limitToFirst=1";
  if (!firebase.request("GET", CommandPath, "", &text, 1024, Query)) return;
  JsonDocument doc;
  if (deserializeJson(doc, text) || !doc.is<JsonObject>()) return;
  for (JsonPairConst pair : doc.as<JsonObjectConst>()) {
    const char* key = pair.key().c_str();
    const JsonVariantConst row = pair.value();
    const auto now = time(nullptr);
    if (!validKey(key) || strncmp(key, "--", 2) != 0 || strcmp(key, urgentStopKey) == 0 ||
        strcmp(key, pending.key) == 0 || strcmp(row["action"] | "", "stop") != 0 ||
        !row["session"].isNull() || !freshCommand(row["ts"] | int64_t(0), now, true)) continue;
    Packet stop;
    stop.code = Stop;
    lastStopAt = now;
    if (gatewayRadio::dispatch(stop) == Executed) strlcpy(urgentStopKey, key, sizeof(urgentStopKey));
  }
}

static void pollCommands(time_t now) {
  if (!journalReady) { pollUrgentStop(); return; }
  if (pending.key[0]) {
    pollUrgentStop();
    saveAndPublishReceipt(now);
    return;
  }
  String text;
  if (!firebase.request("GET", CommandPath, "", &text, 8192, "orderBy=%22%24key%22&limitToFirst=8")) return;
  JsonDocument doc;
  if (deserializeJson(doc, text) || !doc.is<JsonObject>()) return;
  const char* key = nullptr;
  const char* action = "";
  JsonVariantConst selected;
  int64_t commandTime = INT64_MAX;
  int priority = 4;
  for (JsonPairConst pair : doc.as<JsonObjectConst>()) {
    if (!validKey(pair.key().c_str())) continue;
    const JsonVariantConst row = pair.value();
    const int64_t ts = row["ts"] | int64_t(0);
    const char* candidate = row["action"] | "";
    const bool scoped = !row["session"].isNull() || strncmp(pair.key().c_str(), "p_", 2) == 0;
    const int rank = !scoped && strcmp(candidate, "stop") == 0 ? 0 :
                     (!scoped && strcmp(candidate, "capture") != 0) ? 1 :
                     scoped && strcmp(candidate, "pickup_cancel") == 0 ? 2 : scoped ? 3 : 4;
    if (!key || rank < priority || (rank == priority && ts < commandTime)) {
      key = pair.key().c_str();
      action = candidate;
      selected = row;
      commandTime = ts;
      priority = rank;
    }
  }
  if (!key) return;
  const Action parsed = parseAction(action);
  const bool scoped = !selected["session"].isNull() || strncmp(key, "p_", 2) == 0;
  const bool manualStop = !scoped && parsed == Stop;
  Packet packet;
  packet.code = parsed;
  uint32_t robotBoot = 0;
  strlcpy(pending.key, key, sizeof(pending.key));
  strlcpy(pending.action, action, sizeof(pending.action));
  if (parsed == Invalid || (scoped ? !parsePickupCommand(selected, key, packet, robotBoot) : parsed > AutoPick)) {
    pending.state = InvalidAction;
  } else if (manualStop && strcmp(key, urgentStopKey) == 0) {
    pending.state = Applied;
  } else {
    if (!freshCommand(commandTime, time(nullptr), manualStop)) {
      pending.state = TooOld;
    } else {
      // Persist the claim before sending anything that could cause motion or a capture.
      // A reboot with an unresolved claim reports an unknown outcome, so it cannot replay the action.
      pending.state = Claimed;
      if (journal.putBytes("receipt", &pending, sizeof(pending)) != sizeof(pending)) {
        pending = Receipt{};
        return;
      }
      if (!freshCommand(commandTime, time(nullptr), manualStop) || (parsed == AutoPick && commandTime <= lastStopAt)) {
        pending.state = TooOld;
      } else {
        if (manualStop) lastStopAt = time(nullptr);
        pending.state = dispatchCommand(packet, robotBoot);
      }
    }
  }
  saveAndPublishReceipt(time(nullptr));
}

static void putSensor(JsonDocument& doc, const char* field, bool present, float value) {
  if (present) doc[field] = roundf(value * 10.0f) / 10.0f;
}

static String buildTelemetry(const gatewayRadio::Snapshot& snapshot, time_t epoch, uint32_t now) {
  JsonDocument doc;
  const Packet& robot = snapshot.robot;
  const Packet& env = snapshot.env;
  const bool robotOnline = gatewayRadio::robotFresh(snapshot, now);
  const bool available = env.boot && fresh(now, snapshot.envAt);
  doc["node_id"] = "robot_main";
  doc["ts"] = static_cast<int64_t>(epoch);
  doc["seq"] = increment(combinedSeq);
  doc["robot_link_ok"] = robotOnline;
  if (robotOnline) {
    doc["robot_source_id"] = "node_chassis";
    doc["robot_seq"] = robot.seq;
    doc["robot_boot"] = robot.boot;
    putSensor(doc, "ultrasonic_cm", robot.flags & First, robot.a);
    putSensor(doc, "pitch_deg", robot.flags & Second, robot.b);
    putSensor(doc, "roll_deg", robot.flags & Second, robot.c);
  }
  if (available) {
    doc["environment_source_id"] = "gateway";
    doc["environment_seq"] = env.seq;
    putSensor(doc, "temp_c", env.flags & First, env.a);
    if (env.flags & Second) doc["ldr_raw"] = static_cast<int>(env.b);
    if (env.flags & Third) doc["hw485_d0"] = static_cast<int>(env.c);
  }
  // A0 is physically disconnected. RTDB stores an unavailable property as absent.
  String body;
  serializeJson(doc, body);
  return body;
}

static String buildStatus(const gatewayRadio::Snapshot& snap, time_t epoch, uint32_t now) {
  JsonDocument doc;
  const bool robotOnline = gatewayRadio::robotFresh(snap, now);
  doc["ts"] = static_cast<int64_t>(epoch);
  doc["uptime_s"] = now / 1000;
  doc["wifi_rssi"] = WiFi.RSSI();
  doc["free_heap"] = ESP.getFreeHeap();
  doc["estop"] = false;  // The optional BOOT and sound-triggered E-stops are disabled.
  doc["obstacle"] = robotOnline && (snap.robot.flags & First) && snap.robot.a < 20.0f;
  doc["robot_link_ok"] = robotOnline;
  doc["robot_moving"] = robotOnline && (snap.robot.flags & Moving);
  doc["buffered_items"] = pending.key[0] ? 1 : 0;
  JsonObject metrics = doc["metrics"].to<JsonObject>();
  metrics["http_ok_count"] = firebase.okCount;
  metrics["http_fail_count"] = firebase.failCount;
  metrics["latency_min_ms"] = firebase.minLatency;
  metrics["latency_avg_ms"] = firebase.okCount ? firebase.latencySum / firebase.okCount : 0;
  metrics["latency_max_ms"] = firebase.maxLatency;
  String body;
  serializeJson(doc, body);
  return body;
}

static void publish(time_t epoch, uint32_t now) {
  const auto snap = gatewayRadio::latest();
  if (publishStatus) {
    firebase.request("PUT", StatusPath, buildStatus(snap, epoch, now));
  } else {
    const String body = buildTelemetry(snap, epoch, now);
    if (firebase.request("PUT", LatestPath, body) && now - lastLog >= LogMs) {
      if (firebase.request("POST", HistoryPath, body)) lastLog = now;
    }
  }
  publishStatus = !publishStatus;
}

void setup() {
  Serial.begin(115200);
  restoreJournal();
  gatewayCamera::begin();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  Serial.printf("Gateway STA MAC: %s\n", WiFi.macAddress().c_str());
  gatewayRadio::begin();
  if (GATEWAY_WIFI_SSID[0]) WiFi.begin(GATEWAY_WIFI_SSID, GATEWAY_WIFI_PASSWORD);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
}

void loop() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiWasConnected) Serial.printf("Gateway Wi-Fi channel: %d\n", WiFi.channel());
  wifiWasConnected = connected;
  const uint32_t now = millis();
  const time_t epoch = time(nullptr);
  if (connected && epoch >= 1700000000 && firebase.configured()) {
    if (now - lastPoll >= PollMs) { lastPoll = now; pollCommands(epoch); publishPickupSession(); }
    if (millis() - lastPublish >= PublishMs) { lastPublish = millis(); publish(time(nullptr), lastPublish); }
  }
  delay(5);
}
