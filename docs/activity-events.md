# Pickup activity and camera notifications

The pickup controller can publish activity over HTTPS from a background worker. The Discord bot consumes it with its existing polling loop. Camera detections come from the separate `vision_worker.py` feed, which produces a result for each processed image.

## Enable the publisher

From the repository root, install the project's locked Python dependencies with `uv sync --locked`. Supply the settings in [the publisher environment example](../config/activity.env.example) to the controller process. Use a private environment file or your process manager's secret variables. The controller reads the process environment. Provide a Firebase Email/Password identity dedicated to this writer.

| Publisher variable | Default | Use |
| --- | --- | --- |
| `ACTIVITY_PUBLISH_ENABLED` | `false` | Set to `true` to publish controller activity. The position-only utility has no pickup controller. |
| `ACTIVITY_OUTBOX_PATH` | `pickup-activity.sqlite3` | Persistent local SQLite spool on the controller host. The directory must already exist. Relative values use the working directory. |
| `FIREBASE_DB_URL` | Required when enabled | HTTPS Realtime Database root URL |
| `FIREBASE_API_KEY` | Required when enabled | Firebase project's web API key |
| `FIREBASE_EMAIL`, `FIREBASE_PASSWORD` | Required when enabled | Dedicated publisher identity |

Start the existing controller normally. For an end-to-end simulation in a separate test Firebase project, set `ACTIVITY_PUBLISH_ENABLED=true`, supply the remaining settings in the controller environment, and run `uv run --locked python -m robot_pickup --simulate`. Keep simulation and production environments separate and use a distinct outbox per Firebase database.

Invalid settings, missing credentials, and publisher startup failures log a warning and leave local control available. If the worker cannot open or initialize its SQLite outbox, publication is disabled for that run. Fix the configuration or outbox and restart the controller when safe.

The publisher needs read access to `/activity/latest` and write access to `/activity/latest` and `/activity/events/<event_id>`, including deletion of expired event rows. It sends both writes in one multi-location `PATCH` at `/activity`. Grant the Discord identity read access to `/activity/latest` and `/activity/events` if activity monitoring is enabled, plus `/vision/result` if vision monitoring is enabled. Use a separate read-only Discord identity. Keep synchronized clocks on the publisher, camera, vision worker, and bot. [Firebase multi-location writes](https://firebase.google.com/docs/database/rest/save-data) · [Firebase query behavior](https://firebase.google.com/docs/database/rest/retrieve-data)

## Firebase activity contract

`/activity/latest` holds the full latest event. `/activity/events/<event_id>` stores the same event at its stable key. `event_id` consists of `e` followed by the 19-digit zero-padded `stream_seq`. Both are allocated from the durable controller outbox. The prefix and fixed width make Firebase key order match sequence order. Several events may share the same `ts`.

```json
{
  "schema_version": 1,
  "event_id": "e0000000000000000042",
  "stream_id": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
  "stream_seq": 42,
  "attempt_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
  "sequence": 4,
  "activity": "target_locked",
  "state": "SELECT",
  "ts": 1800000000,
  "target_id": 1,
  "target_label": "black-eraser",
  "mode": "hardware"
}
```

`stream_id` is a persistent UUID in the outbox. `attempt_id` is a new UUID per controller run, including its initial idle state. Both are encoded as 32 lowercase hexadecimal characters. `stream_seq` orders events across attempts and restarts. `sequence` starts at 1 for each attempt. `target_id` and `target_label` are optional controller observations. Terminal events include `result` (`verified`, `unverified`, or `failed`). `reason` can describe loss, failure, abort, or missing verification. `ts` is Unix seconds. `mode` is `hardware`, `simulation`, or `dry_run`. Hardware mode identifies a session using the real serial link. Actual movement and pickup require the associated hardware evidence.

| Activity | `state` | Evidence |
| --- | --- | --- |
| `idle` | `IDLE` | Controller initialized, awaiting activation. |
| `searching` | `SEARCH` | Controller entered search. Search can be stationary. |
| `target_locked` | `SELECT` | Controller committed to a tracked target after STOP acknowledgment. |
| `aligning`, `approaching` | `ALIGN`, `APPROACH` | Controller phases. Approach can include turning, braking, or waiting. |
| `target_lost` | `ALIGN` or `APPROACH` | Selected target was absent through its timeout. The controller attempts STOP before reporting the loss. |
| `pickup_started` | `PICKUP` | First arm command sent. |
| `verifying` | `VERIFY` | Matching arm completion messages received for the sequence. |
| `pickup_verified`, `pickup_unverified` | `COMPLETE` | Fresh grip feedback confirms holding, or verification timed out without evidence. |
| `pickup_failed` | `RECOVER` | Controller recorded failure or aborted. |
| `attempt_completed` | `COMPLETE` or `RECOVER` | Terminal attempt with its result. Discord combines this with the preceding outcome when available. |

### Ordering, retry, and retention

- Use **one publisher per Firebase activity stream** and preserve its outbox across runs. Reopening the SQLite file preserves stream identity and sequence. The publisher stops advancing if Firebase and the outbox disagree. Recover the original outbox or use a separate test database for a new stream. Independent publishers with their own outboxes require separate Firebase databases.
- The controller offers events to a 256-entry memory buffer without waiting for Firebase or SQLite. The background worker stages them in a 1,024-entry disk outbox, publishes oldest first, and removes the row after success. It uses a three-second socket timeout and backs off from one to 30 seconds on network or authentication errors. A lost reply retries the same key. Each successful update keeps latest and history consistent and prunes the event 1,024 positions behind the head.
- Full buffers drop the newest events and log the loss locally. The controller runs its existing stop and resource cleanup before waiting up to six seconds for the publisher. An in-progress publication may outlast that wait. Pending events committed to SQLite are replayed on the next publisher run. Events still in memory, including final outcome or abort events, can be lost if shutdown times out or the process exits abruptly. The age of retained Firebase history depends on the transition rate.
- A Discord database with no cursor baselines at the current latest event without announcing historical activity. An initially empty feed is tracked from the first event onward. After restart the bot resumes from the saved cursor, sorts each page by key, and reads up to 100 events per polling iteration. It waits at an otherwise valid event with a future timestamp while preserving earlier events already read. Gaps, malformed records, and conflicting execution modes within an observed attempt produce an incomplete-history warning. A missing page or a changed stream identity leaves the cursor in place and reports the problem. Losses before the publisher has durably staged an event may only be visible in controller logs or in a subsequent per-attempt sequence gap.

## Offline verification and hardware dependencies

Run the robot suite from the repository root and the Discord suite from `discord_bot/` after syncing their dependencies. Leave activity publication disabled. Both suites use mock services, temporary SQLite databases, or simulated hardware.

```sh
uv run --offline --no-sync python -m unittest discover -s tests -v
```

The actuator firmware still needs the real serial protocol, independent watchdog, sequence-correlated arm completion, and a real gripper or object-presence reading sampled after the final arm step. The bench and built-in simulation generate simulated feedback. `unverified` means the verification timeout elapsed without qualifying grip evidence. Confirm the actual firmware and hardware feedback before treating a hardware notification as physical confirmation. Returning, drop-off, and arrival remain outside the existing controller lifecycle. [Arduino feedback contract](arduino-protocol.md)
