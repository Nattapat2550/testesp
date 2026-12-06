
import unittest
import tempfile
import sqlite3

from contextlib import closing
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

import discord

from config import MonitoringSettings
from firebase import FirebaseError
from monitor import AlertChannelError, MonitorHealth, monitor_robot, poll_robot, resolve_alert_channel
from storage import AlertStorage
from telemetry import is_stale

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

    async def simulate(self, samples, *, send=None, health=None, cached_channel=None):
        responses = []

        for sample in samples:
            if isinstance(sample, Exception):
                responses.extend([sample, sample])
            else:
                responses.extend(sample)

        sender = send if send is not None else AsyncMock()
        channel = SimpleNamespace(send=sender)

        bot = SimpleNamespace(
            firebase=SimpleNamespace(
                get=AsyncMock(side_effect=responses)
            ),
            wait_until_ready=AsyncMock(),
            is_closed=Mock(
                side_effect=[False] * len(samples) + [True]
            ),
            get_channel=cached_channel if cached_channel is not None else Mock(return_value=channel),
        )

        with (
            patch("storage.DB_PATH", self.db_path),
            patch("monitor.time.time", return_value=NOW),
            patch("monitor.asyncio.sleep", new_callable=AsyncMock),
        ):
            await monitor_robot(bot, 123, health=health)

        return [
            call.kwargs["embed"].description
            for call in sender.await_args_list
        ]

    def pending(self):
        with patch("storage.DB_PATH", self.db_path):
            return AlertStorage().pending(100)

    @staticmethod
    def discord_failure():
        return discord.HTTPException(SimpleNamespace(status=503, reason="Unavailable"), "simulated")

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

    async def test_delivery_failure_followed_by_recovery_keeps_both_in_order(self):
        send = AsyncMock(side_effect=[self.discord_failure(), None])
        with self.assertLogs("monitor", level="WARNING"):
            messages = await self.simulate([
                (gateway(estop=True), telemetry()),
                (gateway(), telemetry()),
            ], send=send)

        self.assertEqual(len(messages), 2)
        self.assertLess(messages[1].index("Emergency stop active"), messages[1].index("Emergency stop reported cleared"))
        self.assertEqual(self.pending(), [])

    async def test_pending_notification_survives_restart_without_duplicate_state(self):
        with self.assertLogs("monitor", level="WARNING"):
            await self.simulate([(gateway(obstacle=True), telemetry())], send=AsyncMock(side_effect=self.discord_failure()))
        self.assertEqual(len(self.pending()), 1)

        messages = await self.simulate([(gateway(obstacle=True), telemetry()), (gateway(), telemetry())])

        self.assertEqual(len(messages), 2)
        self.assertEqual(messages[0].count("Obstacle detected"), 1)
        self.assertIn("Obstacle flag cleared", messages[1])
        self.assertEqual(self.pending(), [])

    async def test_oversized_batches_respect_embed_limit_and_order(self):
        nodes = {f"node{i:02d}-{'🤖' * 150}": None for i in range(30)}
        messages = await self.simulate([(gateway(), nodes)])

        self.assertGreater(len(messages), 1)
        self.assertTrue(all(len(message.encode("utf-16-le")) // 2 <= 4096 for message in messages))
        self.assertEqual("\n\n".join(messages).split("\n\n"), [f"⚠️ Sensor `{node}` data is stale or missing" for node in nodes])

    async def test_partial_delivery_does_not_resend_confirmed_batch_after_restart(self):
        nodes = {f"node{i:02d}-{'x' * 500}": None for i in range(30)}
        with self.assertLogs("monitor", level="WARNING"):
            first_attempts = await self.simulate(
                [(gateway(), nodes)], send=AsyncMock(side_effect=[None, self.discord_failure()]),
            )
        pending = [message for _, message in self.pending()]
        self.assertEqual(len(first_attempts), 2)
        self.assertTrue(pending)
        self.assertNotIn(pending[0], first_attempts[0])

        messages = await self.simulate([(gateway(), nodes)])
        self.assertEqual(messages[0], first_attempts[1])
        self.assertEqual("\n\n".join(messages).split("\n\n"), pending)
        self.assertEqual(self.pending(), [])

    async def test_invalid_alert_destination_is_reported_and_retried(self):
        send = AsyncMock()
        health = MonitorHealth()
        cached_channel = Mock(side_effect=[object(), SimpleNamespace(send=send)])
        with self.assertLogs("monitor", level="WARNING") as logs:
            messages = await self.simulate(
                [(gateway(estop=True), telemetry()), (gateway(), telemetry())],
                cached_channel=cached_channel, send=send, health=health,
            )
        self.assertIn("does not support messages", logs.output[0])
        self.assertEqual(health.delivery, "Ready")
        self.assertEqual(len(messages), 1)
        self.assertIn("Emergency stop active", messages[0])
        self.assertIn("Emergency stop reported cleared", messages[0])

    async def test_alert_destination_checks_channel_permissions(self):
        channel = Mock(spec=discord.TextChannel)
        channel.guild = SimpleNamespace(me=object())
        channel.permissions_for.return_value = discord.Permissions(view_channel=True, send_messages=True)
        bot = SimpleNamespace(get_channel=Mock(return_value=None), fetch_channel=AsyncMock(return_value=channel))

        with self.assertRaisesRegex(AlertChannelError, "Embed Links"):
            await resolve_alert_channel(bot, 123)
        channel.permissions_for.return_value.embed_links = True
        self.assertIs(await resolve_alert_channel(bot, 123), channel)

    async def test_sqlite_write_failure_retries_same_observation_before_polling_again(self):
        actual_save = AlertStorage.save
        saves = 0

        def fail_once(storage, states, alerts):
            nonlocal saves
            saves += 1
            if saves == 1:
                raise sqlite3.OperationalError("simulated lock")
            actual_save(storage, states, alerts)

        with patch.object(AlertStorage, "save", fail_once), self.assertLogs("monitor", level="ERROR"):
            messages = await self.simulate([
                (gateway(estop=True), telemetry()), (gateway(), telemetry()), (gateway(), telemetry()),
            ])
        self.assertEqual(len(messages), 2)
        self.assertIn("Emergency stop active", messages[0])
        self.assertIn("Emergency stop reported cleared", messages[1])

    async def test_sqlite_ack_failure_retries_ack_without_resend(self):
        actual_ack = AlertStorage.acknowledge
        acknowledgments = 0

        def fail_once(storage, through_id):
            nonlocal acknowledgments
            acknowledgments += 1
            if acknowledgments == 1:
                raise sqlite3.OperationalError("simulated lock")
            actual_ack(storage, through_id)

        with patch.object(AlertStorage, "acknowledge", fail_once), self.assertLogs("monitor", level="ERROR"):
            messages = await self.simulate([(gateway(estop=True), telemetry())] * 2)
        self.assertEqual(len(messages), 1)
        self.assertEqual(acknowledgments, 2)
        self.assertEqual(self.pending(), [])

    def test_legacy_database_migration_and_atomic_rollback(self):
        with closing(sqlite3.connect(self.db_path)) as conn, conn:
            conn.execute("CREATE TABLE alert_states (key TEXT PRIMARY KEY, abnormal INTEGER NOT NULL)")
            conn.execute("INSERT INTO alert_states VALUES ('obstacle', 0)")

        with patch("storage.DB_PATH", self.db_path):
            storage = AlertStorage()
            with closing(sqlite3.connect(self.db_path)) as conn, conn:
                conn.execute("""
                    CREATE TRIGGER fail_enqueue BEFORE INSERT ON pending_notifications
                    BEGIN SELECT RAISE(ABORT, 'simulated failure'); END
                """)
            with self.assertRaises(sqlite3.IntegrityError):
                storage.save({"obstacle": True}, ["Obstacle detected"])

            self.assertEqual(storage.load(), {"obstacle": False})
            self.assertEqual(storage.pending(100), [])

    async def test_missing_expected_node_grace_and_discovery(self):
        settings = MonitoringSettings(expected_nodes=frozenset({"expected"}), startup_grace=20)
        bot = SimpleNamespace(firebase=SimpleNamespace(get=AsyncMock(side_effect=[
            gateway(), telemetry(), gateway(), {}, gateway(), {"expected": {"ts": NOW}},
        ])))

        with patch("monitor.time.time", return_value=NOW), patch("monitor.monotonic", return_value=119) as clock:
            previous, alerts, _ = await poll_robot(bot, {}, settings, grace_deadline=120)
            self.assertEqual(alerts, [])
            self.assertFalse(previous["node:robot_main"])
            self.assertNotIn("node:expected", previous)

            clock.return_value = 120
            previous, alerts, _ = await poll_robot(bot, previous, settings, grace_deadline=120)
            self.assertTrue(previous["node:expected"])
            self.assertTrue(previous["node:robot_main"])
            self.assertEqual(len(alerts), 2)

            previous, alerts, _ = await poll_robot(bot, previous, settings, grace_deadline=120)
            self.assertFalse(previous["node:expected"])
            self.assertEqual(alerts, ["✅ Sensor `expected` updates resumed"])

    async def test_invalid_safety_flags_do_not_clear_existing_alerts(self):
        messages = await self.simulate([
            (gateway(estop=True, obstacle=True), telemetry()),
            ({"ts": NOW, "obstacle": 0}, telemetry()),
            ({"ts": NOW, "estop": "false"}, telemetry()),
            (gateway(), telemetry()),
        ])

        self.assertEqual(len(messages), 3)
        self.assertIn("Gateway safety flags missing or invalid", messages[1])
        self.assertNotIn("cleared", messages[1])
        self.assertIn("Gateway safety flags available again", messages[2])
        self.assertIn("Emergency stop reported cleared", messages[2])
        self.assertIn("Obstacle flag cleared", messages[2])

    async def test_malformed_telemetry_reports_a_transition_and_recovery(self):
        messages = await self.simulate([
            (gateway(), ["unexpected"]), (gateway(), ["unexpected"]), (gateway(), telemetry()),
        ])

        self.assertEqual(messages, ["⚠️ Sensor telemetry has an invalid format", "✅ Sensor telemetry format restored"])

    def test_freshness_boundaries_and_malformed_timestamps(self):
        for timeout in (15, 30, 40):
            with self.subTest(timeout=timeout):
                self.assertFalse(is_stale({"ts": NOW - timeout}, timeout, NOW))
                self.assertTrue(is_stale({"ts": NOW - timeout - 0.25}, timeout, NOW))
        for timestamp in (None, False, "1800000000", float("nan"), float("inf"), NOW + 1, 0, 10**400):
            with self.subTest(timestamp=timestamp):
                self.assertTrue(is_stale({"ts": timestamp}, 30, NOW))
        self.assertTrue(is_stale([], 30, NOW))


if __name__ == "__main__":
    unittest.main()
