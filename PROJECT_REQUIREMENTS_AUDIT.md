# Project requirements audit

The baseline is local `main` at `5738841`, two commits ahead of its local `origin/main` reference at the start of the audit. The current working tree is on `feature/buffering` at the same commit. The assessment uses item 34 and item 35 on page 8 of the Embedded System Final Project 2110356 worksheet and the team’s E4/E5 proposal on page 4 of `full_pdf.pdf`. The worksheet calls for ACK/retry plus store-and-forward under E4. It names MQTT over TLS with authentication and no repository secrets under E5. The proposal specifies authenticated Firebase over TLS, encrypted ESP-NOW and secrets stored outside Git. The original handout linked by the worksheet was inaccessible. The current Firebase REST design follows the team proposal, and the course’s treatment of HTTPS in place of MQTT remains to be confirmed.

## E4 reliable communication

| Requirement | Baseline on local main | Working tree |
| --- | --- | --- |
| Command acknowledgement and retry | Gateway retries the same command at 160 ms intervals for up to 800 ms. The robot caches the result, observes the existing action deadline and stops radio-owned movement on link timeout. The gateway keeps one command receipt in NVS. | Existing command protocol, execution and journal preserved. |
| Chassis telemetry ACK/retry | Boot and sequence checks prevented stale or duplicate samples from replacing the current sample. Transmission was best-effort. | Separate telemetry ACK validates both boot IDs and the sequence. One retry at 80 ms fits within the normal 200 ms slot. Duplicates earn another ACK without extending freshness. Fresh traffic takes precedence, including frame requests during Auto Pick. |
| Store-and-forward | History depended on Wi-Fi, valid time, Firebase configuration and a successful latest write. History used POST. `buffered_items` counted a pending command receipt. | Sampling runs through Wi-Fi or Firebase loss. A 64-entry FIFO in RAM drops the incoming row at capacity and empties on restart. Stable time-ordered child keys and idempotent PUT preserve each sample’s payload across retries. The gateway publishes live snapshots separately and reports real queue, replay and drop counters. |

The E4 implementation covers the local code paths. A live bench run is still needed for radio loss, WAN recovery, replay and emergency stopping. See the [three-board integration guide](docs/three-board-integration.md#demonstrate-an-internet-outage) for the WAN and radio procedures. Update the gateway and ESP32-S3 together to enable telemetry ACK/retry. A mixed pair continues with compatible best-effort telemetry and existing commands. The ESP32-CAM firmware can stay in place.

## E5 security

| Surface | Result |
| --- | --- |
| Gateway and ESP-NOW | `firebase_client.h` requires HTTPS, uses a configured CA and disables redirects. It signs in, renews tokens and logs request method and status. `TestEspRadio.h` rejects unset keys, installs the PMK/LMK and enables encryption for the configured peer. The active three-board firmware uses ignored local credentials. The fallback combined sketch’s TLS path uses a CA, and its sign-in and refresh failure logs now report only HTTP status. |
| Python Firebase clients | The vision and webcam tools previously allowed configurable plaintext database URLs, unauthenticated calls and default redirect behavior. Error messages could include request details. Both now use verified HTTPS, require authentication, refuse redirects and log exception types. Webcam sign-in is pinned to the Firebase Identity Toolkit endpoint. The optional vision webhook also requires HTTPS. The activity publisher already validated its HTTPS URL and used verified TLS. |
| Dashboard and Discord | The dashboard and voice view sign in and refresh via HTTPS. Their checked-in web API key and database URL are public client configuration. Browser refresh tokens persist in the current browser profile, so shared bench operators should sign out. The Discord bot takes its bot token and Firebase account from environment variables, verifies HTTPS, rejects redirects and sanitizes connection errors. The bot code only reads Firebase. The actual identity grants remain subject to deployment verification. [Firebase API key guidance](https://firebase.google.com/docs/projects/api-keys) |
| Tracked content and history | A redacted scan of tracked files and reachable local refs found no current tracked credential file. It found a Firebase email/password pair in historical `worker_config.json` from `99f9b63`. Removal in `694f05e` left the earlier object reachable. The history scan also found public Firebase client configuration and test fixtures. Ignore rules cover local environment variants, credential files and firmware secret headers. The vision image build context now admits only the files the Dockerfile copies. |

E5 was partially implemented on local main and remains partially verified. The repository fixes address the confirmed client and build-context gaps. Credential revocation, live policy verification and removal of the historical material from reachable Git objects remain open. Historical scan coverage is limited to the local refs and recognizable credential patterns.

### Redacted remediation checklist

1. Identify the Firebase Auth account from the historical file using a restricted administrative session. Reset its password, revoke its refresh sessions and review available authentication and database activity for misuse. Treat the old password as compromised. Check the associated web API key’s API restrictions and quota. Rotate that public key if it grants unintended access to other APIs or the owner identifies abuse.
2. Replace the vision worker’s secret in its deployment and in any local worker environment using the same account. Replace credentials in the webcam uploader, gateway `secrets.h`, Discord deployment, activity publisher or operator logins only where the exposed account was reused. Use a distinct account for each service. An API key replacement also requires updating the clients configured with that key, including both static web pages if they use it.
3. Verify the following permissions in an emulator or separate test project using distinct test identities. Confirm anonymous access is denied and the Discord identity cannot write. Check that repeated gateway PUTs to one history child succeed and leave a single row. Confirm that a dashboard operator can enqueue a command and read its receipt, and that the gateway can delete a consumed command.
4. Coordinate any Git history cleanup after rotation and approval. Account for remote refs and forks, and have collaborators replace or clean old clones that can reintroduce the object.

### Least-privilege Firebase configuration example

Start with root `.read` and `.write` set to `false`. Use per-path rules with dedicated `auth.uid` values or trusted custom claims below. Allow reads at the exact paths requested by clients, since Realtime Database rules apply to a read at its requested location.

| Identity | Read access | Write access |
| --- | --- | --- |
| Gateway | `/commands/pending`, `/vision/result` | Delete children of `/commands/pending`. Write `/commands/last_ack`, `/status/gateway`, `/telemetry/latest/robot_main`, `/telemetry/logs/robot_main/$sample` and `/camera/latest`. |
| Vision worker | `/camera/latest`, its node under `/telemetry/latest`, `/status/gateway` | `/vision/result`, `/vision/annotated`. Create pending commands only if cloud vision control is used. |
| Webcam uploader | None required | `/camera/latest` in the test environment used for camera substitution. |
| Dashboard operator | `/commands/last_ack`, `/status/gateway`, the configured telemetry node and its history, `/camera/latest`, `/vision/result` and `/vision/annotated` | Create children of `/commands/pending`. |
| Discord bot | `/status/gateway`, `/telemetry/latest`, and optionally `/vision/result`, `/activity/latest` and `/activity/events` | None. |
| Activity publisher | `/activity/latest` | `/activity/latest` and `/activity/events/$event` for the atomic update implemented by the publisher. |

For example, use `auth != null && auth.uid === 'GATEWAY_UID' && data.exists() && !newData.exists()` to restrict a pending-child rule to gateway deletions. Add the separate operator create clause `auth != null && auth.uid === 'OPERATOR_UID' && !data.exists() && newData.exists()` and validate the allowed action, source and timestamp fields. For a history child, permit the gateway UID to write a valid nonempty sample with a numeric `ts` so the same idempotent PUT can succeed after a lost response. Keep these grants below the parent path so the gateway can only delete individual pending records. [Realtime Database rules conditions](https://firebase.google.com/docs/database/security/rules-conditions)

## Verification

The baseline passed 67 project Python tests, 67 Discord tests, two firmware source-contract tests, both Auto Pick logic tests, and the existing C++ protocol and JavaScript consumer checks. The working tree passed 70 project Python tests, the same 67 Discord tests, three source-contract tests, both Auto Pick logic tests, and the C++ and JavaScript checks. The new telemetry test exercises packet and ACK loss, duplicate and stale packets, sequence rollover, an unavailable WAN, failed Firebase writes with Wi-Fi up, ordered and idempotent replay, overflow and restart. Offline vision and webcam smoke checks exercised the existing Firebase paths and failure-log redaction.

The existing firmware simulations passed before and after the changes. They covered 27 combined-sketch scenarios, seven sensor-node scenarios and 55 unchanged control checkpoints. The sensor-node scenarios include Auto Pick, emergency stopping and radio-link loss.

| Compile and link target | Arduino-ESP32 core | Flash bytes | Static RAM bytes |
| --- | --- | ---: | ---: |
| ESP32 gateway | 3.3.12 | 926,210 | 53,980 |
| ESP32-S3 sensor node | 3.3.12 | 1,008,676 | 48,640 |
| AI Thinker ESP32-CAM | 3.3.12 | 372,897 | 34,124 |

The results cover host simulation and compile-only firmware builds. Bench timing, physical behavior and production authorization remain to be verified.

## Changed files

- Gateway history and radio handling live in `arduino/gateway_poll/gateway_poll.ino`, `arduino/gateway_poll/gateway_history.h` and `arduino/gateway_poll/gateway_radio.h`.
- The telemetry wire type and retry logic live in `arduino/sensor_node/robot_link.h`, `arduino/libraries/TestEspProtocol/src/TestEspProtocol.h` and `arduino/libraries/TestEspProtocol/src/TestEspTelemetry.h`.
- Security changes are in `firebase_http.py`, `vision_worker.py`, `webcam_to_firebase.py`, `main_wheel_servo_sensor_firebase/main_wheel_servo_sensor_firebase.ino`, `Dockerfile`, `.dockerignore` and `.gitignore`.
- Tests changed or added are `tests/firmware/test_reliable_telemetry.cpp`, `tests/firmware/test_source_contract.py` and `tests/test_firebase_http.py`.
- Documentation changed here and in `docs/three-board-integration.md`.
