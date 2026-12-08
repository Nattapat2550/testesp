// Runs the real sensor_node sketch. One scenario per process, like a real reset.
#include "harness.h"
#include "node.cpp"
#include <cstring>

using namespace testesp;

static int failed = 0;
#define CHECK(cond, msg) do { if (!(cond)) { failed++; printf("  FAIL %s (t=%lu)\n", msg, g_ms); } } while (0)

// ---- world: robot pose and one eraser 60 cm ahead, a little to the right ----
static double px = 0, py = 0, th = 0, ex = 15, ey = 60;
static void bearing(double& b, double& d) {
  const double dx = ex - px, dy = ey - py;
  d = sqrt(dx * dx + dy * dy);
  b = atan2(dx, dy) - th;
  while (b > M_PI) b -= 2 * M_PI;
  while (b < -M_PI) b += 2 * M_PI;
}
static void worldStep(double dt) {
  const int fl = curDir[0], fr = curDir[1], rl = curDir[2], rr = curDir[3];
  th += (fl - fr + rl - rr) / 4.0 * (M_PI / 3) * speedVal / 150.0 * dt;
  const double f = (fl + fr + rl + rr) / 4.0 * 20 * speedVal / 150.0 * dt;
  px += f * sin(th);
  py += f * cos(th);
}

// ---- gateway ----
static bool gatewayUp = true, cameraUp = true;
static uint32_t envSeq = 0, commandSeq = 0, replyAt = 0;
static uint8_t asked = 0, lastAck = 0;
static Packet telemetry;
static unsigned long longestRun = 0, runStarted = 0;
static bool wasMoving = false, grabbedInReach = false, evaluated = false;

static void toRobot(const Packet& p) {
  uint8_t wire[WireSize];
  encode(p, wire);
  robotLink::receiveFrom(GATEWAY_MAC, wire, WireSize);
}
static Packet fromGateway(Kind kind) {
  Packet p;
  p.kind = kind; p.node = Gateway; p.boot = 82; p.target = robotLink::boot;
  p.stamp = g_ms + PacketWindowMs;
  return p;
}
static void command(Action action) {
  Packet p = fromGateway(Command);
  p.code = action; p.seq = ++commandSeq;
  toRobot(p);
}
static void gateway() {
  Packet p;
  if (xQueueReceive(robotLink::outgoingTelemetry, &p, 0) == pdTRUE) {
    telemetry = p;
    uint8_t wire[WireSize];
    Packet check;
    encode(p, wire);
    CHECK(decode(wire, WireSize, Robot, check), "robot telemetry is accepted by the protocol");
  }
  if (xQueueReceive(robotLink::outgoingAcks, &p, 0) == pdTRUE) lastAck = p.code;
  if (!gatewayUp) return;
  if (g_ms % 200 < 5) { Packet env = fromGateway(Environment); env.seq = ++envSeq; toRobot(env); }
  if ((telemetry.flags & WantFrame) && telemetry.code != asked) {
    asked = telemetry.code;
    replyAt = g_ms + 3000;          // capture + upload + YOLO
    CHECK(!carIsMoving(), "wheels are stopped when a frame is requested");
  }
  if (replyAt && g_ms >= replyAt && cameraUp) {
    replyAt = 0;
    double b, d;
    bearing(b, d);
    Packet t = fromGateway(Target);
    t.seq = asked;
    const float cx = b / (M_PI / 6);
    float cy = 0.55 - (d - 8) / 60.0;
    if (fabs(cx) <= 1 && cy >= -1) { t.flags = First; t.a = cx; t.b = cy > 1 ? 1 : cy; }
    toRobot(t);
  }
}

static void run(unsigned long ms) {
  const unsigned long end = g_ms + ms;
  while (g_ms < end) {
    loop();
    const bool moving = carIsMoving();
    if (moving && !wasMoving) runStarted = g_ms;
    if (moving && g_ms - runStarted > longestRun) longestRun = g_ms - runStarted;
    wasMoving = moving;
    g_ms += 5;
    worldStep(0.005);
    double b, d;
    bearing(b, d);
    const float dist = fabs(b) < 0.2 && d < 12 ? d : 150;
    if (g_ms % 100 < 5) xQueueOverwrite(ultrasonicReadings, &dist);
    if (!evaluated && ap.gripped) { evaluated = true; grabbedInReach = d <= 13 && fabs(b) <= 0.18; }
    gateway();
  }
}

int main(int argc, char** argv) {
  const std::string test = argc > 1 ? argv[1] : "pick";
  for (int i = 0; i < 16; i++) g_pcaOff[i] = -1;
  setup();
  run(1000);

  if (test == "normal") {            // existing remote commands behave as before
    command(Forward); run(500);
    CHECK(lastAck == Executed && carIsMoving() && !autoPickActive(), "forward drives");
    run(ROBOT_REMOTE_DRIVE_MS + 500);
    CHECK(!carIsMoving(), "forward still stops by itself");
    command(Close); run(200);
    CHECK(servoAngle[2] == constrain(GRIPPER_CLOSE_ANGLE, SERVO[2].minAngle, SERVO[2].maxAngle), "close gripper");
    CHECK(!(telemetry.flags & (WantFrame | AutoActive)), "no auto flags without auto pick");
  } else {
    if (test == "voice") voiceHandle("ไปคีบ"); else command(AutoPick);
    run(300);
    CHECK(autoPickActive(), "auto pick starts");
    if (test != "voice") CHECK(lastAck == Executed, "auto_pick is acknowledged");
  }
  if (test == "pick" || test == "voice") {
    run(180000);
    CHECK(ap.state == "done" && grabbedInReach, "picks up the eraser");
    CHECK(longestRun <= 750, "every move is a short pulse");
    CHECK(!carIsMoving() && speedVal == 180, "stopped and speed restored");
  } else if (test == "stop" || test == "drive") {
    for (int i = 0; i < 20000 && !carIsMoving(); i++) run(5);
    CHECK(carIsMoving(), "robot is moving");
    command(test == "stop" ? Stop : Backward); run(100);
    CHECK(!autoPickActive() && lastAck == Executed, "user command cancels auto pick");
    CHECK(test == "stop" ? !carIsMoving() : carIsMoving(), "wheels follow the user");
    run(5000);
    CHECK(!carIsMoving() && !(telemetry.flags & (WantFrame | AutoActive)), "ends stopped");
  } else if (test == "nocamera") {
    cameraUp = false;
    run(40000);
    CHECK(ap.state == "failed" && !carIsMoving() && longestRun == 0, "fails without moving when no picture arrives");
  } else if (test == "linkloss") {
    for (int i = 0; i < 20000 && !carIsMoving(); i++) run(5);
    gatewayUp = false;
    run(2000);
    CHECK(!autoPickActive() && !carIsMoving(), "stops when the gateway disappears");
  }
  printf("%-9s %s  state=%s steps=%d longest move=%lu ms\n", test.c_str(), failed ? "FAILED" : "ok",
         ap.state.c_str(), ap.steps, longestRun);
  return failed ? 1 : 0;
}
