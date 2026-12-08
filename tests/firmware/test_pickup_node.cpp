#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <TestEspProtocol.h>

using namespace testesp;
using std::abs;
using std::isfinite;
using std::max;
using std::min;

constexpr int NUM_SERVOS = 3, GRIPPER_OPEN_ANGLE = 90, GRIPPER_CLOSE_ANGLE = 0, ARM_UP_SIGN = 1;
static uint32_t now = 1000;
static int servoAngle[NUM_SERVOS], servoWrites;
static bool servoEnabled[NUM_SERVOS], moving, writeOK = true;
static bool webDriving, voiceDriving, remoteDriving;
constexpr uint32_t SERVO_ACTIVE_MS = 1500;
static unsigned long servoLastCommandMs[NUM_SERVOS];
static struct { float cm; uint32_t sampleAt; } ultrasonic;

static uint32_t millis() { return now; }
static void stopAll() { moving = false; }
static bool carIsMoving() { return moving; }
static void runDriveCmd(char) { moving = true; }
static void disableAllServos() { std::fill_n(servoEnabled, NUM_SERVOS, false); }
static bool setServoAngle(int channel, int angle) {
  if (!writeOK) return false;
  ++servoWrites;
  servoEnabled[channel] = true;
  servoAngle[channel] = angle;
  return true;
}

#include "../../arduino/sensor_node/robot_pickup.h"

static Packet step(uint32_t ordinal, Action action) {
  Packet packet;
  packet.kind = Command;
  packet.node = Gateway;
  packet.boot = 1;
  packet.target = 2;
  packet.code = action;
  packet.seq = ordinal;
  packet.stamp = now + 500;
  packet.session = pickup::session();
  packet.step = ordinal;
  return packet;
}

static void advance(uint32_t ms, float cm, bool online = true) {
  now += ms;
  ultrasonic = {cm, now};
  pickup::service(now, online);
}

static void navigation() {
  assert(pickup::start(false, now) == Unavailable);
  webDriving = voiceDriving = remoteDriving = true;
  assert(pickup::start(true, now) == Executed);
  assert(!webDriving && !voiceDriving && !remoteDriving);
  assert(pickup::start(true, now) == Unavailable);
  advance(10, 30);
  auto forward = step(1, Forward);
  forward.a = 150;
  forward.b = 12;
  forward.c = 30;
  forward.sampleAt = now;
  uint8_t wire[WireSize];
  encode(forward, wire);
  Packet decoded;
  assert(decode(wire, sizeof(wire), Gateway, decoded));
  assert(pickup::execute(decoded, now) == Accepted && moving);
  assert(pickup::execute(decoded, now) == Duplicate);
  advance(149, 28);
  assert(moving && pickup::active.seq == 1);
  advance(1, 28);
  assert(!moving && pickup::completed.seq == 1 && pickup::completion == Completed);

  forward.step = forward.seq = 2;
  forward.c = 28;
  assert(pickup::execute(forward, now) == Accepted);
  advance(20, 11);
  assert(!moving && !pickup::session() && pickup::completion == Interrupted);
  assert(pickup::start(true, now) == Executed);
  assert(pickup::execute(forward, now) == Duplicate);
  forward = step(1, Forward);
  forward.a = 150;
  forward.b = 12;
  forward.c = 29;
  forward.sampleAt = now - PickupObservationMs - 1;
  assert(pickup::execute(forward, now) == Unsafe && !moving);
  forward.step = forward.seq = 2;
  forward.sampleAt = now;
  advance(10, 30);
  now += SonarFreshMs + 1;
  assert(pickup::execute(forward, now) == Unsafe && !moving);
  advance(10, 30);
  forward.step = forward.seq = 3;
  assert(pickup::execute(forward, now) == Accepted && moving);
  advance(10, 30, false);
  assert(!moving && !pickup::session() && pickup::completion == Interrupted);
}

static void gripSequence() {
  advance(SERVO_ACTIVE_MS, 11);
  assert(pickup::start(true, now) == Executed);
  assert(pickup::execute(step(1, Stop), now) == Completed);
  auto open = step(2, Open);
  open.a = 9;
  open.b = 12;
  open.c = 11;
  open.sampleAt = now;
  assert(pickup::execute(open, now) == Accepted);
  int writes = servoWrites;
  assert(pickup::execute(open, now) == Duplicate && servoWrites == writes);
  advance(1400, 11);
  assert(pickup::completion == Completed && servoAngle[2] == GRIPPER_OPEN_ANGLE);
  auto lower = step(3, ArmDown);
  lower.a = -91;
  uint8_t wire[WireSize];
  encode(lower, wire);
  Packet decoded;
  assert(!decode(wire, sizeof(wire), Gateway, decoded));
  lower.a = -60;
  assert(pickup::execute(lower, now) == Accepted);
  advance(1400, 11);
  assert(servoAngle[1] == -60 && pickup::completion == Completed);
  assert(pickup::execute(step(4, Close), now) == Accepted);
  advance(1400, 11);
  assert(servoAngle[2] == GRIPPER_CLOSE_ANGLE && pickup::completion == Completed);
  auto lift = step(5, ArmUp);
  lift.a = 30;
  assert(pickup::execute(lift, now) == Accepted);
  advance(1400, 11);
  assert(servoAngle[1] == 30 && servoEnabled[2] && pickup::completion == Completed);
  assert(pickup::execute(step(6, PickupFinish), now) == Completed && !pickup::session());

  assert(pickup::start(true, now) == Executed);
  assert(pickup::execute(step(1, Stop), now) == Completed);
  open.session = pickup::session();
  open.sampleAt = now;
  assert(pickup::execute(open, now) == Accepted);
  pickup::manual();
  assert(!moving && !pickup::session() && pickup::completion == Interrupted && !servoEnabled[2]);
  assert(pickup::start(true, now) == Unavailable);
  advance(SERVO_ACTIVE_MS, 11);
  assert(pickup::start(true, now) == Executed);
  assert(pickup::execute(step(1, Stop), now) == Completed);
  open.session = pickup::session();
  open.sampleAt = now;
  writeOK = false;
  assert(pickup::execute(open, now) == Interrupted && !pickup::session());
}

int main() {
  navigation();
  gripSequence();
  puts("Passed pickup node phase, range watchdog, cancellation and servo completion checks.");
}
