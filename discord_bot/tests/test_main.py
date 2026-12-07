import os
import sqlite3
import tempfile
import unittest
from contextlib import chdir
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

import discord

from config import BotSettings, ConfigurationError, FirebaseSettings, MonitoringSettings
from firebase import FirebaseError
from main import RobotBot, main
from storage import DB_PATH, AlertStorage


ENV = {
    "DISCORD_TOKEN": "test-token",
    "DISCORD_ALERT_CHANNEL_ID": "123",
    "FIREBASE_API_KEY": "test-key",
    "FIREBASE_DB_URL": "https://database.invalid/",
    "FIREBASE_EMAIL": "robot@example.invalid",
    "FIREBASE_PASSWORD": "test-password",
}
NOW = 1_800_000_000


class TestConfig(unittest.TestCase):
    def test_defaults_and_configured_expected_nodes(self):
        with patch.dict(os.environ, ENV, clear=True):
            self.assertEqual(BotSettings.from_env().monitoring, MonitoringSettings())

        values = {
            **ENV, "EXPECTED_SENSOR_NODES": " chassis, arm, chassis ",
            "GATEWAY_TIMEOUT_SECONDS": "35.5", "SENSOR_TIMEOUT_SECONDS": "45",
            "SENSOR_STARTUP_GRACE_SECONDS": "0",
        }
        with patch.dict(os.environ, values, clear=True):
            settings = BotSettings.from_env()
        self.assertEqual(settings.monitoring, MonitoringSettings(35.5, 45, frozenset({"chassis", "arm"}), 0))
        self.assertNotIn(ENV["DISCORD_TOKEN"], repr(settings))
        self.assertNotIn(ENV["FIREBASE_PASSWORD"], repr(settings))

    def test_missing_required_values_name_the_setting(self):
        for name in ENV:
            values = ENV.copy()
            del values[name]
            with self.subTest(name=name), patch.dict(os.environ, values, clear=True):
                with self.assertRaisesRegex(ConfigurationError, name):
                    BotSettings.from_env()

    def test_invalid_values_are_rejected_without_including_the_value(self):
        cases = [
            ("DISCORD_TOKEN", "private token with whitespace"),
            ("DISCORD_ALERT_CHANNEL_ID", "abcdef"), ("DISCORD_ALERT_CHANNEL_ID", "0"),
            ("DISCORD_ALERT_CHANNEL_ID", "18446744073709551616"),
            ("FIREBASE_DB_URL", "http://database.invalid/"),
            ("FIREBASE_DB_URL", "https://user:private-password@database.invalid/"),
            ("FIREBASE_DB_URL", "https://database.invalid/?auth=private-value"),
            ("FIREBASE_DB_URL", "https://database.invalid/not-root"),
            ("GATEWAY_TIMEOUT_SECONDS", "nan"), ("SENSOR_TIMEOUT_SECONDS", "inf"),
            ("SENSOR_TIMEOUT_SECONDS", "-1"), ("SENSOR_TIMEOUT_SECONDS", "0"),
            ("SENSOR_STARTUP_GRACE_SECONDS", "-1"),
            ("EXPECTED_SENSOR_NODES", "arm,,chassis"), ("EXPECTED_SENSOR_NODES", "arm/child"),
        ]
        for name, value in cases:
            with self.subTest(name=name, value=value), patch.dict(os.environ, {**ENV, name: value}, clear=True):
                with self.assertRaisesRegex(ConfigurationError, name) as error:
                    BotSettings.from_env()
                if len(value) > 1:
                    self.assertNotIn(value, str(error.exception))


class TestDatabasePath(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.default_path = self.root / "alerts.db"
        self.enterContext(patch("storage.DB_PATH", self.default_path))
        self.enterContext(patch("main.load_dotenv"))
        self.enterContext(patch("main.logging.basicConfig"))
        self.bot = self.enterContext(patch("main.RobotBot"))

    def test_unset_and_empty_paths_use_the_local_default(self):
        self.assertEqual(DB_PATH, Path(__file__).resolve().parents[1] / "alerts.db")
        for environment in (ENV, {**ENV, "ALERT_DB_PATH": ""}):
            with self.subTest(path=environment.get("ALERT_DB_PATH")), patch.dict(os.environ, environment, clear=True):
                main()
                _, storage = self.bot.call_args.args
                self.assertEqual(storage.db_path, self.default_path)
                self.assertTrue(self.default_path.is_file())

    def test_configured_path_keeps_states_and_queue_across_restarts(self):
        volume = self.root / "mounted volume"
        volume.mkdir()
        path = volume / "custom alerts.db"
        with patch.dict(os.environ, {**ENV, "ALERT_DB_PATH": str(path)}, clear=True):
            main()
            _, storage = self.bot.call_args.args
            storage.save({"estop": True}, ["Alert", "Recovery"])

            main()
            _, restarted = self.bot.call_args.args
        self.assertEqual(restarted.db_path, path)
        self.assertEqual(restarted.load(), {"estop": True})
        pending = restarted.pending(10)
        self.assertEqual([message for _, message in pending], ["Alert", "Recovery"])
        restarted.acknowledge(pending[0][0])
        self.assertEqual(AlertStorage(path).pending(10), pending[1:])
        self.assertFalse(self.default_path.exists())

    def test_relative_path_is_anchored_at_initialization(self):
        with chdir(self.root):
            storage = AlertStorage("relative.db")
        storage.save({"obstacle": True}, ["Obstacle"])
        self.assertEqual(storage.db_path, self.root / "relative.db")
        self.assertEqual(AlertStorage(self.root / "relative.db").load(), {"obstacle": True})

    def test_missing_database_directory_stops_startup(self):
        path = self.root / "unmounted" / "alerts.db"
        with patch.dict(os.environ, {**ENV, "ALERT_DB_PATH": str(path)}, clear=True):
            with self.assertRaisesRegex(SystemExit, "ALERT_DB_PATH"):
                main()
        self.bot.assert_not_called()
        self.assertFalse(path.parent.exists())
        self.assertFalse(self.default_path.exists())

    def test_existing_read_only_database_stops_startup(self):
        path = self.root / "read-only.db"
        AlertStorage(path).save({"estop": True}, ["Alert"])
        # SQLite's read-only mode makes this test independent of host permissions.
        connection = sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)
        with (
            patch.dict(os.environ, {**ENV, "ALERT_DB_PATH": str(path)}, clear=True),
            patch("storage.sqlite3.connect", return_value=connection),
            self.assertRaisesRegex(SystemExit, "ALERT_DB_PATH.*readonly"),
        ):
            main()
        self.bot.assert_not_called()
        self.assertEqual(AlertStorage(path).load(), {"estop": True})


class TestBot(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        firebase = FirebaseSettings("test-key", "https://database.invalid", "robot@example.invalid", "test-password")
        self.bot = RobotBot(BotSettings("test-token", 123, firebase, MonitoringSettings(gateway_timeout=12, sensor_timeout=25)))
        self.bot.firebase = SimpleNamespace(get=AsyncMock(), start=Mock(), close=AsyncMock())
        self.interaction = SimpleNamespace(
            response=SimpleNamespace(defer=AsyncMock()), followup=SimpleNamespace(send=AsyncMock()),
        )

    def test_original_slash_commands_are_registered(self):
        self.assertEqual({command.name for command in self.bot.tree.get_commands()}, {"ping", "status", "sensors"})

    async def test_failed_monitor_is_logged_and_both_clients_close(self):
        async def fail(*args):
            raise RuntimeError("simulated sensitive request context")

        with (
            patch.object(self.bot.tree, "sync", AsyncMock(return_value=[])),
            patch("main.monitor_robot", fail),
            patch.object(discord.Client, "close", AsyncMock()) as close_discord,
            self.assertLogs("main", level="ERROR") as logs,
        ):
            await self.bot.setup_hook()
            with self.assertRaises(RuntimeError):
                await self.bot.monitor_task
            await self.bot.close()

        self.assertIn("Robot monitoring task failed", logs.output[0])
        self.assertNotIn("sensitive request context", logs.output[0])
        self.assertIn("Failed", self.bot.monitor_health.polling)
        self.assertEqual(self.bot.monitor_health.delivery, "Stopped")
        self.bot.firebase.close.assert_awaited_once()
        close_discord.assert_awaited_once()

    async def test_discord_closes_even_when_firebase_close_fails(self):
        self.bot.firebase.close.side_effect = RuntimeError("simulated close failure")
        with patch.object(discord.Client, "close", AsyncMock()) as close_discord:
            with self.assertRaises(RuntimeError):
                await self.bot.close()
        close_discord.assert_awaited_once()

    async def test_status_displays_monitor_health_when_firebase_is_unavailable(self):
        self.bot.monitor_health.polling = "Failed. Check the bot logs."
        self.bot.monitor_health.delivery = "Stopped"
        self.bot.monitor_health.vision = "Unavailable · Firebase read failed"
        self.bot.monitor_health.activity = "Last reported 3s ago · [Simulation] Controller entered approach phase"
        self.bot.firebase.get.side_effect = FirebaseError("simulated failure")

        await self.bot.status(self.interaction)

        self.interaction.response.defer.assert_awaited_once()
        message = self.interaction.followup.send.await_args.args[0]
        self.assertIn("Polling: Failed", message)
        self.assertIn("Alert delivery: Stopped", message)
        self.assertIn("Vision: Unavailable", message)
        self.assertIn("Activity: Last reported 3s ago · [Simulation]", message)

    async def test_status_uses_configured_boundary_and_unreliable_flags_stay_unknown(self):
        for age, connection in ((12, "incomplete"), (12.5, "Stale")):
            self.bot.firebase.get.return_value = {"ts": NOW - age, "estop": "false", "obstacle": 0}
            with patch("telemetry.time.time", return_value=NOW):
                await self.bot.status(self.interaction)
            embed = self.interaction.followup.send.await_args.kwargs["embed"]
            fields = {field.name: field.value for field in embed.fields}
            self.assertIn(connection, fields["Connection"])
            self.assertEqual(fields["Emergency Stop"], "Unknown")
            self.assertEqual(fields["Obstacle"], "Unknown")

    async def test_malformed_and_empty_sensor_results_always_get_followup(self):
        for data in (None, [], {}, {"robot_main": 42}, {"robot_main": {}}, {"robot_main": {"unexpected": 1}}):
            with self.subTest(data=data):
                self.interaction.followup.send.reset_mock()
                self.bot.firebase.get.return_value = data
                await self.bot.sensors(self.interaction)
                self.interaction.followup.send.assert_awaited_once()
                self.assertIn("No usable sensor data", self.interaction.followup.send.await_args.args[0])

    async def test_sensor_uses_configured_boundary_and_marks_invalid_values(self):
        for age, connection in ((25, "Delayed"), (25.5, "Stale"), (-1, "Stale")):
            self.bot.firebase.get.return_value = {"node": {
                "ts": NOW - age, "ultrasonic_cm": -1, "temp_c": float("nan"), "ldr_raw": {"bad": 1},
                "pitch_deg": True, "hw485_d0": False, "roll_deg": 12,
            }}
            with patch("telemetry.time.time", return_value=NOW):
                await self.bot.sensors(self.interaction)
            embed = self.interaction.followup.send.await_args.kwargs["embed"]
            self.assertIn(connection, embed.description)
            fields = {field.name: field.value for field in embed.fields}
            for name in ("Distance", "Temperature", "Light Sensor", "Pitch"):
                self.assertIn("Invalid reading", fields[name])
            self.assertEqual(fields["HW485 Digital"], "0")
            self.assertEqual(fields["Roll"], "12 °")
