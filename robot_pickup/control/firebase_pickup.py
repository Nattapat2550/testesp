"""Coordinate pickup on the three-board robot through its Firebase command queue."""

import logging
import re
from dataclasses import dataclass
from time import monotonic, time

from robot_pickup.control.controller import PickupResult, TargetPolicy
from robot_pickup.models import BoundingBox, Detection, DistanceReading, DistanceSample, Scene, finite_number, is_fresh
from robot_pickup.perception.tracking import CentroidTracker
from robot_pickup.sensors.association import BeamAssociation, BeamSettings

LOG = logging.getLogger(__name__)
SESSION_PATH = "/pickup/session"
STATUS_PATH = "/pickup/status"
ACK_PATH = "/commands/pickup_ack"
VISION_PATH = "/vision/result"
SESSION_ID = re.compile(r"[0-9a-f]{16}")
CAPTURE_ID = re.compile(r"[0-9A-F]{16}")
ARM_SEQUENCE = (
    ("OPEN_GRIPPER", "arm_open"), ("LOWER_ARM", "arm_down"), ("GRAB", "arm_close"), ("LIFT", "arm_up"),
)


@dataclass(frozen=True)
class FirebasePickupSettings:
    pickup_cm: float = 12.0
    pickup_floor_cm: float = 9.0
    alignment_tolerance: float = 0.10
    arm_down_angle: int = -60
    arm_up_angle: int = 30
    pulse_ms: int = 150
    settle_s: float = 0.35
    capture_timeout_s: float = 24.0
    operation_timeout_s: float = 8.0
    observation_age_s: float = 9.0
    session_timeout_s: float = 150.0
    search_frames: int = 3
    max_moves: int = 16

    def __post_init__(self):
        bounds = (
            (self.pickup_floor_cm, 7, 24), (self.pickup_cm, 8, 25),
            (self.alignment_tolerance, 0.01, 0.4), (self.settle_s, 0.15, 2),
            (self.capture_timeout_s, 1, 30), (self.operation_timeout_s, 1, 10),
            (self.observation_age_s, 0.3, 10), (self.session_timeout_s, 1, 175),
        )
        integer_bounds = (
            (self.arm_down_angle, -90, 90), (self.arm_up_angle, -90, 90), (self.pulse_ms, 60, 500),
            (self.search_frames, 1, 10), (self.max_moves, 1, 40),
        )
        if (any(not finite_number(value) or not low <= value <= high for value, low, high in bounds)
                or any(type(value) is not int or not low <= value <= high for value, low, high in integer_bounds)
                or self.pickup_floor_cm >= self.pickup_cm or self.arm_down_angle >= self.arm_up_angle):
            raise ValueError("invalid Firebase pickup settings")


@dataclass(frozen=True)
class Awaiting:
    key: str
    action: str
    deadline: float


class FirebasePickup:
    def __init__(self, get, put, update_status, settings: FirebasePickupSettings, beam: BeamSettings,
                 policy: TargetPolicy, *, activity=None, clock=monotonic, wall=time):
        self.get, self.put, self.update_status = get, put, update_status
        self.settings = settings
        self.beam = BeamAssociation(beam)
        self.policy = policy
        self.clock, self.wall = clock, wall
        self.activity = activity
        self.session = None
        self.seen_session = None
        self.state = "IDLE"
        self.pending = None

    def tick(self):
        session = self.get(SESSION_PATH)
        if self.session is None:
            if isinstance(session, str) and SESSION_ID.fullmatch(session) and session != self.seen_session:
                self._start(session)
            return
        now = self.clock()
        pending = self.pending
        # Finishing releases the node's session, so read that step's receipt even if the lease just closed.
        finishing = pending and pending.action == "pickup_finish"
        if session != self.session and not finishing:
            self._end("ABORTED", "robot stopped or session expired")
        elif now >= self.deadline or (pending and now >= pending.deadline):
            self.stop("pickup operation timed out")
        elif pending:
            self._await(pending)
        elif now >= self.capture_after:
            self._send("capture")

    def _start(self, session):
        if not self.update_status({"session": session, "state": "SEARCH", "ts": int(self.wall())}, claim=True):
            self.seen_session = session
            return
        self.session = self.seen_session = session
        self.step = self.moves = self.empty_frames = 0
        self.target_id = None
        self.last_capture_id = None
        self.last_range_stamp = None
        self.confirming = False
        self.arm_index = 0
        self.capture_after = self.clock() + self.settings.settle_s
        self.deadline = self.clock() + self.settings.session_timeout_s
        self.tracker = CentroidTracker(0.42, self.settings.capture_timeout_s + self.settings.operation_timeout_s)
        self.state = "SEARCH"
        if self.activity:
            self.activity.new_attempt()
            self.activity.report("searching", self.state)
        if not self.beam.settings.calibrated:
            self.stop("camera and ultrasonic alignment must be calibrated")

    def _state(self, state, activity=None):
        if self.state == state:
            return
        self.state = state
        self.update_status({"session": self.session, "state": state, "ts": int(self.wall())})
        if activity and self.activity:
            self.activity.report(activity, state)

    def _send(self, action, *, a=0, b=0, c=0, sample_at=0, observed_at=None):
        if action != "pickup_cancel" and self.clock() >= self.deadline:
            self.stop("pickup session timed out")
            return
        if observed_at is not None and not is_fresh(observed_at, self.wall(), self.settings.observation_age_s):
            self.stop("pickup observation expired before dispatch")
            return
        self.step += 1
        key = f"p_{self.session}_{self.step:08x}"
        timeout = self.settings.capture_timeout_s if action == "capture" else self.settings.operation_timeout_s
        self.pending = Awaiting(key, action, self.clock() + timeout)
        self.put(f"/commands/pending/{key}", {
            "action": action, "source": "auto_pickup_worker", "ts": int(self.wall()),
            "session": self.session, "step": self.step, "a": a, "b": b, "c": c, "sample_at": sample_at,
        })

    def _await(self, pending):
        ack = self.get(ACK_PATH)
        if self.clock() >= min(pending.deadline, self.deadline):
            self.stop("pickup operation timed out")
            return
        if not isinstance(ack, dict) or ack.get("key") != pending.key or ack.get("action") != pending.action:
            return
        if ack.get("status") == "rejected":
            self.stop(f"{pending.action} rejected")
            return
        if ack.get("status") != "completed":
            return
        if pending.action == "capture":
            result = self.get(VISION_PATH)
            if self.clock() >= min(pending.deadline, self.deadline):
                self.stop("pickup observation timed out")
            elif isinstance(result, dict) and result.get("request_id") == pending.key:
                self.pending = None
                self._observe(result)
            return
        self.pending = None
        if pending.action == "pickup_finish":
            self._end("COMPLETE", "Actuator sequence completed. Object hold is unverified.")
        elif pending.action in ("slide_left", "slide_right", "forward", "stop"):
            self.capture_after = self.clock() + self.settings.settle_s
        else:
            self._advance_arm()

    def _observe(self, result):
        captured_ms = result.get("captured_ms")
        width, height = result.get("img_w"), result.get("img_h")
        capture_id = result.get("capture_id")
        if (not isinstance(capture_id, str) or not CAPTURE_ID.fullmatch(capture_id) or capture_id == self.last_capture_id
                or not finite_number(captured_ms) or not is_fresh(captured_ms / 1000, self.wall(), self.settings.observation_age_s)
                or type(width) is not int or type(height) is not int or not (0 < width <= 4096 and 0 < height <= 4096)
                or result.get("targets_complete") is not True or result.get("error")):
            self.stop("stale or invalid vision result")
            return
        observed_at = captured_ms / 1000
        self.last_capture_id = capture_id
        detections = result.get("targets", [])  # RTDB omits an empty array.
        if not isinstance(detections, list) or len(detections) > 32:
            self.stop("invalid vision targets")
            return
        objects = [self._detection(row, width, height) for row in detections]
        if any(obj is None for obj in objects):
            self.stop("invalid target geometry")
            return
        scene = Scene(observed_at, width, height, self.tracker.update(objects, observed_at))
        if self.target_id is None:
            target = self.policy.select(scene, self.beam.aim_x)
            if target is None:
                self.empty_frames += 1
                if self.empty_frames >= self.settings.search_frames:
                    self.stop("target not found")
                else:
                    self.capture_after = self.clock() + self.settings.settle_s
                return
            self.target_id = target.object_id
            if self.activity:
                self.activity.report("target_locked", "SELECT", target_id=target.object_id, target_label=target.label)
        else:
            target = next((obj for obj in scene.objects if obj.object_id == self.target_id and self.policy.eligible(obj)), None)
            if target is None:
                self.stop("target lost", target_lost=True)
                return
        self._navigate(scene, target, result.get("range"))

    @staticmethod
    def _detection(row, width, height):
        if not isinstance(row, dict):
            return None
        box, label, confidence = row.get("bbox"), row.get("label"), row.get("conf")
        if (not isinstance(box, list) or len(box) != 4 or any(type(n) is not int for n in box)
                or not isinstance(label, str) or not finite_number(confidence) or not 0 <= confidence <= 1):
            return None
        x1, y1, x2, y2 = box
        if not (0 <= x1 < x2 <= width and 0 <= y1 < y2 <= height):
            return None
        return Detection.from_box(label, BoundingBox(*box), width, height, confidence)

    def _navigate(self, scene, target, raw_range):
        settings = self.settings
        raw_range = raw_range if isinstance(raw_range, dict) else {}
        cm, stamp, age_ms = (raw_range.get(field) for field in ("cm", "stamp", "age_ms"))
        if (not finite_number(cm) or not settings.pickup_floor_cm <= cm <= 400
                or type(stamp) is not int or not 0 <= stamp <= 0xFFFFFFFF or stamp == self.last_range_stamp
                or not finite_number(age_ms) or not 0 <= age_ms <= min(500, self.beam.settings.max_skew_s * 1000)):
            self.stop("ultrasonic sample invalid, stale or too close")
            return
        self.last_range_stamp = stamp
        reading = DistanceReading(DistanceSample(cm, scene.observed_at - age_ms / 1000), cm)
        args = {"b": settings.pickup_cm, "c": cm, "sample_at": stamp, "observed_at": scene.observed_at}
        offset = target.cx - self.beam.aim_x
        associated = self.beam.estimate(target, scene, reading) is not None
        aligned = abs(offset) <= settings.alignment_tolerance
        ready = aligned and associated and cm <= settings.pickup_cm
        if self.confirming:
            if ready:
                self._advance_arm(floor=settings.pickup_floor_cm, **args)
            else:
                self.stop("target or distance changed after stopping")
        elif ready:
            self.confirming = True
            self._state("STOP")
            self._send("stop")
        elif not aligned and cm >= 20:
            self._move("ALIGN", "aligning", "slide_right" if offset > 0 else "slide_left", args)
        elif aligned and associated:
            self._move("APPROACH", "approaching", "forward", args)
        else:
            self.stop("range does not match the aligned target or an obstacle is too close")

    def _move(self, state, activity, action, args):
        if self.moves >= self.settings.max_moves:
            self.stop("navigation step limit reached")
            return
        self.moves += 1
        self._state(state, activity)
        self._send(action, a=self.settings.pulse_ms, **args)

    def _advance_arm(self, *, floor=0, **args):
        if self.arm_index == len(ARM_SEQUENCE):
            self._state("VERIFY", "verifying")
            self._send("pickup_finish")
            return
        state, action = ARM_SEQUENCE[self.arm_index]
        parameter = {"arm_open": floor, "arm_down": self.settings.arm_down_angle,
                     "arm_up": self.settings.arm_up_angle}.get(action, 0)
        self._state(state)
        if not self.arm_index and self.activity:
            self.activity.report("pickup_started", "PICKUP")
        self.arm_index += 1
        self._send(action, a=parameter, **args)

    def stop(self, reason, *, aborted=False, target_lost=False):
        if self.session is None:
            return
        try:
            self._send("pickup_cancel")
        except Exception as error:
            LOG.warning("Pickup cancellation delivery unconfirmed (%s)", type(error).__name__)
        if target_lost and self.activity:
            phase = "ALIGN" if self.state == "ALIGN" else "APPROACH"
            self.activity.report("target_lost", phase, target_id=self.target_id, reason=reason)
        self._end("ABORTED" if aborted else "FAILED", reason)

    def _end(self, state, reason):
        session = self.session
        self.session, self.pending, self.state = None, None, state
        result = PickupResult.UNVERIFIED if state == "COMPLETE" else PickupResult.FAILED
        LOG.info("Pickup %s %s. %s", session, state, reason)
        if self.activity:
            event, phase = ("pickup_unverified", "COMPLETE") if state == "COMPLETE" else ("pickup_failed", "RECOVER")
            self.activity.report(event, phase, result=result.value, reason=reason)
            self.activity.report("attempt_completed", phase, result=result.value, reason=reason)
        try:
            self.update_status({"session": session, "state": state, "reason": reason,
                                "result": result.value, "ts": int(self.wall())})
        except Exception as error:
            LOG.warning("Pickup status delivery unconfirmed (%s)", type(error).__name__)
