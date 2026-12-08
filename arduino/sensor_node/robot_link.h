#pragma once

#include <TestEspRadio.h>
#include <TestEspTelemetry.h>

namespace robotLink {
using namespace testesp;

static QueueHandle_t incomingEnv, incomingCommands, incomingTarget, outgoingTelemetry, outgoingAcks;
static QueueHandle_t incomingTelemetryAck;
static uint32_t boot, seq, lastSent;
static bool available;
static CommandWindow window;

static void receiveFrom(const uint8_t* mac, const uint8_t* bytes, int length) {
  Packet packet;
  if (memcmp(mac, GATEWAY_MAC, sizeof(GATEWAY_MAC)) != 0 ||
      !decode(bytes, length, Gateway, packet) || packet.target != boot) return;
  if (packet.kind == Environment) xQueueOverwrite(incomingEnv, &packet);
  if (packet.kind == Command) xQueueSend(incomingCommands, &packet, 0);
  if (packet.kind == Target) xQueueOverwrite(incomingTarget, &packet);
  if (packet.kind == TelemetryAck) xQueueOverwrite(incomingTelemetryAck, &packet);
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
  TelemetryRetry telemetry;
  for (;;) {
    Packet packet;
    if (xQueueReceive(outgoingAcks, &packet, pdMS_TO_TICKS(20)) == pdTRUE) radioSend(GATEWAY_MAC, packet);
    if (xQueueReceive(incomingTelemetryAck, &packet, 0) == pdTRUE) telemetry.acknowledge(packet);
    const uint32_t now = millis();
    if (xQueueReceive(outgoingTelemetry, &packet, 0) == pdTRUE) {
      telemetry.sent(packet, now);
      radioSend(GATEWAY_MAC, packet);
    } else if (telemetry.retry(now, packet)) {
      radioSend(GATEWAY_MAC, packet);
    }
  }
}

static void begin() {
  boot = bootId();
  Serial.printf("Robot STA MAC: %s; channel: %d\n", WiFi.macAddress().c_str(), WiFi.channel());
  incomingEnv = xQueueCreate(1, sizeof(Packet));
  incomingCommands = xQueueCreate(6, sizeof(Packet));
  incomingTarget = xQueueCreate(1, sizeof(Packet));
  outgoingTelemetry = xQueueCreate(1, sizeof(Packet));
  outgoingAcks = xQueueCreate(6, sizeof(Packet));
  incomingTelemetryAck = xQueueCreate(1, sizeof(Packet));
  if (incomingEnv && incomingCommands && incomingTarget && outgoingTelemetry && outgoingAcks && incomingTelemetryAck &&
      radioStart(GATEWAY_MAC, ESPNOW_PMK, ESPNOW_LMK, receive)) {
    available = xTaskCreate(sendTask, "robot-radio", 4096, nullptr, 1, nullptr) == pdPASS;
    if (!available) esp_now_deinit();
  }
  if (!available) Serial.println("Robot radio unavailable; local controls remain available");
}

static Result execute(uint8_t action) {
  if (action == AutoPick) {
    autoPickStart("เว็บ");
  } else if (action == Stop) {
    autoPickAbort("stop");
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

static void service() {
  const uint32_t now = millis();
  Packet packet;
  if (available && xQueueReceive(incomingEnv, &packet, 0) == pdTRUE &&
      window.heartbeat(packet, boot, now)) {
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
    autoPickAbort("ขาดการเชื่อมต่อกับ gateway");
  }
  if (!voiceDriving) remoteDriving = false;
  if (!available) return;

  if (xQueueReceive(incomingTarget, &packet, 0) == pdTRUE && packet.boot == window.connectedGateway(now)) {
    apDeliverFrame(static_cast<uint8_t>(packet.seq), packet.flags & First, packet.a, packet.b);
  }

  // Bound control-loop work and give the existing local watchdogs a turn each iteration.
  if (xQueueReceive(incomingCommands, &packet, 0) == pdTRUE) {
    Result result = window.check(packet, boot, now);
    if (result == 0) {
      result = execute(packet.code);
      window.remember(packet.seq, result);
    }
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

  if (now - lastSent >= SendPeriodMs) {
    lastSent = now;
    Packet telemetry;
    telemetry.kind = RobotData;
    telemetry.node = Robot;
    telemetry.boot = boot;
    telemetry.target = window.connectedGateway(now);
    telemetry.seq = increment(seq);
    telemetry.stamp = now;
    if (isfinite(distCm)) { telemetry.flags |= First; telemetry.a = distCm; }
    if (mpuOk && isfinite(mpuPitch) && isfinite(mpuRoll)) {
      telemetry.flags |= Second;
      telemetry.b = mpuPitch;
      telemetry.c = mpuRoll;
    }
    if (carIsMoving()) telemetry.flags |= Moving;
    if (autoPickActive()) telemetry.flags |= AutoActive;
    if (const uint8_t frame = apFrameWanted()) {
      telemetry.flags |= WantFrame;
      telemetry.code = frame;
    }
    xQueueOverwrite(outgoingTelemetry, &telemetry);
  }
}
}  // namespace robotLink
