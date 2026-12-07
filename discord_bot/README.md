# Pickup Robot Discord Monitor

The bot polls Firebase Realtime Database for pickup robot status and telemetry, sending automatic alerts to Discord when abnormal conditions are detected or resolved. Optional monitors add camera detections and pickup controller activity. It provides `/ping`, `/status`, and `/sensors` and uses read-only Firebase access. The robot's local safety system operates independently.

## Local development

Use **Python 3.14** and **uv**. The bot has its own dependency lockfile and virtual environment. From the repository root, install the locked dependencies and copy `.env.example` to `.env` if you are setting up for the first time.

Run these commands in Windows PowerShell.

```powershell
cd discord_bot
uv sync --locked
if (-not (Test-Path -LiteralPath .env)) { Copy-Item .env.example .env }
```

On Linux, use these commands.

```sh
cd discord_bot
uv sync --locked
test -e .env || cp .env.example .env
```

Fill in the required settings from the table below in your local `.env`. If it already exists, edit it in place. Enter cloud credentials directly in Railway Variables. Keep credential values out of commits, terminal commands, and shared logs.

1. In the Discord Developer Portal, install the application in your server with the `bot` and `applications.commands` scopes. Copy the bot token and the destination’s numeric channel ID. A server text channel is the simplest destination.
2. Grant the bot **View Channel**, **Send Messages**, and **Embed Links** in the destination. Threads require **Send Messages in Threads** in place of **Send Messages**. Allow the intended users to use application commands. The bot uses default intents.
3. Ask the Firebase maintainer for a dedicated Email/Password identity and the project’s web API key and HTTPS Realtime Database URL. Grant read access to `/status/gateway` and `/telemetry/latest`, plus the paths required for any optional monitors below. Use a separate identity from writers and administrators.

[Discord app setup](https://docs.discord.com/developers/quick-start/getting-started) · [Discord permissions](https://docs.discord.com/developers/topics/permissions) · [Firebase Auth REST API](https://firebase.google.com/docs/reference/rest/auth)

| Environment variable           | Local default           | Meaning                                                                                                                                |
| ------------------------------ | ----------------------- | -------------------------------------------------------------------------------------------------------------------------------------- |
| `DISCORD_TOKEN`                | Required                | Bot token from the Discord Developer Portal                                                                                            |
| `DISCORD_ALERT_CHANNEL_ID`     | Required                | Positive numeric ID of the destination channel or thread                                                                               |
| `FIREBASE_API_KEY`             | Required                | Firebase project’s web API key                                                                                                         |
| `FIREBASE_DB_URL`              | Required                | HTTPS Realtime Database root URL without credentials, path, query, or fragment                                                         |
| `FIREBASE_EMAIL`               | Required                | Dedicated Firebase Auth account email                                                                                                  |
| `FIREBASE_PASSWORD`            | Required                | Firebase Auth account password                                                                                                         |
| `ALERT_DB_PATH`                | `discord_bot/alerts.db` | SQLite database file. Use `/data/alerts.db` on Railway.                                                                                |
| `GATEWAY_TIMEOUT_SECONDS`      | `30`                    | Maximum gateway sample age, inclusive                                                                                                  |
| `SENSOR_TIMEOUT_SECONDS`       | `40`                    | Maximum age of a sensor node’s sample, inclusive                                                                                       |
| `EXPECTED_SENSOR_NODES`        | Empty                   | Comma-separated Firebase node IDs confirmed for your deployment                                                                        |
| `SENSOR_STARTUP_GRACE_SECONDS` | `40`                    | Time after the monitor starts before first alerting on absent expected nodes. Set `0` to alert on the first successful telemetry read. |
| `VISION_MONITORING_ENABLED` | `false` | Read `/vision/result` and report camera detection changes and feed health. |
| `VISION_TIMEOUT_SECONDS` | `30` | Maximum camera capture and inference result age. |
| `ACTIVITY_MONITORING_ENABLED` | `false` | Read `/activity/latest` and page through `/activity/events`. |
| `ACTIVITY_TIMEOUT_SECONDS` | `60` | Age at which `/status` labels the last activity report stale. Older retained events can still be delivered. |
| `ACTIVITY_INCLUDE_SIMULATED` | `false` | Deliver explicitly labeled simulation and dry-run notifications. `/status` labels those modes whenever displayed. |

Process environment variables take precedence over `.env`. Timing values are finite seconds. Freshness timeouts must be positive and startup grace can be zero. With no expected IDs configured, the monitor discovers nodes from Firebase and remembers previously observed IDs in SQLite.

### Start and stop locally

Run the bot from `discord_bot/` with Internet access.

```sh
uv run main.py
```

Press `Ctrl+C` in that terminal to stop the local process. Run **one bot instance at a time**. Stop the Railway deployment before starting locally, and stop the local process before deploying or resuming on Railway. If `/status` shows a failed monitor, inspect the logs and restart the process after resolving the issue.

### Run the tests

From `discord_bot/`, run the full automated suite with the locked, preinstalled dependencies.

```sh
uv run --offline --no-sync python -m unittest discover -s tests -v
```

The suite uses mock Discord and Firebase clients, fake credentials, and temporary SQLite databases. It exercises configured database paths, startup and runtime storage failures, delivery failures, restarts, ordering, partial batches, auth retry and concurrency, status and sensor responses, and malformed or stale data.

## Vision and activity monitoring

Set the desired enable flags in `discord_bot/.env` locally or in Railway Variables for the worker. Grant the bot read access to `/vision/result` for vision and to `/activity/latest` and `/activity/events` for activity. The publisher has its own identity and [activity event contract](../docs/activity-events.md). `/status` shows camera age and detection, latest reported activity and age, and unavailable or incomplete feeds. Gateway, sensor, vision, and activity reads are evaluated independently.

- **Vision.** The first fresh frame establishes a silent baseline even if it shows an eraser. Later fresh changes report object detected with label and confidence, or object no longer detected. The worker's `src_key` ties the capture timestamp, image length, and image suffix to the result. Duplicate and older frames are ignored. Distinct frames tied on both timestamps are evaluated in observation order. The bot remembers up to 64 keys for a capture timestamp and then waits for the next timestamp. Stale, malformed, missing, or unreadable data produces a feed alert and preserves the previous detection. A fresh current frame resumes the feed. Frame identity and detection persist across restarts. The feed exposes the latest processed image, so a transition between polls can be missed. The controller selects its own target independently of these camera alerts.
- **Activity.** Alerts describe controller idle, searching, target lock, alignment, approach phase, selected target loss, pickup start, verification, and the terminal verified, unverified, or failed/aborted outcome. The terminal alert also reports that the attempt ended. A fresh Discord database starts at the existing head without replaying old events. Subsequent starts catch up from the stored cursor while events are retained. Missing or malformed history is reported. Simulation and dry-run notifications are opt-in and labeled. Activity freshness measures the age of the last report.

## Railway setup

### Create and configure the service

1. Create a [Railway account](https://railway.com/), open the dashboard, and create an **Empty Project**. On the project canvas, select **New → Empty Service** and name it `discord-bot`. [Railway project and service setup](https://docs.railway.com/deployments/monorepo)
2. In the service's **Variables** tab, enter the six required values from the environment table above. They are `DISCORD_TOKEN`, `DISCORD_ALERT_CHANNEL_ID`, `FIREBASE_API_KEY`, `FIREBASE_DB_URL`, `FIREBASE_EMAIL`, and `FIREBASE_PASSWORD`. Set any optional monitoring values you need for this environment. [Railway Variables](https://docs.railway.com/variables)
3. From the project canvas, add a **Volume**, attach it to `discord-bot`, and set its mount path to `/data`. In the service's **Variables** tab, set `ALERT_DB_PATH=/data/alerts.db` and `RAILWAY_RUN_UID=0`. Railway mounts the volume as root. The container entrypoint sets ownership on the volume directory and any existing root-owned SQLite files, then switches to UID and GID `10001` before starting the bot. Apply both variables before deploying the updated image. [Railway volume permissions](https://docs.railway.com/volumes#permissions)
4. Configure one replica and the **On Failure** restart policy. Disable Serverless if your plan exposes that setting. Leave the HTTP health check path and public networking unset. The worker uses outbound connections to Discord and Firebase, so leave `PORT` unset as well. Leave the root directory and build command at their defaults for the CLI upload. Leave the start command at its default so Railway runs the Docker entrypoint. [Railway restart policies](https://docs.railway.com/deployments/restart-policy) · [Railway start command](https://docs.railway.com/deployments/start-command)
5. Open **Details** in the canvas's staged changes banner and review the changes. Hold `Alt` (`Option` on macOS) while clicking **Deploy** to apply them without triggering a redeploy. Apply any pending configuration before uploading the bot. [Railway staged changes](https://docs.railway.com/deployments/staged-changes)

If you later deploy through a connected GitHub source, select `feature/discord-railway` and set that service's **Root Directory** to `/discord_bot`. [Railway monorepo settings](https://docs.railway.com/deployments/monorepo)

### Link and deploy from the CLI

With Node.js and npm installed, run the following from the repository root on `feature/discord-railway`.

```sh
cd discord_bot
npm install -g @railway/cli
railway login
railway link
railway service
```

Complete the browser login, select the workspace, project, and environment you configured when prompted by `railway link`, then select `discord-bot` with `railway service`. Run `railway status` to confirm the target. [Railway CLI installation](https://docs.railway.com/cli) · [Project linking](https://docs.railway.com/cli/link) · [Service linking](https://docs.railway.com/cli/service)

Stop the local bot before uploading. If preserving an existing alert queue, follow the [SQLite migration steps](#notification-delivery-and-sqlite) before starting the Railway worker. Run this command from inside `discord_bot/`.

```sh
railway up . --path-as-root --service discord-bot
```

The CLI uploads the current contents of `discord_bot/` as the deployment root and follows `.gitignore`. Keep private files outside the upload or covered by those ignore rules. The Dockerfile uses Linux Python 3.14 and `uv sync --locked --no-dev --no-build` to install dependencies from wheels pinned in `uv.lock`. Its build context allowlist includes the bot source and dependency metadata. [Railway CLI deployment](https://docs.railway.com/cli/up)

## Railway management

### Check status and logs

Run management commands from the linked `discord_bot/` directory. Use `railway status` to see the environment, deployment, and attached volume. Use `railway logs` to stream the worker's logs or `railway logs --lines 100` to fetch a snapshot. After deployment, look for `Logged in as` and `Robot monitoring started` in the logs, then run `/status` in Discord to verify polling and alert delivery. [Railway status](https://docs.railway.com/cli/status) · [Railway logs](https://docs.railway.com/cli/logs)

Press `Ctrl+C` in `railway logs` to exit the local log viewer. The Railway worker keeps running when you close the terminal or turn off your computer.

### Stop compute or bring the bot back

To conserve credits, check the target with `railway status`, then run `railway down --service discord-bot` and confirm. This removes the latest successful deployment and stops its compute. Keep the service and its `/data` volume attached. In the service's **Deployments** tab, verify that the deployment is **Removed** and that no other deployment is running or queued. [Railway stop command](https://docs.railway.com/cli/down) · [Railway deployment actions](https://docs.railway.com/deployments/deployment-actions)

To start the bot again after `railway down`, stop any local bot and run `railway up . --path-as-root --service discord-bot` from `discord_bot/`. This creates a fresh deployment on the same service and volume. To create a new deployment using previously uploaded source from an existing deployment, use `railway redeploy --service discord-bot`. [Railway deploy command](https://docs.railway.com/cli/up) · [Railway redeploy command](https://docs.railway.com/cli/redeploy)

### Restart and verify SQLite persistence

1. Let `/status` show that polling is running so the bot has had a chance to save alert states. Check that `alerts.db` appears under `/data` with `railway service files list /data --service discord-bot`. [Railway service files](https://docs.railway.com/cli/service#manage-files)
2. Run `railway restart --service discord-bot` and confirm. Railway restarts the existing image without rebuilding it. [Railway restart command](https://docs.railway.com/cli/restart)
3. Use `railway logs --lines 100` and check that the new startup line `Robot monitoring started with … saved alert states` reports a nonzero count after the previous run saved states. Confirm that `alerts.db` is still in `/data` and that `/status` shows polling and alert delivery have recovered. To check persistence across a new container, repeat the verification after `railway redeploy --service discord-bot`.

### Monitor usage and trial credits

Open the service's **Metrics** tab to see CPU, memory, disk, and network use. In **Workspace Settings → Usage**, review current and estimated costs and applied credits. Check the workspace billing or trial details for the remaining credit balance and expiry. `railway usage` shows a workspace usage summary from the CLI. [Railway metrics](https://docs.railway.com/observability/metrics) · [Project usage](https://docs.railway.com/projects/project-usage) · [Trial details](https://docs.railway.com/pricing/free-plan)

The retained volume may still incur storage charges or use credits while compute is stopped. [Railway billing](https://docs.railway.com/pricing/understanding-your-bill)

## Firebase payloads and slash commands

| Path                | Expected JSON                                                                                                                                                                      |
| ------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `/status/gateway`   | Object with `ts` in Unix seconds and Boolean `estop` and `obstacle`. Optional display fields are `wifi_rssi`, `uptime_s`, `free_heap`, and `buffered_items`.                       |
| `/telemetry/latest` | Object keyed by node ID. Each node includes `ts` in Unix seconds and may include `seq`, `temp_c`, `ldr_raw`, `pitch_deg`, `roll_deg`, `ultrasonic_cm`, `hw485_a0`, and `hw485_d0`. |

The standalone `firebase.py` diagnostic also checks `/commands/last_ack`. Use a separate diagnostic identity with read permission for that path if you need the check.

| Command    | Result                                                                                                                                                                              |
| ---------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `/ping`    | Shows Discord Gateway latency when available.                                                                                                                                       |
| `/status`  | Shows gateway freshness, reported safety flags, polling and delivery health, and enabled vision and activity feeds. |
| `/sensors` | Shows each usable sensor record, its freshness and validated readings. A valid sample older than 15 seconds may be labeled delayed until it crosses the configured stale threshold. |

The monitor reads gateway and telemetry independently. It alerts on emergency-stop and obstacle transitions, missing or malformed safety flags in fresh gateway data, stale or missing samples, malformed telemetry, and Firebase read failures and recovery. An invalid safety flag leaves the prior alert state intact. Invalid, future, or missing timestamps are treated as stale or unknown. Use synchronized clocks on the producer and bot host. Known nodes that disappear can alert immediately on a successful telemetry read. The startup grace applies to expected IDs with no prior state and no record in the current telemetry response.

The poll loop sleeps five seconds between iterations. Firebase reads, SQLite operations, and Discord delivery add to that time. The gateway default increased from 15 to 30 seconds because the checked-in firmware alternates gateway and telemetry writes and can wait up to about 10 seconds between attempts during continuous motion. This can leave about 20 seconds between gateway updates before network delay. The sensor timeout remains 40 seconds. Check the actual deployed cadence before adjusting either threshold. [Gateway firmware](../main_wheel_servo_sensor_firebase/main_wheel_servo_sensor_firebase.ino#L814)

The bot signs in using Firebase Auth, refreshes tokens before expiry, and retries a database read once after an HTTP `401`. A definitively rejected refresh token triggers one new sign-in attempt. Explicit sign-in rejections pause new sign-in attempts for 30 seconds. Temporary connection errors preserve cached credentials for retry. Auth and database requests use HTTPS and reject redirects.

## Notification delivery and SQLite

The monitor atomically writes the newest observed alert state and its notification text to SQLite. When `ALERT_DB_PATH` is unset or empty, local runs use `alerts.db` beside `main.py` and the container uses `/var/lib/discord-bot/alerts.db`. Railway uses `/data/alerts.db` as configured above. Each database has its own saved states and pending queue. A configured relative path is resolved from the process's starting working directory. Use an absolute path for a service. The database's parent directory must already exist, and startup exits with an `ALERT_DB_PATH` error if SQLite cannot open and write to the configured location.

Startup adds a metadata table for the vision baseline, accepted frame, and activity cursor. The bot commits this metadata alongside queued notifications. Existing saved states and queued messages carry forward. Keep the same Railway volume and `ALERT_DB_PATH=/data/alerts.db` across upgrades and restarts.

The worker sends queued rows in observation order and deletes a batch only after Discord accepts it. Batches respect the Discord embed description limit. Failed batches and later alerts stay queued for retry, including after a process restart. `/status` and the logs show delivery and runtime storage failures. Long outages can grow the queue, so check available disk space on the host. [Discord embed limits](https://docs.discord.com/developers/resources/message#embed-limits)

An existing database gains the queue table on startup and retains its saved alert states. Follow these steps when moving to another host.

1. Stop the old bot and wait for it to exit. Keep the new bot stopped while copying.
2. Back up the existing database, then restore it at the new worker's `ALERT_DB_PATH` (`/data/alerts.db` on Railway). With the default local settings, the source is `discord_bot/alerts.db`. If any SQLite journal or WAL sidecar files remain after shutdown, keep them with the database or use a consistent SQLite backup. Mount the Railway volume before restoring the files. Never copy a live database as a regular file.
3. Supply credentials separately. Confirm the new host uses the same robot Firebase project and intended Discord destination before starting it. Pending alerts go to the destination configured at startup.

Delivery is **at least once for durably queued alerts when storage is intact and Discord eventually accepts delivery**. A crash after Discord accepts a send, a timeout with an ambiguous result, or running multiple instances can produce duplicates. Polling only the latest snapshot can miss faults that start and clear between reads or while the bot is stopped. A stale heartbeat can reflect Wi-Fi, Firebase, clock, or publisher problems.

## Firmware and infrastructure follow-up

Physical robot integration testing remains pending, including device behavior and alert timing. Live Discord delivery and team Firebase access rules still require verification on the deployment.

- The checked-in Firebase producer hardcodes `estop = false`. The firmware team must publish the real E-stop state and verify activation and reset on hardware.
- The firmware can publish `obstacle = false` after an invalid ultrasonic measurement. The bot reports the flag it receives. The firmware team must distinguish clear from invalid or unavailable.
- Confirm the physical sensor IDs, heartbeat cadence during motion, and recovery behavior before configuring expected nodes. The checked-in publisher uses `robot_main`.
- Have the Firebase maintainer confirm the read-only rules. Have the project team confirm whether the bot account satisfies the proposal’s webhook design. If the project requires replay of brief faults, the producer needs a durable event feed.
