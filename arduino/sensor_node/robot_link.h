#pragma once

#include <TestEspRadio.h>

namespace robotLink {
using namespace testesp;

static QueueHandle_t incomingEnv, incomingCommands, incomingStop, outgoingTelemetry, outgoingAcks;
static uint32_t boot, seq, lastSent, lastGateway;
static bool available;
static CommandWindow window;

static void receiveFrom(const uint8_t* mac, const uint8_t* bytes, int length) {
  Packet packet;
  if (memcmp(mac, GATEWAY_MAC, sizeof(GATEWAY_MAC)) != 0 ||
      !decode(bytes, length, Gateway, packet) || packet.target != boot) return;
  if (packet.kind == Environment) xQueueOverwrite(incomingEnv, &packet);
  if (packet.kind == Command) {
    if (!packet.session && packet.code == Stop) xQueueOverwrite(incomingStop, &packet);
    else xQueueSend(incomingCommands, &packet, 0);
  }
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

static void sendTask(void*) {
  for (;;) {
    Packet packet;
    if (xQueueReceive(outgoingAcks, &packet, pdMS_TO_TICKS(20)) == pdTRUE) radioSend(GATEWAY_MAC, packet);
    if (xQueueReceive(outgoingTelemetry, &packet, 0) == pdTRUE) radioSend(GATEWAY_MAC, packet);
  }
}

static void begin() {
  boot = bootId();
  Serial.printf("Robot STA MAC: %s; channel: %d\n", WiFi.macAddress().c_str(), WiFi.channel());
  incomingEnv = xQueueCreate(1, sizeof(Packet));
  incomingCommands = xQueueCreate(6, sizeof(Packet));
  incomingStop = xQueueCreate(1, sizeof(Packet));
  outgoingTelemetry = xQueueCreate(1, sizeof(Packet));
  outgoingAcks = xQueueCreate(6, sizeof(Packet));
  if (incomingEnv && incomingCommands && incomingStop && outgoingTelemetry && outgoingAcks &&
      radioStart(GATEWAY_MAC, ESPNOW_PMK, ESPNOW_LMK, receive)) {
    available = xTaskCreate(sendTask, "robot-radio", 4096, nullptr, 1, nullptr) == pdPASS;
    if (!available) esp_now_deinit();
  }
  if (!available) Serial.println("Robot radio unavailable; local controls remain available");
}

static bool requestPickup() {
  const uint32_t now = millis();
  return pickup::start(window.online(now), now) == Executed;
}

static Result executeManual(uint8_t action) {
  if (action == AutoPick) return requestPickup() ? Executed : Unavailable;
  pickup::manual();
  if (action == Stop) {
    stopAll();
    remoteDriving = webDriving = voiceDriving = false;
  } else if (const char key = driveKey(action)) {
    if (!runDriveCmd(key)) return Unavailable;
    webDriving = false;
    remoteDriving = voiceDriving = true;
    voiceDriveUntil = millis() + ROBOT_REMOTE_DRIVE_MS;
  } else {
    switch (action) {
      case BaseLeft: setServoAngle(0, servoAngle[0] + BASE_LEFT_SIGN * VOICE_STEP_BASE); break;
      case BaseRight: setServoAngle(0, servoAngle[0] - BASE_LEFT_SIGN * VOICE_STEP_BASE); break;
      case ArmUp: setServoAngle(1, servoAngle[1] + ARM_UP_SIGN * VOICE_STEP_ARM); break;
      case ArmDown: setServoAngle(1, servoAngle[1] - ARM_UP_SIGN * VOICE_STEP_ARM); break;
      case Open: setServoAngle(2, GRIPPER_OPEN_ANGLE); break;
      case Close: setServoAngle(2, GRIPPER_CLOSE_ANGLE); break;
      default: return Unavailable;
    }
  }
  return Executed;
}

static void acknowledge(const Packet& packet, Result result, uint32_t now) {
  Packet ack;
  ack.kind = Ack;
  ack.node = Robot;
  ack.boot = boot;
  ack.target = packet.boot;
  ack.seq = packet.seq;
  ack.code = result;
  ack.stamp = now;
  xQueueSend(outgoingAcks, &ack, 0);
}

static void guardPickup() {
  const uint32_t now = millis();
  pickup::service(now, window.online(now));
}

static void service() {
  const uint32_t now = millis();
  Packet packet;
  if (available && xQueueReceive(incomingEnv, &packet, 0) == pdTRUE &&
      window.heartbeat(packet, boot, now)) {
    if (lastGateway && lastGateway != packet.boot) pickup::cancel();
    lastGateway = packet.boot;
    tempC = packet.flags & First ? packet.a : NAN;
    ldrRaw = packet.flags & Second ? static_cast<int>(packet.b) : -1;
    hwD0 = packet.flags & Third ? static_cast<int>(packet.c) : -1;
  }
  if (!window.online(now)) {
    tempC = NAN;
    ldrRaw = hwD0 = -1;
    if (remoteDriving && voiceDriving) {
      stopAll();
      voiceDriving = false;
    }
    remoteDriving = false;
  }
  if (!voiceDriving) remoteDriving = false;
  if (!available) return;

  pickup::service(now, window.online(now));
  if (pickup::completed.seq) {
    const Packet& finished = pickup::completed;
    if (window.check(finished, boot, now) == Accepted) {
      window.remember(finished.seq, pickup::completion);
      acknowledge(finished, pickup::completion, now);
    }
    pickup::completed.seq = 0;
  }

  // Bound control-loop work and give the existing local watchdogs a turn each iteration.
  if (xQueueReceive(incomingStop, &packet, 0) == pdTRUE || xQueueReceive(incomingCommands, &packet, 0) == pdTRUE) {
    Result result = window.check(packet, boot, now);
    if (result == 0) {
      result = packet.session ? pickup::execute(packet, now) : executeManual(packet.code);
      window.remember(packet.seq, result);
    }
    acknowledge(packet, result, now);
  }

  if (now - lastSent >= SendPeriodMs) {
    lastSent = now;
    Packet telemetry;
    telemetry.kind = RobotData;
    telemetry.node = Robot;
    telemetry.boot = boot;
    telemetry.target = window.connectedGateway(now);
    telemetry.seq = increment(seq);
    telemetry.stamp = now;
    telemetry.session = pickup::session();
    if (now - ultrasonic.sampleAt <= SonarFreshMs && isfinite(distCm)) {
      telemetry.flags |= First;
      telemetry.a = distCm;
      telemetry.sampleAt = ultrasonic.sampleAt;
    }
    if (mpuOk && isfinite(mpuPitch) && isfinite(mpuRoll)) {
      telemetry.flags |= Second;
      telemetry.b = mpuPitch;
      telemetry.c = mpuRoll;
    }
    if (carIsMoving()) telemetry.flags |= Moving;
    xQueueOverwrite(outgoingTelemetry, &telemetry);
  }
}
}  // namespace robotLink
