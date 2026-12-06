# Pickup Robot Discord Monitor

A Discord monitoring bot for the Voice-Driven
Autonomous Mobile Manipulator with AI-Based
Obstacle Avoidance project.

The bot retrieves robot telemetry and status from
Firebase Realtime Database and automatically
notifies users when abnormal conditions occur.

## Features

- Robot gateway status monitoring
- Sensor telemetry monitoring
- Emergency stop notifications
- Obstacle detection notifications
- Stale gateway and sensor data detection
- Firebase connection failure notifications
- Recovery notifications
- Duplicate alert prevention
- Persistent alert states using SQLite
- Automatic Firebase authentication token refresh

## Architecture

ESP32 Gateway
|
v
Firebase Realtime Database
|
v
Python Discord Bot
|
v
Discord Server

The bot only reads Firebase data. It does not
send commands to or directly control the robot.

## Technologies

- Python
- uv
- discord.py
- aiohttp
- python-dotenv
- SQLite
- Firebase Realtime Database

## Installation

Navigate to the Discord bot directory:

```bash
cd discord_bot
```

Install the locked dependencies:

```bash
uv sync --locked
```

## Configuration

Copy `.env.example` to `.env`.

For Windows PowerShell:

```powershell
Copy-Item .env.example .env
```

Configure the following environment variables:

| Variable                 | Description                      |
| ------------------------ | -------------------------------- |
| DISCORD_TOKEN            | Discord bot authentication token |
| DISCORD_ALERT_CHANNEL_ID | Notification channel ID          |
| FIREBASE_API_KEY         | Firebase project API key         |
| FIREBASE_DB_URL          | Firebase database URL            |
| FIREBASE_EMAIL           | Firebase authentication email    |
| FIREBASE_PASSWORD        | Firebase authentication password |

Obtain authorized credentials from the project team.
Use a dedicated read-only Firebase account if available.

Never commit or publicly share the `.env` file.

## Running the Bot

```bash
uv run main.py
```

The bot must remain running to provide automatic
monitoring and notifications.

Run only one monitoring instance at a time.

Press Ctrl+C to stop the bot.

## Slash Commands

| Command  | Description                    |
| -------- | ------------------------------ |
| /ping    | Check Discord bot connectivity |
| /status  | Display robot gateway status   |
| /sensors | Display latest sensor readings |

## Automatic Notifications

The bot monitors the following conditions:

- Emergency stop activation and recovery
- Obstacle detection and recovery
- Stale gateway status and recovery
- Stale sensor telemetry and recovery
- Firebase connection failure and recovery

Repeated notifications are suppressed while
the same abnormal condition remains active.

## Monitoring Configuration

| Parameter                 | Value      |
| ------------------------- | ---------- |
| Polling interval          | 5 seconds  |
| Gateway freshness timeout | 15 seconds |
| Sensor freshness timeout  | 40 seconds |

The polling interval excludes network request time.

The freshness thresholds follow the existing
project dashboard's monitoring conventions.

These are monitoring thresholds, not physical
robot safety thresholds.

## Firebase Data Sources

| Path              | Purpose                         |
| ----------------- | ------------------------------- |
| /status/gateway   | Gateway status and safety flags |
| /telemetry/latest | Latest sensor measurements      |

## Project Structure

```text
discord_bot/
├── main.py
├── firebase.py
├── monitor.py
├── storage.py
├── tests/
│   ├── __init__.py
│   └── test_monitor.py
├── .env.example
├── .gitignore
├── .python-version
├── pyproject.toml
├── uv.lock
└── README.md
```

### File Responsibilities

- main.py: Discord client and slash commands.
- firebase.py: Firebase authentication and REST reads.
- monitor.py: Background monitoring and alert detection.
- storage.py: Persistent alert state management.
- tests/: Automated simulated monitoring tests.

## Alert Persistence

The bot automatically creates a local SQLite database
named `alerts.db`.

This database remembers previous abnormal conditions
and prevents repeated alerts after ordinary restarts.

The database and its runtime files are excluded from
Git.

## Testing

Run automated tests with:

```bash
uv run python -m unittest discover -s tests -v
```

The tests simulate:

- Normal operating conditions
- Emergency stop and recovery
- Obstacle detection and recovery
- Gateway and sensor staleness and recovery
- Firebase connection failure and recovery
- Alert persistence across restarts

Tests use mocked Firebase responses, a mocked Discord
channel, and a temporary SQLite database.

No physical robot is required.

## Verification Status

- Discord connectivity: Verified
- Firebase authentication and reads: Verified
- Slash commands: Verified
- Automatic stale-data notifications: Verified
- Duplicate prevention: Verified
- SQLite restart persistence: Verified
- Automated monitoring tests: 6/6 passed
- Live hardware fault and recovery testing: Pending
- Live Firebase token expiration testing: Pending

## Limitations

- Monitoring requires an active bot process.
- Internet connectivity is required.
- Short events between polling cycles may be missed.
- Stale Firebase data does not necessarily mean
  the robot has physically disconnected.
- Exactly-once notification delivery is not guaranteed
  during crashes or multiple running instances.
- The bot is a monitoring tool, not a safety controller.

The robot's local safety system must operate
independently of Discord and Firebase.
