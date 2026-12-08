#pragma once

#include <DallasTemperature.h>
#include <OneWire.h>
#include <TestEspRadio.h>
#include <TestEspTelemetry.h>

namespace gatewayRadio {
using namespace testesp;

constexpr int TemperaturePin = 27;
constexpr int LdrPin = 32;
constexpr int SoundPin = 4;
constexpr uint32_t RetryMs = 160;
constexpr uint32_t RadioCommandTimeoutMs = 800;
constexpr uint32_t MaxDispatchAgeMs = 600;
constexpr unsigned RobotReceiveDepth = 4;

struct Snapshot {
  Packet robot, env;
  uint32_t robotAt = 0, envAt = 0;
};
struct RobotReading { Packet packet; uint32_t receivedAt; };
struct Job { uint32_t seq; uint8_t action; };
struct Outcome { uint32_t seq; Result result; };

static QueueHandle_t receivedRobot, receivedAck, snapshots, jobs, outcomes, targets;
static uint32_t boot, nextJob;
static bool available;
static OneWire oneWire(TemperaturePin);
static DallasTemperature ds18(&oneWire);

static void receiveFrom(const uint8_t* mac, const uint8_t* bytes, int length) {
  Packet packet;
  if (memcmp(mac, ROBOT_MAC, sizeof(ROBOT_MAC)) != 0 || !decode(bytes, length, Robot, packet)) return;
  if (packet.kind == RobotData) {
    const RobotReading reading = {packet, millis()};
    xQueueSend(receivedRobot, &reading, 0);
  }
  if (packet.kind == Ack && packet.target == boot) xQueueOverwrite(receivedAck, &packet);
}

#if ESP_IDF_VERSION_MAJOR >= 5
static void receive(const esp_now_recv_info_t* info, const uint8_t* bytes, int length) {
  receiveFrom(info->src_addr, bytes, length);
}
#else
static void receive(const uint8_t* mac, const uint8_t* bytes, int length) {
  receiveFrom(mac, bytes, length);
}
#endif

static bool robotFresh(const Snapshot& snap, uint32_t now) {
  return snap.robot.boot && fresh(now, snap.robotAt);
}

static void readEnvironment(Packet& env, uint32_t now) {
  static uint32_t lastAdc, dsAt;
  static bool waiting;
  if (now - lastAdc >= 200) {
    lastAdc = now;
    long total = 0;
    for (int i = 0; i < 8; ++i) total += analogRead(LdrPin);
    env.b = total / 8;
    env.c = digitalRead(SoundPin);
    env.flags |= Second | Third;
  }
  if (now - dsAt >= (waiting ? 800u : 1000u)) {
    if (waiting) {
      const float temp = ds18.getTempCByIndex(0);
      env.flags &= ~First;
      env.a = 0;
      if (temp >= -55 && temp <= 125) { env.flags |= First; env.a = temp; }
    } else {
      ds18.requestTemperatures();
    }
    waiting = !waiting;
    dsAt = millis();
  }
}

static void task(void*) {
  Snapshot snap;
  snap.env.kind = Environment;
  snap.env.node = Gateway;
  snap.env.boot = boot;
  uint32_t envSeq = 0, lastEnv = 0, commandStarted = 0, commandSent = 0;
  Packet command, target;
  TelemetryReceiver telemetry;
  for (;;) {
    Packet incoming, sampleAck;
    RobotReading reading;
    for (unsigned i = 0; i < RobotReceiveDepth && xQueueReceive(receivedRobot, &reading, 0) == pdTRUE; ++i) {
      if (!fresh(millis(), reading.receivedAt)) continue;
      const Packet& packet = reading.packet;
      if (telemetry.receive(packet, reading.receivedAt, snap.robot, snap.robotAt) &&
          packet.target == boot && telemetryRetryEligible(packet)) {
        sampleAck = telemetryAck(packet, boot);
      }
    }
    const uint32_t now = millis();
    if (now - lastEnv >= SendPeriodMs) {
      lastEnv = now;
      snap.env.seq = increment(envSeq);
      snap.envAt = now;
      if (robotFresh(snap, now) && now - snap.robotAt < PacketWindowMs) {
        snap.env.target = snap.robot.boot;
        snap.env.stamp = snap.robot.stamp + PacketWindowMs;
        if (available) radioSend(ROBOT_MAC, snap.env);
        // Repeat the eraser position until the robot stops asking for this frame.
        xQueueReceive(targets, &target, 0);
        if (available && (snap.robot.flags & WantFrame) && target.target == snap.robot.boot &&
            target.seq == snap.robot.code) radioSend(ROBOT_MAC, target);
      }
    }
    if (command.seq) {
      Outcome outcome = {command.seq, Unavailable};
      const bool acked = xQueueReceive(receivedAck, &incoming, 0) == pdTRUE &&
                         incoming.seq == command.seq && incoming.boot == command.target;
      if (acked || now - commandStarted >= RadioCommandTimeoutMs || snap.robot.boot != command.target) {
        if (acked) outcome.result = static_cast<Result>(incoming.code);
        xQueueOverwrite(outcomes, &outcome);
        command.seq = 0;
      } else if (now - commandSent >= RetryMs) {
        commandSent = now;
        radioSend(ROBOT_MAC, command);
      }
    }
    Job job;
    if (!command.seq && xQueueReceive(jobs, &job, 0) == pdTRUE) {
      if (available && robotFresh(snap, now) && now - snap.robotAt < MaxDispatchAgeMs &&
          snap.robot.target == boot) {
        command = Packet{};
        command.kind = Command;
        command.node = Gateway;
        command.code = job.action;
        command.boot = boot;
        command.target = snap.robot.boot;
        command.seq = job.seq;
        command.stamp = snap.robot.stamp + PacketWindowMs;
        commandSent = commandStarted = now;
        radioSend(ROBOT_MAC, command);
      } else {
        const Outcome outcome = {job.seq, Unavailable};
        xQueueOverwrite(outcomes, &outcome);
      }
    }
    if (available && sampleAck.seq) radioSend(ROBOT_MAC, sampleAck);
    readEnvironment(snap.env, now);
    xQueueOverwrite(snapshots, &snap);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static void begin() {
  boot = bootId();
  pinMode(SoundPin, INPUT);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  ds18.begin();
  ds18.setWaitForConversion(false);
  receivedRobot = xQueueCreate(RobotReceiveDepth, sizeof(RobotReading));
  receivedAck = xQueueCreate(1, sizeof(Packet));
  snapshots = xQueueCreate(1, sizeof(Snapshot));
  jobs = xQueueCreate(1, sizeof(Job));
  outcomes = xQueueCreate(1, sizeof(Outcome));
  targets = xQueueCreate(1, sizeof(Packet));
  if (receivedRobot && receivedAck && snapshots && jobs && outcomes && targets) {
    available = radioStart(ROBOT_MAC, ESPNOW_PMK, ESPNOW_LMK, receive);
    if (xTaskCreate(task, "gateway-radio", 4096, nullptr, 2, nullptr) == pdPASS) return;
    if (available) esp_now_deinit();
    available = false;
  }
  Serial.println("Gateway sensor/radio task unavailable");
}

static Snapshot latest() {
  Snapshot value;
  if (snapshots) xQueuePeek(snapshots, &value, 0);
  return value;
}

static void sendTarget(uint32_t robotBoot, uint8_t request, bool found, float cx, float cy) {
  if (!targets) return;
  Packet packet;
  packet.kind = Target;
  packet.node = Gateway;
  packet.boot = boot;
  packet.target = robotBoot;
  packet.seq = request;
  if (found) { packet.flags = First; packet.a = cx; packet.b = cy; }
  xQueueOverwrite(targets, &packet);
}

static Result dispatch(uint8_t action) {
  if (!available) return Unavailable;
  const Job job = {increment(nextJob), action};
  if (xQueueSend(jobs, &job, 0) != pdTRUE) return Unavailable;
  const uint32_t started = millis();
  Outcome result;
  while (millis() - started < RadioCommandTimeoutMs + 250) {
    if (xQueueReceive(outcomes, &result, pdMS_TO_TICKS(30)) == pdTRUE && result.seq == job.seq) return result.result;
  }
  return Unavailable;
}
}  // namespace gatewayRadio
