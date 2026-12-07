import os
import runpy
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, call, patch


ENTRYPOINT = Path(__file__).resolve().parents[1] / "docker_entrypoint.py"
BOT_PYTHON = "/app/.venv/bin/python"
BOT_COMMAND = [BOT_PYTHON, "-u", "-B", "/app/main.py"]


class DockerEntrypointTests(unittest.TestCase):
    def run_entrypoint(self, *, args=(), environment=None, uid=10001):
        system = Mock()
        system.getuid.return_value = uid
        with (
            patch.dict(os.environ, environment or {}, clear=True),
            patch.object(sys, "argv", [str(ENTRYPOINT), *args]),
            patch.multiple(
                os,
                create=True,
                getuid=system.getuid,
                setgroups=system.setgroups,
                setgid=system.setgid,
                setuid=system.setuid,
                execv=system.execv,
                execvp=system.execvp,
            ),
        ):
            runpy.run_path(str(ENTRYPOINT), run_name="__main__")
            return system, os.environ["ALERT_DB_PATH"]

    def test_starts_bot_without_container_arguments(self):
        system, db_path = self.run_entrypoint()

        self.assertEqual(system.mock_calls, [call.getuid(), call.execv(BOT_PYTHON, BOT_COMMAND)])
        self.assertEqual(db_path, "/var/lib/discord-bot/alerts.db")

    def test_container_arguments_cannot_change_the_bot_command(self):
        system, db_path = self.run_entrypoint(
            args=("example-program", "--example-option"),
            environment={"ALERT_DB_PATH": "/data/custom.db"},
        )

        self.assertEqual(system.mock_calls, [call.getuid(), call.execv(BOT_PYTHON, BOT_COMMAND)])
        self.assertEqual(db_path, "/data/custom.db")

    def test_drops_root_privileges_before_starting_the_bot(self):
        system, _ = self.run_entrypoint(uid=0)

        self.assertEqual(system.mock_calls, [
            call.getuid(),
            call.setgroups([]),
            call.setgid(10001),
            call.setuid(10001),
            call.execv(BOT_PYTHON, BOT_COMMAND),
        ])
