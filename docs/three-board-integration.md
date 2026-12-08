# Three-board firmware integration

The ESP32-S3 controls the robot and sends chassis telemetry over encrypted ESP-NOW to the classic ESP32 gateway. The gateway samples its environmental sensors, connects to Firebase over Wi-Fi, and requests JPEG stills from the AI-Thinker ESP32-CAM over the existing UART. Keep the original combined sketch as a fallback. Run one firmware architecture at a time so only one device polls and consumes the Firebase command queue.

```text
Local web / serial / voice → ESP32-S3 robot (motors, servos, sonar, MPU6050)
                                 ↕ encrypted ESP-NOW
Dashboard ↔ Firebase ↔ classic ESP32 gateway (temperature, light, sound D0)
                                 ↕ UART
                             ESP32-CAM
Firebase /camera/latest → vision_worker.py → existing vision data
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

- ESP-NOW packets are 36-byte little-endian messages with a version, role, type, validity flags, boot ID, sequence, timestamp or deadline, and three numeric slots. Receive callbacks validate the configured sender and packet and enqueue without waiting. Robot-clock deadlines and session IDs bound how long an old packet can affect the robot.
- The robot sends chassis telemetry every 200 ms. The gateway acknowledges paired samples using a separate `TelemetryAck` packet, which includes the sending gateway boot ID, robot boot ID and sample sequence. The robot retries an unacknowledged sample once after 80 ms, within the original 200 ms slot. New samples take precedence, and samples sent during Auto Pick use their regular transmission slot to protect frame requests. The gateway re-acknowledges duplicates without changing the reading or extending its freshness. The packet version and other message layouts are unchanged. Mixed versions keep best-effort telemetry and existing control traffic. Update the ESP32 gateway and ESP32-S3 together to enable telemetry ACK/retry. The ESP32-CAM can keep its current firmware.
- A radio task retries the same command ID for up to 800 ms. Only the robot control loop applies the command. Retries return the cached result without repeating a servo step or extending a movement. After 1.5 s without a fresh gateway heartbeat, the robot loop stops movement owned by the radio link. Its existing web and voice watchdogs run locally. The gateway NVS journal retains one command receipt until Firebase accepts it. A reboot with an unresolved claim produces an unconfirmed result without replaying the command.
- A capture uses `SNAP <16 hex digits>` and `IMG:<same tag>:<Base64>` or `ERR:<same tag>:<reason>`. The camera also accepts legacy untagged `SNAP`. The gateway allows one request at a time and ignores replies with another tag. It validates Base64 and the QVGA JPEG structure, with a 48 KiB JPEG limit and a 12 s UART deadline. It reports execution only after successful Firebase upload.
- Firebase uses `/commands/pending`, `/commands/last_ack`, `/status/gateway`, `/telemetry/latest/robot_main`, `/telemetry/logs/robot_main` and `/camera/latest`. The gateway writes `img` and Unix-seconds `ts` together under `/camera/latest`. The existing vision worker consumes those fields and writes its usual vision outputs. Give the gateway identity permission to read/delete pending commands, read `/vision/result` for Auto Pick and write the receipt, telemetry, status and camera paths. Allow history writes to each sample child path. See the [E5 audit](../PROJECT_REQUIREMENTS_AUDIT.md#e5-security) for the identity and path matrix.
- `robot_main` retains the combined sensor fields and units and adds the source-node IDs, independent sequences and `robot_link_ok`. Firebase omits unavailable readings, including analog microphone A0. The robot’s local web API uses JSON `null` for A0 and stale or missing readings. The hosted dashboard and Discord consumer already tolerate absent measurements.

## Telemetry store-and-forward

- The gateway samples history on the original 8-second telemetry tick with a 30-second logging threshold, normally one row every 32 seconds. The radio and sensor tasks keep their existing cadence. Sampling and the RAM queue operate through Internet and Firebase failures. A missing radio link leaves gateway measurements available and omits chassis readings after the link timeout.
- The gateway keeps 64 historical rows in RAM, about 34 minutes at the normal cadence. At capacity it drops the incoming row and retains the oldest rows for FIFO upload. Reboot or loss of power clears queued rows and counters. The command receipt journal continues to use NVS. Historical records and control actions use separate paths.
- Each sample keeps its capture time and source sequences. Before the gateway obtains valid time, a sample retains its monotonic capture time. The first valid wall clock from the same boot anchors those earlier samples. The gateway publishes them only after synchronization and their reconstructed Unix timestamps are approximate within clock drift. A sample captured with valid wall time retains that time across network outages.
- The cloud worker checks commands and services Auto Pick before telemetry. It publishes `/telemetry/latest/robot_main` from the current snapshot. It retries history at a fixed child key using `PUT`, so a lost response can safely be retried. Successful history writes are paced to at most one per second, and unsuccessful writes wait four seconds. The worker pauses history while the chassis is moving, Auto Pick is active or a command receipt is pending. An HTTPS request already in flight must return or time out before the next cloud poll. Local control, watchdogs and sensor collection run independently.
- `/status/gateway` reports `buffered_items`, `replayed_samples` and `dropped_samples` for the current boot. `replayed_samples` counts confirmed deliveries that had to wait for connectivity, an earlier row or a failed write. At 115200 baud, the gateway logs `Telemetry buffered`, `Telemetry retained (upload failed)`, `Telemetry replayed` and overflow events with sequence and count information.

### Demonstrate an Internet outage

1. On an existing fixed-channel 2.4 GHz network, open the gateway Serial Monitor at 115200 baud. Record the Wi-Fi channel, verify `robot_link_ok`, and record the latest Firebase timestamp, history timestamp and counters. Park the robot for this test.
2. Disconnect the router's WAN uplink or use its existing Internet-access control for just the gateway. Keep the access point powered and its 2.4 GHz channel unchanged. Leave the hotspot running if it provides the local network. A hotspot shutdown can cut ESP-NOW as well as Internet access.
3. Leave the outage in place for at least two minutes. Change the light at the LDR and move an object by hand in front of the stationary robot’s sonar. Confirm that `Telemetry buffered` continues and that both source sequence numbers are nonzero and advance. Firebase should show the last online record while the WAN is down.
4. Restore the WAN. Compare the new history rows with the Serial Monitor. Verify one row per logged sequence in FIFO delivery order, capture timestamps inside the outage, decreasing queue depth, and increasing `replayed_samples`. Check that `latest` shows a current timestamp as history catches up. A repeat at the same child key leaves one history row.
5. To demonstrate Firebase failure with working Wi-Fi, use a separate test project and a gateway identity temporarily denied only history writes. Confirm `Telemetry retained (upload failed)` while live telemetry advances, then restore the test permission and observe replay. Use the offline host test to reproduce this case without changing a deployment.

For a separate radio-link test with the Internet available, turn off the stationary ESP32-S3 and observe `robot_link_ok: false` and continued gateway readings after the 1.5-second link timeout. Bring it back on the same channel and check that new chassis sequences resume. The supervised movement-stop check below uses the same local watchdog.

## Physical test procedure

1. With the wheels clear, check each motor direction, servo range, and the robot’s local web, serial and voice controls. Measure the existing local watchdogs before enabling gateway commands.
2. Confirm both station MACs and the channel. Confirm actual distance and MPU6050 readings from the robot and temperature, LDR and D0 readings from the gateway. Interrupt ESP-NOW while a remote movement is active and time the stop. Restore the link and confirm refreshed data, stack headroom and watchdog cadence under web and Firebase load.
3. Send a dashboard movement and a relative servo command. Check that the receipt follows robot execution. Interrupt the acknowledgement path and check that retransmission does not repeat the servo step. Retry an old command and verify rejection.
4. Request a capture from the dashboard and check the UART tag, image and timestamp at `/camera/latest`, and the subsequent `/vision/result`. Repeat with the camera disconnected and with an intentionally denied Firebase image write. In both cases expect a rejected or unconfirmed result. Verify both UART speeds if the original wiring is marginal.
5. Open Discord `/sensors` and the dashboard. Confirm real `robot_main` readings with A0 absent, a working camera image, and a single notification stream from the existing Discord bot.

## Assessment and limits

| Item | Implementation evidence | Physical evidence still needed |
| --- | --- | --- |
| M1 | Five sensor types distributed two on the node and three on the gateway. | Show real readings from all five. |
| M3 | Encrypted ESP-NOW sends node telemetry to the gateway. The codec and receiver contract passed host tests. | Demonstrate the live robot-to-gateway transfer. |
| E1 | Three robot tasks with queues. Ultrasonic priority 3 for Echo completion, MPU6050 priority 2 for regular I²C, and radio priority 1 to yield to sampling. Actuators remain owned by the control loop. | Measure task timing, stack headroom and watchdog behavior on the ESP32-S3. |
| E2 | GPIO 15 ISR timestamps the edges and uses a FromISR queue. Distance calculation and timeout processing are deferred to the ultrasonic task. | Measure echo timing, timeout and recovery. |
| E4 | Command ACK/retry, command NVS journal, chassis telemetry ACK/retry and bounded history replay. | Demonstrate WAN recovery, radio link loss and emergency stopping on the current firmware. |
| E5 | Authenticated HTTPS, certificate verification, encrypted ESP-NOW and ignored local credential files. | Verify production Firebase rules and complete historical credential remediation. |
| E8 | The original MPU6050 register write, burst read, scale factors, tilt math and recovery are preserved. | Compare actual axis readings and demonstrate recovery. |

Live radio pairing, UART reliability, camera power, TLS credentials and Firebase rules need bench verification. A cloud STOP may wait behind an active capture. The robot’s local watchdog runs independently of the gateway, and local HTTP processing still affects its loop cadence. The robot’s Wi-Fi page scans asynchronously, so enter the SSID manually or reload the page for scan results.

## Files and host checks

- `arduino/sensor_node/` contains `sensor_node.ino`, `control_page.h`, `robot_link.h` and `robot_config.example.h`.
- `arduino/gateway_poll/` contains `gateway_poll.ino`, `gateway_history.h`, `firebase_client.h`, `gateway_camera.h`, `gateway_auto.h`, `gateway_radio.h` and `gateway_config.example.h`.
- `arduino/espcam/espcam.ino` contains the camera application.
- `arduino/libraries/TestEspProtocol/` includes the wire codec, the encrypted radio and camera helpers, and `src/TestEspTelemetry.h`.
- `tests/firmware/` contains `test_three_board.cpp`, `test_reliable_telemetry.cpp`, `test_source_contract.py` and `test_consumers.js`.
- `docs/three-board-integration.md` is this guide.

The web consumer test requires Chrome, Chromium, or Microsoft Edge installed in its standard system location.

```sh
g++ -std=c++11 -Wall -Wextra -Werror -Iarduino/libraries/TestEspProtocol/src tests/firmware/test_three_board.cpp -o /tmp/test-three-board
/tmp/test-three-board
g++ -std=c++11 -Wall -Wextra -Werror -Iarduino/libraries/TestEspProtocol/src -Iarduino/gateway_poll tests/firmware/test_reliable_telemetry.cpp -o /tmp/test-reliable-telemetry
/tmp/test-reliable-telemetry
python tests/firmware/test_source_contract.py
node tests/firmware/test_consumers.js
```
