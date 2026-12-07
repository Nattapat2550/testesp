#pragma once
// ตรรกะตัดสินใจของโหมด "สั่งครั้งเดียวแล้วไปคีบเอง" (auto pick)
// ไฟล์นี้เป็น C++ ล้วน ไม่ใช้ Arduino API จึงทดสอบบนคอมได้ (ดู tests/test_auto_pick_logic.cpp)
//
// หุ่นทำงานแบบ "ขยับสั้น ๆ -> หยุด -> ดูภาพใหม่ -> ตัดสินใจ" วนไปเรื่อย ๆ
// ทำให้ใช้ได้แม้ภาพจากกล้องจะช้า (ผ่าน Firebase) หรือเร็ว (UDP จาก robot_pickup)
//
// พิกัดภาพ: cx, cy อยู่ในช่วง -1..1, (0,0) = กลางภาพ, x บวก = ขวา, y บวก = ลง
// กล้องติดบนตัวหุ่นหันไปข้างหน้า วัตถุบนพื้นยิ่งใกล้ยิ่งอยู่ต่ำในภาพ (cy มากขึ้น)

#include <math.h>

namespace autopick {

struct Tuning {
  float aimCx = 0.0f;
  float aimCy = 0.55f;
  float tolX = 0.08f;        // คลาดซ้าย-ขวาได้เท่านี้ถือว่าตรงแล้ว
  float tolY = 0.06f;        // ห่างจากจุดเล็งในแนวตั้งได้เท่านี้ถือว่าถึงแล้ว
  float tooCloseY = 0.20f;   // เลยจุดเล็งลงไปเกินนี้ = ใกล้เกิน ให้ถอยนิดหนึ่ง
  float grabDistCm = 9.0f;   // HC-SR04 วัดได้ใกล้กว่านี้ ถือว่าถึงระยะคีบ (0 = ไม่ใช้)
  // สิ่งกีดขวาง: HC-SR04 เจอของใกล้กว่า obstacleCm แต่ YOLO บอกว่าเป้า (ยางลบ) ไม่ได้อยู่ใกล้
  // = ของที่ขวางอยู่ไม่ใช่เป้า ให้หยุดรอคำสั่ง (0 = ปิด)
  float obstacleCm = 20.0f;  // ค่าเดียวกับ OBSTACLE_CM ในสเก็ตช์หลัก
  float nearY = 0.25f;       // เป้าอยู่ห่างจากจุดเล็งไม่เกินนี้ (แนวตั้ง) = ของที่ใกล้น่าจะเป็นเป้าเอง
  int turnMsPerUnit = 600;   // เวลาหมุนตัว (ms) ต่อความคลาด 1.0
  int fwdMsPerUnit = 900;    // เวลาเดินหน้า/ถอย (ms) ต่อความคลาด 1.0
  int minPulseMs = 80;
  int maxTurnMs = 350;
  int maxFwdMs = 500;
  int searchPulseMs = 250;   // หมุนหาเป้าครั้งละเท่านี้
  int maxSearchSteps = 16;   // หมุนหาเกินนี้แล้วยังไม่เจอ = ยกเลิก
  int maxLostRechecks = 2;   // เคยเห็นแล้วหายไป ให้ดูซ้ำโดยไม่ขยับก่อนกี่ครั้ง
};

enum class Move { None, SpinLeft, SpinRight, Forward, Backward };
enum class Action { DoMove, LookAgain, Grab, Fail, Blocked };

struct Observation {
  bool found = false;
  float cx = 0.0f;
  float cy = 0.0f;
  bool hasAim = false;       // มี pickup point ที่สอนไว้ (จาก robot_pickup) หรือไม่
  float aimCx = 0.0f;
  float aimCy = 0.0f;
  float distCm = NAN;        // NAN = ไม่มีค่า
};

struct Memory {
  int searchSteps = 0;
  int lostCount = 0;
  bool everSeen = false;
  float lastSeenCx = 0.0f;
};

struct Decision {
  Action action;
  Move move;
  int pulseMs;
  const char* reason;
};

inline int clampPulse(float ms, int lo, int hi) {
  if (!(ms > lo)) return lo;
  if (ms > hi) return hi;
  return (int)ms;
}

inline Decision decide(const Observation& o, Memory& m, const Tuning& t) {
  if (!o.found) {
    if (m.everSeen && m.lostCount < t.maxLostRechecks) {
      m.lostCount++;
      return {Action::LookAgain, Move::None, 0, "lost_recheck"};
    }
    if (m.searchSteps >= t.maxSearchSteps) {
      return {Action::Fail, Move::None, 0, "not_found"};
    }
    m.searchSteps++;
    // หมุนไปทางที่เห็นเป้าครั้งล่าสุด (ยังไม่เคยเห็น = หมุนซ้าย)
    // หมุนอยู่กับที่ไม่ชนอะไร จึงไม่ต้องเช็กสิ่งกีดขวางตอนหา
    const Move dir = m.lastSeenCx > 0.0f ? Move::SpinRight : Move::SpinLeft;
    return {Action::DoMove, dir, t.searchPulseMs, "search"};
  }

  m.everSeen = true;
  m.lostCount = 0;
  m.searchSteps = 0;
  m.lastSeenCx = o.cx;

  const float ax = o.hasAim ? o.aimCx : t.aimCx;
  const float ay = o.hasAim ? o.aimCy : t.aimCy;
  const float ex = o.cx - ax;
  const float ey = o.cy - ay;
  const bool distValid = isfinite(o.distCm) && o.distCm > 0.0f;
  const bool distClose = t.grabDistCm > 0.0f && distValid && o.distCm <= t.grabDistCm;
  const bool somethingClose = t.obstacleCm > 0.0f && distValid && o.distCm < t.obstacleCm;

  if (fabsf(ex) > t.tolX) {
    const int ms = clampPulse(fabsf(ex) * t.turnMsPerUnit, t.minPulseMs, t.maxTurnMs);
    return {Action::DoMove, ex > 0.0f ? Move::SpinRight : Move::SpinLeft, ms, "align"};
  }
  if (ey > t.tooCloseY) {
    const int ms = clampPulse(ey * t.fwdMsPerUnit, t.minPulseMs, t.maxFwdMs);
    return {Action::DoMove, Move::Backward, ms, "too_close"};
  }
  if (ey >= -t.tolY) {
    return {Action::Grab, Move::None, 0, "in_range"};
  }
  // ข้างหน้ามีของใกล้ แต่ในภาพเป้ายังอยู่ไกล -> ของนั้นไม่ใช่เป้า
  if (somethingClose && ey < -t.nearY) {
    return {Action::Blocked, Move::None, 0, "obstacle"};
  }
  if (distClose) {
    return {Action::Grab, Move::None, 0, "in_range_ultrasonic"};
  }
  const int ms = clampPulse(-ey * t.fwdMsPerUnit, t.minPulseMs, t.maxFwdMs);
  return {Action::DoMove, Move::Forward, ms, "approach"};
}

}
