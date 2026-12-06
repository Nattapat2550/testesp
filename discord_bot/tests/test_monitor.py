
import unittest
import tempfile

from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from firebase import FirebaseError
from monitor import monitor_robot

NOW = 1800000000


def gateway(estop=False, obstacle=False, age=0):
    return {
        "ts": NOW - age,
        "estop": estop,
        "obstacle": obstacle,
    }


def telemetry(age=0):
    return {
        "robot_main": {
            "ts": NOW - age,
            "ultrasonic_cm": 62.4,
        }
    }


class TestMonitor(unittest.IsolatedAsyncioTestCase):

    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)

        self.db_path = (
            Path(self.temp_dir.name) / "test_alerts.db"
        )

    async def simulate(self, samples):
        responses = []

        for sample in samples:
            if isinstance(sample, Exception):
                responses.extend([sample, sample])
            else:
                responses.extend(sample)

        channel = SimpleNamespace(
            send=AsyncMock()
        )

        bot = SimpleNamespace(
            firebase=SimpleNamespace(
                get=AsyncMock(side_effect=responses)
            ),
            wait_until_ready=AsyncMock(),
            is_closed=Mock(
                side_effect=[False] * len(samples) + [True]
            ),
            get_channel=Mock(return_value=channel),
        )

        with (
            patch("storage.DB_PATH", self.db_path),
            patch("monitor.time.time", return_value=NOW),
            patch("monitor.asyncio.sleep", new_callable=AsyncMock),
        ):
            await monitor_robot(bot, 123)

        return [
            call.kwargs["embed"].description
            for call in channel.send.await_args_list
        ]

    async def test_normal_conditions(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
        ])

        self.assertEqual(messages, [])

    async def test_emergency_stop_and_recovery(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            (gateway(estop=True), telemetry()),
            (gateway(estop=True), telemetry()),
            (gateway(estop=False), telemetry()),
        ])

        self.assertEqual(len(messages), 2)
        self.assertIn(
            "Emergency stop active", messages[0]
        )
        self.assertIn(
            "Emergency stop reported cleared", messages[1]
        )

    async def test_obstacle_and_recovery(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            (gateway(obstacle=True), telemetry()),
            (gateway(obstacle=True), telemetry()),
            (gateway(obstacle=False), telemetry()),
        ])

        self.assertEqual(len(messages), 2)
        self.assertIn("Obstacle detected", messages[0])
        self.assertIn("Obstacle flag cleared", messages[1])

    async def test_stale_data_and_recovery(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            (gateway(age=60), telemetry(age=60)),
            (gateway(age=60), telemetry(age=60)),
            (gateway(), telemetry()),
        ])

        self.assertEqual(len(messages), 2)

        self.assertIn(
            "Gateway status is stale", messages[0]
        )
        self.assertIn(
            "Sensor `robot_main` data is stale", messages[0]
        )
        self.assertIn(
            "Gateway updates resumed", messages[1]
        )
        self.assertIn(
            "Sensor `robot_main` updates resumed", messages[1]
        )

    async def test_firebase_failure_and_recovery(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            FirebaseError("Simulated connection failure"),
            FirebaseError("Simulated connection failure"),
            (gateway(), telemetry()),
        ])

        self.assertEqual(len(messages), 2)
        self.assertIn(
            "Firebase monitoring unavailable", messages[0]
        )
        self.assertIn(
            "Firebase monitoring restored", messages[1]
        )

    async def test_restart_persistence(self):
        first_run = await self.simulate([
            (gateway(age=60), telemetry(age=60)),
        ])

        second_run = await self.simulate([
            (gateway(age=60), telemetry(age=60)),
        ])

        self.assertEqual(len(first_run), 1)
        self.assertEqual(len(second_run), 0)



    async def test_telemetry_failure_preserves_estop_alert(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            (gateway(estop=True), FirebaseError("Telemetry failed")),
        ])

        self.assertEqual(len(messages), 1)
        self.assertIn("Emergency stop active", messages[0])
        self.assertIn("/telemetry/latest", messages[0])

    async def test_gateway_failure_preserves_sensor_alert(self):
        messages = await self.simulate([
            (gateway(), telemetry()),
            (FirebaseError("Gateway failed"), telemetry(age=60)),
        ])

        self.assertEqual(len(messages), 1)
        self.assertIn("Sensor `robot_main` data is stale", messages[0])
        self.assertIn("/status/gateway", messages[0])


if __name__ == "__main__":
    unittest.main()
