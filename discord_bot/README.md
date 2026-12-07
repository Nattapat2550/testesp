# Pickup Robot Discord Monitor

The bot reads the pickup robot’s status and telemetry from Firebase Realtime Database and sends abnormal-condition and recovery alerts to Discord. It also provides `/ping`, `/status`, and `/sensors`. Its Firebase access is read-only, and the robot’s local safety system operates independently.

## Install and run

Use **Python 3.14** and **uv**. The bot has its own dependency lockfile and virtual environment. Run these commands from the repository root on Windows.

```powershell
cd discord_bot
uv sync --locked
if (-not (Test-Path -LiteralPath .env)) { Copy-Item .env.example .env }
```

On Linux, use the following commands.

```sh
cd discord_bot
uv sync --locked
test -e .env || cp .env.example .env
```

Fill in the new `.env` before starting the bot. Keep it private. An existing `.env` should be edited in place with the required settings.

1. In the Discord Developer Portal, install the application in your server with the `bot` and `applications.commands` scopes. Copy the bot token and the destination’s numeric channel ID. A server text channel is the simplest destination.
2. Grant the bot **View Channel**, **Send Messages**, and **Embed Links** in the destination. Threads require **Send Messages in Threads** in place of **Send Messages**. Allow the intended users to use application commands. The bot uses default intents.
3. Ask the Firebase maintainer for a dedicated Email/Password identity and the project’s web API key and HTTPS Realtime Database URL. Limit the bot identity to reads of `/status/gateway` and `/telemetry/latest` in the project’s Security Rules. Use a separate identity from writers and administrators.

[Discord app setup](https://docs.discord.com/developers/quick-start/getting-started) · [Discord permissions](https://docs.discord.com/developers/topics/permissions) · [Firebase Auth REST API](https://firebase.google.com/docs/reference/rest/auth)

```powershell
uv run --locked python main.py
```

Run **one bot instance** with one SQLite database. Keep the process running on a host with Internet access for continuous monitoring. Press `Ctrl+C` to stop it. If `/status` shows a failed monitor, inspect the logs and restart the process after resolving the issue.

| Environment variable | Default | Meaning |
| --- | --- | --- |
| `DISCORD_TOKEN` | Required | Bot token from the Discord Developer Portal |
| `DISCORD_ALERT_CHANNEL_ID` | Required | Positive numeric ID of the destination channel or thread |
| `FIREBASE_API_KEY` | Required | Firebase project’s web API key |
| `FIREBASE_DB_URL` | Required | HTTPS Realtime Database root URL without credentials, path, query, or fragment |
| `FIREBASE_EMAIL` | Required | Dedicated Firebase Auth account email |
| `FIREBASE_PASSWORD` | Required | Firebase Auth account password |
| `ALERT_DB_PATH` | `discord_bot/alerts.db` | SQLite database file. Use `/data/alerts.db` on Railway. |
| `GATEWAY_TIMEOUT_SECONDS` | `30` | Maximum gateway sample age, inclusive |
| `SENSOR_TIMEOUT_SECONDS` | `40` | Maximum age of a sensor node’s sample, inclusive |
| `EXPECTED_SENSOR_NODES` | Empty | Comma-separated Firebase node IDs confirmed for your deployment |
| `SENSOR_STARTUP_GRACE_SECONDS` | `40` | Time after the monitor starts before first alerting on absent expected nodes. Set `0` to alert on the first successful telemetry read. |

Process environment variables take precedence over `.env`. Timing values are finite seconds. Freshness timeouts must be positive and startup grace can be zero. With no expected IDs configured, the monitor discovers nodes from Firebase and remembers previously observed IDs in SQLite.

## Railway deployment

1. When ready to deploy, connect a Railway service to the repository and select the `feature/discord-railway` source branch. Set the service **Root Directory** to `/discord_bot`. Railway detects the `Dockerfile` there. Leave build and start overrides empty so the image supplies both commands. [Railway monorepo settings](https://docs.railway.com/deployments/monorepo) · [Railway Dockerfile builds](https://docs.railway.com/builds/dockerfiles)
2. Attach a persistent volume to the service at `/data`. Set `ALERT_DB_PATH=/data/alerts.db` and enter the six required Discord and Firebase settings from the table in Railway Variables. A fresh database is created on first startup if the mounted directory is writable. [Railway volumes](https://docs.railway.com/volumes)
3. Use one replica with Serverless disabled and the **On Failure** restart policy. Leave the HTTP health check path and public networking unset. This worker uses outbound connections to Discord and Firebase and requires no `PORT` setting. [Railway restart policies](https://docs.railway.com/deployments/restart-policy)
4. After the first deployment, check the service logs for Discord login and `Robot monitoring started`. Run `/status` in Discord to verify polling and alert delivery. If carrying over an existing alert queue, follow the SQLite migration steps below before starting the Railway worker.

The Docker build uses Linux Python 3.14 and `uv sync --locked --no-dev` to install the dependencies from `uv.lock`. Its start command runs `main.py` with the environment built into the image. The build context allowlist includes the bot source and dependency metadata. Keep credentials in Railway Variables and database files on the volume.

## Firebase payloads and slash commands

| Path | Expected JSON |
| --- | --- |
| `/status/gateway` | Object with `ts` in Unix seconds and Boolean `estop` and `obstacle`. Optional display fields are `wifi_rssi`, `uptime_s`, `free_heap`, and `buffered_items`. |
| `/telemetry/latest` | Object keyed by node ID. Each node includes `ts` in Unix seconds and may include `seq`, `temp_c`, `ldr_raw`, `pitch_deg`, `roll_deg`, `ultrasonic_cm`, `hw485_a0`, and `hw485_d0`. |

The standalone `firebase.py` diagnostic also checks `/commands/last_ack`. Use a separate diagnostic identity with read permission for that path if you need the check.

| Command | Result |
| --- | --- |
| `/ping` | Shows Discord Gateway latency when available. |
| `/status` | Shows gateway freshness, reported safety flags, and polling and delivery health. |
| `/sensors` | Shows each usable sensor record, its freshness and validated readings. A valid sample older than 15 seconds may be labeled delayed until it crosses the configured stale threshold. |

The monitor reads gateway and telemetry independently. It alerts on emergency-stop and obstacle transitions, missing or malformed safety flags in fresh gateway data, stale or missing samples, malformed telemetry, and Firebase read failures and recovery. An invalid safety flag leaves the prior alert state intact. Invalid, future, or missing timestamps are treated as stale or unknown. Use synchronized clocks on the producer and bot host. Known nodes that disappear can alert immediately on a successful telemetry read. The startup grace applies to expected IDs with no prior state and no record in the current telemetry response.

The poll loop sleeps five seconds between iterations. Firebase reads, SQLite operations, and Discord delivery add to that time. The gateway default increased from 15 to 30 seconds because the checked-in firmware alternates gateway and telemetry writes and can wait up to about 10 seconds between attempts during continuous motion. This can leave about 20 seconds between gateway updates before network delay. The sensor timeout remains 40 seconds. Check the actual deployed cadence before adjusting either threshold. [Gateway firmware](../main_wheel_servo_sensor_firebase/main_wheel_servo_sensor_firebase.ino#L814)

The bot signs in using Firebase Auth, refreshes tokens before expiry, and retries a database read once after an HTTP `401`. A definitively rejected refresh token triggers one new sign-in attempt. Explicit sign-in rejections pause new sign-in attempts for 30 seconds. Temporary connection errors preserve cached credentials for retry. Auth and database requests use HTTPS and reject redirects.

## Notification delivery and SQLite

The monitor atomically writes the newest observed alert state and its notification text to SQLite. When `ALERT_DB_PATH` is unset or empty, the file is `alerts.db` beside `main.py`. A configured relative path is resolved from the process's starting working directory. Use an absolute path for a service. The database's parent directory must already exist, and startup exits with an `ALERT_DB_PATH` error if SQLite cannot open and write to the configured location.

The worker sends queued rows in observation order and deletes a batch only after Discord accepts it. Batches respect the Discord embed description limit. Failed batches and later alerts stay queued for retry, including after a process restart. `/status` and the logs show delivery and runtime storage failures. Long outages can grow the queue, so check available disk space on the host. [Discord embed limits](https://docs.discord.com/developers/resources/message#embed-limits)

An existing database gains the queue table on startup and retains its saved alert states. Follow these steps when moving to another host.

1. Stop the old bot and wait for it to exit. Keep the new bot stopped while copying.
2. Back up the existing database, then restore it at the new worker's `ALERT_DB_PATH` (`/data/alerts.db` on Railway). With the default local settings, the source is `discord_bot/alerts.db`. If any SQLite journal or WAL sidecar files remain after shutdown, keep them with the database or use a consistent SQLite backup. Mount the Railway volume before restoring the files. Never copy a live database as a regular file.
3. Supply credentials separately. Confirm the new host uses the same robot Firebase project and intended Discord destination before starting it. Pending alerts go to the destination configured at startup.

Delivery is **at least once for durably queued alerts when storage is intact and Discord eventually accepts delivery**. A crash after Discord accepts a send, a timeout with an ambiguous result, or running multiple instances can produce duplicates. Polling only the latest snapshot can miss faults that start and clear between reads or while the bot is stopped. A stale heartbeat can reflect Wi-Fi, Firebase, clock, or publisher problems.

## Testing and verification

Run the simulated suite from `discord_bot/`.

```powershell
uv run python -m unittest discover -s tests -v
```

With the locked dependencies already synced, use `uv run --offline --no-sync python -m unittest discover -s tests -v` to keep uv offline as well. The suite uses mock Discord and Firebase clients, fake credentials, and temporary SQLite databases. It exercises configured database paths, startup and runtime storage failures, delivery failures, restarts, ordering, partial batches, auth retry and concurrency, status and sensor responses, and malformed or stale data.

Live Discord delivery, team Firebase access rules, device behavior, and physical alert timing still require verification.

## Firmware and infrastructure follow-up

- The checked-in Firebase producer hardcodes `estop = false`. The firmware team must publish the real E-stop state and verify activation and reset on hardware.
- The firmware can publish `obstacle = false` after an invalid ultrasonic measurement. The bot reports the flag it receives. The firmware team must distinguish clear from invalid or unavailable.
- Confirm the physical sensor IDs, heartbeat cadence during motion, and recovery behavior before configuring expected nodes. The checked-in publisher uses `robot_main`.
- Have the Firebase maintainer confirm the read-only rules. Have the project team confirm whether the bot account satisfies the proposal’s webhook design. If the project requires replay of brief faults, the producer needs a durable event feed.
