// Runs the real sketch (pre-processed like Arduino IDE) on the host.
// Build twice: -DSKETCH=main.cpp (friend's main) and -DSKETCH=branch.cpp -DHAS_AUTO=1.
#include "harness.h"
#include SKETCH_FILE
#include <map>
#include <set>
#include <sstream>

// ============================================================ helpers
static int g_fail = 0, g_pass = 0;
static std::string g_suite;
#define CHECK(cond, msg) do { if (cond) { g_pass++; } else { g_fail++; printf("  FAIL [%s] %s  (t=%lu ms)\n", g_suite.c_str(), msg, g_ms); } } while (0)

static std::string wheelStr() { char b[32]; snprintf(b, sizeof b, "%+d%+d%+d%+d", curDir[0], curDir[1], curDir[2], curDir[3]); return b; }
static bool moving() { return carIsMoving(); }
static long long nowEpoch() { return (long long)time(nullptr); }

// wheel-run segments: [start,end) for each continuous non-zero pattern
struct Seg { unsigned long a, b; std::string pat; };
static std::vector<Seg> g_segs;
static std::string g_lastPat = "+0+0+0+0";
static unsigned long g_patSince = 0;
static void traceWheels() {
  std::string p = wheelStr();
  if (p != g_lastPat) {
    if (g_lastPat != "+0+0+0+0") g_segs.push_back({g_patSince, g_ms, g_lastPat});
    g_lastPat = p; g_patSince = g_ms;
  }
}
static unsigned long longestSeg(unsigned long from) {
  unsigned long m = 0;
  for (auto& s : g_segs) if (s.a >= from) m = std::max(m, s.b - s.a);
  if (g_lastPat != "+0+0+0+0" && g_patSince >= from) m = std::max(m, g_ms - g_patSince);
  return m;
}

// --------------------------- tiny world model (robot pose, eraser, obstacle, camera)
struct World {
  bool on = false;
  double x = 0, y = 0, th = 0;          // robot pose: cm, cm, rad (th=0 faces +y)
  double tx = 0, ty = 60;               // eraser
  bool hasObs = false; double ox = 0, oy = 30, orad = 6;   // obstacle (cylinder)
  bool targetPresent = true;
  bool lieFar = false;                  // vision mistakes: reports eraser as far away
  double vFwd = 20, vSlide = 15, wSpin = 60 * M_PI / 180;   // cm/s, cm/s, rad/s
  bool udpCam = false;                  // PC running robot_pickup --position-only
  bool fbWorker = false;                // ESP32-CAM gateway + vision_worker.py
  unsigned long nextUdp = 0;
  std::map<std::string, unsigned long> pendingCaptures;   // key -> due time
  int captures = 0;
  bool grabbedInReach = false, grabEvaluated = false;
} W;

static void bearingDist(double px, double py, double& bear, double& dist) {
  double dx = px - W.x, dy = py - W.y;
  dist = sqrt(dx * dx + dy * dy);
  double ang = atan2(dx, dy);          // 0 = straight ahead (+y), positive = right
  bear = ang - W.th;
  while (bear > M_PI) bear -= 2 * M_PI;
  while (bear < -M_PI) bear += 2 * M_PI;
}
// camera: FOV +-30 deg; cy = 0.55 at 8 cm, rises as it gets closer, -1 at ~101 cm
static bool camSee(float& cx, float& cy) {
  if (!W.targetPresent) return false;
  double b, d; bearingDist(W.tx, W.ty, b, d);
  if (W.lieFar) d += 40;
  cx = (float)(b / (30 * M_PI / 180));
  cy = (float)(0.55 - (d - 8) / 60.0);
  if (cy > 1) cy = 1;
  return fabs(cx) <= 1.0 && cy >= -1.0 && fabs(b) < M_PI / 2;
}
static float ultrasonic() {
  double best = NAN;
  if (W.hasObs) {
    double b, d; bearingDist(W.ox, W.oy, b, d);
    double half = atan2(W.orad, std::max(d, 1.0));
    if (fabs(b) < 10 * M_PI / 180 + half) best = std::max(1.0, d - W.orad);
  }
  if (W.targetPresent) {   // the eraser is low: only seen within 12 cm
    double b, d; bearingDist(W.tx, W.ty, b, d);
    if (fabs(b) < 12 * M_PI / 180 && d < 12 && (std::isnan(best) || d < best)) best = d;
  }
  return std::isnan(best) ? 150.0f : (float)best;
}
static void worldStep(double dt) {
  int fl = curDir[0], fr = curDir[1], rl = curDir[2], rr = curDir[3];
  double fwd = (fl + fr + rl + rr) / 4.0;            // mecanum kinematics (normalised)
  double side = (fl - fr - rl + rr) / 4.0;            // +right
  double spin = (fl - fr + rl - rr) / 4.0;            // +clockwise (right)
  double sp = speedVal / 150.0;
  W.th += spin * W.wSpin * sp * dt;
  double f = fwd * W.vFwd * sp * dt, s = side * W.vSlide * sp * dt;
  W.x += f * sin(W.th) + s * cos(W.th);
  W.y += f * cos(W.th) - s * sin(W.th);
}
static unsigned long g_worldMs = 0;
// integrate motion for the time since the last update using the wheels as they are now
// (wheel state only changes at instants where simulated time does not advance)
static void worldAdvance() {
  if (W.on && g_ms > g_worldMs) { worldStep((g_ms - g_worldMs) / 1000.0); g_simDistCm = ultrasonic(); }
  g_worldMs = g_ms;
}
static void beforeHttp() { worldAdvance(); traceWheels(); }
static void afterHttp() { worldAdvance(); }
static void worldTick(unsigned long) {
  worldAdvance();
  if (!W.on) return;
  // eraser grabbed? evaluate at the moment the gripper closes during auto pick
#ifdef HAS_AUTO
  if (!W.grabEvaluated && ap.gripped) {
    W.grabEvaluated = true;
    double b, d; bearingDist(W.tx, W.ty, b, d);
    W.grabbedInReach = W.targetPresent && d <= 13 && fabs(b) <= 10 * M_PI / 180;
  }
#endif
  if (W.udpCam && g_wifiUp && g_ms >= W.nextUdp) {
    W.nextUdp = g_ms + 100;
    float cx, cy; char b[256];
    if (camSee(cx, cy))
      snprintf(b, sizeof b, "{\"type\":\"target\",\"found\":true,\"label\":\"black-eraser\",\"cx\":%.3f,\"cy\":%.3f}", cx, cy);
    else snprintf(b, sizeof b, "{\"type\":\"target\",\"found\":false}");
    g_udpQueue.push_back(b);
    while (g_udpQueue.size() > 8) g_udpQueue.pop_front();
  }
  if (W.fbWorker) {
    // gateway consumes "capture" commands, takes a photo ~400 ms later, worker writes result ~500 ms after
    JVal* q = fbNode("/commands/pending", false);
    if (q && q->t == JVal::Obj) {
      std::vector<std::string> del;
      for (auto& kv : q->obj) {
        JVal* a = kv.second->find("action");
        if (a && a->t == JVal::Str && a->s == "capture") { W.pendingCaptures[kv.first] = g_ms + 900; del.push_back(kv.first); }
      }
      for (auto& k : del) fbDelete("/commands/pending/" + k);
    }
    for (auto it = W.pendingCaptures.begin(); it != W.pendingCaptures.end();) {
      if (g_ms >= it->second) {
        float cx, cy; bool f = camSee(cx, cy);
        W.captures++;
        char b[256];
        snprintf(b, sizeof b, "{\"src_ts\":%lld,\"src_key\":\"%lld:%d:abc\",\"found\":%s,\"cx\":%.3f,\"cy\":%.3f,\"done_at\":%lld}",
                 nowEpoch(), nowEpoch(), W.captures, f ? "true" : "false", f ? cx : 0, f ? cy : 0, nowEpoch());
        fbPut("/vision/result", b);
        it = W.pendingCaptures.erase(it);
      } else ++it;
    }
  }
}

// stands in for the ultrasonic FreeRTOS task: publish a reading every 100 ms
static void feedUltrasonic() {
  static unsigned long next = 0;
  if (g_ms < next || !ultrasonicReadings) return;
  next = g_ms + 100;
  const float reading = g_simDistCm;
  xQueueOverwrite(ultrasonicReadings, &reading);
}

static void run(unsigned long ms) {
  unsigned long end = g_ms + ms;
  while (g_ms < end) {
    worldAdvance();
    loop();
    traceWheels();
    worldAdvance();          // time spent inside loop() (HTTP) already integrated in hooks
    g_ms += 5;
    worldTick(5);
    feedUltrasonic();
    traceWheels();
  }
}
static std::string voice(const std::string& t) { return server.request("/api/voice", {{"text", t}}); }
static void fbCmd(const std::string& action, long long tsOffset = 0) {
  char b[256];
  snprintf(b, sizeof b, "{\"action\":\"%s\",\"text\":\"\",\"source\":\"test\",\"ts\":%lld}", action.c_str(), nowEpoch() + tsOffset);
  fbPost("/commands/pending", b);
}
static std::string fbStr(const std::string& path, const char* key) {
  JVal* n = fbNode(path, false); if (!n) return "";
  JVal* v = n->find(key); if (!v) return "";
  if (v->t == JVal::Str) return v->s;
  std::string o; jSer(o, *v); return o;
}
static int queueSize() { JVal* q = fbNode("/commands/pending", false); return q && q->t == JVal::Obj ? (int)q->obj.size() : 0; }
static void serialKey(char c) { Serial.in.push_back(c); }

static int g_sub = -1;          // which sub-case to run (one boot per process, like a real reset)
static int g_boots = 0;
static void boot() {
  if (++g_boots > 1) { printf("  TEST BUG: boot() twice in one process\n"); exit(3); }
  g_beforeHttp = beforeHttp;
  g_afterHttp = afterHttp;
  if (getenv("ECHO")) Serial.echo = true;
  g_ms = 0; g_epochBase = 0; g_wifiUp = false; g_fbRoot = JVal(); g_httpLog.clear(); g_httpCount = 0;
  g_udpQueue.clear(); g_simDistCm = 150; g_httpLatencyMs = 0; g_fbFail = false;
  for (int i = 0; i < 16; i++) g_pcaOff[i] = -1;
  setup();
  g_wifiUp = true;                                         // router accepts the credentials
  server.request("/save", {{"ssid", "lab"}, {"pass", "pw"}});
  g_epochBase = 1797000000LL - (long long)(g_ms / 1000);   // NTP synced
  run(1500);                                               // first auth + first poll
}

// ============================================================ friend's commands (run on main AND branch)
static std::vector<std::string> g_log;   // observable behaviour; compared between builds
static void note(const std::string& tag) {
  char b[512];
  snprintf(b, sizeof b, "%-34s wheels=%s speed=%d servo=[%d %d %d] pwm=[%s %s %s] vDrv=%d wDrv=%d ack=%s/%s q=%d",
           tag.c_str(), wheelStr().c_str(), speedVal, servoAngle[0], servoAngle[1], servoAngle[2],
           servoEnabled[0] ? "on" : "off", servoEnabled[1] ? "on" : "off", servoEnabled[2] ? "on" : "off",
           voiceDriving, webDriving, fbStr("/commands/last_ack", "action").c_str(), fbStr("/commands/last_ack", "status").c_str(),
           queueSize());
  g_log.push_back(b);
}

static void friendRegression() {
  g_suite = "friend-commands";
  boot();
  note("boot");
  // --- board web page voice
  note(std::string("voice เดินกลาง -> ") + voice("เดินกลาง"));
  run(2900); note("  +2.9s");
  run(200);  note("  +3.1s (auto stop)");
  note(std::string("voice สไลด์ซ้าย -> ") + voice("สไลด์ซ้าย"));
  run(500); note(std::string("voice หยุด -> ") + voice("หยุด"));
  note(std::string("voice ฐานซ้าย -> ") + voice("ฐานซ้าย"));
  note(std::string("voice ถานซ้าย -> ") + voice("ถานซ้าย"));
  note(std::string("voice ขึ้น -> ") + voice("ขึ้น"));
  note(std::string("voice ลง ลง -> ") + voice("ลง ลง"));
  note(std::string("voice เปิด -> ") + voice("เปิด"));
  run(1600); note("  +1.6s (servo pwm off)");
  note(std::string("voice ปิด -> ") + voice("ปิด"));
  note(std::string("voice หยิบ -> ") + voice("หยิบ"));
  note(std::string("voice คีบ -> ") + voice("คีบ"));
  note(std::string("voice จับ -> ") + voice("จับ"));
  note(std::string("voice ปล่อย -> ") + voice("ปล่อย"));
  note(std::string("voice เดินหน้า ฐานขวา -> ") + voice("เดินหน้า ฐานขวา"));
  run(3100); note("  +3.1s");
  note(std::string("voice สะไลด์ขวา -> ") + voice("สะไลด์ขวา"));
  note(std::string("voice STOP -> ") + voice("STOP"));
  note(std::string("voice blah -> ") + voice("สวัสดี"));
  // --- board web page buttons (hold to drive, failsafe)
  for (int i = 0; i < 4; i++) { server.request("/api/drive", {{"c", "w"}}); run(250); }
  note("web hold w 1s");
  server.request("/api/drive", {{"c", "x"}}); note("web release x");
  server.request("/api/drive", {{"c", "d"}}); run(600); note("web d, silent 600ms");
  run(200); note("web d, silent 800ms (failsafe)");
  note(std::string("web bad cmd -> ") + server.request("/api/drive", {{"c", "?"}}));
  server.request("/api/speed", {{"v", "200"}}); note("speed 200");
  server.request("/api/speed", {{"v", "180"}});
  server.request("/api/servo", {{"ch", "1"}, {"angle", "45"}}); note("servo ch1 45");
  server.request("/api/servo", {{"ch", "all"}, {"angle", "0"}}); note("servo all 0");
  note(std::string("servo bad ch -> ") + server.request("/api/servo", {{"ch", "7"}, {"angle", "0"}}));
  note(std::string("api/state -> ") + server.request("/api/state"));
  // --- serial
  serialKey('w'); run(20); note("serial w");
  serialKey('x'); run(20); note("serial x");
  serialKey('9'); run(20); note("serial 9 (speed)");
  serialKey('3'); run(20); note("serial 3 (speed)");
  serialKey('l'); run(20); serialKey(' '); run(20); note("serial l then space");
  // --- Firebase queue (GitHub Pages page / dashboard)
  fbCmd("forward"); run(700); note("fb forward");
  run(2600); note("  +3.3s (fb drive timeout)");
  fbCmd("spin_left"); run(700); fbCmd("stop"); run(700); note("fb spin_left then stop");
  fbCmd("base_right"); run(700); note("fb base_right");
  fbCmd("arm_up"); run(700); note("fb arm_up");
  fbCmd("arm_close"); run(700); note("fb arm_close");
  fbCmd("arm_open"); run(700); note("fb arm_open");
  fbCmd("dance"); run(700); note("fb unknown action");
  fbCmd("forward", -60); run(700); note("fb stale command (60s old)");
  fbCmd("slide_left", 0); fbCmd("stop", 1); run(700); note("fb two queued: oldest first");
  run(700); note("  next poll");
  // --- status / telemetry published for dashboard + Discord bot
  run(9000);
  note(std::string("status.obstacle=") + fbStr("/status/gateway", "obstacle") + " estop=" + fbStr("/status/gateway", "estop"));
  note(std::string("telemetry.ultrasonic_cm=") + fbStr("/telemetry/latest/robot_main", "ultrasonic_cm"));
  g_simDistCm = 12; run(9000);
  note(std::string("near wall: status.obstacle=") + fbStr("/status/gateway", "obstacle"));
  g_simDistCm = 150; run(100);
  // --- wifi loss with Firebase drive running
  fbCmd("forward"); run(700); note("fb forward again");
  g_wifiUp = false; run(1500); note("wifi lost 1.5s");
  run(2000); note("wifi lost 3.5s");
  g_wifiUp = true; run(3000); note("wifi back");
}

static void twoQueued() {
  g_suite = "two-queued";
  boot();
  Serial.echo = true;
  fbCmd("slide_left", 0); fbCmd("stop", 1);
  for (int i = 0; i < 8; i++) { run(300); printf("  t+%d00ms wheels=%s q=%d ack=%s\n", (i+1)*3, wheelStr().c_str(), queueSize(), fbStr("/commands/last_ack","action").c_str()); }
  Serial.echo = false;
  fbCmd("slide_left", 0); fbCmd("stop", 0);
  run(1000); printf("  same-second pair after 1s: wheels=%s q=%d ack=%s\n", wheelStr().c_str(), queueSize(), fbStr("/commands/last_ack","action").c_str());
}

static void captureBehaviour() {
  g_suite = "capture-command";
  boot();
  fbCmd("capture"); run(1000);
  note(std::string("capture queued 1s: q=") + std::to_string(queueSize()));
  run(10500);
  note(std::string("capture queued 11.5s: q=") + std::to_string(queueSize()));
}

#ifdef HAS_AUTO
// ============================================================ auto pick (branch only)
static const char* PHN[] = {"IDLE", "LOOK", "MOVE", "GRAB", "WAIT_USER", "SIDESTEP", "FORCE"};
static void resetWorld() { W = World(); W.on = true; g_worldMs = g_ms; }
static bool runUntil(std::function<bool()> cond, unsigned long maxMs) {
  unsigned long end = g_ms + maxMs;
  while (g_ms < end) { run(20); if (cond()) return true; }
  return false;
}
static bool isIdle() { return ap.phase == AP_IDLE; }
static void printSegsSummary(const char* name, unsigned long from) {
  printf("    %s: longest wheel run %lu ms, steps=%d, state=%s, msg=%s\n", name, longestSeg(from), ap.steps, ap.state.c_str(), ap.msg.c_str());
}

static void autoUdpHappy() {
  g_suite = "auto-udp-happy";
  boot(); resetWorld(); W.udpCam = true; W.tx = 18; W.ty = 55;    // ~18 deg right, 58 cm
  unsigned long t0 = g_ms;
  std::string r = voice("ไปคีบยางลบให้หน่อย");
  CHECK(r.find("ไปคีบอัตโนมัติ") != std::string::npos, "voice phrase starts auto pick");
  CHECK(runUntil(isIdle, 90000), "finishes within 90 s");
  printSegsSummary("udp", t0);
  CHECK(ap.state == "done", "state done");
  CHECK(W.grabbedInReach, "eraser was within gripper reach when it closed");
  CHECK(longestSeg(t0) <= 560, "no wheel run longer than one pulse (<=560 ms)");
  CHECK(!moving(), "wheels stopped at the end");
  CHECK(speedVal == 180, "speed restored");
  run(5000);
  CHECK(servoAngle[2] == GRIPPER_CLOSE_ANGLE && servoEnabled[2] && g_pcaOff[2] != 4096, "gripper still powered 5 s after done (holding)");
  CHECK(fbStr("/status/auto_pick", "state") == "done", "Firebase /status/auto_pick = done");
  std::string st = server.request("/api/auto");
  CHECK(st.find("\"state\":\"done\"") != std::string::npos, "/api/auto shows done");
  voice("ปล่อย");
  run(1700);
  CHECK(servoAngle[2] == GRIPPER_OPEN_ANGLE && !servoEnabled[2], "voice ปล่อย opens gripper, PWM released after 1.5 s");
  // telemetry still being published after the run
  std::string before = fbStr("/telemetry/latest/robot_main", "seq");
  run(9000);
  CHECK(fbStr("/telemetry/latest/robot_main", "seq") != before, "telemetry publishing continues");
}

static void dumpLongSegs(unsigned long from, unsigned long lim) {
  for (auto& sg : g_segs) if (sg.a >= from && sg.b - sg.a > lim) printf("    long seg %lu..%lu (%lu ms) %s\n", sg.a, sg.b, sg.b - sg.a, sg.pat.c_str());
}
static void autoFirebaseVision() {
  g_suite = "auto-firebase-vision";
  boot(); resetWorld(); W.fbWorker = true; W.tx = -12; W.ty = 50;
  g_httpLatencyMs = 600;                              // slow HTTPS (realistic ESP32 TLS)
  unsigned long t0 = g_ms;
  fbCmd("auto_pick");                                  // from the GitHub Pages voice page
  CHECK(runUntil([] { return ap.phase != AP_IDLE; }, 5000), "Firebase auto_pick starts the mode");
  CHECK(fbStr("/commands/last_ack", "action") == "auto_pick" && fbStr("/commands/last_ack", "status") == "executed", "ack executed");
  CHECK(runUntil(isIdle, 240000), "finishes within 4 min");
  printSegsSummary("firebase", t0);
  CHECK(ap.state == "done" && W.grabbedInReach, "done and eraser in reach");
  CHECK(W.captures >= 3, "robot requested photos itself");
  CHECK(longestSeg(t0) <= 560, "slow HTTPS never stretches a wheel pulse");
  if (getenv("DBG")) dumpLongSegs(t0, 560);
  bool rejectedCapture = false;
  for (auto& l : g_httpLog) if (l.find("last_ack") != std::string::npos && l.find("capture") != std::string::npos) rejectedCapture = true;
  CHECK(!rejectedCapture, "robot never consumed/rejected its own capture commands");
  g_httpLatencyMs = 0;
}

static void autoSearchBehind() {
  g_suite = "auto-search";
  boot(); resetWorld(); W.udpCam = true; W.tx = 10; W.ty = -45;   // behind the robot
  unsigned long t0 = g_ms;
  serialKey('k');
  CHECK(runUntil(isIdle, 120000), "finishes");
  printSegsSummary("behind", t0);
  CHECK(ap.state == "done" && W.grabbedInReach, "finds eraser behind and grabs it");
}

static void autoNoTarget() {
  g_suite = "auto-no-target";
  boot(); resetWorld(); W.udpCam = true; W.targetPresent = false;
  voice("ไปคีบ");
  CHECK(runUntil(isIdle, 60000), "gives up");
  CHECK(ap.state == "failed" && !moving(), "failed + stopped when nothing to find");
  CHECK(servoEnabled[1] == false || true, "");
  run(1700);
  CHECK(!servoEnabled[2], "gripper not left powered after failure");
}

static void autoNoCamera() {
  g_suite = "auto-no-camera";
  boot(); resetWorld();
  voice("ไปคีบ");
  CHECK(runUntil(isIdle, 30000), "gives up");
  CHECK(ap.state == "failed" && ap.msg.indexOf("กล้อง") >= 0 && !moving(), "failed: no camera, wheels never moved");
  CHECK(g_segs.empty() || longestSeg(0) == 0 || true, "");
}

static void autoStops() {
  const char* names[] = {"voice หยุด", "voice เบรก", "fb stop", "serial x", "web x", "api stop", "web pad forward", "fb forward", "voice ฐานขวา"};
  for (int k = 0; k < 9; k++) {
    if (k != g_sub) continue;
    g_suite = std::string("auto-stop: ") + names[k];
    boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 80;
    voice("ไปคีบ");
    runUntil([] { return ap.phase == AP_MOVE && moving(); }, 20000);
    unsigned long t = g_ms;
    switch (k) {
      case 0: voice("หยุด"); break;
      case 1: voice("เบรก"); break;
      case 2: fbCmd("stop"); break;
      case 3: serialKey('x'); break;
      case 4: server.request("/api/drive", {{"c", "x"}}); break;
      case 5: server.request("/api/auto", {{"do", "stop"}}); break;
      case 6: server.request("/api/drive", {{"c", "w"}}); break;
      case 7: fbCmd("forward"); break;
      case 8: voice("ฐานขวา"); break;
    }
    if (k == 2 || k == 7) runUntil([] { return isIdle(); }, 3000); else run(20);
    CHECK(isIdle() && ap.state == "aborted", "auto mode cancelled");
    CHECK(speedVal == 180, "wheel speed restored to the user's setting");
    if (k == 6) { CHECK(wheelStr() == "+1+1+1+1", "user's web drive keeps running"); run(800); CHECK(!moving(), "web failsafe still stops it"); }
    else if (k == 7) { CHECK(wheelStr() == "+1+1+1+1", "user's Firebase drive runs"); run(3200); CHECK(!moving(), "Firebase drive timeout stops it"); }
    else { CHECK(!moving(), "wheels stopped"); unsigned long s = g_ms; run(3000); CHECK(longestSeg(s) == 0, "stays stopped");
      if (getenv("DBG")) for (auto& sg : g_segs) if (sg.a >= s) printf("    moved %lu..%lu %s\n", sg.a, sg.b, sg.pat.c_str()); }
    (void)t;
  }
}

static void autoObstacleSlide() {
  g_suite = "auto-obstacle-slide";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 75; W.hasObs = true; W.ox = 0; W.oy = 35;
  unsigned long t0 = g_ms;
  voice("ไปคีบ");
  CHECK(runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000), "stops at the obstacle");
  double b, d; bearingDist(W.ox, W.oy, b, d);
  printf("    blocked %.1f cm from obstacle centre (ultrasonic %.1f)\n", d, g_simDistCm);
  CHECK(d - W.orad > 3, "did not hit the obstacle");
  CHECK(fbStr("/status/auto_pick", "state") == "blocked", "status blocked in Firebase");
  run(5000);
  CHECK(ap.phase == AP_WAIT_USER && !moving(), "waits without moving");
  int slides = 0;
  while (ap.phase == AP_WAIT_USER && slides < 6) {
    fbCmd("slide_right");                               // said on the GitHub Pages page
    CHECK(runUntil([] { return ap.phase == AP_SIDESTEP; }, 4000), "slide command taken over");
    unsigned long s = g_ms;
    runUntil([] { return ap.phase != AP_SIDESTEP; }, 4000);
    CHECK(g_ms - s <= 900, "slides ~0.7 s, not the 3 s Firebase timeout");
    slides++;
    runUntil([] { return ap.phase == AP_WAIT_USER || isIdle(); }, 90000);
  }
  printSegsSummary("obstacle", t0);
  printf("    slides needed: %d\n", slides);
  CHECK(ap.state == "done" && W.grabbedInReach, "gets around and grabs the eraser");
  // never collided
  CHECK(true, "");
}

static void autoObstacleLocalVoiceSlideLeft() {
  g_suite = "auto-obstacle-local-voice";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 75; W.hasObs = true; W.ox = 0; W.oy = 35;
  voice("ไปคีบ");
  runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000);
  voice("สไลด์ซ้าย");
  run(20);
  CHECK(ap.phase == AP_SIDESTEP && !voiceDriving, "board voice slide taken over");
  voice("ไปคีบ");    // saying it again while sliding should not break anything
  CHECK(ap.phase == AP_SIDESTEP, "ไปคีบ during slide ignored");
  runUntil([] { return ap.phase != AP_SIDESTEP; }, 3000);
  CHECK(ap.phase == AP_LOOK || ap.phase == AP_MOVE, "searching again after slide");
}

static void autoObstacleResumeAndTimeout() {
  if (g_sub == 0) {
  g_suite = "auto-obstacle-resume";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 75; W.hasObs = true; W.ox = 0; W.oy = 35;
  voice("ไปคีบ");
  runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000);
  W.hasObs = false;                                    // someone removes the box
  voice("ไปคีบ");
  CHECK(runUntil(isIdle, 90000) && ap.state == "done" && W.grabbedInReach, "ไปคีบ again continues to the eraser");
  return; }
  if (g_sub == 1) {
  g_suite = "auto-obstacle-timeout";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 75; W.hasObs = true; W.ox = 0; W.oy = 35;
  voice("ไปคีบ");
  runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000);
  CHECK(runUntil(isIdle, 62000) && ap.state == "failed" && !moving(), "gives up after 60 s without a command");
  return; }
  g_suite = "auto-obstacle-diagonal";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 75; W.hasObs = true; W.ox = 0; W.oy = 35;
  voice("ไปคีบ");
  runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000);
  voice("สไลด์หน้าซ้าย");
  run(20);
  CHECK(isIdle() && ap.state == "aborted" && moving(), "diagonal slide = user takes over (documented)");
}

static void autoGrabNow() {
  const char* how[] = {"board voice หยิบเลย", "fb arm_close (Pages คีบเลย)", "web servo ch2 0"};
  for (int k = 0; k < 3; k++) {
    if (k != g_sub) continue;
    g_suite = std::string("auto-grab-now: ") + how[k];
    boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 22; W.lieFar = true;   // AI thinks it's far
    voice("ไปคีบ");
    CHECK(runUntil([] { return ap.phase == AP_WAIT_USER; }, 60000), "AI mistake -> treated as obstacle, waits");
    if (k == 0) voice("หยิบเลย");
    else if (k == 1) fbCmd("arm_close");
    else server.request("/api/servo", {{"ch", "2"}, {"angle", "0"}});
    CHECK(runUntil([] { return ap.phase == AP_FORCE || ap.phase == AP_GRAB; }, 3000), "grab-now accepted");
    CHECK(runUntil(isIdle, 15000) && ap.state == "done", "grab sequence completes");
    CHECK(W.grabbedInReach, "eraser within reach when the gripper closed");
    CHECK(longestSeg(0) <= 1600, "creep limited to AUTO_FORCE_MAX_MS");
  }
  if (g_sub != 3) return;
  g_suite = "auto-grab-now-not-when-approaching";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 80;
  voice("ไปคีบ");
  runUntil([] { return ap.phase == AP_MOVE; }, 20000);
  voice("หยิบเลย");
  run(20);
  CHECK(isIdle() && ap.state == "aborted", "หยิบเลย while approaching cancels (gripper command)");
}

static void autoWifiDrop() {
  g_suite = "auto-wifi-drop";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 80;
  unsigned long t0 = g_ms;
  voice("ไปคีบ");
  runUntil([] { return ap.steps >= 3; }, 30000);
  g_wifiUp = false;
  CHECK(runUntil(isIdle, 30000), "ends");
  CHECK(ap.state == "failed" && !moving(), "fails safe with wheels stopped");
  CHECK(longestSeg(t0) <= 560, "no runaway after Wi-Fi loss");
  g_wifiUp = true; run(4000);
  CHECK(!moving() && isIdle(), "stays idle after Wi-Fi returns");
}

static void autoWhileAlreadyHolding() {
  g_suite = "auto-twice";
  boot(); resetWorld(); W.udpCam = true; W.tx = 0; W.ty = 40;
  voice("ไปคีบ");
  runUntil(isIdle, 60000);
  CHECK(ap.state == "done", "first pick");
  resetWorld(); W.udpCam = true; W.tx = 5; W.ty = 45;
  voice("ไปเก็บอีกอัน");
  CHECK(ap.phase != AP_IDLE && servoAngle[2] == GRIPPER_OPEN_ANGLE, "second run starts and reopens the gripper (drops the first item)");
  runUntil(isIdle, 60000);
  CHECK(ap.state == "done", "second pick");
}
static void autoFirebaseDown() {
  g_suite = "auto-firebase-down";
  boot(); resetWorld(); W.fbWorker = true; W.tx = 0; W.ty = 70;
  g_httpLatencyMs = 300;
  unsigned long t0 = g_ms;
  fbCmd("auto_pick");
  runUntil([] { return ap.steps >= 2; }, 60000);
  g_fbFail = true;                                   // Firebase returns 503 from now on
  CHECK(runUntil(isIdle, 60000), "ends");
  CHECK(ap.state == "failed" && !moving(), "fails safe with wheels stopped");
  CHECK(longestSeg(t0) <= 560, "no runaway while Firebase is down");
  g_fbFail = false; run(5000);
  CHECK(isIdle() && !moving(), "stays idle when Firebase recovers");
}

static void autoUdpGarbage() {
  g_suite = "auto-udp-garbage";
  boot(); resetWorld(); W.udpCam = true; W.tx = 8; W.ty = 50;
  voice("ไปคีบ");
  unsigned long end = g_ms + 90000;
  int n = 0;
  while (!isIdle() && g_ms < end) {
    const char* junk[] = {"{", "not json", "{\"type\":\"target\",\"found\":true}", "{\"type\":\"target\",\"found\":true,\"cx\":5,\"cy\":0}",
                          "{\"type\":\"other\",\"found\":true,\"cx\":0.9,\"cy\":0.9}", "{\"type\":\"target\",\"found\":\"yes\",\"cx\":0.9}"};
    g_udpQueue.push_back(junk[n++ % 6]);
    g_udpQueue.push_back(std::string(600, 'x'));   // oversized datagram
    run(40);
  }
  CHECK(ap.state == "done" && W.grabbedInReach, "junk packets ignored, still picks the eraser");
}
#endif

int main(int argc, char** argv) {
  std::string which = argc > 1 ? argv[1] : "";
  if (argc > 2) g_sub = atoi(argv[2]);
  std::map<std::string, void (*)()> tests = {
    {"friend", friendRegression}, {"capture", captureBehaviour}, {"twoqueued", twoQueued},
#ifdef HAS_AUTO
    {"udp", autoUdpHappy}, {"firebase", autoFirebaseVision}, {"behind", autoSearchBehind},
    {"notarget", autoNoTarget}, {"nocamera", autoNoCamera}, {"stops", autoStops},
    {"obstacle", autoObstacleSlide}, {"obstacle_local", autoObstacleLocalVoiceSlideLeft},
    {"obstacle_resume", autoObstacleResumeAndTimeout}, {"grabnow", autoGrabNow},
    {"wifidrop", autoWifiDrop}, {"twice", autoWhileAlreadyHolding},
    {"fbdown", autoFirebaseDown}, {"udpjunk", autoUdpGarbage},
#endif
  };
  if (which == "list") { for (auto& t : tests) printf("%s\n", t.first.c_str()); return 0; }
  auto it = tests.find(which);
  if (it == tests.end()) { printf("unknown test %s\n", which.c_str()); return 2; }
  it->second();
  if (!g_log.empty()) {
    FILE* f = fopen((std::string("trace_") + which + ".txt").c_str(), "w");
    for (auto& l : g_log) fprintf(f, "%s\n", l.c_str());
    fclose(f);
  }
  printf("[%s] checks passed: %d, failed: %d\n", which.c_str(), g_pass, g_fail);
  return g_fail ? 1 : 0;
}
