import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
BASELINE = (ROOT / "main_wheel_servo_sensor_firebase" / "main_wheel_servo_sensor_firebase.ino").read_text(
    encoding="utf-8"
)
NODE = (ROOT / "arduino" / "sensor_node" / "sensor_node.ino").read_text(encoding="utf-8")
GATEWAY = (ROOT / "arduino" / "gateway_poll" / "gateway_poll.ino").read_text(encoding="utf-8")


def section(source, start, end):
    return source.split(start, 1)[1].split(end, 1)[0]


class ExistingContractTests(unittest.TestCase):
    def test_calibration_and_local_watchdogs_match_fallback(self):
        sections = [
            ("const int PWM_FREQ", "void disableAllServos()"),
            ("void updateServoOutputs()", "const int PIN_TRIG"),
            ("void voiceWatchdog()", "\n\n\n"),
            ("bool mpuInit()", "float readUltrasonic()"),
            ("enum class EchoPhase", "bool mpuInit()"),
        ]
        for start, end in sections:
            with self.subTest(section=start):
                self.assertEqual(section(NODE, start, end), section(BASELINE, start, end))
        self.assertEqual(
            section(NODE, "float readUltrasonic()", "static void delayUntilNextSample").strip(),
            section(BASELINE, "float readUltrasonic()", "int readAdcAvg").strip(),
        )
        baseline_routes = set(re.findall(r'server\.on\("([^"]+)"', BASELINE))
        self.assertEqual(set(re.findall(r'server\.on\("([^"]+)"', NODE)), baseline_routes | {"/control"})
        self.assertNotIn("firebasePoll(", NODE)
        loop = NODE.split("void loop()", 1)[1]
        self.assertLess(loop.index("carWatchdog()"), loop.index("robotLink::service()"))
        self.assertLess(loop.index("voiceWatchdog()"), loop.index("robotLink::service()"))
        for source in (NODE, BASELINE):
            self.assertIn("angle = constrain(angle, s.minAngle, s.maxAngle);", source)
            self.assertIn("map(angle, s.minAngle, s.maxAngle, s.pulseAtMin, s.pulseAtMax)", source)

    def test_combined_payload_fields_and_missing_analog(self):
        payload = section(GATEWAY, "static String buildTelemetry", "static String buildStatus")
        for field in (
            "node_id", "ts", "seq", "ultrasonic_cm", "temp_c", "pitch_deg", "roll_deg",
            "ldr_raw", "hw485_d0", "robot_seq", "environment_seq", "robot_link_ok",
        ):
            self.assertIn(f'"{field}"', payload)
        self.assertNotIn('"hw485_a0"', payload)
        self.assertIn(r'\"a0\":null', NODE)
        for path in (
            "/telemetry/latest/robot_main", "/telemetry/logs/robot_main",
            "/status/gateway", "/commands/pending", "/commands/last_ack",
        ):
            self.assertIn(f'"{path}"', GATEWAY)


if __name__ == "__main__":
    unittest.main()
