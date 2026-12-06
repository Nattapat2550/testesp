import os
import time
import asyncio
from contextlib import suppress

import discord
from discord import app_commands
from dotenv import load_dotenv

from firebase import FirebaseClient, FirebaseError
from monitor import monitor_robot

load_dotenv()

TOKEN = os.getenv("DISCORD_TOKEN")
ALERT_CHANNEL_ID = int(
    os.getenv("DISCORD_ALERT_CHANNEL_ID", "0")
)

if ALERT_CHANNEL_ID <= 0:
    raise RuntimeError("Missing alert channel ID")

# Based on the existing dashboard's timeout
GATEWAY_TIMEOUT = 15

if not TOKEN:
    raise RuntimeError("DISCORD_TOKEN is missing")



class RobotBot(discord.Client):
    def __init__(self):
        super().__init__(
            intents=discord.Intents.default()
        )

        self.tree = app_commands.CommandTree(self)
        self.firebase = FirebaseClient()
        self.monitor_task = None

    async def setup_hook(self):
        await self.firebase.start()

        synced = await self.tree.sync()
        print(f"Synced {len(synced)} commands")

        self.monitor_task = asyncio.create_task(
            monitor_robot(self, ALERT_CHANNEL_ID)
        )

    async def on_ready(self):
        print(f"Logged in as {self.user}")

    async def close(self):
        if self.monitor_task is not None:
            self.monitor_task.cancel()

            with suppress(asyncio.CancelledError):
                await self.monitor_task

        await self.firebase.close()
        await super().close()



bot = RobotBot()


@bot.tree.command(name="ping", description="Check bot connectivity")
async def ping(interaction: discord.Interaction):
    latency = round(bot.latency * 1000)

    await interaction.response.send_message(
        f"Pong! Latency: {latency} ms"
    )


@bot.tree.command(name="status", description="Show robot gateway status")
async def status(interaction: discord.Interaction):

    await interaction.response.defer()

    try:
        data = await bot.firebase.get("/status/gateway")

    except FirebaseError:
        await interaction.followup.send(
            "❌ Unable to retrieve Firebase data."
        )
        return

    if not isinstance(data, dict) or not data:
        await interaction.followup.send(
            "⚠️ No gateway status available."
        )
        return

    # Check how old the data is
    ts = data.get("ts")

    valid_ts = (
        isinstance(ts, (int, float))
        and not isinstance(ts, bool)
        and 0 < ts <= time.time()
    )

    age = time.time() - ts if valid_ts else None
    fresh = age is not None and age <= GATEWAY_TIMEOUT

    estop = data.get("estop")
    obstacle = data.get("obstacle")

    # Determine embed color
    if not fresh:
        color = discord.Color.orange()
        connection = "⚠️ Stale or unknown"
    elif estop is True or obstacle is True:
        color = discord.Color.red()
        connection = "🟢 Recent update"
    elif estop is False and obstacle is False:
        color = discord.Color.green()
        connection = "🟢 Recent update"
    else:
        color = discord.Color.orange()
        connection = "🟢 Recent update — incomplete status"

    embed = discord.Embed(
        title="🤖 Robot Gateway Status",
        description="Last reported data from Firebase",
        color=color
    )

    embed.add_field(
        name="Connection",
        value=connection,
        inline=False
    )

    embed.add_field(
        name="Emergency Stop",
        value=(
            "🔴 Active" if estop is True else
            "Inactive" if estop is False else "Unknown"
        ),
        inline=True
    )

    embed.add_field(
        name="Obstacle",
        value=(
            "🔴 Detected" if obstacle is True else
            "Not detected" if obstacle is False else "Unknown"
        ),
        inline=True
    )

    embed.add_field(
        name="Wi-Fi Signal",
        value=f"{data.get('wifi_rssi', 'N/A')} dBm",
        inline=True
    )

    embed.add_field(
        name="Uptime",
        value=f"{data.get('uptime_s', 'N/A')} s",
        inline=True
    )

    embed.add_field(
        name="Free Heap",
        value=f"{data.get('free_heap', 'N/A')} bytes",
        inline=True
    )

    embed.add_field(
        name="Buffered Items",
        value=str(data.get("buffered_items", "N/A")),
        inline=True
    )

    embed.add_field(
        name="Last Updated",
        value=f"<t:{int(ts)}:F>\n<t:{int(ts)}:R>"
        if valid_ts else "Unknown",
        inline=False
    )

    if not fresh:
        embed.add_field(
            name="Warning",
            value="These readings may not reflect the robot's current state.",
            inline=False
        )

    embed.set_footer(text="Source: Firebase Realtime Database")

    await interaction.followup.send(embed=embed)


@bot.tree.command(
    name="sensors",
    description="Show latest robot sensor readings"
)
async def sensors(interaction: discord.Interaction):
    await interaction.response.defer()

    try:
        data = await bot.firebase.get("/telemetry/latest")

    except FirebaseError:
        await interaction.followup.send(
            "❌ Unable to retrieve sensor data."
        )
        return

    if not isinstance(data, dict) or not data:
        await interaction.followup.send(
            "⚠️ No sensor data available."
        )
        return

    sensor_fields = {
        "temp_c": ("Temperature", "°C"),
        "ldr_raw": ("Light Sensor", ""),
        "pitch_deg": ("Pitch", "°"),
        "roll_deg": ("Roll", "°"),
        "ultrasonic_cm": ("Distance", "cm"),
        "hw485_a0": ("HW485 Analog", ""),
        "hw485_d0": ("HW485 Digital", ""),
    }

    for node_id, readings in data.items():
        if not isinstance(readings, dict):
            continue

        ts = readings.get("ts")

        valid_ts = (
            isinstance(ts, (int, float))
            and not isinstance(ts, bool)
            and 0 < ts <= time.time()
        )

        age = time.time() - ts if valid_ts else None

        if age is None or age > 40:
            connection = "🔴 Stale"
            color = discord.Color.red()
        elif age > 15:
            connection = "🟠 Delayed"
            color = discord.Color.orange()
        else:
            connection = "🟢 Recent update"
            color = discord.Color.green()

        embed = discord.Embed(
            title=f"📡 Sensor Node: {node_id}",
            description=connection,
            color=color
        )

        for key, (name, unit) in sensor_fields.items():
            if key not in readings:
                continue

            value = readings[key]

            if value is None:
                display = "Unavailable"
            elif key == "ultrasonic_cm" and (
                not isinstance(value, (int, float))
                or isinstance(value, bool)
                or value < 0
            ):
                display = "⚠️ Invalid reading"
            else:
                display = f"{value} {unit}".strip()

            embed.add_field(
                name=name,
                value=display,
                inline=True
            )

        embed.add_field(
            name="Sequence",
            value=str(readings.get("seq", "N/A")),
            inline=True
        )

        embed.add_field(
            name="Last Updated",
            value=f"<t:{int(ts)}:F>\n<t:{int(ts)}:R>"
            if valid_ts else "Unknown",
            inline=False
        )

        embed.set_footer(
            text="Source: Firebase Realtime Database"
        )

        await interaction.followup.send(embed=embed)



bot.run(TOKEN)
