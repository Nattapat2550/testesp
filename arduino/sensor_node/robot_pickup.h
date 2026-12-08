#pragma once

#include <TestEspProtocol.h>

namespace pickup {
using namespace testesp;

enum Phase : uint8_t { Inactive, Navigate, Stopped, Opened, Lowered, Closed, Lifted };

static Phase phase;
static uint32_t count, lastStep, started, lastStepAt, armStarted, manualAt;
static bool manualSeen;
static Packet active, completed;
static Result completion;
static uint32_t actionAt, duration;

static uint32_t session() { return phase == Inactive ? 0 : count; }
static bool handlingArm() { return phase >= Opened; }

static void settle(Result result) {
  if (!active.seq) return;
  completed = active;
  completion = result;
  active = Packet{};
}

static void cancel() {
  if (!session()) return;
  stopAll();
  if (handlingArm()) disableAllServos();
  phase = Inactive;
  settle(Interrupted);
}

static void manual() {
  manualSeen = true;
  manualAt = millis();
  cancel();
}

static Result start(bool online, uint32_t now) {
  if (!online || session() || carIsMoving() || (manualSeen && now - manualAt < SERVO_ACTIVE_MS)) return Unavailable;
  webDriving = voiceDriving = remoteDriving = false;
  increment(count);
  lastStep = armStarted = 0;
  started = lastStepAt = now;
  phase = Navigate;
  return Executed;
}

static bool freshRange(uint32_t now) {
  return now - ultrasonic.sampleAt <= SonarFreshMs && isfinite(ultrasonic.cm) &&
         ultrasonic.cm >= PickupMinCm && ultrasonic.cm <= MaxSonarCm;
}

static bool clearance(const Packet& command, uint32_t now, bool beginning) {
  if (!freshRange(now) || now - command.sampleAt > PickupObservationMs) return false;
  const float cm = ultrasonic.cm;
  if (beginning && fabsf(cm - command.c) > 3.0f) return false;
  if (command.code == Open) return cm >= command.a && cm <= command.b;
  if (command.code != Forward) return cm >= LateralMinCm;
  return cm > command.b && cm >= command.c - 5.0f;
}

static Result move(const Packet& command, uint32_t now) {
  if ((phase != Navigate && phase != Stopped) || !clearance(command, now, true)) return Unsafe;
  phase = Navigate;
  runDriveCmd(driveKey(command.code));
  duration = static_cast<uint32_t>(command.a);
  return Accepted;
}

static uint32_t servoSettling(int channel, int angle) {
  const int travel = abs(angle - servoAngle[channel]);
  if (!setServoAngle(channel, angle)) return 0;
  return min<uint32_t>(1400, 400 + 10 * travel);
}

static Result arm(const Packet& command, uint32_t now) {
  switch (command.code) {
    case Open:
      if (phase != Stopped || !clearance(command, now, true)) return Unsafe;
      phase = Opened;
      armStarted = now;
      duration = servoSettling(0, 0);
      if (!duration) break;
      if (const uint32_t gripDuration = servoSettling(2, GRIPPER_OPEN_ANGLE)) duration = max(duration, gripDuration);
      else duration = 0;
      break;
    case ArmDown:
      if (phase != Opened) return Unsafe;
      duration = servoSettling(1, static_cast<int>(command.a));
      phase = Lowered;
      break;
    case Close:
      if (phase != Lowered) return Unsafe;
      duration = servoSettling(2, GRIPPER_CLOSE_ANGLE);
      if (duration) duration = max<uint32_t>(700, duration);
      phase = Closed;
      break;
    case ArmUp:
      if (phase != Closed || (command.a - servoAngle[1]) * ARM_UP_SIGN <= 0) return Unsafe;
      duration = servoSettling(1, static_cast<int>(command.a));
      phase = Lifted;
      break;
    default: return Unsafe;
  }
  if (!duration) { cancel(); return Interrupted; }
  return Accepted;
}

static Result execute(const Packet& command, uint32_t now) {
  if (command.session != session() || !newer(command.step, lastStep)) return Duplicate;
  lastStep = command.step;
  lastStepAt = now;
  if (command.code == PickupCancel) { cancel(); return Completed; }
  if (active.seq) return Unavailable;
  if (command.code == PickupFinish) {
    if (phase != Lifted) return Unsafe;
    phase = Inactive;
    return Completed;
  }
  if (command.code == Capture) return carIsMoving() || handlingArm() ? Unsafe : Completed;
  if (command.code == Stop) {
    stopAll();
    if (phase == Navigate) phase = Stopped;
    return Completed;
  }
  const Result result = pickupDrive(command.code) ? move(command, now) : arm(command, now);
  if (result == Accepted) { active = command; actionAt = now; }
  return result;
}

static void service(uint32_t now, bool online) {
  if (!session()) return;
  if (!online || now - started >= PickupSessionMs || now - lastStepAt >= PickupIdleMs ||
      (handlingArm() && now - armStarted >= 25000)) {
    cancel();
    return;
  }
  // Hold the grasp through the lift, using the same calibrated output and normal PWM cutoff after finish.
  if (handlingArm()) {
    for (int channel = 0; channel < NUM_SERVOS; ++channel) {
      if (servoEnabled[channel]) servoLastCommandMs[channel] = now;
    }
  }
  if (!active.seq) return;
  if (pickupDrive(active.code) && !clearance(active, now, false)) {
    if (active.code == Forward && freshRange(now) && ultrasonic.cm <= active.b &&
        ultrasonic.cm >= active.c - 5.0f) {
      stopAll();
      settle(Completed);  // Reobserve at rest before permitting any arm motion.
    } else {
      cancel();
    }
    return;
  }
  if (now - actionAt >= duration) {
    if (pickupDrive(active.code)) stopAll();
    settle(Completed);
  }
}
}  // namespace pickup
