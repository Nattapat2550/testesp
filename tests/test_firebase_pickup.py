import base64
import unittest
from dataclasses import replace
from importlib.util import find_spec
from types import SimpleNamespace
from unittest.mock import Mock, patch

from robot_pickup.activity import ActivityRecorder
from robot_pickup.control.controller import TargetPolicy
from robot_pickup.control.firebase_pickup import ACK_PATH, SESSION_PATH, STATUS_PATH, VISION_PATH, FirebasePickup
from robot_pickup.control.firebase_pickup import FirebasePickupSettings
from robot_pickup.sensors.association import BeamSettings


CENTER = [135, 106, 185, 144]
RIGHT = [173, 106, 223, 144]


class IntegrationHarness:
    def __init__(self, *, calibrated=True):
        self.now = 100.0
        self.frame = 0
        self.db = {}
        self.commands = []
        self.clock = lambda: self.now
        self.settings = FirebasePickupSettings(arm_down_angle=-55, arm_up_angle=25)
        self.beam = BeamSettings(calibrated=calibrated, center_y=0.05, max_skew_s=0.35)
        self.controller = self.worker()

    def worker(self):
        return FirebasePickup(self.db.get, self.put, self.update_status, self.settings, self.beam, TargetPolicy(),
                              clock=self.clock, wall=self.clock)

    def put(self, path, value):
        self.db[path] = value
        if path.startswith("/commands/pending/"):
            self.commands.append((path.rsplit("/", 1)[-1], value))

    def update_status(self, value, *, claim=False):
        same_session = self.db.get(STATUS_PATH, {}).get("session") == value["session"]
        if same_session == claim:
            return False
        self.put(STATUS_PATH, value)
        return True

    def start(self, session="0123456700000001"):
        self.db[SESSION_PATH] = session
        self.controller.tick()
        self.capture()

    def capture(self):
        self.now += 0.36
        self.controller.tick()

    @property
    def actions(self):
        return [command["action"] for _, command in self.commands]

    def ack(self, status="completed", **overrides):
        key, command = self.commands[-1]
        self.db[ACK_PATH] = {"key": key, "action": command["action"], "status": status, **overrides}
        self.controller.tick()

    def vision(self, box=CENTER, cm=30, **overrides):
        self.frame += 1
        targets = [{"label": "black-eraser", "bbox": box, "conf": 0.92}] if box is not None else []
        self.db[VISION_PATH] = {
            "request_id": self.commands[-1][0], "capture_id": f"{self.frame + 0xA:016X}",
            "captured_ms": int(self.now * 1000) - 20, "img_w": 320, "img_h": 240,
            "targets_complete": True, "targets": targets,
            "range": {"cm": cm, "stamp": 1500 + self.frame * 200, "age_ms": 110}, **overrides,
        }
        self.ack()


class FirebasePickupTests(unittest.TestCase):
    def test_full_sequence_and_second_explicit_session(self):
        h = IntegrationHarness()
        events = []
        h.controller.activity = ActivityRecorder(events.append, "hardware")
        h.db[VISION_PATH] = {"found": True}
        h.controller.tick()
        self.assertEqual(h.actions, [])
        h.start()
        h.vision(RIGHT)
        self.assertEqual(h.actions[-1], "slide_right")
        h.ack("accepted")
        h.capture()
        self.assertEqual(h.actions[-1], "slide_right")
        h.ack(key="different")
        h.capture()
        self.assertEqual(h.actions[-1], "slide_right")
        h.ack()
        h.capture()
        h.vision(cm=24)
        self.assertEqual(h.actions[-1], "forward")
        h.ack()
        h.capture()
        h.vision(cm=12)
        self.assertEqual(h.actions[-1], "stop")
        h.ack()
        h.capture()
        h.vision(cm=11.4)
        self.assertEqual(h.actions[-1], "arm_open")
        for expected in ("arm_down", "arm_close", "arm_up", "pickup_finish"):
            h.ack("executed")
            self.assertNotEqual(h.actions[-1], expected)
            h.ack()
            self.assertEqual(h.actions[-1], expected)
        h.db[SESSION_PATH] = None
        h.ack()
        self.assertEqual(h.actions, ["capture", "slide_right", "capture", "forward", "capture", "stop", "capture",
                                     "arm_open", "arm_down", "arm_close", "arm_up", "pickup_finish"])
        self.assertEqual([row["a"] for _, row in h.commands if row["action"] in ("arm_down", "arm_up")], [-55, 25])
        self.assertEqual(h.db[STATUS_PATH]["result"], "unverified")
        self.assertEqual([event["activity"] for event in events[-2:]], ["pickup_unverified", "attempt_completed"])
        h.start("0123456700000002")
        self.assertEqual(h.commands[-1][1]["step"], 1)
        self.assertEqual(h.actions[-1], "capture")
        self.assertNotEqual(events[-2]["attempt_id"], events[-1]["attempt_id"])

    def test_capture_request_correlation_and_stale_vision(self):
        h = IntegrationHarness()
        h.start()
        h.vision(request_id="another-capture")
        self.assertEqual(h.actions, ["capture"])
        h.vision(captured_ms=70000)
        self.assertEqual(h.actions, ["capture", "pickup_cancel"])
        self.assertEqual(h.db[STATUS_PATH]["state"], "FAILED")

    def test_missing_stale_unsafe_and_unassociated_range(self):
        overlapping = [
            {"label": "black-eraser", "bbox": CENTER, "conf": 0.92},
            {"label": "wrapped eraser", "bbox": [150, 108, 210, 147], "conf": 0.88},
        ]
        for options in ({"range": None}, {"range": {"cm": 24, "stamp": 12, "age_ms": 600}},
                        {"range": {"cm": 24, "stamp": 12, "age_ms": -1}}, {"cm": 8},
                        {"cm": True}, {"box": [130, 8, 190, 48]}, {"targets": overlapping},
                        {"box": [10, 10, 290, 220], "range": None}, {"box": RIGHT, "cm": 15}):
            with self.subTest(options=options):
                h = IntegrationHarness()
                h.start()
                h.vision(**options)
                self.assertEqual(h.actions, ["capture", "pickup_cancel"])

    def test_target_loss_stops_and_does_not_select_a_replacement(self):
        h = IntegrationHarness()
        h.start()
        h.vision()
        self.assertEqual(h.actions[-1], "forward")
        h.ack()
        h.capture()
        h.vision(targets=[{"label": "wrapped eraser", "bbox": CENTER, "conf": 0.92}])
        self.assertEqual(h.actions[-1], "pickup_cancel")
        self.assertEqual(h.db[STATUS_PATH]["reason"], "target lost")

    def test_stop_requires_a_second_independent_range_sample(self):
        h = IntegrationHarness()
        h.start()
        sample = {"cm": 11, "stamp": 4500, "age_ms": 80}
        h.vision(range=sample)
        self.assertEqual(h.actions[-1], "stop")
        h.ack()
        h.capture()
        h.vision(range=sample)
        self.assertEqual(h.actions[-1], "pickup_cancel")
        self.assertNotIn("arm_open", h.actions)

    def test_manual_takeover_and_duplicate_worker(self):
        h = IntegrationHarness()
        h.start()
        other = h.worker()
        other.tick()
        self.assertIsNone(other.session)
        h.db[SESSION_PATH] = None
        h.vision()
        self.assertEqual(h.actions, ["capture"])
        self.assertEqual(h.db[STATUS_PATH]["state"], "ABORTED")

    def test_late_terminal_update_cannot_replace_the_next_session_claim(self):
        h = IntegrationHarness()
        h.start()
        other = h.worker()
        h.db[SESSION_PATH] = "0123456700000002"
        other.tick()
        h.controller.tick()
        self.assertEqual(h.controller.state, "ABORTED")
        self.assertEqual(h.db[STATUS_PATH]["session"], "0123456700000002")
        self.assertEqual(h.db[STATUS_PATH]["state"], "SEARCH")

    def test_timeouts_and_rejected_commands_recover_on_next_session(self):
        h = IntegrationHarness()
        h.start()
        h.now += 25
        h.ack()
        self.assertEqual(h.actions[-1], "pickup_cancel")
        h.controller.tick()
        self.assertEqual(h.actions.count("capture"), 1)
        h.start("0123456700000002")
        h.ack("rejected")
        self.assertEqual(h.db[STATUS_PATH]["reason"], "capture rejected")
        h.start("0123456700000003")
        h.controller.stop("Firebase communication failed")
        self.assertEqual(h.actions[-1], "pickup_cancel")

    def test_uncalibrated_and_invalid_angles_fail_closed(self):
        h = IntegrationHarness(calibrated=False)
        h.start()
        self.assertEqual(h.actions, ["pickup_cancel"])
        with self.assertRaises(ValueError):
            replace(h.settings, arm_down_angle=-91)

    def test_search_is_bounded_and_stationary(self):
        h = IntegrationHarness()
        h.start()
        for _ in range(h.settings.search_frames):
            h.vision(box=None)
            h.capture()
        self.assertEqual(h.actions, ["capture"] * h.settings.search_frames + ["pickup_cancel"])

    @unittest.skipUnless(find_spec("ultralytics") and find_spec("requests"), "vision worker dependencies are optional")
    def test_vision_worker_carries_capture_identity_and_uses_one_model_pass(self):
        import cv2
        import numpy as np
        import vision_worker

        h = IntegrationHarness()
        h.start()
        image = np.zeros((240, 320, 3), dtype=np.uint8)
        ok, jpg = cv2.imencode(".jpg", image)
        self.assertTrue(ok)
        capture = {"img": base64.b64encode(jpg).decode(), "ts": int(h.now), "captured_ms": int(h.now * 1000) - 10,
                   "capture_id": "ABCDEF1000000001", "request_id": h.commands[-1][0],
                   "range": {"stamp": 5300, "age_ms": 85, "cm": 24}}
        box = SimpleNamespace(cls=0, conf=0.96, xyxy=[CENTER])
        model = Mock(return_value=[SimpleNamespace(boxes=[box], plot=lambda: image)])
        model.names = {0: "black-eraser"}
        with patch.object(vision_worker, "model", model, create=True), patch.object(vision_worker, "db_put") as put:
            put.side_effect = lambda path, payload, **kwargs: h.put(path, payload)
            vision_worker.process(capture, vision_worker.cam_key(capture))
        model.assert_called_once()
        self.assertEqual(h.db[VISION_PATH]["capture_id"], capture["capture_id"])
        self.assertEqual(h.db["/vision/annotated"]["capture_id"], capture["capture_id"])
        h.ack()
        self.assertEqual(h.actions[-1], "forward")


if __name__ == "__main__":
    unittest.main()
