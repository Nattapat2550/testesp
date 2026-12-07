import os
import sqlite3
import tempfile
import unittest
from contextlib import closing
from pathlib import Path
from threading import Event, get_ident
from types import SimpleNamespace
from unittest.mock import Mock, patch

from robot_pickup.activity import (RETENTION, ActivityOutbox, ActivityPublisher, ActivityRecorder,
                                   FirebaseActivityWriter, PublicationError, activity_recorder, event_key)
from robot_pickup.__main__ import _run_camera, _run_simulation
from robot_pickup.communication.commands import STOP, MockArduino
from robot_pickup.config import load_config
from robot_pickup.control.controller import State
from robot_pickup.simulation import Simulation
from test_controller import Rig


ACTIVITY_ENV = {
    "ACTIVITY_PUBLISH_ENABLED": "true",
    "FIREBASE_DB_URL": "https://firebase.invalid/",
    "FIREBASE_API_KEY": "fake-config-key",
    "FIREBASE_EMAIL": "test@example.invalid",
    "FIREBASE_PASSWORD": "fake-config-password",
}


class MemoryWriter:
    def __init__(self):
        self.events = {}
        self.head = None
        self.calls = []
        self.lose_reply = False

    def latest(self):
        return self.head

    def publish(self, event):
        self.calls.append(event)
        self.events[event["event_id"]] = event
        self.head = event
        if self.lose_reply:
            self.lose_reply = False
            raise PublicationError("simulated lost reply")


class ControllerActivityTests(unittest.TestCase):
    def test_success_and_abort_have_identical_control_traces_with_or_without_reporting(self):
        def simulate(recorder, stop_after):
            demo = Simulation(load_config(None), recorder)
            trace = []
            for _ in range(stop_after):
                _, status = demo.step()
                trace.append(status)
                if demo.controller.terminal:
                    break
            demo.stop()
            return trace, demo.arduino.history, demo.controller.state, demo.controller.result

        for stop_after in (4, 1000):
            with self.subTest(stop_after=stop_after):
                baseline = simulate(None, stop_after)
                events = []
                self.assertEqual(simulate(ActivityRecorder(events.append, "simulation"), stop_after), baseline)
                self.assertEqual(events[-1]["activity"], "attempt_completed")
                broken = Mock(side_effect=RuntimeError("fake private error"))
                with self.assertLogs("robot_pickup.control.controller", "ERROR"):
                    self.assertEqual(simulate(ActivityRecorder(broken, "simulation"), stop_after), baseline)

    def test_simulation_publishes_successful_attempt_with_one_identity(self):
        events = []
        demo = Simulation(load_config(None), ActivityRecorder(events.append, "simulation"))
        for _ in range(1000):
            demo.step()
            if demo.controller.terminal:
                break
        activities = [event["activity"] for event in events]
        self.assertEqual(activities, ["idle", "searching", "target_locked", "aligning", "approaching",
                                      "pickup_started", "verifying", "pickup_verified", "attempt_completed"])
        self.assertEqual({event["mode"] for event in events}, {"simulation"})
        self.assertEqual(len({event["attempt_id"] for event in events}), 1)
        self.assertEqual([event["sequence"] for event in events], list(range(1, len(events) + 1)))
        self.assertEqual(events[-1]["result"], "verified")

    def test_missing_and_negative_grip_feedback_have_distinct_results(self):
        for holding, expected in ((None, "unverified"), (False, "failed")):
            with self.subTest(expected=expected):
                events = []
                rig = Rig(MockArduino(on_action=lambda _, holding=holding: holding), activity=ActivityRecorder(events.append, "dry_run"))
                rig.controller.activate(rig.now)
                rig.reach(State.APPROACH)
                for _ in range(160):
                    rig.step(cm=11.0)
                    if rig.controller.terminal:
                        break
                self.assertEqual([event["activity"] for event in events[-2:]], [f"pickup_{expected}", "attempt_completed"])
                self.assertEqual(events[-1]["result"], expected)
                self.assertEqual(events[-1]["mode"], "dry_run")

    def test_target_loss_records_abort_after_stop(self):
        events = []
        rig = Rig(activity=ActivityRecorder(events.append, "hardware"))
        rig.controller.activate(rig.now)
        rig.reach(State.APPROACH)
        for _ in range(30):
            rig.step(objects=())
            if rig.controller.terminal:
                break
        self.assertEqual(rig.arduino.history[-1].command, STOP)
        self.assertEqual([event["activity"] for event in events[-3:]],
                         ["target_lost", "pickup_failed", "attempt_completed"])
        self.assertEqual(events[-3]["target_id"], 1)
        self.assertEqual(events[-1]["reason"], "selected target was lost")

    def test_reporting_failure_does_not_interrupt_stop_or_state_change(self):
        sink = Mock(side_effect=RuntimeError("fake private transport context"))
        with self.assertLogs("robot_pickup.control.controller", level="ERROR") as captured:
            rig = Rig(activity=ActivityRecorder(sink, "hardware"))
            rig.controller.activate(rig.now)
            rig.controller.abort(rig.now, "operator canceled")
        self.assertIs(rig.controller.state, State.RECOVER)
        self.assertEqual(rig.arduino.history[-1].command, STOP)
        self.assertNotIn("private transport context", "\n".join(captured.output))


class ActivityPublisherTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "activity.sqlite3"

    def test_outbox_keeps_global_order_across_tasks_and_process_restarts(self):
        staged = []
        first = ActivityRecorder(staged.append, "simulation")
        second = ActivityRecorder(staged.append, "hardware")
        first.report("idle", "IDLE")
        first.report("searching", "SEARCH")
        second.report("idle", "IDLE")
        self.assertNotEqual(staged[0]["attempt_id"], staged[2]["attempt_id"])
        writer = MemoryWriter()
        with closing(sqlite3.connect(self.path)) as db:
            outbox = ActivityOutbox(db)
            self.assertEqual(outbox.stage(staged[:2]), 0)
            self.assertTrue(outbox.publish_next(writer))
        with closing(sqlite3.connect(self.path)) as db:
            outbox = ActivityOutbox(db)
            self.assertEqual(outbox.stage(staged[2:]), 0)
            self.assertTrue(outbox.publish_next(writer))
            self.assertTrue(outbox.publish_next(writer))
            self.assertFalse(outbox.publish_next(writer))
        self.assertEqual(list(writer.events), [event_key(1), event_key(2), event_key(3)])
        self.assertEqual([event["sequence"] for event in writer.calls], [1, 2, 1])
        self.assertEqual(len({event["stream_id"] for event in writer.calls}), 1)

    def test_lost_reply_retries_same_event_and_foreign_stream_is_rejected(self):
        items = []
        ActivityRecorder(items.append, "simulation").report("idle", "IDLE")
        writer = MemoryWriter()
        writer.lose_reply = True
        with closing(sqlite3.connect(self.path)) as db:
            outbox = ActivityOutbox(db)
            outbox.stage(items)
            with self.assertRaises(PublicationError):
                outbox.publish_next(writer)
        with closing(sqlite3.connect(self.path)) as db:
            self.assertTrue(ActivityOutbox(db).publish_next(writer))
        self.assertEqual(writer.calls[0], writer.calls[1])
        self.assertEqual(len(writer.events), 1)
        with closing(sqlite3.connect(self.path.with_suffix(".new"))) as db:
            outbox = ActivityOutbox(db)
            outbox.stage(items)
            with self.assertRaisesRegex(PublicationError, "does not match"):
                outbox.publish_next(writer)
        self.assertEqual(len(writer.calls), 2)

    def test_blocked_network_does_not_block_offering_and_overflow_is_reported(self):
        writer = MemoryWriter()
        entered, unblock = Event(), Event()
        caller = get_ident()
        worker = []

        def blocking_latest():
            worker.append(get_ident())
            entered.set()
            unblock.wait(3)
            return writer.head

        writer.latest = blocking_latest
        publisher = ActivityPublisher(writer, self.path, buffer_limit=1)
        publisher.start()
        self.addCleanup(publisher.close)
        self.addCleanup(unblock.set)
        recorder = ActivityRecorder(publisher.offer, "simulation")
        recorder.report("idle", "IDLE")
        self.assertTrue(entered.wait(3))
        recorder.report("searching", "SEARCH")
        recorder.report("aligning", "ALIGN")
        self.assertFalse(unblock.is_set())
        with self.assertLogs("robot_pickup.activity", level="WARNING") as captured:
            unblock.set()
            publisher.close()
        self.assertNotIn(caller, worker)
        self.assertEqual([event["activity"] for event in writer.calls], ["idle", "searching"])
        self.assertIn("Dropped 1", "\n".join(captured.output))

    def test_disk_outbox_drops_newest_when_full(self):
        with patch("robot_pickup.activity.OUTBOX_LIMIT", 1), closing(sqlite3.connect(self.path)) as db:
            outbox = ActivityOutbox(db)
            self.assertEqual(outbox.stage([{"record": 1}, {"record": 2}]), 1)
            writer = MemoryWriter()
            outbox.publish_next(writer)
        self.assertEqual([event["record"] for event in writer.calls], [1])

    def test_inaccessible_outbox_disables_worker_without_retaining_new_events(self):
        writer = Mock()
        publisher = ActivityPublisher(writer, self.path.parent / "missing" / "outbox.sqlite3")
        self.addCleanup(publisher.close)
        with self.assertLogs("robot_pickup.activity", "WARNING") as logs:
            publisher.start()
            self.assertTrue(publisher._stopped.wait(2))
        publisher.offer({"activity": "idle"})
        self.assertTrue(publisher._queue.empty())
        self.assertIn("Could not initialize the SQLite outbox", logs.output[0])
        writer.latest.assert_not_called()

    def test_unexpected_background_failure_is_logged_and_staged_data_can_replay(self):
        writer = Mock()
        writer.latest.side_effect = RuntimeError("fake private transport context")
        publisher = ActivityPublisher(writer, self.path)
        self.addCleanup(publisher.close)
        with self.assertLogs("robot_pickup.activity", "WARNING") as logs:
            publisher.start()
            publisher.offer({"activity": "idle"})
            self.assertTrue(publisher._stopped.wait(2))
        publisher.offer({"activity": "searching"})
        self.assertTrue(publisher._queue.empty())
        self.assertIn("stopped unexpectedly (RuntimeError)", logs.output[0])
        self.assertNotIn("fake private transport context", logs.output[0])
        recovered = MemoryWriter()
        with closing(sqlite3.connect(self.path)) as conn:
            outbox = ActivityOutbox(conn)
            self.assertTrue(outbox.publish_next(recovered))
            self.assertFalse(outbox.publish_next(recovered))
        self.assertEqual([event["activity"] for event in recovered.calls], ["idle"])

    def test_shutdown_deadline_stops_later_publications_and_retains_outbox(self):
        entered, unblock = Event(), Event()
        writer = MemoryWriter()

        def blocking_latest():
            entered.set()
            unblock.wait(3)
            return writer.head

        writer.latest = blocking_latest
        publisher = ActivityPublisher(writer, self.path)
        self.addCleanup(publisher.close)
        self.addCleanup(unblock.set)
        publisher.offer({"activity": "idle"})
        publisher.offer({"activity": "searching"})
        publisher.start()
        self.assertTrue(entered.wait(2))
        with patch("robot_pickup.activity.SHUTDOWN_TIMEOUT", 0.01), self.assertLogs("robot_pickup.activity", "WARNING"):
            publisher.close()
        self.assertFalse(publisher._stopped.is_set())
        unblock.set()
        self.assertTrue(publisher._stopped.wait(2))
        self.assertEqual([event["activity"] for event in writer.calls], ["idle"])
        with closing(sqlite3.connect(self.path)) as conn:
            self.assertTrue(ActivityOutbox(conn).publish_next(writer))
        self.assertEqual([event["activity"] for event in writer.calls], ["idle", "searching"])

    def test_writer_atomically_writes_history_and_latest_and_prunes_one_old_key(self):
        writer = FirebaseActivityWriter("https://firebase.invalid/", "test-api-key", "test@example.invalid", "test-password")
        sequence = RETENTION + 1
        event = {"event_id": event_key(sequence), "stream_seq": sequence}
        with patch.object(writer, "_request", side_effect=[
            (200, {"idToken": "fake-token", "expiresIn": "3600"}),
            (401, None),
            (200, {"idToken": "second-fake-token", "expiresIn": "3600"}),
            (204, None),
        ]) as request:
            writer.publish(event)
        first, retry = request.call_args_list[1], request.call_args_list[3]
        self.assertEqual(first.args[2], "PATCH")
        self.assertTrue(first.args[3].startswith("/activity.json?"))
        expected = {"latest": event, f"events/{event_key(sequence)}": event, f"events/{event_key(1)}": None}
        self.assertEqual(first.args[4], expected)
        self.assertEqual(retry.args[4], expected)

    def test_failed_signin_does_not_echo_response_body_or_credentials(self):
        writer = FirebaseActivityWriter("https://firebase.invalid/", "test-api-key", "test@example.invalid", "test-password")
        with patch.object(writer, "_request", return_value=(403, {"error": "fake-secret"})):
            with self.assertRaisesRegex(PublicationError, r"^Firebase sign-in failed \(HTTP 403\)$"):
                writer.latest()


class ActivityStartupAndCleanupTests(unittest.TestCase):
    def test_missing_credentials_and_invalid_configuration_fall_back_to_local_control(self):
        missing_password = {name: value for name, value in ACTIVITY_ENV.items() if name != "FIREBASE_PASSWORD"}
        invalid = [
            (missing_password, "FIREBASE_PASSWORD"),
            ({**ACTIVITY_ENV, "FIREBASE_DB_URL": "https://user:fake-private-url-value@firebase.invalid/"}, "FIREBASE_DB_URL"),
            ({**ACTIVITY_ENV, "FIREBASE_DB_URL": "\x1fhttps://firebase.invalid/"}, "FIREBASE_DB_URL"),
            ({**ACTIVITY_ENV, "ACTIVITY_PUBLISH_ENABLED": "fake-private-flag-value"}, "ACTIVITY_PUBLISH_ENABLED"),
            ({**ACTIVITY_ENV, "ACTIVITY_OUTBOX_PATH": "    "}, "ACTIVITY_OUTBOX_PATH"),
        ]
        for environment, setting in invalid:
            with self.subTest(setting=setting), patch.dict(os.environ, environment, clear=True):
                with self.assertLogs("robot_pickup.activity", "WARNING") as logs:
                    with activity_recorder("simulation") as recorder:
                        self.assertIsNone(recorder)
                self.assertIn(setting, logs.output[0])
                self.assertNotIn("fake-private", logs.output[0])
                self.assertNotIn(ACTIVITY_ENV["FIREBASE_PASSWORD"], logs.output[0])

    def test_publisher_initialization_and_thread_start_failures_are_sanitized(self):
        for target in ("robot_pickup.activity.ActivityPublisher", "robot_pickup.activity.Thread.start"):
            with (self.subTest(target=target), patch.dict(os.environ, ACTIVITY_ENV, clear=True),
                  patch(target, side_effect=RuntimeError("fake private startup context")),
                  self.assertLogs("robot_pickup.activity", "WARNING") as logs):
                with activity_recorder("simulation") as recorder:
                    self.assertIsNone(recorder)
            self.assertIn("Publisher startup failed (RuntimeError)", logs.output[0])
            self.assertNotIn("fake private startup context", logs.output[0])

    def test_shutdown_failure_does_not_mask_an_original_controller_error(self):
        publisher = Mock()
        publisher.close.side_effect = RuntimeError("fake private shutdown context")
        with (patch.dict(os.environ, ACTIVITY_ENV, clear=True),
              patch("robot_pickup.activity.configured_publisher", return_value=publisher),
              self.assertLogs("robot_pickup.activity", "WARNING") as logs):
            recorder = activity_recorder("simulation")
            with self.assertRaisesRegex(ValueError, "original controller error"), recorder:
                raise ValueError("original controller error")
        publisher.close.assert_called_once()
        self.assertIn("shutdown failed (RuntimeError)", logs.output[0])
        self.assertNotIn("fake private shutdown context", logs.output[0])

    def test_simulation_stops_before_waiting_for_publisher(self):
        order = []
        publisher = Mock(close=Mock(side_effect=lambda: order.append("publisher")))
        demo = Mock(controller=SimpleNamespace(terminal=False), step=Mock(return_value=(None, None)),
                    stop=Mock(side_effect=lambda: order.append("stop")))
        window = Mock(show=Mock(return_value=False), close=Mock(side_effect=lambda: order.append("window")))
        with (patch.dict(os.environ, ACTIVITY_ENV, clear=True),
              patch("robot_pickup.activity.configured_publisher", return_value=publisher),
              patch("robot_pickup.__main__.Simulation", return_value=demo),
              patch("robot_pickup.__main__.DebugWindow", return_value=window)):
            self.assertEqual(_run_simulation(load_config(None), display=True), 130)
        self.assertEqual(order, ["stop", "window", "publisher"])

    def test_camera_tries_stop_and_closes_resources_before_publisher_even_on_stop_error(self):
        order = []

        def fail_stop(*_):
            order.append("stop")
            raise RuntimeError("original safety error")

        publisher = Mock(close=Mock(side_effect=lambda: order.append("publisher")))
        camera = Mock(latest=None, error=None, finished=Mock(is_set=Mock(return_value=True)),
                      close=Mock(side_effect=lambda: order.append("camera")))
        serial = Mock(close=Mock(side_effect=lambda: order.append("serial")))
        window = Mock(close=Mock(side_effect=lambda: order.append("window")))
        args = SimpleNamespace(hardware=True, activate=True, display=True, serial_port="fake")
        with (patch.dict(os.environ, ACTIVITY_ENV, clear=True),
              patch("robot_pickup.activity.configured_publisher", return_value=publisher),
              patch("robot_pickup.__main__.CameraVision", return_value=camera),
              patch("robot_pickup.__main__.SerialArduino.open", return_value=serial),
              patch("robot_pickup.__main__.DebugWindow", return_value=window),
              patch("robot_pickup.__main__.PickupController", return_value=Mock(abort=Mock(side_effect=fail_stop)))):
            with self.assertRaisesRegex(RuntimeError, "original safety error"):
                _run_camera(args, load_config(None), Mock(), "serial")
        self.assertEqual(order, ["stop", "window", "camera", "serial", "publisher"])
