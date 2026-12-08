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
            ("const int PWM_FREQ", "const int PIN_TRIG"),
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

    def test_gateway_samples_without_cloud_and_replay_only_writes_history(self):
        loop = GATEWAY.split("void loop()", 1)[1]
        self.assertIn("collectHistory(connected);", loop)
        self.assertNotIn("firebase.request", loop)
        upload = section(GATEWAY, "static uint32_t uploadHistory", "static void cloudTask")
        self.assertIn('firebase.request("PUT", path.c_str()', upload)
        self.assertIn("String(HistoryPath)", upload)
        self.assertNotIn("LatestPath", upload)
        worker = section(GATEWAY, "static void cloudTask", "void setup()")
        self.assertLess(worker.index("pollCommands(epoch)"), worker.index("uploadHistory()"))
        self.assertLess(worker.index("gatewayAuto::service(firebase)"), worker.index("uploadHistory()"))
        self.assertLess(worker.index("LatestPath"), worker.index("uploadHistory()"))
        self.assertIn("AutoActive | WantFrame | Moving", worker)


if __name__ == "__main__":
    unittest.main()
