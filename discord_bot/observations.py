"""Consume camera snapshots and versioned pickup events independently of safety telemetry."""

import json
import re

from discord.utils import escape_markdown

from firebase import FirebaseError
from telemetry import sample_age


ACTIVITY_PAGE_SIZE = 100
VISION_KEYS_PER_CAPTURE = 64
MAX_SEQUENCE = 2**63 - 1
ACTIVITY_STATES = {
    "idle": "IDLE", "searching": "SEARCH", "target_locked": "SELECT", "aligning": "ALIGN",
    "approaching": "APPROACH", "pickup_started": "PICKUP", "verifying": "VERIFY",
    "pickup_verified": "COMPLETE", "pickup_unverified": "COMPLETE", "pickup_failed": "RECOVER",
}
OUTCOMES = {"pickup_verified": "verified", "pickup_unverified": "unverified", "pickup_failed": "failed"}
ACTIVITY_MESSAGES = {
    "idle": "💤 Robot controller idle",
    "searching": "🔍 Searching for target",
    "target_locked": "🎯 Target locked",
    "aligning": "🧭 Aligning with target",
    "approaching": "🚗 Controller entered approach phase",
    "target_lost": "⚠️ Selected target lost",
    "pickup_started": "🦾 Pickup sequence started (first arm command sent)",
    "verifying": "🔎 Verifying pickup",
    "pickup_verified": "✅ Pickup verified. Pickup attempt completed.",
    "pickup_unverified": "⚠️ Pickup attempt completed without verification.",
    "pickup_failed": "❌ Pickup attempt ended in failure or was aborted.",
}
MODE_PREFIX = {"hardware": "", "simulation": "[Simulation] ", "dry_run": "[Dry run] "}


def bounded_text(value, limit):
    return isinstance(value, str) and 0 < len(value) <= limit and bool(value.strip()) and value.isprintable()


def number_in(value, minimum, maximum):
    return type(value) in (int, float) and minimum <= value <= maximum


def valid_frame_key(key, captured):
    if not isinstance(key, str) or len(key) > 128:
        return False
    parts = re.fullmatch(r"(\d+(?:\.\d+)?):([1-9]\d*):([A-Za-z0-9+/= \t\r\n]{1,24})", key, flags=re.ASCII)
    if parts is None:
        return False
    timestamp, length, suffix = parts.groups()
    return float(timestamp) == captured and len(suffix) == min(int(length), 24)


def vision_snapshot(value, now, timeout):
    if not isinstance(value, dict) or type(value.get("found")) is not bool:
        return None, "Missing or malformed result"
    key, captured, finished = (value.get(name) for name in ("src_key", "src_ts", "done_at"))
    capture_age = sample_age({"ts": captured}, now)
    result_age = sample_age({"ts": finished}, now)
    if (capture_age is None or result_age is None or captured > finished
            or not valid_frame_key(key, captured)):
        return None, "Invalid frame identity or timestamp"
    if max(capture_age, result_age) > timeout:
        return None, f"Stale frame ({capture_age:.0f}s old)"
    frame = {"key": key, "captured": captured, "finished": finished, "found": value["found"]}
    label, confidence = value.get("label"), value.get("conf")
    if ((value["found"] or "label" in value) and not bounded_text(label, 80)
            or (value["found"] or "conf" in value) and not number_in(confidence, 0, 1)):
        return None, "Invalid detection label or confidence"
    if value["found"]:
        frame.update(label=label, confidence=confidence)
    reason = vision_geometry_error(value)
    return (None, reason) if reason else (frame, "")


def vision_geometry_error(value):
    for name, limits in {"cx": (-1, 1), "cy": (-1, 1), "area": (0, 1)}.items():
        if name in value and not number_in(value[name], *limits):
            return "Invalid detection geometry"
    if "bbox" in value:
        box = value["bbox"]
        if (not isinstance(box, list) or len(box) != 4 or any(type(point) is not int for point in box)
                or box[0] > box[2] or box[1] > box[3]):
            return "Invalid detection box"
    for name, minimum in (("img_w", 1), ("img_h", 1), ("infer_ms", 0)):
        if name in value and (type(value[name]) is not int or value[name] < minimum):
            return "Invalid image dimensions or inference time"
    return ""


def vision_status(frame, now):
    age = max(0, now - frame["captured"])
    detection = f"{escape_markdown(frame['label'])} ({frame['confidence']:.0%})" if frame["found"] else "No object detected"
    return f"{detection} · frame {age:.0f}s old"


def capture_keys(frame, previous):
    if previous is None:
        return []
    keys = previous.get("capture_keys", [previous["key"]]) if frame["captured"] == previous["captured"] else []
    replay = frame["key"] in keys and frame["key"] != previous["key"]
    older = (frame["captured"], frame["finished"]) < (previous["captured"], previous["finished"])
    if replay or older or (len(keys) >= VISION_KEYS_PER_CAPTURE and frame["key"] not in keys):
        return None
    return keys


def vision_transition(frame):
    if frame["found"]:
        return f"🎯 Object detected in camera frame · {escape_markdown(frame['label'])} ({frame['confidence']:.0%})"
    return "Object no longer detected in camera frame"


async def poll_vision(firebase, metadata, settings, now):
    changes, alerts = {}, []
    try:
        value = await firebase.get("/vision/result")
    except FirebaseError:
        frame, reason = None, "Firebase read failed"
    else:
        frame, reason = vision_snapshot(value, now(), settings.vision_timeout)

    old_unavailable = metadata.get("vision_unavailable")
    if frame is None:
        changes["vision_unavailable"] = True
        if old_unavailable is not True:
            alerts.append(f"⚠️ Vision data stale or unavailable. {reason}.")
        return changes, alerts, f"Unavailable · {reason}"

    previous = metadata.get("vision_frame")
    keys = capture_keys(frame, previous)
    if keys is None:
        status = "Unavailable · Waiting for a current frame" if old_unavailable else vision_status(previous, now())
        return changes, alerts, status

    changes["vision_unavailable"] = False
    if old_unavailable is True:
        alerts.append("✅ Vision data resumed")
    if previous is not None and frame["key"] == previous["key"]:
        return changes, alerts, vision_status(previous, now())

    frame["capture_keys"] = [*keys, frame["key"]]
    changes["vision_frame"] = frame
    if previous is not None and frame["found"] != previous["found"]:
        alerts.append(vision_transition(frame))
    return changes, alerts, vision_status(frame, now())


def activity_key(sequence):
    return f"e{sequence:019d}"


def positive_sequence(value):
    return type(value) is int and 0 < value <= MAX_SEQUENCE


def valid_activity(event):
    if not isinstance(event, dict) or type(event.get("schema_version")) is not int or event["schema_version"] != 1:
        return False
    for name in ("stream_id", "attempt_id"):
        value = event.get(name)
        if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{32}", value):
            return False
    if (not positive_sequence(event.get("stream_seq")) or not positive_sequence(event.get("sequence"))
            or event.get("event_id") != activity_key(event["stream_seq"])
            or not positive_sequence(event.get("ts"))):
        return False
    return valid_activity_state(event) and valid_activity_details(event)


def valid_activity_state(event):
    kind, state, mode, result = (event.get(name) for name in ("activity", "state", "mode", "result"))
    if not isinstance(kind, str) or not isinstance(mode, str) or mode not in MODE_PREFIX:
        return False
    if kind == "attempt_completed":
        return ((result in ("verified", "unverified") and state == "COMPLETE") or
                (result == "failed" and state == "RECOVER"))
    if kind == "target_lost":
        return state in ("ALIGN", "APPROACH") and result is None
    return (kind in ACTIVITY_STATES and state == ACTIVITY_STATES[kind]
            and result == OUTCOMES.get(kind))


def valid_activity_details(event):
    return (("target_id" not in event or positive_sequence(event["target_id"])) and
            ("target_label" not in event or bounded_text(event["target_label"], 80)) and
            ("reason" not in event or bounded_text(event["reason"], 256)))


def activity_message(event, *, details=False):
    kind = event["activity"]
    if kind == "attempt_completed":
        kind = next(name for name, result in OUTCOMES.items() if result == event["result"])
    message = MODE_PREFIX[event["mode"]] + ACTIVITY_MESSAGES[kind]
    if kind == "target_locked" and event.get("target_label"):
        message += f" · {escape_markdown(event['target_label'])}"
    if details and event.get("reason"):
        message += f" · {escape_markdown(event['reason'])}"
    return message


def event_page(payload):
    if payload is None:
        return []
    if not isinstance(payload, dict) or len(payload) > ACTIVITY_PAGE_SIZE:
        raise ValueError("Invalid activity page")
    items = []
    for key, value in payload.items():
        if not isinstance(key, str) or not re.fullmatch(r"e\d{19}", key, flags=re.ASCII):
            raise ValueError("Invalid activity event key")
        sequence = int(key[1:])
        if not positive_sequence(sequence):
            raise ValueError("Invalid activity stream sequence")
        items.append((sequence, value))
    return sorted(items)


def activity_problem(metadata, reason, summary=None):
    alerts = [] if metadata.get("activity_problem") == reason else [f"⚠️ Activity monitoring unavailable. {reason}."]
    status = f"Unavailable · {reason}"
    if summary is not None:
        status += f" · {summary}"
    return {"activity_problem": reason}, alerts, status


def missing_activity_stream(metadata, cursor):
    if cursor is not None and cursor["stream_id"] is not None:
        return activity_problem(metadata, "Previously observed activity stream is missing")
    changes = {"activity_problem": None}
    if cursor is None:
        changes["activity_cursor"] = {"stream_id": None, "stream_seq": 0}
    return changes, [], "Waiting for first event"


def activity_status(latest, age, timeout, metadata):
    latest_mode = metadata.get("activity_attempts", {}).get(latest["attempt_id"], {}).get("mode")
    if age < 0:
        status = "Latest event has a future timestamp"
    elif latest_mode not in (None, latest["mode"]):
        status = "Latest event changed the execution mode of an existing attempt"
    else:
        freshness = "Last report stale" if age > timeout else "Last reported"
        status = f"{freshness} {age:.0f}s ago · {activity_message(latest)}"
    return status


def start_activity_cursor(metadata, latest, age, status):
    if age < 0:
        return activity_problem(metadata, status)
    return {
        "activity_problem": None,
        "activity_cursor": {"stream_id": latest["stream_id"], "stream_seq": latest["stream_seq"]},
        "activity_attempts": {
            latest["attempt_id"]: {"sequence": latest["sequence"], "mode": latest["mode"]},
        },
    }, [], status


async def poll_activity(firebase, metadata, settings, now):
    changes, alerts = {"activity_problem": None}, []
    cursor = metadata.get("activity_cursor")
    try:
        latest = await firebase.get("/activity/latest")
    except FirebaseError:
        return activity_problem(metadata, "Firebase read failed")

    if latest is None:
        return missing_activity_stream(metadata, cursor)
    if not valid_activity(latest):
        return activity_problem(metadata, "Latest event is malformed")

    head = latest["stream_seq"]
    stream = latest["stream_id"]
    observed_at = now()
    age = observed_at - latest["ts"]
    status = activity_status(latest, age, settings.activity_timeout, metadata)
    if cursor is None:
        return start_activity_cursor(metadata, latest, age, status)
    after = cursor["stream_seq"]
    if cursor["stream_id"] not in (None, stream) or head < after:
        return activity_problem(metadata, "Activity stream identity or sequence changed unexpectedly")
    if head == after:
        if age < 0:
            return activity_problem(metadata, status)
        suffix = " · Earlier history incomplete" if metadata.get("activity_history_incomplete") else ""
        return changes, alerts, status + suffix

    query = {"orderBy": json.dumps("$key"), "startAt": json.dumps(activity_key(after + 1)),
             "endAt": json.dumps(activity_key(head)), "limitToFirst": str(ACTIVITY_PAGE_SIZE)}
    try:
        page = event_page(await firebase.get("/activity/events", query=query))
    except FirebaseError:
        return activity_problem(metadata, "Event history read failed", status)
    except ValueError:
        return activity_problem(metadata, "Event history contains invalid keys or exceeds the page size", status)

    return process_activity_page(page, latest, after, observed_at, status, metadata, settings)


def process_activity_page(page, latest, after, observed_at, status, metadata, settings):
    changes, alerts = {"activity_problem": None}, []
    head, stream = latest["stream_seq"], latest["stream_id"]
    entries = [(seq, event) for seq, event in page if after < seq <= head]
    if not entries:
        return activity_problem(metadata, "Expected event history is missing", status)

    issues = False
    attempts = metadata.get("activity_attempts", {}).copy()
    for sequence, event in entries:
        valid = valid_activity(event) and event["stream_id"] == stream and event["stream_seq"] == sequence
        if valid and event["ts"] > observed_at:
            problem, warnings, status = activity_problem(metadata, "Activity event has a future timestamp", status)
            changes.update(problem)
            alerts.extend(warnings)
            break
        issues |= sequence != after + 1
        after = sequence
        if not valid:
            issues = True
            continue
        issue, mode_changed, alert = record_activity_attempt(attempts, event, settings)
        issues |= issue
        if mode_changed and sequence == head:
            status = "Latest event changed the execution mode of an existing attempt"
        if alert:
            alerts.append(alert)
    if issues:
        alerts.insert(0, "⚠️ Activity history incomplete. Some events were missing, expired, or malformed.")
        changes["activity_history_incomplete"] = True
    changes["activity_cursor"] = {"stream_id": stream, "stream_seq": after}
    changes["activity_attempts"] = dict(list(attempts.items())[-128:])
    return changes, alerts, page_status(status, after, head, issues or metadata.get("activity_history_incomplete"))


def page_status(status, after, head, history_incomplete):
    if after < head:
        status += f" · {head - after} awaiting processing"
    if history_incomplete:
        status += " · Earlier history incomplete"
    return status


def record_activity_attempt(attempts, event, settings):
    attempt, ordinal = event["attempt_id"], event["sequence"]
    mode, kind = event["mode"], event["activity"]
    previous = attempts.pop(attempt, {"sequence": 0})
    if previous.get("mode") not in (None, mode):
        attempts[attempt] = previous
        return True, True, None
    if ordinal <= previous["sequence"]:
        attempts[attempt] = previous
        return False, False, None

    consecutive = ordinal == previous["sequence"] + 1
    eligible = mode == "hardware" or settings.activity_include_simulated
    redundant = (kind == "attempt_completed" and consecutive
                 and previous.get("notified_outcome") == event["result"])
    alert = activity_message(event, details=True) if eligible and not redundant else None
    attempts[attempt] = {"sequence": ordinal, "mode": mode,
                         "notified_outcome": OUTCOMES.get(kind) if eligible else None}
    return not consecutive, False, alert
