#pragma once

#include <DallasTemperature.h>
#include <OneWire.h>
#include <TestEspRadio.h>

namespace gatewayRadio {
using namespace testesp;

constexpr int TemperaturePin = 27;
constexpr int LdrPin = 32;
constexpr int SoundPin = 4;
constexpr uint32_t RetryMs = 160;
constexpr uint32_t RadioCommandTimeoutMs = 800;
constexpr uint32_t PickupCommandTimeoutMs = 2250;
constexpr uint32_t MaxDispatchAgeMs = 600;

struct Snapshot {
  Packet robot, env;
  uint32_t robotAt = 0, envAt = 0;
};
struct Job { Packet command; uint32_t robotBoot; };
struct Outcome { uint32_t seq; Result result; };

static QueueHandle_t receivedRobot, receivedAck, snapshots, jobs, outcomes;
static uint32_t boot, nextJob;
static bool available;
static OneWire oneWire(TemperaturePin);
static DallasTemperature ds18(&oneWire);

static void receiveFrom(const uint8_t* mac, const uint8_t* bytes, int length) {
  Packet packet;
  if (memcmp(mac, ROBOT_MAC, sizeof(ROBOT_MAC)) != 0 || !decode(bytes, length, Robot, packet)) return;
  if (packet.kind == RobotData) xQueueOverwrite(receivedRobot, &packet);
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
  Packet command;
  for (;;) {
    const uint32_t now = millis();
    Packet incoming;
    if (xQueueReceive(receivedRobot, &incoming, 0) == pdTRUE &&
        (incoming.boot == snap.robot.boot ? newer(incoming.seq, snap.robot.seq) : !robotFresh(snap, now))) {
      snap.robot = incoming;
      snap.robotAt = now;
    }
    if (now - lastEnv >= SendPeriodMs) {
      lastEnv = now;
      snap.env.seq = increment(envSeq);
      snap.envAt = now;
      if (robotFresh(snap, now) && now - snap.robotAt < PacketWindowMs) {
        snap.env.target = snap.robot.boot;
        snap.env.stamp = snap.robot.stamp + PacketWindowMs;
        if (available) radioSend(ROBOT_MAC, snap.env);
      }
    }
    if (command.seq) {
      Outcome outcome = {command.seq, Unavailable};
      const bool acked = xQueueReceive(receivedAck, &incoming, 0) == pdTRUE &&
                         incoming.seq == command.seq && incoming.boot == command.target;
      const bool done = acked && incoming.code != Accepted;
      const uint32_t timeout = command.session ? PickupCommandTimeoutMs : RadioCommandTimeoutMs;
      if (done || now - commandStarted >= timeout || snap.robot.boot != command.target) {
        if (done) outcome.result = static_cast<Result>(incoming.code);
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
          snap.robot.target == boot && (!job.robotBoot || job.robotBoot == snap.robot.boot) &&
          (!job.command.session || job.command.session == snap.robot.session)) {
        command = job.command;
        command.kind = Command;
        command.node = Gateway;
        command.boot = boot;
        command.target = snap.robot.boot;
        command.stamp = snap.robot.stamp + PacketWindowMs;
        commandSent = commandStarted = now;
        radioSend(ROBOT_MAC, command);
      } else {
        const Outcome outcome = {job.command.seq, Unavailable};
        xQueueOverwrite(outcomes, &outcome);
      }
    }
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
  receivedRobot = xQueueCreate(1, sizeof(Packet));
  receivedAck = xQueueCreate(1, sizeof(Packet));
  snapshots = xQueueCreate(1, sizeof(Snapshot));
  jobs = xQueueCreate(1, sizeof(Job));
  outcomes = xQueueCreate(1, sizeof(Outcome));
  if (receivedRobot && receivedAck && snapshots && jobs && outcomes) {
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

static Result dispatch(Packet command, uint32_t robotBoot = 0) {
  if (!available) return Unavailable;
  command.seq = increment(nextJob);
  const Job job = {command, robotBoot};
  if (xQueueSend(jobs, &job, 0) != pdTRUE) return Unavailable;
  const uint32_t started = millis();
  Outcome result;
  const uint32_t timeout = command.session ? PickupCommandTimeoutMs : RadioCommandTimeoutMs;
  while (millis() - started < timeout + 250) {
    if (xQueueReceive(outcomes, &result, pdMS_TO_TICKS(30)) == pdTRUE && result.seq == command.seq) return result.result;
  }
  return Unavailable;
}
}  // namespace gatewayRadio
