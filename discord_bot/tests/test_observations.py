import json
import sqlite3
import tempfile
import unittest
from contextlib import closing
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from config import MonitoringSettings
from firebase import FirebaseError
from monitor import MonitorHealth, monitor_robot
from observations import ACTIVITY_PAGE_SIZE, activity_key, poll_activity, poll_vision
from storage import AlertStorage


NOW = 1_800_000_000
STREAM = "a" * 32
ATTEMPT = "b" * 32


def vision(frame, *, found=False, age=0, **fields):
    timestamp = NOW - age
    result = {"src_key": f"{timestamp}:100:{frame:0<24}", "src_ts": timestamp, "done_at": timestamp, "found": found}
    if found:
        result.update(label="wrapped eraser", conf=0.83)
    return {**result, **fields}


def activity(seq, kind="searching", state="SEARCH", *, attempt=ATTEMPT, ordinal=None, **fields):
    return {"schema_version": 1, "event_id": activity_key(seq), "stream_id": STREAM,
            "stream_seq": seq, "attempt_id": attempt, "sequence": seq if ordinal is None else ordinal,
            "activity": kind, "state": state, "ts": NOW - 1, "mode": "hardware", **fields}


class MockFirebase:
    def __init__(self):
        self.records = {}
        self.events = {}
        self.queries = []

    async def get(self, path, *, query=None):
        if path == "/activity/events" and path not in self.records:
            self.queries.append(query)
            lower, upper = json.loads(query["startAt"]), json.loads(query["endAt"])
            keys = sorted(key for key in self.events if lower <= key <= upper)[:int(query["limitToFirst"])]
            # Firebase REST can return entries in any order.
            return {key: self.events[key] for key in reversed(keys)}
        result = self.records.get(path)
        if isinstance(result, FirebaseError):
            raise result
        return result

    def publish(self, *events):
        for event in events:
            self.events[event["event_id"]] = event
        self.records["/activity/latest"] = events[-1]


class ObservationTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.storage = AlertStorage(self.root / "alerts.db")
        self.firebase = MockFirebase()
        self.settings = MonitoringSettings(vision_enabled=True, activity_enabled=True)

    async def read_vision(self, value):
        self.firebase.records["/vision/result"] = value
        return await self.observe(poll_vision)

    async def observe(self, poll):
        metadata = self.storage.load_metadata()
        updates, alerts, status = await poll(self.firebase, metadata, self.settings, lambda: NOW)
        self.storage.save({}, alerts, updates)
        return alerts, status

    async def test_vision_positive_baseline_and_persisted_transitions(self):
        self.assertEqual((await self.read_vision(vision("frame1", found=True, age=4)))[0], [])
        self.storage = AlertStorage(self.storage.db_path)
        self.assertEqual((await self.read_vision(vision("frame1", age=4)))[0], [])
        self.assertEqual((await self.read_vision(vision("frame2", found=True, age=3)))[0], [])
        self.assertIn("no longer detected", (await self.read_vision(vision("frame3", age=2)))[0][0])
        self.assertEqual((await self.read_vision(vision("frame2", found=True, age=3)))[0], [])
        alerts, status = await self.read_vision(vision("frame4", found=True, age=1))
        self.assertIn("Object detected in camera frame", alerts[0])
        self.assertIn("wrapped eraser (83%)", alerts[0])
        self.assertIn("frame 1s old", status)
        self.assertEqual(self.storage.load_metadata()["vision_frame"]["key"], vision("frame4", age=1)["src_key"])

    async def test_vision_unavailable_and_read_failure_preserve_detection(self):
        await self.read_vision(vision("baseline", found=True, age=4))
        failures = [vision("old", age=60), vision("future", age=-1), None, {"found": False},
                    vision("invalidconf", found=True, conf=2.0), vision("!", age=2),
                    vision("wrongtimestamp", age=2, src_ts=NOW - 3), FirebaseError("test")]
        for index, value in enumerate(failures):
            alerts, status = await self.read_vision(value)
            self.assertIn("Unavailable", status)
            self.assertTrue(self.storage.load_metadata()["vision_frame"]["found"])
            self.assertEqual(len(alerts), int(index == 0))
            self.assertTrue(all("no longer detected" not in alert for alert in alerts))
        self.storage = AlertStorage(self.storage.db_path)
        alerts, _ = await self.read_vision(vision("new", found=True, age=1))
        self.assertEqual(alerts, ["✅ Vision data resumed"])

    async def test_recent_processing_cannot_make_old_capture_fresh(self):
        alerts, status = await self.read_vision(vision("stale", found=True, age=31, done_at=NOW))
        self.assertIn("stale", alerts[0])
        self.assertIn("31s old", status)

    async def test_distinct_same_second_frames_and_replayed_frame_survive_restart(self):
        first, second, third = (vision("first"), vision("second", found=True), vision("third"))
        self.assertEqual((await self.read_vision(first))[0], [])
        self.assertIn("Object detected", (await self.read_vision(second))[0][0])
        self.assertIn("Object no longer detected", (await self.read_vision(third))[0][0])
        self.storage = AlertStorage(self.storage.db_path)
        self.assertEqual((await self.read_vision(second))[0], [])
        self.assertEqual(self.storage.load_metadata()["vision_frame"]["key"], third["src_key"])

    async def test_vision_out_of_order_frame_does_not_announce_recovery(self):
        current = vision("current", found=True, age=1)
        await self.read_vision(current)
        await self.read_vision(FirebaseError("test outage"))
        alerts, status = await self.read_vision(vision("older", age=2))
        self.assertEqual(alerts, [])
        self.assertIn("Unavailable", status)
        self.assertEqual((await self.read_vision(current))[0], ["✅ Vision data resumed"])

    async def test_vision_accepts_worker_key_from_wrapped_base64(self):
        key = f"{NOW}:100:{'A' * 22}\r\n"
        _, status = await self.read_vision(vision("wrapped", found=True, src_key=key))
        self.assertIn("wrapped eraser", status)
        self.assertEqual(self.storage.load_metadata()["vision_frame"]["key"], key)

    async def test_activity_startup_baselines_then_paginates_ordered_history(self):
        self.firebase.publish(activity(1), activity(2, "aligning", "ALIGN"))
        self.assertEqual((await self.observe(poll_activity))[0], [])
        self.assertEqual(self.firebase.queries, [])
        self.firebase.publish(*(activity(i, "approaching", "APPROACH") for i in range(3, ACTIVITY_PAGE_SIZE + 5)))
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(len(alerts), ACTIVITY_PAGE_SIZE)
        self.assertIn("2 awaiting processing", status)
        self.assertEqual(self.firebase.queries[0]["startAt"], json.dumps(activity_key(3)))
        self.assertEqual(self.firebase.queries[0]["limitToFirst"], str(ACTIVITY_PAGE_SIZE))
        self.storage = AlertStorage(self.storage.db_path)
        self.assertEqual(len((await self.observe(poll_activity))[0]), 2)
        self.assertEqual((await self.observe(poll_activity))[0], [])

    async def test_activity_orders_rapid_events_deduplicates_and_labels_simulation(self):
        self.assertIn("Waiting for first event", (await self.observe(poll_activity))[1])
        self.settings = MonitoringSettings(activity_enabled=True, activity_include_simulated=True)
        self.firebase.publish(activity(1, "idle", "IDLE"), activity(2, "target_locked", "SELECT", target_label="eraser"),
                              activity(3, "aligning", "ALIGN"), activity(4, "aligning", "ALIGN", ordinal=3),
                              activity(5, "pickup_verified", "COMPLETE", attempt="c" * 32, ordinal=1,
                                       result="verified", mode="simulation"),
                              activity(6, "attempt_completed", "COMPLETE", attempt="c" * 32, ordinal=2,
                                       result="verified", mode="simulation"))
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(len(alerts), 4)
        self.assertIn("idle", alerts[0])
        self.assertIn("Target locked · eraser", alerts[1])
        self.assertIn("Aligning", alerts[2])
        self.assertIn("[Simulation]", alerts[3])
        self.assertIn("[Simulation]", status)
        self.assertEqual((await self.observe(poll_activity))[0], [])

    async def test_simulation_notifications_are_opt_in(self):
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "pickup_verified", "COMPLETE", mode="dry_run", result="verified"))
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(alerts, [])
        self.assertIn("[Dry run]", status)
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 1)

    async def test_expired_and_malformed_history_warn_and_catch_up(self):
        self.firebase.publish(activity(1))
        await self.observe(poll_activity)
        self.firebase.events.clear()
        self.firebase.publish(activity(8, "aligning", "ALIGN"), activity(9, "approaching", "APPROACH"),
                              activity(10, "verifying", "VERIFY"))
        self.firebase.events[activity_key(9)] = {"malformed": True}
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(len(alerts), 3)
        self.assertIn("history incomplete", alerts[0])
        self.assertIn("Aligning", alerts[1])
        self.assertIn("Verifying", alerts[2])
        self.assertIn("history incomplete", status)
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 10)
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(alerts, [])
        self.assertIn("history incomplete", status)

    async def test_missing_history_and_stream_reset_leave_cursor_unchanged(self):
        self.firebase.publish(activity(1))
        await self.observe(poll_activity)
        self.firebase.records["/activity/latest"] = activity(5)
        alerts, status = await self.observe(poll_activity)
        self.assertIn("history is missing", status)
        self.assertEqual(len(alerts), 1)
        self.assertEqual((await self.observe(poll_activity))[0], [])
        self.firebase.records["/activity/latest"] = activity(5, stream_id="c" * 32)
        self.assertIn("identity or sequence changed", (await self.observe(poll_activity))[1])
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 1)

    async def test_future_history_event_is_deferred_and_replayed_in_order_after_restart(self):
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "idle", "IDLE"),
                              activity(2, "target_locked", "SELECT", ts=NOW + 1),
                              activity(3, "aligning", "ALIGN"))
        alerts, status = await self.observe(poll_activity)
        self.assertTrue(any("idle" in alert for alert in alerts))
        self.assertTrue(all("Aligning" not in alert for alert in alerts))
        self.assertIn("future timestamp", status)
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 1)
        self.assertEqual((await self.observe(poll_activity))[0], [])

        self.storage = AlertStorage(self.storage.db_path)
        metadata = self.storage.load_metadata()
        changes, alerts, _ = await poll_activity(self.firebase, metadata, self.settings, lambda: NOW + 2)
        self.storage.save({}, alerts, changes)
        self.assertIn("Target locked", alerts[0])
        self.assertIn("Aligning", alerts[1])
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 3)

    async def test_future_head_is_not_baselined_or_allowed_to_hide_earlier_eligible_rows(self):
        self.firebase.publish(activity(1, ts=NOW + 1))
        self.assertIn("future timestamp", (await self.observe(poll_activity))[1])
        self.assertNotIn("activity_cursor", self.storage.load_metadata())
        self.firebase.records.clear()
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "idle", "IDLE"), activity(2, ts=NOW + 1))
        alerts, status = await self.observe(poll_activity)
        self.assertTrue(any("idle" in alert for alert in alerts))
        self.assertIn("future timestamp", status)
        self.assertEqual(self.storage.load_metadata()["activity_cursor"]["stream_seq"], 1)

    async def test_attempt_mode_cannot_change_to_hardware_across_restart(self):
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "idle", "IDLE", mode="simulation"))
        self.assertEqual((await self.observe(poll_activity))[0], [])
        self.storage = AlertStorage(self.storage.db_path)
        self.firebase.publish(activity(2, "pickup_verified", "COMPLETE", result="verified"))
        alerts, status = await self.observe(poll_activity)
        self.assertEqual(len(alerts), 1)
        self.assertIn("history incomplete", alerts[0])
        self.assertIn("changed the execution mode", status)
        self.assertNotIn("Pickup verified", status)

    async def test_metadata_and_outbox_rollback_together(self):
        with self.assertRaises(sqlite3.IntegrityError):
            self.storage.save({"estop": True}, [None], {"activity_cursor": {"stream_seq": 9}})
        self.assertEqual(self.storage.load_metadata(), {})
        self.assertEqual(self.storage.load(), {})
        with self.assertRaises(ValueError):
            self.storage.save({"estop": True}, ["Queued"], {"invalid": float("nan")})
        self.assertEqual(self.storage.pending(10), [])
        self.assertEqual(self.storage.load(), {})

    async def test_monitor_keeps_failures_independent_and_retries_durable_notifications(self):
        self.firebase.records.update({"/status/gateway": {"ts": NOW, "estop": True, "obstacle": False},
                                      "/telemetry/latest": {}, "/vision/result": FirebaseError("test")})
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "target_locked", "SELECT"))
        send = AsyncMock(side_effect=TimeoutError)
        health = MonitorHealth()

        async def run_once(sender):
            bot = SimpleNamespace(firebase=self.firebase, wait_until_ready=AsyncMock(),
                                  is_closed=Mock(side_effect=[False, True]),
                                  get_channel=Mock(return_value=SimpleNamespace(send=sender)))
            with patch("monitor.time.time", return_value=NOW), patch("monitor.asyncio.sleep", AsyncMock()):
                await monitor_robot(bot, 123, self.settings, health, self.storage)

        with self.assertLogs("monitor", "WARNING"):
            await run_once(send)
        pending = self.storage.pending(10)
        self.assertEqual(len(pending), 3)
        self.assertIn("Emergency stop active", pending[0][1])
        self.assertIn("Vision data", pending[1][1])
        self.assertIn("Target locked", pending[2][1])
        self.assertIn("Unavailable", health.vision)
        self.assertIn("Target locked", health.activity)
        self.assertEqual(health.polling, "Running")
        self.storage = AlertStorage(self.storage.db_path)
        self.firebase.records["/activity/latest"] = FirebaseError("test activity outage")
        self.firebase.records["/vision/result"] = vision("resumed", found=True)
        send = AsyncMock()
        await run_once(send)
        self.assertEqual(send.await_count, 1)
        batch = send.await_args.kwargs["embed"].description
        self.assertEqual(batch.count("Target locked"), 1)
        self.assertIn("Vision data resumed", batch)
        self.assertIn("Activity monitoring unavailable", batch)
        self.assertIn("wrapped eraser", health.vision)
        self.assertIn("Unavailable", health.activity)
        self.assertEqual(self.storage.pending(10), [])

    async def test_bad_optional_metadata_does_not_stop_base_polling_or_reset_cursor(self):
        with closing(sqlite3.connect(self.storage.db_path)) as conn, conn:
            conn.execute("INSERT INTO monitoring_metadata VALUES (?, ?)", ("activity_cursor", "invalid json"))
        self.firebase.records["/status/gateway"] = {"ts": NOW, "estop": True, "obstacle": False}
        sender = AsyncMock()
        bot = SimpleNamespace(firebase=self.firebase, wait_until_ready=AsyncMock(),
                              is_closed=Mock(side_effect=[False, True]),
                              get_channel=Mock(return_value=SimpleNamespace(send=sender)))
        health = MonitorHealth()
        with (patch("monitor.time.time", return_value=NOW), patch("monitor.asyncio.sleep", AsyncMock()),
              self.assertLogs("monitor", "WARNING")):
            await monitor_robot(bot, 123, self.settings, health, self.storage)
        self.assertIn("Emergency stop active", sender.await_args.kwargs["embed"].description)
        self.assertIn("metadata is invalid", health.vision)
        self.assertIn("metadata is invalid", health.activity)
        self.assertEqual(health.polling, "Running")
        with closing(sqlite3.connect(self.storage.db_path)) as conn:
            row = conn.execute("SELECT value FROM monitoring_metadata WHERE key = 'activity_cursor'").fetchone()
        self.assertEqual(row, ("invalid json",))

    async def test_unexpected_optional_check_failure_leaves_other_feeds_running(self):
        self.firebase.records["/status/gateway"] = {"ts": NOW, "estop": False, "obstacle": True}
        await self.observe(poll_activity)
        self.firebase.publish(activity(1, "target_locked", "SELECT"))
        sender = AsyncMock()
        bot = SimpleNamespace(firebase=self.firebase, wait_until_ready=AsyncMock(),
                              is_closed=Mock(side_effect=[False, True]),
                              get_channel=Mock(return_value=SimpleNamespace(send=sender)))
        health = MonitorHealth()
        with (patch("monitor.time.time", return_value=NOW), patch("monitor.asyncio.sleep", AsyncMock()),
              patch("monitor.poll_vision", AsyncMock(side_effect=RuntimeError("fake private Firebase response"))),
              self.assertLogs("monitor", "WARNING") as logs):
            await monitor_robot(bot, 123, self.settings, health, self.storage)
        message = sender.await_args.kwargs["embed"].description
        self.assertIn("Obstacle detected", message)
        self.assertIn("Target locked", message)
        self.assertIn("Monitoring check failed", health.vision)
        self.assertIn("RuntimeError", logs.output[0])
        self.assertNotIn("fake private Firebase response", logs.output[0])
