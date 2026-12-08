"""Compile and run the C++ host test for the ESP32 auto-pick decision logic."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class AutoPickLogicTest(unittest.TestCase):
    def test_sensor_node_copy_matches(self):
        # Arduino sketches cannot share a header across folders, so the logic is copied.
        a, b = ((ROOT / p / "auto_pick_logic.h").read_text(encoding="utf-8")
                for p in ("main_wheel_servo_sensor_firebase", "arduino/sensor_node"))
        self.assertEqual(a, b)

    def test_cpp_logic(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if compiler is None:
            self.skipTest("no C++ compiler on PATH")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "auto_pick_test"
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "main_wheel_servo_sensor_firebase"),
                 str(ROOT / "autoPilot" / "tests" / "test_auto_pick_logic.cpp"), "-o", str(exe)],
                check=True,
            )
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
