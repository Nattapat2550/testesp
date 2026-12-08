#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "gateway_config.example.h"
#endif
#include "gateway_radio.h"
#include "firebase_client.h"
#include "gateway_camera.h"
#include "gateway_auto.h"
#include "gateway_history.h"

using namespace testesp;

static FirebaseClient firebase;
static Preferences journal;
static bool journalReady, wifiWasConnected, cloudConfigured;
static uint32_t combinedSeq;
static uint64_t historySession, chipId;
static gatewayHistory::History history;
static gatewayHistory::Clock sampleClock;
static portMUX_TYPE historyLock = portMUX_INITIALIZER_UNLOCKED;

constexpr char CommandPath[] = "/commands/pending";
constexpr char AckPath[] = "/commands/last_ack";
constexpr char LatestPath[] = "/telemetry/latest/robot_main";
constexpr char HistoryPath[] = "/telemetry/logs/robot_main";
constexpr char StatusPath[] = "/status/gateway";
constexpr uint32_t PollMs = 350;
constexpr uint32_t LiveStepMs = gatewayHistory::PublishMs / 2;
constexpr uint32_t ReplayMs = 1000;
constexpr uint32_t ReplayBackoffMs = 4000;
constexpr int64_t CommandAgeSeconds = 10;

enum ReceiptState : uint8_t { Claimed, Applied, InvalidAction, TooOld, RobotUnconfirmed, CameraInvalid, ImageUploadUnconfirmed };
struct Receipt {
  char key[65];
  char action[25];
  int64_t completedAt;
  ReceiptState state;
};
static Receipt pending;
static bool outcomeSaved, ackPublished;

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
      !memchr(pending.action, 0, sizeof(pending.action)) || pending.state > ImageUploadUnconfirmed) {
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
    default: return "execution not confirmed";
  }
}

static bool freshCommand(int64_t timestamp, int64_t now) {
  return timestamp > 0 && timestamp <= now + 2 && now - timestamp <= CommandAgeSeconds;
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
    doc["status"] = pending.state == Applied ? "executed" : "rejected";
    if (pending.state != Applied) doc["reason"] = receiptReason(pending.state);
    doc["ts"] = pending.completedAt;
    doc["key"] = pending.key;
    String body;
    serializeJson(doc, body);
    ackPublished = firebase.request("PUT", AckPath, body);
  }
  if (!ackPublished) return false;
  const String path = String(CommandPath) + "/" + pending.key;
  if (!firebase.request("DELETE", path.c_str(), "") || !journal.remove("receipt")) return false;
  pending = Receipt{};
  ackPublished = outcomeSaved = false;
  return true;
}

static void pollCommands(time_t now) {
  if (!journalReady) return;
  if (pending.key[0]) { saveAndPublishReceipt(now); return; }
  String text;
  if (!firebase.request("GET", CommandPath, "", &text, 8192, "orderBy=%22%24key%22&limitToFirst=8")) return;
  JsonDocument doc;
  if (deserializeJson(doc, text) || !doc.is<JsonObject>()) return;
  const char* key = nullptr;
  const char* action = "";
  const char* source = "";
  int64_t commandTime = INT64_MAX;
  for (JsonPairConst pair : doc.as<JsonObjectConst>()) {
    if (!validKey(pair.key().c_str())) continue;
    const JsonVariantConst row = pair.value();
    const int64_t ts = row["ts"] | int64_t(0);
    if (ts < commandTime) {
      key = pair.key().c_str();
      action = row["action"] | "";
      source = row["source"] | "";
      commandTime = ts;
    }
  }
  if (!key) return;
  if (gatewayAuto::ownsRobot() && strcmp(source, "cloud_vision") == 0) {
    const String path = String(CommandPath) + "/" + key;
    firebase.request("DELETE", path.c_str(), "");
    return;
  }
  const Action parsed = parseAction(action);
  strlcpy(pending.key, key, sizeof(pending.key));
  strlcpy(pending.action, action, sizeof(pending.action));
  if (parsed == Invalid) {
    pending.state = InvalidAction;
  } else {
    if (!freshCommand(commandTime, time(nullptr))) {
      pending.state = TooOld;
    } else {
      // Persist the claim before sending anything that could cause motion or a capture.
      // A reboot with an unresolved claim reports an unknown outcome, so it cannot replay the action.
      pending.state = Claimed;
      if (journal.putBytes("receipt", &pending, sizeof(pending)) != sizeof(pending)) {
        pending = Receipt{};
        return;
      }
      if (!freshCommand(commandTime, time(nullptr))) {
        pending.state = TooOld;
      } else if (parsed == Capture) {
        const auto result = gatewayCamera::captureAndUpload(firebase, gatewayRadio::boot);
        pending.state = result == gatewayCamera::Uploaded ? Applied :
                        result == gatewayCamera::ImageUnavailable ? CameraInvalid : ImageUploadUnconfirmed;
      } else {
        const Result result = gatewayRadio::dispatch(parsed);
        pending.state = result == Executed ? Applied : result == Expired ? TooOld : RobotUnconfirmed;
      }
    }
  }
  saveAndPublishReceipt(time(nullptr));
}

static void putSensor(JsonDocument& doc, const char* field, bool present, float value) {
  if (present) doc[field] = roundf(value * 10.0f) / 10.0f;
}

static String buildTelemetry(const gatewayHistory::Sample& sample, int64_t unixMs) {
  JsonDocument doc;
  const Packet& robot = sample.robot;
  const Packet& env = sample.environment;
  const bool robotOnline = robot.boot != 0;
  doc["node_id"] = "robot_main";
  doc["ts"] = unixMs / 1000;
  doc["seq"] = sample.sequence;
  doc["robot_link_ok"] = robotOnline;
  if (robotOnline) {
    doc["robot_source_id"] = "node_chassis";
    doc["robot_seq"] = robot.seq;
    doc["robot_boot"] = robot.boot;
    putSensor(doc, "ultrasonic_cm", robot.flags & First, robot.a);
    putSensor(doc, "pitch_deg", robot.flags & Second, robot.b);
    putSensor(doc, "roll_deg", robot.flags & Second, robot.c);
  }
  if (env.boot) {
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
  portENTER_CRITICAL(&historyLock);
  const auto counts = history.counts();
  portEXIT_CRITICAL(&historyLock);
  doc["buffered_items"] = counts.buffered;
  doc["replayed_samples"] = counts.replayed;
  doc["dropped_samples"] = counts.dropped;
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

static int64_t wallTimeMs() {
  timeval wall = {};
  gettimeofday(&wall, nullptr);
  return static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_usec / 1000;
}

static gatewayHistory::Sample captureTelemetry() {
  const auto snap = gatewayRadio::latest();
  // Snapshot first so a radio update from the other core cannot postdate the sample.
  const uint64_t capturedMs = esp_timer_get_time() / 1000;
  auto sample = gatewayHistory::capture(snap.robot, snap.robotAt, snap.env, snap.envAt, capturedMs, wallTimeMs());
  portENTER_CRITICAL(&historyLock);
  sample.sequence = increment(combinedSeq);
  portEXIT_CRITICAL(&historyLock);
  return sample;
}

static void collectHistory(bool connected) {
  static gatewayHistory::Cadence cadence;
  const uint64_t now = esp_timer_get_time() / 1000;
  const int64_t wall = wallTimeMs();
  portENTER_CRITICAL(&historyLock);
  sampleClock.observe(now, wall);
  portEXIT_CRITICAL(&historyLock);
  if (!cadence.historyDue(now)) return;
  const auto sample = captureTelemetry();
  portENTER_CRITICAL(&historyLock);
  const bool saved = history.push(sample, !connected || !sample.unixMs || !cloudConfigured);
  const auto counts = history.counts();
  portEXIT_CRITICAL(&historyLock);
  Serial.printf("Telemetry %s seq=%lu buffered=%u dropped=%lu robot_seq=%lu environment_seq=%lu\n",
                saved ? "buffered" : "dropped (buffer full)", static_cast<unsigned long>(sample.sequence),
                static_cast<unsigned>(counts.buffered), static_cast<unsigned long>(counts.dropped),
                static_cast<unsigned long>(sample.robot.seq), static_cast<unsigned long>(sample.environment.seq));
}

static uint32_t uploadHistory() {
  gatewayHistory::Sample sample;
  portENTER_CRITICAL(&historyLock);
  const int64_t unixMs = history.peek(sample) ? sampleClock.timestamp(sample) : 0;
  portEXIT_CRITICAL(&historyLock);
  if (!unixMs) return ReplayMs;
  char key[gatewayHistory::KeySize];
  gatewayHistory::keyFor(key, unixMs, chipId, historySession, sample.capturedMs);
  const String path = String(HistoryPath) + "/" + key;
  const bool uploaded = firebase.request("PUT", path.c_str(), buildTelemetry(sample, unixMs));
  portENTER_CRITICAL(&historyLock);
  const bool replayed = history.finish(uploaded);
  const auto counts = history.counts();
  portEXIT_CRITICAL(&historyLock);
  Serial.printf("Telemetry %s seq=%lu ts=%lld buffered=%u replayed=%lu dropped=%lu\n",
                uploaded ? (replayed ? "replayed" : "uploaded") : "retained (upload failed)",
                static_cast<unsigned long>(sample.sequence), static_cast<long long>(unixMs / 1000),
                static_cast<unsigned>(counts.buffered), static_cast<unsigned long>(counts.replayed),
                static_cast<unsigned long>(counts.dropped));
  return uploaded ? ReplayMs : ReplayBackoffMs;
}

static void cloudTask(void*) {
  uint32_t lastPoll = 0, lastPublish = millis(), lastHistory = 0;
  uint32_t historyDelay = 0;
  bool wasReady = false, publishStatus = false;
  for (;;) {
    const uint32_t now = millis();
    const time_t epoch = time(nullptr);
    const bool ready = WiFi.status() == WL_CONNECTED && epoch >= gatewayHistory::MinUnixMs / 1000;
    if (ready) {
      gatewayAuto::ownsRobot();
      if (!wasReady || now - lastPoll >= PollMs) {
        pollCommands(epoch);
        gatewayAuto::service(firebase);
        lastPoll = millis();
        if (!wasReady) {
          lastPublish = now - LiveStepMs;
          publishStatus = false;
          historyDelay = 0;
        }
      } else if (now - lastPublish >= LiveStepMs) {
        lastPublish = now;
        if (publishStatus) {
          firebase.request("PUT", StatusPath, buildStatus(gatewayRadio::latest(), epoch, now));
        } else {
          const auto sample = captureTelemetry();
          if (sample.unixMs) firebase.request("PUT", LatestPath, buildTelemetry(sample, sample.unixMs));
        }
        publishStatus = !publishStatus;
      } else if (!pending.key[0] && now - lastHistory >= historyDelay) {
        const auto snap = gatewayRadio::latest();
        const bool controlling = gatewayRadio::robotFresh(snap, millis()) &&
                                 (snap.robot.flags & (AutoActive | WantFrame | Moving));
        if (!controlling) {
          historyDelay = uploadHistory();
          lastHistory = millis();
        }
      }
    }
    wasReady = ready;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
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
  chipId = ESP.getEfuseMac();
  historySession = (static_cast<uint64_t>(gatewayRadio::boot) << 32) | esp_random();
  cloudConfigured = firebase.configured();
  if (cloudConfigured && xTaskCreate(cloudTask, "gateway-cloud", 12288, nullptr, 1, nullptr) != pdPASS) {
    cloudConfigured = false;
    Serial.println("Gateway cloud task unavailable");
  }
}

void loop() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiWasConnected) Serial.printf("Gateway Wi-Fi channel: %d\n", WiFi.channel());
  wifiWasConnected = connected;
  collectHistory(connected);
  delay(5);
}
