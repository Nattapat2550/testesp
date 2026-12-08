#!/bin/bash
# Runs the real sensor_node.ino on a PC. The test acts as gateway + ESP32-CAM + vision_worker.py.
# Needs: g++ (C++17), python3.  Usage: autoPilot/tests/sensor_node_sim/run.sh
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
SIM="$HERE/../firmware_sim"
SK="$ROOT/arduino/sensor_node"
B=$(mktemp -d /tmp/nodesim.XXXX)
python3 "$SIM/protogen.py" "$SK/sensor_node.ino" > "$B/node.cpp"
g++ -std=gnu++17 -O1 -w -I "$HERE/stubs" -I "$SIM/stubs" -I "$SIM" -I "$SK" \
  -I "$ROOT/arduino/libraries/TestEspProtocol/src" -I "$B" "$HERE/driver.cpp" -o "$B/sim"
for t in normal pick stop drive nocamera linkloss voice; do "$B/sim" $t; done
