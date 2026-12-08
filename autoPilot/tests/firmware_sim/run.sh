#!/bin/bash
# Firmware simulation tests: runs the real main_wheel_servo_sensor_firebase.ino on a PC
# with simulated hardware, Wi-Fi, Firebase, camera and a small model of the field.
#   1) friend's existing commands: compares this branch against `main` (must be identical)
#   2) auto pick / obstacle / grab-now scenarios
# Needs: g++ (C++17), python3, git.  Usage: autoPilot/tests/firmware_sim/run.sh
set -e
# what the friend's commands are compared against (after merging: BASE=<commit before auto pick>)
BASE=${BASE:-main}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
SK="$ROOT/main_wheel_servo_sensor_firebase"
B=$(mktemp -d /tmp/fwsim.XXXX)
# secrets.h is not in git: the simulator writes its own fake one below. On ESP32 `unsigned long` is 32-bit,
# on a 64-bit PC it is 64-bit, so one comparison is rewritten to keep ESP32 arithmetic.
prep() { python3 "$HERE/protogen.py" "$1" | sed 's|(FIREBASE_COMMAND_MAX_AGE / 1000UL)|(FIREBASE_COMMAND_MAX_AGE / 1000U)|' > "$2"; }
# fake secrets for the simulator (written next to the generated sketch so it wins over a real secrets.h)
cat > "$B/secrets.h" <<'SECRETS'
#pragma once
#define DB_URL "https://db.test/"
#define API_KEY "test-key"
#define EMAIL "robot@test"
#define PASSWORD "pw"
#define FIREBASE_ROOT_CA "ca"
#define FIREBASE_COMMAND_PATH "/commands/pending"
#define FIREBASE_POLL_INTERVAL 300
#define FIREBASE_DRIVE_TIMEOUT 3000
#define FIREBASE_COMMAND_MAX_AGE 10000
SECRETS
prep "$SK/main_wheel_servo_sensor_firebase.ino" "$B/branch.cpp"
CXX="g++ -std=gnu++17 -O1 -w -I $HERE/stubs -I $HERE -I $SK -I $B"
$CXX -DSKETCH_FILE='"branch.cpp"' -DHAS_AUTO=1 "$HERE/driver.cpp" -o "$B/sim_branch"
if git -C "$ROOT" show "$BASE":main_wheel_servo_sensor_firebase/main_wheel_servo_sensor_firebase.ino > "$B/main.ino" 2>/dev/null; then
  prep "$B/main.ino" "$B/main.cpp"
  $CXX -DSKETCH_FILE='"main.cpp"' "$HERE/driver.cpp" -o "$B/sim_main"
  mkdir -p "$B/m" "$B/b"
  (cd "$B/m" && "$B/sim_main" friend >/dev/null) && (cd "$B/b" && "$B/sim_branch" friend >/dev/null)
  if diff "$B/m/trace_friend.txt" "$B/b/trace_friend.txt" >/dev/null; then
    echo "friend's commands: IDENTICAL to main ($(wc -l < "$B/m/trace_friend.txt") checkpoints)"
  else
    echo "friend's commands: DIFFERENT from main:"; diff "$B/m/trace_friend.txt" "$B/b/trace_friend.txt"; exit 1
  fi
else
  echo "(no local 'main' branch: skipping the comparison with main)"
fi
"$HERE/run_auto.sh" "$B/sim_branch"
