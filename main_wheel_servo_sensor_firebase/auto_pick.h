#pragma once
// =====================================================================
//   AUTO PICK: สั่งครั้งเดียว ("ไปคีบ") แล้วหุ่น หาเป้า -> หันเข้าหา -> เดินเข้าใกล้ -> คีบ -> ยกขึ้น เอง
// =====================================================================
// วิธีต่อเข้ากับ main_wheel_servo_sensor_firebase.ino ดู docs/auto-pick.md
// (ต้อง #include ไฟล์นี้ "หลัง" บรรทัด  #define V_GRIP 4  ในสเก็ตช์หลัก)
//
// แหล่งตำแหน่งเป้า (ใช้อันไหนก็ได้ อันแรกมีก่อนจะถูกใช้ก่อน):
//   1) UDP port 8765 จาก  python -m robot_pickup --position-only --target-ip <IP บอร์ด>
//      (เร็ว ~10 ภาพ/วินาที และใช้ pickup point ที่สอนไว้ด้วยปุ่ม P ได้)
//   2) Firebase /vision/result จาก vision_worker.py (ช้ากว่า แต่ใช้ระบบเดิมได้เลย)
//      หุ่นจะส่งคำสั่ง "capture" ไปที่ /commands/pending เองเพื่อขอภาพใหม่ทุกครั้งที่หยุดดู
//
// เจอสิ่งกีดขวาง (HC-SR04 < 20 cm แต่ YOLO บอกว่ายางลบยังอยู่ไกล = ของนั้นไม่ใช่เป้า):
//   หยุด -> รอผู้ใช้สั่ง "สไลด์ซ้าย" / "สไลด์ขวา" -> สไลด์ AUTO_SIDESTEP_MS -> หาเป้าใหม่
//   พูด "ไปคีบ" ซ้ำ = ไปต่อโดยไม่สไลด์, "หยุด" หรือคำสั่งอื่น = ยกเลิก
//   พูด "หยิบเลย" / "คีบเลย" (หรือคำสั่งปิดกริปเปอร์ใด ๆ) = ของตรงหน้าคือเป้า คืบเข้าไปแล้วคีบเลย
//
// ใช้ของที่ประกาศไว้ในสเก็ตช์หลักแล้ว: drive(), stopAll(), curDir[], speedVal, applyAll(),
// setServoAngle(), servoAngle[], servoEnabled[], servoLastCommandMs[], SERVO[], distCm,
// GRIPPER_OPEN_ANGLE, GRIPPER_CLOSE_ANGLE, ARM_UP_SIGN, webDriving

#include <WiFiUdp.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <time.h>
#include "auto_pick_logic.h"

// ของที่นิยามไว้ "ถัดลงไป" ในสเก็ตช์หลัก
extern bool wifiConnected;
extern bool voiceDriving;
extern String firebaseIdToken;
String firebaseBaseUrl();
bool firebaseEnsureAuth();
bool firebaseWrite(const String& path, const char* method, const String& body);
bool firebaseHttpRequest(const String& url, const char* method, const String& body,
                         String& response, int& statusCode, const char* contentType);

// ------------------------- ค่าที่ต้องจูนกับหุ่นจริง -------------------------
const int  AUTO_SPEED            = 150;    // ความเร็วล้อระหว่างโหมดอัตโนมัติ (0-255)
const bool AUTO_TURN_INVERT      = false;  // หมุนผิดทาง (เป้าอยู่ขวาแต่หุ่นหันซ้าย) ให้เป็น true
const int  AUTO_BASE_ANGLE       = 0;      // มุมฐานแขนตอนคีบ (หันตรงไปข้างหน้า)
const int  AUTO_ARM_CARRY_ANGLE  = 30 * ARM_UP_SIGN;    // แขนยกขึ้น (ตอนวิ่ง/หลังคีบ)
const int  AUTO_ARM_PICK_ANGLE   = -60 * ARM_UP_SIGN;   // แขนลงไปถึงพื้น
const int  AUTO_ARM_RAMP_DEG     = 3;      // ขยับแขนทีละกี่องศา (ให้นุ่ม ไม่กระแทก)
const unsigned long AUTO_ARM_RAMP_MS   = 30;
const unsigned long AUTO_GRAB_CREEP_MS = 0;   // เดินหน้าอีกนิดก่อนลดแขน (0 = ไม่เดิน)
const unsigned long AUTO_GRIP_MS       = 700; // รอกริปเปอร์ปิดให้สนิท
const unsigned long AUTO_SETTLE_MS     = 350; // หยุดรถแล้วรอให้นิ่งก่อนดูภาพ
const unsigned long AUTO_LOOK_TIMEOUT_MS = 5000; // รอภาพใหม่นานสุดต่อครั้ง
const int  AUTO_MAX_NO_FRAME     = 3;      // ไม่ได้ภาพติดกันกี่ครั้งแล้วยกเลิก
const int  AUTO_MAX_STEPS        = 80;     // ขยับรวมเกินนี้แล้วยังไม่ได้คีบ = ยกเลิก
const float AUTO_MIN_FRONT_CM    = 5.0f;   // เดินหน้าอยู่แล้วเจออะไรใกล้กว่านี้ หยุดทันที
const bool AUTO_REQUEST_CAPTURE  = true;   // ใช้ Firebase: ส่ง "capture" ขอภาพเอง
const unsigned long AUTO_VISION_POLL_MS = 300;
const uint16_t AUTO_UDP_PORT     = 8765;   // ตรงกับ robot_pickup --target-ip
// เจอสิ่งกีดขวาง: หยุดรอให้ผู้ใช้สั่ง "สไลด์ซ้าย" / "สไลด์ขวา" แล้วหุ่นสไลด์เองแค่ระยะนี้ แล้วหาเป้าใหม่
const unsigned long AUTO_SIDESTEP_MS  = 700;
const unsigned long AUTO_WAIT_USER_MS = 60000;  // รอคำสั่งนานสุดเท่านี้แล้วยกเลิก
// "หยิบเลย" ตอนรอ (AI อาจดูผิด ของตรงหน้าเป็นเป้าจริง): คืบเข้าไปจนถึงระยะคีบแล้วคีบเลย
const unsigned long AUTO_FORCE_MAX_MS = 1500;   // คืบเข้าไปนานสุดเท่านี้ แล้วคีบตรงนั้น

autopick::Tuning autoTuning;   // จุดเล็ง/ค่าคลาด/เวลาขยับ ดูใน auto_pick_logic.h

// ------------------------------ สถานะ ------------------------------
enum AutoPhase : uint8_t { AP_IDLE, AP_LOOK, AP_MOVE, AP_GRAB, AP_WAIT_USER, AP_SIDESTEP, AP_FORCE };

struct AutoVision {
  bool found = false;
  float cx = 0, cy = 0;
  bool hasAim = false;
  float aimCx = 0, aimCy = 0;
  unsigned long atMs = 0;
};

struct AutoPickState {
  AutoPhase phase = AP_IDLE;
  autopick::Memory mem;
  int expect[4] = {0, 0, 0, 0};  // ทิศล้อที่โหมดนี้สั่งไว้ (ถ้าไม่ตรง = มีคนสั่งรถเอง)
  int steps = 0;
  int noFrame = 0;
  int savedSpeed = 0;
  bool lookStarted = false;
  unsigned long lookReadyAt = 0, lookBeganMs = 0, lastVisionPollMs = 0;
  time_t lookEpoch = 0;
  bool captureSent = false;
  String lastVisionKey;
  autopick::Move move = autopick::Move::None;
  unsigned long moveUntil = 0;
  bool moveStartedClose = false;  // เริ่มเดินหน้าตอนของข้างหน้าอยู่ใกล้แล้ว (เป็นเป้าเอง)
  unsigned long waitSince = 0;
  unsigned long sidestepUntil = 0;
  int sidestepDir = 0;            // -1 = ซ้าย, +1 = ขวา
  unsigned long forceUntil = 0;
  int grabStep = 0;
  unsigned long grabAt = 0;
  bool gripped = false;
  String state = "idle";
  String msg = "";
  bool statusDirty = false;
};

AutoPickState ap;
void apStartLookAfter(unsigned long delayMs);   // นิยามไว้ด้านล่าง
bool apHolding[3] = {false, false, false};   // servo ที่โหมดนี้ค้าง PWM ไว้
int  apHoldAngle[3] = {0, 0, 0};

WiFiUDP apUdp;
bool apUdpOn = false;
AutoVision apUdpLast;
bool apUdpEver = false;

bool autoPickActive() { return ap.phase != AP_IDLE; }
// ใช้ใน loop(): ระหว่างล้อหมุนอย่าให้ Firebase (HTTPS ใช้เวลานาน) บล็อก ไม่งั้นรถวิ่งเกินระยะ
bool autoPickMovingNow() { return autoPickActive() && carIsMoving(); }

void apSetStatus(const char* state, const String& msg) {
  ap.state = state;
  ap.msg = msg;
  ap.statusDirty = true;
  Serial.printf("[AutoPick] %s %s\n", state, msg.c_str());
}

// ------------------------------ ล้อ ------------------------------
void apDrive(int fl, int fr, int rl, int rr) {
  ap.expect[0] = fl; ap.expect[1] = fr; ap.expect[2] = rl; ap.expect[3] = rr;
  drive(fl, fr, rl, rr);
}

void apStop() { apDrive(0, 0, 0, 0); }

void apDriveMove(autopick::Move m) {
  using autopick::Move;
  if (AUTO_TURN_INVERT) {
    if (m == Move::SpinLeft) m = Move::SpinRight;
    else if (m == Move::SpinRight) m = Move::SpinLeft;
  }
  switch (m) {   // แพทเทิร์นเดียวกับ runDriveCmd()
    case Move::SpinLeft:  apDrive(-1, +1, -1, +1); break;   // 'j'
    case Move::SpinRight: apDrive(+1, -1, +1, -1); break;   // 'l'
    case Move::Forward:   apDrive(+1, +1, +1, +1); break;   // 'w'
    case Move::Backward:  apDrive(-1, -1, -1, -1); break;   // 's'
    default:              apStop(); break;
  }
}

bool apUserTookWheels() {
  for (int i = 0; i < 4; i++) if (curDir[i] != ap.expect[i]) return true;
  return false;
}

// ------------------------------ servo ค้างตำแหน่ง ------------------------------
void apHold(int i, int angle) {
  setServoAngle(i, angle);
  apHoldAngle[i] = servoAngle[i];   // setServoAngle จำกัดมุมให้อยู่ในช่วงแล้ว
  apHolding[i] = true;
}

void apReleaseHolds() {
  for (int i = 0; i < 3; i++) apHolding[i] = false;   // updateServoOutputs จะปิด PWM เอง
}

// คืน bitmask ของ servo ที่ค้างไว้แต่มีคนสั่งไปมุมอื่น (bit 0 = ฐาน, 1 = แขน, 2 = กริปเปอร์)
int apMaintainHolds() {
  int userMoved = 0;
  for (int i = 0; i < 3; i++) {
    if (!apHolding[i]) continue;
    if (servoAngle[i] != apHoldAngle[i]) {   // ผู้ใช้สั่งเอง เช่น พูด "เปิด"
      apHolding[i] = false;
      userMoved |= 1 << i;
      continue;
    }
    if (!servoEnabled[i]) setServoAngle(i, apHoldAngle[i]);
    servoLastCommandMs[i] = millis();   // กันไม่ให้ updateServoOutputs ปิด PWM
  }
  return userMoved;
}

// ------------------------------ จบงาน ------------------------------
void apFinish(const char* state, const String& msg) {
  apStop();
  speedVal = ap.savedSpeed;
  applyAll();
  if (!ap.gripped) apReleaseHolds();      // ยังไม่ได้คีบอะไร ไม่ต้องค้าง servo
  else apHolding[0] = false;              // คีบแล้ว: ค้างแขน+กริปเปอร์ไว้ ปล่อยฐาน
  ap.phase = AP_IDLE;
  apSetStatus(state, msg);
}

void autoPickAbort(const char* why) {
  if (!autoPickActive()) return;
  apFinish("aborted", String("ยกเลิก: ") + why);
}

void autoPickStart(const char* source) {
  if (ap.phase == AP_WAIT_USER) {   // สั่ง "ไปคีบ" ซ้ำตอนรอ = ไปต่อโดยไม่สไลด์ (เช่น ยกของที่ขวางออกแล้ว)
    apSetStatus("searching", String("ไปต่อจาก ") + source);
    apStartLookAfter(0);
    return;
  }
  if (autoPickActive()) {
    Serial.println("[AutoPick] กำลังทำงานอยู่แล้ว");
    return;
  }
  webDriving = false;     // กัน watchdog เดิมมาหยุดรถกลางทาง
  voiceDriving = false;
  stopAll();
  ap = AutoPickState();
  ap.savedSpeed = speedVal;
  speedVal = AUTO_SPEED;
  applyAll();

  // เตรียมแขน: ยกขึ้น กริปเปอร์เปิด ฐานตรง
  apHold(0, AUTO_BASE_ANGLE);
  apHold(1, AUTO_ARM_CARRY_ANGLE);
  apHold(2, GRIPPER_OPEN_ANGLE);

  ap.phase = AP_LOOK;
  ap.lookReadyAt = millis() + 800;   // รอแขนขยับเสร็จก่อนดูภาพ
  apSetStatus("searching", String("เริ่มจาก ") + source);
}

// ------------------------------ ตำแหน่งเป้า: UDP ------------------------------
void apUdpPoll() {
  const bool up = wifiConnected && WiFi.status() == WL_CONNECTED;
  if (up && !apUdpOn) {
    apUdpOn = apUdp.begin(AUTO_UDP_PORT);
  } else if (!up && apUdpOn) {
    apUdp.stop();
    apUdpOn = false;
  }
  if (!apUdpOn) return;

  for (int n = 0; n < 4; n++) {
    const int size = apUdp.parsePacket();
    if (size <= 0) break;
    char buf[512];
    const int len = apUdp.read(buf, sizeof(buf) - 1);
    while (apUdp.available() > 0) apUdp.read();   // ทิ้งส่วนเกิน
    if (len <= 0 || len != size) continue;
    buf[len] = '\0';

    JsonDocument d;
    if (deserializeJson(d, buf) || strcmp(d["type"] | "", "target") != 0) continue;
    AutoVision v;
    v.found = d["found"] | false;
    if (v.found) {
      if (!d["cx"].is<float>() || !d["cy"].is<float>()) continue;
      v.cx = d["cx"].as<float>();
      v.cy = d["cy"].as<float>();
      if (fabsf(v.cx) > 1.0f || fabsf(v.cy) > 1.0f) continue;
      if (d["pickup_cx"].is<float>() && d["pickup_cy"].is<float>()) {
        v.hasAim = true;
        v.aimCx = d["pickup_cx"].as<float>();
        v.aimCy = d["pickup_cy"].as<float>();
      }
    }
    v.atMs = millis();
    apUdpLast = v;
    apUdpEver = true;
  }
}

bool apUdpAlive() { return apUdpEver && millis() - apUdpLast.atMs < 1500; }

// ------------------------------ ตำแหน่งเป้า: Firebase ------------------------------
void apRequestCapture() {
  time_t now = time(nullptr);
  if (now < 1700000000) return;
  JsonDocument d;
  d["action"] = "capture";
  d["text"] = "robot_auto_pick";
  d["source"] = "robot";
  d["ts"] = (long long)now;
  String body;
  serializeJson(d, body);
  firebaseWrite("/commands/pending", "POST", body);
}

// อ่าน /vision/result: คืน true เมื่อได้ผลจากภาพที่ถ่าย "หลัง" หุ่นหยุดนิ่งแล้ว
bool apPollFirebaseVision(AutoVision& out) {
  if (!wifiConnected || WiFi.status() != WL_CONNECTED || !firebaseEnsureAuth()) return false;
  String url = firebaseBaseUrl() + "/vision/result.json?auth=" + firebaseIdToken;
  String resp;
  int code = 0;
  if (!firebaseHttpRequest(url, "GET", "", resp, code, "application/json") || code != 200) return false;

  JsonDocument d;
  if (deserializeJson(d, resp) || !d.is<JsonObject>()) return false;
  String key = d["src_key"] | "";
  if (!key.length() || key == ap.lastVisionKey) return false;
  ap.lastVisionKey = key;

  long long srcTs = d["src_ts"] | 0LL;
  if (ap.lookEpoch > 1700000000 && srcTs > 0 && srcTs < (long long)ap.lookEpoch - 1) {
    return false;   // ภาพเก่า (ถ่ายตอนหุ่นยังขยับ)
  }
  out = AutoVision();
  out.found = d["found"] | false;
  if (out.found) {
    out.cx = d["cx"] | 0.0f;
    out.cy = d["cy"] | 0.0f;
  }
  out.atMs = millis();
  return true;
}

// ------------------------------ ขั้นตอนหลัก ------------------------------
void apStartLookAfter(unsigned long delayMs) {
  ap.phase = AP_LOOK;
  ap.lookStarted = false;
  ap.lookReadyAt = millis() + delayMs;
}

const char* apMoveName(autopick::Move m) {
  switch (m) {
    case autopick::Move::SpinLeft:  return "หมุนซ้าย";
    case autopick::Move::SpinRight: return "หมุนขวา";
    case autopick::Move::Forward:   return "เดินหน้า";
    case autopick::Move::Backward:  return "ถอย";
    default:                        return "-";
  }
}

void apLook() {
  const unsigned long now = millis();
  if ((long)(now - ap.lookReadyAt) < 0) return;
  if (!ap.lookStarted) {
    ap.lookStarted = true;
    ap.lookBeganMs = now;
    ap.lookEpoch = time(nullptr);
    ap.captureSent = false;
  }

  AutoVision v;
  bool got = false;
  if (apUdpAlive()) {
    if ((long)(apUdpLast.atMs - ap.lookBeganMs) >= 0) {
      v = apUdpLast;
      got = true;
    }
  } else {
    if (AUTO_REQUEST_CAPTURE && !ap.captureSent) {
      apRequestCapture();
      ap.captureSent = true;
    }
    if (millis() - ap.lastVisionPollMs >= AUTO_VISION_POLL_MS) {
      ap.lastVisionPollMs = millis();
      got = apPollFirebaseVision(v);
    }
  }

  if (!got) {
    if (millis() - ap.lookBeganMs > AUTO_LOOK_TIMEOUT_MS) {
      if (++ap.noFrame >= AUTO_MAX_NO_FRAME) {
        apFinish("failed", "ไม่ได้รับภาพจากกล้อง (เปิด robot_pickup หรือ vision_worker.py หรือยัง?)");
      } else {
        apStartLookAfter(0);   // ขอภาพใหม่
      }
    }
    return;
  }
  ap.noFrame = 0;

  autopick::Observation o;
  o.found = v.found;
  o.cx = v.cx;
  o.cy = v.cy;
  o.hasAim = v.hasAim;
  o.aimCx = v.aimCx;
  o.aimCy = v.aimCy;
  o.distCm = distCm;
  const autopick::Decision dec = autopick::decide(o, ap.mem, autoTuning);

  switch (dec.action) {
    case autopick::Action::DoMove:
      if (++ap.steps > AUTO_MAX_STEPS) {
        apFinish("failed", "ขยับนานเกินไปแล้วยังไม่ถึงเป้า");
        return;
      }
      Serial.printf("[AutoPick] %s cx=%.2f cy=%.2f dist=%.1f -> %s %d ms\n", dec.reason,
                    v.cx, v.cy, distCm, apMoveName(dec.move), dec.pulseMs);
      if (ap.state != (v.found ? "approaching" : "searching")) {
        apSetStatus(v.found ? "approaching" : "searching", dec.reason);
      }
      ap.move = dec.move;
      ap.moveUntil = millis() + dec.pulseMs;
      ap.moveStartedClose = !isnan(distCm) && distCm > 0 && distCm < autoTuning.obstacleCm;
      ap.phase = AP_MOVE;
      apDriveMove(dec.move);
      break;
    case autopick::Action::Blocked:
      apStop();
      ap.phase = AP_WAIT_USER;
      ap.waitSince = millis();
      Serial.printf("[AutoPick] obstacle %.1f cm, เป้า cx=%.2f cy=%.2f\n", distCm, v.cx, v.cy);
      apSetStatus("blocked", "เจอสิ่งกีดขวาง รอคำสั่ง สไลด์ซ้าย / สไลด์ขวา / หยิบเลย (หรือ หยุด)");
      break;
    case autopick::Action::LookAgain:
      apStartLookAfter(0);
      break;
    case autopick::Action::Grab:
      apSetStatus("grabbing", dec.reason);
      ap.phase = AP_GRAB;
      ap.grabStep = 0;
      ap.grabAt = millis();
      break;
    case autopick::Action::Fail:
      apFinish("failed", "หมุนหาแล้วไม่เจอเป้า");
      break;
  }
}

void apMoveStep() {
  const bool timeUp = (long)(millis() - ap.moveUntil) >= 0;
  const bool fwd = ap.move == autopick::Move::Forward;
  const bool valid = !isnan(distCm) && distCm > 0;
  // หยุดทันทีถ้าใกล้มาก หรือถ้าเพิ่งเจอของใกล้ระหว่างทาง (ให้ apLook ตัดสินว่าเป็นเป้าหรือสิ่งกีดขวาง)
  const bool blocked = fwd && valid &&
                       (distCm < AUTO_MIN_FRONT_CM ||
                        (!ap.moveStartedClose && distCm < autoTuning.obstacleCm));
  if (timeUp || blocked) {
    apStop();
    apStartLookAfter(AUTO_SETTLE_MS);
  }
}

// ขยับแขนทีละนิดไปที่ target คืน true เมื่อถึงแล้ว
bool apRampArm(int target) {
  target = constrain(target, SERVO[1].minAngle, SERVO[1].maxAngle);
  int cur = servoAngle[1];
  if (cur == target) return true;
  int next = cur + constrain(target - cur, -AUTO_ARM_RAMP_DEG, AUTO_ARM_RAMP_DEG);
  apHold(1, next);
  ap.grabAt = millis() + AUTO_ARM_RAMP_MS;
  return false;
}

void apGrabStep() {
  if ((long)(millis() - ap.grabAt) < 0) return;
  switch (ap.grabStep) {
    case 0:   // หยุด เปิดกริปเปอร์ ฐานตรง
      apStop();
      apHold(0, AUTO_BASE_ANGLE);
      apHold(2, GRIPPER_OPEN_ANGLE);
      ap.grabAt = millis() + 400;
      ap.grabStep = 1;
      break;
    case 1:   // (ถ้าตั้งไว้) คืบไปข้างหน้าอีกนิด
      if (AUTO_GRAB_CREEP_MS > 0) {
        apDriveMove(autopick::Move::Forward);
        ap.grabAt = millis() + AUTO_GRAB_CREEP_MS;
      }
      ap.grabStep = 2;
      break;
    case 2:   // ลดแขนลง
      apStop();
      if (apRampArm(AUTO_ARM_PICK_ANGLE)) {
        ap.grabAt = millis() + 300;
        ap.grabStep = 3;
      }
      break;
    case 3:   // คีบ
      apHold(2, GRIPPER_CLOSE_ANGLE);
      ap.gripped = true;
      ap.grabAt = millis() + AUTO_GRIP_MS;
      ap.grabStep = 4;
      break;
    case 4:   // ยกขึ้น
      if (apRampArm(AUTO_ARM_CARRY_ANGLE)) ap.grabStep = 5;
      break;
    default:
      apFinish("done", "คีบเสร็จแล้ว (พูด \"เปิด\" หรือ \"ปล่อย\" เพื่อวางของ)");
      break;
  }
}

// แพทเทิร์นล้อของ "สไลด์ซ้าย" ('a') / "สไลด์ขวา" ('d') ใน runDriveCmd(): คืน -1 / +1 / 0
int apSlidePattern() {
  if (curDir[0] == -1 && curDir[1] == +1 && curDir[2] == +1 && curDir[3] == -1) return -1;
  if (curDir[0] == +1 && curDir[1] == -1 && curDir[2] == -1 && curDir[3] == +1) return +1;
  return 0;
}

// ผู้ใช้สั่งสไลด์ตอนหุ่นรออยู่: รับช่วงต่อ ให้สไลด์แค่ AUTO_SIDESTEP_MS แล้วหาเป้าต่อ
void apBeginSidestep(int dir) {
  voiceDriving = false;   // ไม่ให้ watchdog เดิม (3 วินาที) มาคุมแทน
  webDriving = false;
  for (int i = 0; i < 4; i++) ap.expect[i] = curDir[i];
  ap.sidestepDir = dir;
  ap.sidestepUntil = millis() + AUTO_SIDESTEP_MS;
  ap.phase = AP_SIDESTEP;
  apSetStatus("sidestep", dir < 0 ? "สไลด์ซ้าย หลบสิ่งกีดขวาง" : "สไลด์ขวา หลบสิ่งกีดขวาง");
}

void apSidestepStep() {
  if ((long)(millis() - ap.sidestepUntil) < 0) return;
  apStop();
  // หาเป้าใหม่ตั้งแต่ต้น: สไลด์ไปซ้าย เป้ามักอยู่ทางขวา (และกลับกัน) จึงหมุนหาไปทางนั้นก่อน
  ap.mem = autopick::Memory();
  ap.mem.lastSeenCx = ap.sidestepDir < 0 ? 1.0f : -1.0f;
  ap.noFrame = 0;
  apSetStatus("searching", "สไลด์แล้ว หาเป้าใหม่");
  apStartLookAfter(AUTO_SETTLE_MS);
}

void apWaitUserStep() {
  if (millis() - ap.waitSince >= AUTO_WAIT_USER_MS) {
    apFinish("failed", "รอคำสั่งหลบสิ่งกีดขวางนานเกินไป");
  }
}

// ผู้ใช้ยืนยันว่าของตรงหน้าคือเป้า: เปิดกริปเปอร์ คืบเข้าไปจนถึงระยะคีบ แล้วคีบ
void apBeginForceGrab() {
  apHold(2, GRIPPER_OPEN_ANGLE);   // ผู้ใช้เพิ่งสั่งปิดกริปเปอร์ เปิดกลับก่อนคีบจริง
  const bool inRange = autoTuning.grabDistCm <= 0 ||
                       (!isnan(distCm) && distCm > 0 && distCm <= autoTuning.grabDistCm);
  apSetStatus("grab_now", "ผู้ใช้สั่งหยิบเลย");
  if (inRange) {
    ap.phase = AP_GRAB;
    ap.grabStep = 0;
    ap.grabAt = millis() + 300;   // รอกริปเปอร์เปิด
    return;
  }
  ap.phase = AP_FORCE;
  ap.forceUntil = millis() + AUTO_FORCE_MAX_MS;
  apDriveMove(autopick::Move::Forward);
}

void apForceStep() {
  const bool valid = !isnan(distCm) && distCm > 0;
  const bool reached = valid && (distCm <= autoTuning.grabDistCm || distCm < AUTO_MIN_FRONT_CM);
  if (reached || (long)(millis() - ap.forceUntil) >= 0) {
    apStop();
    ap.phase = AP_GRAB;
    ap.grabStep = 0;
    ap.grabAt = millis();
  }
}

void apFlushStatus() {
  if (!ap.statusDirty || carIsMoving()) return;
  if (!wifiConnected || WiFi.status() != WL_CONNECTED) return;
  time_t now = time(nullptr);
  if (now < 1700000000) return;
  ap.statusDirty = false;
  JsonDocument d;
  d["state"] = ap.state;
  d["msg"] = ap.msg;
  d["active"] = autoPickActive();
  d["steps"] = ap.steps;
  d["ts"] = (long long)now;
  String body;
  serializeJson(d, body);
  firebaseWrite("/status/auto_pick", "PUT", body);
}

// เรียกทุกรอบใน loop()
void autoPickLoop() {
  apUdpPoll();
  const int servoTaken = apMaintainHolds();

  if (autoPickActive()) {
    const int slide = apSlidePattern();
    // โค้ดเดิมตั้ง webDriving (ปุ่มเว็บ) / voiceDriving (เสียง, Firebase) ทุกครั้งที่ผู้ใช้สั่งขับ
    // ใช้จับกรณีผู้ใช้สั่งทิศเดียวกับที่หุ่นกำลังวิ่งอยู่ (ล้อไม่เปลี่ยน แต่ผู้ใช้สั่งแล้ว)
    const bool userDrove = apUserTookWheels() || webDriving || voiceDriving;
    if (ap.phase == AP_WAIT_USER && userDrove && slide != 0) {
      apBeginSidestep(slide);
    } else if (userDrove) {
      // มีคนสั่งรถเอง (ปุ่มเว็บ/เสียง/Serial): ยกเลิก แต่ไม่หยุดคำสั่งของผู้ใช้
      for (int i = 0; i < 4; i++) ap.expect[i] = curDir[i];
      speedVal = ap.savedSpeed;
      applyAll();
      if (!ap.gripped) apReleaseHolds();
      ap.phase = AP_IDLE;
      apSetStatus("aborted", "ยกเลิก: ผู้ใช้สั่งรถเอง");
    } else if (ap.phase == AP_WAIT_USER && servoTaken == (1 << 2) &&
               servoAngle[2] == constrain(GRIPPER_CLOSE_ANGLE, SERVO[2].minAngle, SERVO[2].maxAngle)) {
      // ตอนรอ ผู้ใช้สั่งปิดกริปเปอร์ ("หยิบเลย", "คีบเลย", "หยิบ", ปุ่ม ปิด) = ของตรงหน้าคือเป้า AI ดูผิด
      apBeginForceGrab();
    } else if (servoTaken) {
      autoPickAbort("ผู้ใช้สั่งแขนเอง");
    } else {
      switch (ap.phase) {
        case AP_LOOK: apLook(); break;
        case AP_MOVE: apMoveStep(); break;
        case AP_GRAB: apGrabStep(); break;
        case AP_WAIT_USER: apWaitUserStep(); break;
        case AP_SIDESTEP: apSidestepStep(); break;
        case AP_FORCE: apForceStep(); break;
        default: break;
      }
    }
  }
  apFlushStatus();
}

// ------------------------------ ทริกเกอร์ ------------------------------
// text ต้องผ่านการ toLowerCase + ตัดช่องว่างแล้ว (ตามที่ voiceHandle ทำ)
bool autoPickWanted(const String& text) {
  static const char* const WORDS[] = {
    "ไปคีบ", "ไปหยิบ", "ไปจับ", "ไปเก็บ", "คีบอัตโนมัติ", "อัตโนมัติ",
    "ยางลบ",   // "เก็บยางลบ", "หยิบยางลบ", "เอายางลบมา" ฯลฯ
    "autopick", "pickup", "fetch",
  };
  for (const char* w : WORDS) if (text.indexOf(w) >= 0) return true;
  return false;
}

String autoPickStatusJson() {
  JsonDocument d;
  d["active"] = autoPickActive();
  d["state"] = ap.state;
  d["msg"] = ap.msg;
  d["steps"] = ap.steps;
  d["udp"] = apUdpAlive();
  if (apUdpAlive() && apUdpLast.found) {
    d["cx"] = apUdpLast.cx;
    d["cy"] = apUdpLast.cy;
  }
  String out;
  serializeJson(d, out);
  return out;
}

// /api/auto            -> สถานะ
// /api/auto?do=start   -> เริ่ม
// /api/auto?do=stop    -> ยกเลิก
void autoPickHttp(WebServer& srv) {
  const String act = srv.arg("do");
  if (act == "start") autoPickStart("เว็บ");
  else if (act == "stop") autoPickAbort("กดยกเลิกบนเว็บ");
  srv.send(200, "application/json", autoPickStatusJson());
}
