import argparse
import logging
from contextlib import ExitStack
from importlib.util import find_spec
from ipaddress import IPv4Address
from pathlib import Path
from threading import Event
from time import monotonic

import cv2

from robot_pickup.activity import activity_recorder
from robot_pickup.communication.commands import CommandLink, MockArduino
from robot_pickup.communication.serial_adapter import SerialArduino
from robot_pickup.config import Config, load_config
from robot_pickup.control.controller import PickupController, PickupResult
from robot_pickup.display import DebugWindow
from robot_pickup.logging_utils import sanitized_exception
from robot_pickup.models import is_fresh
from robot_pickup.perception.camera import CameraSource, CameraVision
from robot_pickup.position_output import run_position_output
from robot_pickup.sensors.association import BeamAssociation
from robot_pickup.sensors.distance import DistanceProvider, FilteredDistance, HTTPDistance, NoDistance
from robot_pickup.simulation import Simulation

LOG = logging.getLogger(__name__)


def _result(controller: PickupController, mode: str) -> int:
    result = controller.result
    detail = f" ({controller.reason})" if controller.reason else ""
    LOG.info("%s pickup result: %s%s", mode, result.value, detail)
    return {PickupResult.VERIFIED: 0, PickupResult.FAILED: 2, PickupResult.UNVERIFIED: 3}[result]


def _run_simulation(config: Config, display: bool) -> int:
    with ExitStack() as stack:
        demo = Simulation(config, stack.enter_context(activity_recorder("simulation")))
        window = DebugWindow() if display else None
        if window is not None:
            stack.callback(window.close)
        stack.callback(demo.stop)
        pace = Event()
        while True:
            started = monotonic()
            snapshot, status = demo.step()
            if window is not None and not window.show(snapshot, status, demo.beam):
                return 130
            if demo.controller.terminal:
                return _result(demo.controller, "Simulated")
            if window is not None:
                pace.wait(max(0, started + demo.interval_s - monotonic()))


def _run_camera(args: argparse.Namespace, config: Config, source: CameraSource, distance_kind: str) -> int:
    mode = "Hardware" if args.hardware else "Dry-run"
    LOG.info("%s camera session%s", mode, " (preview only)" if not args.activate else "")
    if config.perception.backend == "hsv":
        LOG.info("HSV detector colors: %s", ", ".join(color.label for color in config.perception.colors))
        detector_name = "HSV colors"
    else:
        LOG.info("YOLO detector weights: %s", config.perception.yolo_weights)
        detector_name = f"YOLO ({Path(config.perception.yolo_weights).name})"
    if distance_kind == "none":
        LOG.info("No range sensor configured. Preview will show detections and tracking IDs.")
    vision = CameraVision(source, config.camera, config.perception.pipeline())
    with ExitStack() as stack:
        activity = stack.enter_context(activity_recorder("hardware" if args.hardware else "dry_run"))
        serial = None
        if args.serial_port:
            wire = config.serial
            serial = SerialArduino.open(args.serial_port, wire.baudrate, wire.write_timeout_s, wire.combined_velocity)
            stack.callback(serial.close)
        link = CommandLink(serial if args.hardware else MockArduino(
            supports_combined_velocity=config.serial.combined_velocity,
        ), config.link)
        serial_ready = monotonic() + config.serial.startup_s if serial is not None else 0.0

        provider = _distance_provider(distance_kind, serial, config, stack)
        controller = PickupController(link, FilteredDistance(provider, config.distance), BeamAssociation(config.beam),
                                      config.control, config.target, activity)
        vision.start()
        stack.callback(vision.close)
        window = DebugWindow(f"Robot pickup - {detector_name}") if args.display else None
        if window is not None:
            stack.callback(window.close)
        stack.callback(lambda: controller.abort(monotonic(), "run ended by operator"))
        return _camera_loop(vision, controller, config, args, serial, serial_ready, window)


def _distance_provider(kind, serial, config, stack) -> DistanceProvider:
    if kind == "serial":
        return serial
    if kind == "http":
        url = config.distance.http_url
        if url is None:
            raise ValueError("set distance.http_url in the project configuration to use HTTP distance")
        http = HTTPDistance(url, config.runtime.http_timeout_s, config.runtime.http_poll_s)
        http.start()
        stack.callback(http.close)
        return http
    return NoDistance()


def _finish_camera(vision, controller, now, armed, mode):
    if vision.error:
        LOG.error("%s", vision.error)
        controller.abort(now, vision.error)
        return _result(controller, mode) if armed else 2
    if not armed:
        return 0
    controller.abort(now, "recorded video ended")
    return _result(controller, mode)


def _show_visible_objects(scene, previous):
    if scene is None:
        return previous
    ids = {obj.object_id for obj in scene.objects}
    if ids != previous:
        LOG.info("Visible objects: %s", ", ".join(f"{obj.label} #{obj.object_id}" for obj in scene.objects) or "none")
    return ids


def _camera_end_status(vision, controller, snapshot, now, startup_deadline, armed, mode):
    if vision.finished.is_set():
        return _finish_camera(vision, controller, now, armed, mode)
    if snapshot is None and now >= startup_deadline:
        LOG.error("No processed camera frame before the startup timeout")
        return 2
    return None


def _camera_activation(controller, scene, now, frame_timeout, serial_ready, activation_deadline, armed, enabled):
    if armed or not enabled:
        return armed
    fresh_frame = scene is not None and is_fresh(scene.observed_at, now, frame_timeout)
    if fresh_frame and now >= serial_ready:
        controller.activate(now)
        return True
    if now >= activation_deadline:
        LOG.error("No fresh camera frame for activation")
        return None
    return False


def _process_camera_frame(controller, snapshot, scene, now, preview_serial, window, beam, visible_ids):
    if preview_serial is not None:
        preview_serial.poll(now)
    status = controller.tick(scene, now)
    visible_ids = _show_visible_objects(scene, visible_ids)
    keep_running = window is None or snapshot is None or window.show(snapshot, status, beam)
    return keep_running, visible_ids


def _camera_loop(vision, controller, config, args, serial, serial_ready, window):
    mode = "Hardware" if args.hardware else "Dry-run"
    startup_deadline = monotonic() + config.camera.startup_timeout_s
    activation_deadline = max(startup_deadline, serial_ready + config.control.frame_timeout_s)
    armed = False
    visible_ids = None
    pace = Event()
    preview_serial = None if args.hardware else serial
    while True:
        snapshot = vision.latest
        now = monotonic()
        result = _camera_end_status(vision, controller, snapshot, now, startup_deadline, armed, mode)
        if result is not None:
            return result

        scene = snapshot.scene if snapshot is not None else None
        armed = _camera_activation(controller, scene, now, config.control.frame_timeout_s,
                                   serial_ready, activation_deadline, armed, args.activate)
        if armed is None:
            return 2
        keep_running, visible_ids = _process_camera_frame(controller, snapshot, scene, now, preview_serial,
                                                         window, config.beam, visible_ids)
        if not keep_running:
            break
        if controller.terminal:
            return _result(controller, mode)
        pace.wait(max(0, now + 1 / config.runtime.tick_hz - monotonic()))
    return 130 if armed else 0


def _validate_cli_modes(parser, args):
    if args.target_ip is not None:
        if not args.position_only:
            parser.error("--target-ip requires --position-only")
        if args.target_ip.is_unspecified or args.target_ip.is_multicast or args.target_ip == IPv4Address("255.255.255.255"):
            parser.error("--target-ip must be the controller ESP32's unicast IPv4 address")
    if args.position_only and (args.source is None or args.activate or args.hardware
                               or args.distance or args.distance_url is not None):
        parser.error("use --position-only with --source and optional --target-ip or --serial-port, without activation or distance options")


def _choose_config_path(args):
    if args.config is not None or args.source is None or args.activate or args.hardware:
        return args.config
    if not (args.position_only or args.source.isdecimal()):
        return None
    preset = Path("config/eraser.example.json")
    if preset.is_file() and Path("best.pt").is_file() and find_spec("ultralytics") is not None:
        return preset
    return None


def _distance_kind(args):
    if args.distance:
        return args.distance
    if args.distance_url is not None:
        return "http"
    return "serial" if args.serial_port else "none"


def _validate_camera_mode(parser, args, config, source):
    distance_kind = _distance_kind(args)
    if distance_kind == "serial" and not args.serial_port:
        parser.error("serial distance requires --serial-port")
    if args.distance_url is not None and (distance_kind != "http" or args.distance_url != config.distance.http_url):
        parser.error("--distance-url must match distance.http_url in your project configuration")
    if distance_kind == "http" and config.distance.http_url is None:
        parser.error("set distance.http_url in your project configuration to use HTTP distance")
    if args.serial_port and not args.hardware and distance_kind != "serial":
        parser.error("--serial-port requires --hardware or serial distance telemetry")
    if args.hardware:
        _validate_hardware(parser, args, config, source, distance_kind)
    return distance_kind


def _validate_hardware(parser, args, config, source, distance_kind):
    if not (args.activate and args.serial_port and source.is_live and distance_kind != "none"):
        parser.error("hardware requires --activate, --serial-port, a live camera, and real distance telemetry")
    if not config.beam.calibrated:
        parser.error("hardware requires beam.calibrated in the config after checking the camera/sensor geometry")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Detect and pick up a configured object using a camera and range sensor.")
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--simulate", action="store_true", help="run the built-in simulation (default without a source)")
    inputs.add_argument("--source", help="webcam index, HTTP/MJPEG URL, or local video file")
    parser.add_argument("--config", type=Path, help="JSON settings file inside config/ (see config/pickup.example.json)")
    parser.add_argument("--display", action="store_true", help="show the OpenCV preview; press Q or Esc to exit")
    parser.add_argument("--position-only", action="store_true", help="output target coordinates as JSON over Wi-Fi or USB")
    parser.add_argument("--activate", action="store_true", help="start the controller once a camera frame arrives")
    parser.add_argument("--hardware", action="store_true", help="send commands to a serial Arduino instead of the mock")
    links = parser.add_mutually_exclusive_group()
    links.add_argument("--serial-port", help="Arduino port, e.g. COM3 or /dev/ttyACM0")
    links.add_argument("--target-ip", type=IPv4Address, help="Wi-Fi IPv4 address of the controller ESP32 in position-only mode")
    parser.add_argument("--distance", choices=("serial", "http", "none"), help="range telemetry source")
    parser.add_argument("--distance-url", help="use HTTP distance with the URL already configured in distance.http_url")
    parser.add_argument("--verbose", action="store_true", help="include command transmissions in logs")
    args = parser.parse_args(argv)
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO, format="%(levelname)s %(message)s")

    try:
        _validate_cli_modes(parser, args)
        config = load_config(_choose_config_path(args))
        if args.source is None:
            if args.hardware or args.serial_port or args.distance or args.distance_url is not None:
                parser.error("camera source is required for hardware and external distance options")
            return _run_simulation(config, args.display)

        source = CameraSource.parse(args.source)
        if args.position_only:
            return run_position_output(config, source, args.display, args.serial_port, target_ip=args.target_ip)
        distance_kind = _validate_camera_mode(parser, args, config, source)
        return _run_camera(args, config, source, distance_kind)
    except KeyboardInterrupt:
        return 130
    except (ValueError, TypeError, KeyError, OSError, cv2.error) as exc:
        LOG.exception("%s", exc, exc_info=sanitized_exception(exc))
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
