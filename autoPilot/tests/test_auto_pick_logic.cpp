// Host test for main_wheel_servo_sensor_firebase/auto_pick_logic.h
// Build: g++ -std=c++17 -I main_wheel_servo_sensor_firebase autoPilot/tests/test_auto_pick_logic.cpp
#include <cstdio>
#include <cstring>

#include "auto_pick_logic.h"

using namespace autopick;

static int failures = 0;

#define CHECK(cond)                                                  \
  do {                                                               \
    if (!(cond)) {                                                   \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
      failures++;                                                    \
    }                                                                \
  } while (0)

static Observation seen(float cx, float cy, float dist = NAN) {
  Observation o;
  o.found = true;
  o.cx = cx;
  o.cy = cy;
  o.distCm = dist;
  return o;
}

int main() {
  const Tuning t;

  {  // target to the right -> spin right, pulse clamped to the turn limits
    Memory m;
    Decision d = decide(seen(0.5f, 0.0f), m, t);
    CHECK(d.action == Action::DoMove && d.move == Move::SpinRight);
    CHECK(d.pulseMs >= t.minPulseMs && d.pulseMs <= t.maxTurnMs);
    d = decide(seen(-1.0f, 0.0f), m, t);
    CHECK(d.move == Move::SpinLeft && d.pulseMs == t.maxTurnMs);
  }

  {  // centred but far -> forward
    Memory m;
    Decision d = decide(seen(0.02f, -0.4f), m, t);
    CHECK(d.action == Action::DoMove && d.move == Move::Forward);
    CHECK(d.pulseMs <= t.maxFwdMs && d.pulseMs >= t.minPulseMs);
  }

  {  // centred at the aim point -> grab
    Memory m;
    Decision d = decide(seen(0.0f, t.aimCy), m, t);
    CHECK(d.action == Action::Grab);
    CHECK(std::strcmp(d.reason, "in_range") == 0);
  }

  {  // target nearly in range and the ultrasonic confirms -> grab
    Memory m;
    Decision d = decide(seen(0.0f, t.aimCy - 0.15f, 6.0f), m, t);
    CHECK(d.action == Action::Grab);
    CHECK(std::strcmp(d.reason, "in_range_ultrasonic") == 0);
    // a bad (zero) reading must not trigger anything
    d = decide(seen(0.0f, -0.5f, 0.0f), m, t);
    CHECK(d.move == Move::Forward);
  }

  {  // something close ahead while the eraser is still far in the image -> obstacle
    Memory m;
    Decision d = decide(seen(0.0f, -0.5f, 15.0f), m, t);
    CHECK(d.action == Action::Blocked);
    d = decide(seen(0.0f, -0.5f, 6.0f), m, t);   // even inside grab distance
    CHECK(d.action == Action::Blocked);
    // nothing close -> keep approaching
    d = decide(seen(0.0f, -0.5f, 80.0f), m, t);
    CHECK(d.move == Move::Forward);
    // the close thing is probably the eraser itself -> keep approaching
    d = decide(seen(0.0f, t.aimCy - 0.15f, 15.0f), m, t);
    CHECK(d.move == Move::Forward);
  }

  {  // obstacle check can be switched off
    Memory m;
    Tuning off = t;
    off.obstacleCm = 0.0f;
    CHECK(decide(seen(0.0f, -0.5f, 15.0f), m, off).move == Move::Forward);
  }

  {  // turning in place and searching are never blocked
    Memory m;
    CHECK(decide(seen(0.5f, -0.5f, 10.0f), m, t).move == Move::SpinRight);
    Memory m2;
    Observation none;
    none.distCm = 10.0f;
    CHECK(decide(none, m2, t).move == Move::SpinLeft);
  }

  {  // alignment comes before range: close but off to the side -> turn first
    Memory m;
    Decision d = decide(seen(0.3f, t.aimCy, 5.0f), m, t);
    CHECK(d.move == Move::SpinRight);
  }

  {  // far below the aim point -> back up
    Memory m;
    Decision d = decide(seen(0.0f, 0.95f), m, t);
    CHECK(d.move == Move::Backward);
  }

  {  // taught pickup point overrides the default aim
    Memory m;
    Observation o = seen(0.30f, 0.40f);
    o.hasAim = true;
    o.aimCx = 0.30f;
    o.aimCy = 0.40f;
    CHECK(decide(o, m, t).action == Action::Grab);
    o.cx = 0.10f;  // the same image position is now left of the aim
    CHECK(decide(o, m, t).move == Move::SpinLeft);
  }

  {  // never seen -> search left, then give up after maxSearchSteps
    Memory m;
    Observation none;
    for (int i = 0; i < t.maxSearchSteps; i++) {
      Decision d = decide(none, m, t);
      CHECK(d.action == Action::DoMove && d.move == Move::SpinLeft);
    }
    CHECK(decide(none, m, t).action == Action::Fail);
  }

  {  // lost after being seen on the right -> recheck without moving, then search right
    Memory m;
    decide(seen(0.6f, 0.0f), m, t);
    Observation none;
    for (int i = 0; i < t.maxLostRechecks; i++) {
      CHECK(decide(none, m, t).action == Action::LookAgain);
    }
    Decision d = decide(none, m, t);
    CHECK(d.action == Action::DoMove && d.move == Move::SpinRight);
    // seeing it again resets the counters
    decide(seen(0.0f, -0.3f), m, t);
    CHECK(m.searchSteps == 0 && m.lostCount == 0);
  }

  if (failures) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("auto_pick_logic: all checks passed\n");
  return 0;
}
