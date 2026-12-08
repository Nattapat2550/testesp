# Three-board firmware integration

The ESP32-S3 controls the robot and sends chassis telemetry over encrypted ESP-NOW to the classic ESP32 gateway. The gateway samples its environmental sensors, connects to Firebase over Wi-Fi, and requests JPEG stills from the AI-Thinker ESP32-CAM over the existing UART. Keep the original combined sketch as a fallback. Run one firmware architecture at a time so only one device polls and consumes the Firebase command queue.

```text
Local web / serial / voice → ESP32-S3 robot (motors, servos, sonar, MPU6050)
                                 ↕ encrypted ESP-NOW
Dashboard ↔ Firebase ↔ classic ESP32 gateway (temperature, light, sound D0)
                                 ↕ UART
                             ESP32-CAM
Firebase /camera/latest → vision_worker.py → /vision/result → pickup coordinator
Pickup coordinator → Firebase /commands/pending → Gateway → Robot
```

## GPIO and targets

| Target | Function | GPIO or channel |
| --- | --- | --- |
| ESP32-S3 Dev Module | HC-SR04 | Trigger 14, Echo 15 through the existing voltage divider |
| ESP32-S3 Dev Module | MPU6050 | SDA 38, SCL 39 on `Wire1`, address `0x68` |
| ESP32-S3 Dev Module | Front-left / front-right motors | 4, 5 / 10, 11 |
| ESP32-S3 Dev Module | Rear-left / rear-right motors | 6, 7 / 12, 13 |
| ESP32-S3 Dev Module | PCA9685 | SDA 20, SCL 21 on `Wire`, address `0x40`, servo channels 0–2 |
| ESP32 Dev Module | KY-001 / DS18B20 | 27 |
| ESP32 Dev Module | LDR | 32 (ADC1, 12-bit, 11 dB, average of eight readings) |
| ESP32 Dev Module | HW-485 / KY-037 | D0 on 4 (one sensor) |
| ESP32 Dev Module | Camera UART2 | RX 16 from U0T, TX 17 to U0R |
| AI Thinker ESP32-CAM | UART0 | U0R GPIO 3, U0T GPIO 1 |
| AI Thinker ESP32-CAM | Camera data D0–D7 | 5, 18, 19, 21, 36, 39, 34, 35 |
| AI Thinker ESP32-CAM | Clock and sync | XCLK 0, PCLK 22, VSYNC 25, HREF 23 |
| AI Thinker ESP32-CAM | Camera bus and power-down | SCCB SDA 26, SCL 27, PWDN 32, no reset GPIO |

The gateway leaves microphone A0 unassigned. The optional gateway BOOT-button and sound-triggered stops are disabled. The robot uses native GPIO numbering.

## Configuration and building

1. Use Arduino-ESP32 **3.3.12**. For Arduino IDE, copy `arduino/libraries/TestEspProtocol` into the sketchbook’s `libraries` folder. Install **Adafruit PWM Servo Driver Library**, **Adafruit BusIO**, **OneWire**, **DallasTemperature**, and **ArduinoJson 7**. The ESP32 package supplies ESP-NOW, Wi-Fi, TLS, Preferences and the camera driver.
2. Read the real station MACs from both boards’ 115200-baud serial logs. Copy `robot_config.example.h` and `gateway_config.example.h` to `secrets.h` in their respective sketch folders. Enter the other board’s station MAC and matching, privately generated, 16-byte PMK and LMK. All-zero values disable ESP-NOW. Git ignores these local headers.
3. Put the gateway on the project’s 2.4 GHz network. Match `ROBOT_AP_CHANNEL` to the network’s fixed channel for AP-only robot operation. The gateway logs its associated channel. Alternatively, use the robot’s `/wifi` page or its optional `ROBOT_WIFI_SSID` and `ROBOT_WIFI_PASSWORD` to join the same network. Its AP follows the STA channel while associated. The local controls are available at `/control` on the robot AP. Use the existing control endpoints on a trusted bench network.
4. Configure the gateway HTTPS Firebase database root, web API key, gateway account credentials, and PEM trust anchors for Firebase. Allow NTP and give the account access to the paths listed below. `ROBOT_REMOTE_DRIVE_MS` defaults to 3000 ms. Enter the previous local `FIREBASE_DRIVE_TIMEOUT` value if your deployment used a different interval.
5. Both UART endpoints default to **921600 baud, 8N1**. If the existing link is unreliable at that rate, define `TESTESP_CAMERA_BAUD 115200` in both `arduino/espcam/secrets.h` and `arduino/gateway_poll/secrets.h` and rebuild both. Verify the existing crossed UART wiring and common ground. The camera uses QVGA JPEG, quality 16, and PSRAM-aware framebuffers. Keep brownout protection enabled.

Build from the repository root with the Arduino CLI.

```sh
arduino-cli compile --fqbn esp32:esp32:esp32s3 --libraries arduino/libraries arduino/sensor_node
arduino-cli compile --fqbn esp32:esp32:esp32 --libraries arduino/libraries arduino/gateway_poll
arduino-cli compile --fqbn esp32:esp32:esp32cam --libraries arduino/libraries arduino/espcam
```

For a supervised bench run, select the corresponding board and its actual serial port in Arduino IDE and use **Upload**. Keep the robot wheels clear. Use the team’s existing AI-Thinker programming procedure and leave programming boot mode before testing UART capture.

## Communication and Firebase

- ESP-NOW version 2 packets are 48-byte little-endian messages. They add the pickup session, step and sonar sample timestamp to the existing telemetry and command fields. Receive callbacks validate the configured sender and enqueue without waiting. Chassis and environmental queues carry the latest value. Robot-clock deadlines and session IDs bound the effect of old packets. Update the gateway and sensor node together when uploading this version.
- The gateway radio task retries the same command ID for up to 800 ms for manual commands and up to 2.25 s for pickup steps. The sensor node's control loop applies the command. A pickup step can return `Accepted` and later `Completed` on the same ID. The gateway publishes pickup completion after the timed motor pulse has stopped or after a successful PWM write and the servo settling interval. Retries return the cached result. After 1.5 s without a fresh gateway heartbeat, the robot stops radio-owned movement and cancels pickup. Its existing web and voice watchdogs run locally. The gateway NVS journal retains one command receipt until Firebase accepts it. A reboot with an unresolved claim produces an unconfirmed result without replay.
- A capture uses `SNAP <16 hex digits>` and `IMG:<same tag>:<Base64>` or `ERR:<same tag>:<reason>`. The camera also accepts legacy untagged `SNAP`. The gateway allows one request at a time and ignores replies with another tag. It validates Base64 and the QVGA JPEG structure, with a 48 KiB JPEG limit and a 12 s UART deadline. It reports execution only after successful Firebase upload.
- Firebase uses `/commands/pending`, `/commands/last_ack`, `/status/gateway`, `/telemetry/latest/robot_main`, `/telemetry/logs/robot_main` and `/camera/latest`. The gateway writes `img`, Unix-seconds `ts`, the UART capture ID and the Firebase request ID atomically. For pickup captures it adds a sonar snapshot with the sample age and robot-clock timestamp. The vision worker carries these fields into `/vision/result` and keeps the existing detection fields for the dashboard and Discord. Give the gateway identity permission to read/delete pending commands and write the receipt, telemetry, status and camera paths.
- `robot_main` retains the combined sensor fields and units and adds the source-node IDs, independent sequences and `robot_link_ok`. Firebase omits unavailable readings, including analog microphone A0. The robot’s local web API uses JSON `null` for A0 and stale or missing readings. The hosted dashboard and Discord consumer already tolerate absent measurements.

## Physical test procedure

1. With the wheels clear, check each motor direction, servo range, and the robot’s local web, serial and voice controls. Measure the existing local watchdogs before enabling gateway commands.
2. Confirm both station MACs and the channel. Confirm actual distance and MPU6050 readings from the robot and temperature, LDR and D0 readings from the gateway. Interrupt ESP-NOW while a remote movement is active and time the stop. Restore the link and confirm refreshed data, stack headroom and watchdog cadence under web and Firebase load.
3. Send a dashboard movement and a relative servo command. Check that the receipt follows robot execution. Interrupt the acknowledgement path and check that retransmission does not repeat the servo step. Retry an old command and verify rejection.
4. Request a capture from the dashboard and check the UART tag, image and timestamp at `/camera/latest`, and the subsequent `/vision/result`. Repeat with the camera disconnected and with an intentionally denied Firebase image write. In both cases expect a rejected or unconfirmed result. Verify both UART speeds if the original wiring is marginal.
5. Open Discord `/sensors` and the dashboard. Confirm real `robot_main` readings with A0 absent, a working camera image, and a single notification stream from the existing Discord bot.

## Autonomous pickup

1. Use the matching ESP32-S3 sensor node and ESP32 gateway builds above. Use the existing ESP32-CAM firmware, UART wiring and baud rate. Serve the updated `docs/dashboard.html` from the team's usual dashboard location.
2. Configure the vision worker's existing `FIREBASE_API_KEY`, `FIREBASE_DB_URL`, `FIREBASE_EMAIL` and `FIREBASE_PASSWORD`. Give the gateway write access to `/pickup/session` and `/commands/pickup_ack`. Give the worker read access to `/pickup/session`, `/commands/pickup_ack`, `/camera/latest` and `/vision/result`, write access to its `p_` keys under `/commands/pending` and its vision paths, and read/write access to `/pickup/status`. The dashboard reads `/pickup/status` and uses its existing command queue permission. Keep these write paths restricted to their trusted accounts. If the dashboard account uses rules that only covered capture commands, allow its `auto_pick` and `stop` commands. The stop button uses an ID beginning `--` so the gateway sees it ahead of ordinary queue entries.
3. Copy `config/firebase-pickup.example.json` to `config/firebase-pickup.json`. With the wheels clear, map the ultrasonic beam onto the camera image and tune `beam.center_x`, `center_y`, `half_width`, `half_height` and `max_skew_s`. Use normalized image coordinates from −1 to 1, with positive x to the right and positive y down. Check the pickup window against measured floor distances and the arm geometry. The example's **12 cm** is the prototype's initial upper threshold. Check the absolute arm setpoints of −60° and +30° from `feat/auto-pick` against the existing ±90° limits and verify the actual open and close angles under supervision. Set `beam.calibrated` to `true` after those checks.
4. Synchronize the worker host clock so it can check the gateway's capture timestamps. Run one `python vision_worker.py --auto-pick-config config/firebase-pickup.json` process from the repository root. It runs the existing `best.pt` model and accepts repeated requests. The worker run without that option still serves vision snapshots. To publish pickup transitions to the existing Discord activity feed, configure the activity outbox and give this worker ownership of that activity stream. [Activity outbox guide](activity-events.md)
5. Use **Auto Pick** on the dashboard or say `Auto Pick`, `ไปคีบ` or `ไปหยิบ` on the sensor node's `/control` page. Use the node's local stop button, `x` over serial, or voice `หยุด` or `ยกเลิก` for an immediate stop at the node. Dashboard **Stop** takes priority in the gateway queue and depends on the cloud connection. The gateway may still be finishing a capture or an actuator receipt when a dashboard stop arrives. The sensor node bounds wheel pulses independently and a capture runs with the pickup wheels stopped. Web, voice, serial, and cloud manual actuator commands cancel the active pickup before taking control.

Search is stationary and bounded by `search_frames`. The worker uses a fresh capture after every completed motion pulse, tracks the selected eraser and stops on target loss, invalid sonar, ambiguous beam geometry, command rejection or timeout. After the stop receipt, another capture must confirm alignment and distance before the gripper opens. `pickup_cm`, `pickup_floor_cm`, `alignment_tolerance`, arm angles, pulse duration, settling time, operation timeouts and the maximum number of movements are configurable. The node checks the current echo against the capture's distance, stops for out-of-range or stale sonar during motion and expires unattended sessions even if the Python worker exits.

Servo completion means the PCA9685 accepted each request and the configured output had time to settle. The hardware has no position or grip feedback. The dashboard and activity feed report **unverified** after the lift. The node keeps the gripper energized through the lift, then uses its normal PWM cutoff. The forward-facing HC-SR04 cannot prove which surface returned the echo or see clearance to either side. Use an open, supervised test area when calibrating the beam, pulse length, pickup window and gripper.

## Assessment and limits

| Item | Implementation evidence | Physical evidence still needed |
| --- | --- | --- |
| M1 | Five sensor types distributed two on the node and three on the gateway. | Show real readings from all five. |
| M3 | Encrypted ESP-NOW sends node telemetry to the gateway. The codec and receiver contract passed host tests. | Demonstrate the live robot-to-gateway transfer. |
| E1 | Three robot tasks with queues. Ultrasonic priority 3 for Echo completion, MPU6050 priority 2 for regular I²C, and radio priority 1 to yield to sampling. Actuators remain owned by the control loop. | Measure task timing, stack headroom and watchdog behavior on the ESP32-S3. |
| E2 | GPIO 15 ISR timestamps the edges and uses a FromISR queue. Distance calculation and timeout processing are deferred to the ultrasonic task. | Measure echo timing, timeout and recovery. |
| E8 | The original MPU6050 register write, burst read, scale factors, tilt math and recovery are preserved. | Compare actual axis readings and demonstrate recovery. |

E4 is unscored. The journal stores command receipts for later delivery. Historical sensor data has no outage replay buffer. Live radio pairing, UART reliability, camera power, TLS credentials and Firebase rules need bench verification. A cloud STOP may wait behind an active capture. The robot’s local watchdog runs independently of the gateway, and local HTTP processing still affects its loop cadence. The robot’s Wi-Fi page scans asynchronously, so enter the SSID manually or reload the page for scan results.

The host checks below cover the wire protocol, leases and command retries, camera framing and upload failures, source compatibility, both web views and the pickup node's actuator phases and watchdog. The Python pickup tests exercise the cloud controller with simulated captures and command receipts.

## Files and host checks

- `arduino/sensor_node/` contains `sensor_node.ino`, `control_page.h`, `robot_link.h` and `robot_config.example.h`.
- `arduino/gateway_poll/` contains `gateway_poll.ino`, `firebase_client.h`, `gateway_camera.h`, `gateway_radio.h` and `gateway_config.example.h`.
- `arduino/espcam/espcam.ino` contains the camera application.
- `arduino/libraries/TestEspProtocol/` contains `library.properties`, `src/TestEspProtocol.h`, `src/TestEspRadio.h` and `src/TestEspCamera.h`.
- `tests/firmware/` contains `test_three_board.cpp`, `test_source_contract.py` and `test_consumers.js`.
- `docs/three-board-integration.md` is this guide.

```sh
g++ -std=c++11 -Wall -Wextra -Werror -Iarduino/libraries/TestEspProtocol/src tests/firmware/test_three_board.cpp -o /tmp/test-three-board
/tmp/test-three-board
g++ -std=c++11 -Wall -Wextra -Werror -Iarduino/libraries/TestEspProtocol/src tests/firmware/test_pickup_node.cpp -o /tmp/test-pickup-node
/tmp/test-pickup-node
python tests/firmware/test_source_contract.py
node tests/firmware/test_consumers.js
```
