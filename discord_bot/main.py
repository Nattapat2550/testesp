import asyncio
import logging
import math
import sqlite3
import traceback
from pathlib import Path

import discord
from discord import app_commands
from dotenv import load_dotenv

from config import BotSettings, ConfigurationError
from firebase import FirebaseClient, FirebaseError
from monitor import MonitorHealth, monitor_robot
from storage import AlertStorage
from telemetry import numeric_display, sample_age, sensor_nodes


logger = logging.getLogger(__name__)
SENSOR_DELAYED_AFTER = 15
RECENT_UPDATE = "🟢 Recent update"
SENSOR_FIELDS = {
    "temp_c": ("Temperature", "°C"),
    "ldr_raw": ("Light Sensor", ""),
    "pitch_deg": ("Pitch", "°"),
    "roll_deg": ("Roll", "°"),
    "ultrasonic_cm": ("Distance", "cm"),
    "hw485_a0": ("HW485 Analog", ""),
    "hw485_d0": ("HW485 Digital", ""),
}


def log_unexpected(message, error):
    # Include the exception type and stack locations without logging raw request details.
    locations = [
        f"  {Path(frame.f_code.co_filename).name}:{line} in {frame.f_code.co_name}"
        for frame, line in traceback.walk_tb(error.__traceback__)
    ]
    logger.error("%s (%s)\n%s", message, type(error).__name__, "\n".join(locations))


def timestamp_display(data, age):
    if age is None:
        return "Unknown"
    timestamp = int(data["ts"])
    return f"<t:{timestamp}:F>\n<t:{timestamp}:R>"



def gateway_connection(fresh, estop, obstacle):
    if not fresh:
        return discord.Color.orange(), "⚠️ Stale or unknown"
    if estop is True or obstacle is True:
        return discord.Color.red(), RECENT_UPDATE
    if estop is False and obstacle is False:
        return discord.Color.green(), RECENT_UPDATE
    return discord.Color.orange(), f"{RECENT_UPDATE} — incomplete status"


def flag_display(value, active, clear):
    if value is True:
        return active
    if value is False:
        return clear
    return "Unknown"


def sensor_connection(age, timeout):
    if age is None or age > timeout:
        return "🔴 Stale or unknown", discord.Color.red()
    if age > SENSOR_DELAYED_AFTER:
        return "🟠 Delayed", discord.Color.orange()
    return RECENT_UPDATE, discord.Color.green()


class RobotBot(discord.Client):
    def __init__(self, settings, storage=None):
        super().__init__(intents=discord.Intents.default())
        self.settings = settings
        self.storage = storage
        self.tree = app_commands.CommandTree(self)
        self.tree.command(name="ping", description="Check bot connectivity")(self.ping)
        self.tree.command(name="status", description="Show robot gateway status")(self.status)
        self.tree.command(name="sensors", description="Show latest robot sensor readings")(self.sensors)
        self.tree.error(self.command_error)
        self.firebase = FirebaseClient(settings.firebase)
        self.monitor_task = None
        self.monitor_health = MonitorHealth()

    async def setup_hook(self):
        self.firebase.start()
        synced = await self.tree.sync()
        logger.info("Synced %d commands", len(synced))
        self.monitor_task = asyncio.create_task(
            monitor_robot(self, self.settings.channel_id, self.settings.monitoring, self.monitor_health, self.storage),
            name="robot-monitor",
        )
        self.monitor_task.add_done_callback(self.monitor_finished)

    def monitor_finished(self, task):
        if task.cancelled():
            return
        error = task.exception()
        if error is not None:
            self.monitor_health.polling = "Failed. Check the bot logs."
            self.monitor_health.delivery = "Stopped"
            log_unexpected("Robot monitoring task failed", error)
        elif not self.is_closed():
            self.monitor_health.polling = "Stopped unexpectedly. Check the bot logs."
            self.monitor_health.delivery = "Stopped"
            logger.error("Robot monitoring task exited unexpectedly")

    async def on_ready(self):
        logger.info("Logged in as %s", self.user)

    async def close(self):
        try:
            if self.monitor_task is not None:
                self.monitor_task.cancel()
                await asyncio.gather(self.monitor_task, return_exceptions=True)
        finally:
            try:
                await self.firebase.close()
            finally:
                await super().close()

    async def command_error(self, interaction, error):
        log_unexpected("Discord slash command failed", getattr(error, "original", error))
        try:
            if interaction.response.is_done():
                await interaction.followup.send("❌ The command failed. Check the bot logs.")
            else:
                await interaction.response.send_message("❌ The command failed. Check the bot logs.")
        except discord.HTTPException as reply_error:
            logger.warning("Discord could not deliver the command error response (HTTP %d)", reply_error.status)

    async def ping(self, interaction: discord.Interaction):
        latency = self.latency
        if math.isfinite(latency):
            message = f"Pong! Latency: {round(latency * 1000)} ms"
        else:
            message = "Pong! Gateway latency is unavailable."
        await interaction.response.send_message(message)

    async def status(self, interaction: discord.Interaction):
        await interaction.response.defer()
        monitoring = (
            f"Polling: {self.monitor_health.polling}\nAlert delivery: {self.monitor_health.delivery}\n"
            f"Vision: {self.monitor_health.vision}\nActivity: {self.monitor_health.activity}"
        )

        try:
            data = await self.firebase.get("/status/gateway")
        except FirebaseError:
            await interaction.followup.send(f"❌ Unable to retrieve Firebase data.\n{monitoring}")
            return
        if not isinstance(data, dict) or not data:
            await interaction.followup.send(f"⚠️ No gateway status available.\n{monitoring}")
            return

        age = sample_age(data)
        fresh = age is not None and age <= self.settings.monitoring.gateway_timeout
        estop = data.get("estop") if fresh else None
        obstacle = data.get("obstacle") if fresh else None
        color, connection = gateway_connection(fresh, estop, obstacle)

        embed = discord.Embed(title="🤖 Robot Gateway Status", description="Last reported data from Firebase", color=color)
        embed.add_field(name="Connection", value=connection, inline=False)
        embed.add_field(name="Monitoring", value=monitoring, inline=False)
        embed.add_field(
            name="Emergency Stop",
            value=flag_display(estop, "🔴 Active", "Reported inactive"),
        )
        embed.add_field(
            name="Obstacle",
            value=flag_display(obstacle, "🔴 Detected", "Reported clear"),
        )
        embed.add_field(name="Wi-Fi Signal", value=numeric_display(data.get("wifi_rssi"), "dBm"))
        embed.add_field(name="Uptime", value=numeric_display(data.get("uptime_s"), "s", nonnegative=True))
        embed.add_field(name="Free Heap", value=numeric_display(data.get("free_heap"), "bytes", nonnegative=True))
        embed.add_field(name="Buffered Items", value=numeric_display(data.get("buffered_items"), nonnegative=True))
        embed.add_field(name="Last Updated", value=timestamp_display(data, age), inline=False)
        if not fresh:
            embed.add_field(name="Warning", value="These readings may not reflect the robot's current state.", inline=False)
        embed.set_footer(text="Source: Firebase Realtime Database")
        await interaction.followup.send(embed=embed)

    async def sensors(self, interaction: discord.Interaction):
        await interaction.response.defer()
        try:
            data = await self.firebase.get("/telemetry/latest")
        except FirebaseError:
            await interaction.followup.send("❌ Unable to retrieve sensor data.")
            return

        sent = False
        for node_id, readings in sensor_nodes(data).items():
            if not isinstance(readings, dict) or not (readings.keys() & (SENSOR_FIELDS.keys() | {"ts", "seq"})):
                continue

            age = sample_age(readings)
            connection, color = sensor_connection(age, self.settings.monitoring.sensor_timeout)

            embed = discord.Embed(title=f"📡 Sensor Node: {node_id[:110]}", description=connection, color=color)
            for key, (name, unit) in SENSOR_FIELDS.items():
                if key in readings:
                    display = numeric_display(
                        readings[key], unit, nonnegative=key == "ultrasonic_cm", digital=key == "hw485_d0",
                    )
                    embed.add_field(name=name, value=display)
            embed.add_field(name="Sequence", value=numeric_display(readings.get("seq"), nonnegative=True))
            embed.add_field(name="Last Updated", value=timestamp_display(readings, age), inline=False)
            embed.set_footer(text="Source: Firebase Realtime Database")
            await interaction.followup.send(embed=embed)
            sent = True

        if not sent:
            await interaction.followup.send("⚠️ No usable sensor data available.")


def main():
    load_dotenv(Path(__file__).with_name(".env"))
    try:
        settings = BotSettings.from_env()
    except ConfigurationError as error:
        raise SystemExit(str(error)) from None

    try:
        storage = AlertStorage(settings.alert_db_path)
    except (sqlite3.Error, OSError, ValueError) as error:
        raise SystemExit(f"Cannot initialize SQLite alert storage. Check ALERT_DB_PATH and write access ({error}).") from None

    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    try:
        RobotBot(settings, storage).run(settings.token, log_handler=None)
    except discord.LoginFailure:
        raise SystemExit("Discord login rejected. Check DISCORD_TOKEN.") from None


if __name__ == "__main__":
    main()
