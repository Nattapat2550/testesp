import asyncio
import logging
import sqlite3
import time
from dataclasses import dataclass
from time import monotonic

import aiohttp
import discord

from config import MonitoringSettings
from firebase import FirebaseError
from storage import AlertStorage
from telemetry import is_stale, sensor_nodes


logger = logging.getLogger(__name__)
POLL_INTERVAL = 5
DELIVERY_TIMEOUT = 10
EMBED_DESCRIPTION_LIMIT = 4096
DELIVERY_PAGE_SIZE = 100
LOG_REPEAT_INTERVAL = 60


@dataclass
class MonitorHealth:
    polling: str = "Starting"
    delivery: str = "Checking alert channel"


def notification_batches(pending):
    batch = []
    length = 0
    for notification in pending:
        # Count UTF-16 units conservatively. A single alert contains at most one valid RTDB node ID.
        size = len(notification[1].encode("utf-16-le")) // 2
        if batch and length + 2 + size > EMBED_DESCRIPTION_LIMIT:
            yield batch
            batch = []
            length = 0
        length += size + (2 if batch else 0)
        batch.append(notification)
    if batch:
        yield batch


class AlertChannelError(Exception):
    pass


async def resolve_alert_channel(bot, channel_id):
    channel = bot.get_channel(channel_id)
    if channel is None:
        channel = await bot.fetch_channel(channel_id)
    if not callable(getattr(channel, "send", None)):
        raise AlertChannelError("configured destination does not support messages")

    if isinstance(channel, (discord.abc.GuildChannel, discord.Thread)) and channel.guild.me is not None:
        permissions = channel.permissions_for(channel.guild.me)
        can_send = (
            permissions.send_messages_in_threads if isinstance(channel, discord.Thread)
            else permissions.send_messages
        )
        if not (permissions.view_channel and can_send and permissions.embed_links):
            raise AlertChannelError("bot needs View Channel, Send Messages, and Embed Links permissions")
    return channel


class AlertDelivery:
    def __init__(self, bot, channel_id, health):
        self.bot = bot
        self.channel_id = channel_id
        self.health = health
        self.channel = None
        self.sent_through = None
        self.last_error = None
        self.next_log = 0

    def report_failure(self, error):
        if isinstance(error, discord.HTTPException):
            reason = f"Discord HTTP {error.status}"
        elif isinstance(error, AlertChannelError):
            reason = str(error)
        elif isinstance(error, discord.InvalidData):
            reason = "Discord returned an unsupported channel type"
        elif isinstance(error, TimeoutError):
            reason = "Discord request timed out"
        else:
            reason = "Discord connection failed"

        self.channel = None
        self.health.delivery = f"Unavailable: {reason}"
        if reason != self.last_error or monotonic() >= self.next_log:
            logger.warning("Alert delivery unavailable for channel %s (%s). Pending alerts retained.", self.channel_id, reason)
            self.last_error = reason
            self.next_log = monotonic() + LOG_REPEAT_INTERVAL

    async def acknowledge(self, storage):
        if self.sent_through is not None:
            await asyncio.to_thread(storage.acknowledge, self.sent_through)
            self.sent_through = None

    async def flush(self, storage):
        # A failed SQLite acknowledgment can be retried without resending in this process.
        await self.acknowledge(storage)
        delivery_errors = (AlertChannelError, discord.HTTPException, discord.InvalidData, aiohttp.ClientError, OSError)
        if self.channel is None:
            try:
                async with asyncio.timeout(DELIVERY_TIMEOUT):
                    self.channel = await resolve_alert_channel(self.bot, self.channel_id)
            except delivery_errors as error:
                self.report_failure(error)
                return

        pending = await asyncio.to_thread(storage.pending, DELIVERY_PAGE_SIZE)
        send_deadline = monotonic() + DELIVERY_TIMEOUT
        for batch in notification_batches(pending):
            remaining = send_deadline - monotonic()
            if remaining <= 0:
                break
            embed = discord.Embed(
                title="🤖 Robot Monitoring Alert",
                description="\n\n".join(message for _, message in batch),
                color=discord.Color.orange(),
                timestamp=discord.utils.utcnow(),
            )
            embed.set_footer(text="Source: Firebase Realtime Database")
            try:
                async with asyncio.timeout(remaining):
                    await self.channel.send(embed=embed, allowed_mentions=discord.AllowedMentions.none())
            except delivery_errors as error:
                self.report_failure(error)
                return

            self.sent_through = batch[-1][0]
            await self.acknowledge(storage)
            logger.info("Sent %d robot monitoring alerts", len(batch))

        if self.last_error is not None:
            logger.info("Alert delivery restored for channel %s", self.channel_id)
        self.last_error = None
        self.health.delivery = "Ready"


async def poll_robot(bot, previous, settings, grace_deadline):
    alerts = []
    current = previous.copy()
    failed_paths = []

    def check(key, abnormal, warning, recovery):
        old = previous.get(key)
        if abnormal and old is not True:
            alerts.append(warning)
        elif not abnormal and old is True:
            alerts.append(recovery)
        current[key] = abnormal

    try:
        gateway = await bot.firebase.get("/status/gateway")
    except FirebaseError:
        failed_paths.append("/status/gateway")
    else:
        stale = is_stale(gateway, settings.gateway_timeout)
        check("gateway_stale", stale, "🔴 Gateway status is stale or unavailable", "✅ Gateway updates resumed")
        if not stale:
            estop = gateway.get("estop")
            obstacle = gateway.get("obstacle")
            missing_flags = [name for name, value in (("estop", estop), ("obstacle", obstacle)) if not isinstance(value, bool)]
            check(
                "gateway_flags_invalid", bool(missing_flags),
                "⚠️ Gateway safety flags missing or invalid: " + ", ".join(missing_flags),
                "✅ Gateway safety flags available again",
            )
            if isinstance(estop, bool):
                check("estop", estop, "🚨 Emergency stop active", "✅ Emergency stop reported cleared")
            if isinstance(obstacle, bool):
                check("obstacle", obstacle, "⚠️ Obstacle detected", "✅ Obstacle flag cleared")

    try:
        telemetry = await bot.firebase.get("/telemetry/latest")
    except FirebaseError:
        failed_paths.append("/telemetry/latest")
    else:
        check(
            "telemetry_invalid", telemetry is not None and not isinstance(telemetry, dict),
            "⚠️ Sensor telemetry has an invalid format", "✅ Sensor telemetry format restored",
        )
        nodes = sensor_nodes(telemetry)
        known_nodes = {key.removeprefix("node:") for key in previous if key.startswith("node:")}
        known_nodes.update(nodes)
        if monotonic() >= grace_deadline:
            known_nodes.update(settings.expected_nodes)

        now = time.time()
        for node_id in sorted(known_nodes):
            label = node_id.replace("`", "′")
            check(
                f"node:{node_id}", is_stale(nodes.get(node_id), settings.sensor_timeout, now),
                f"⚠️ Sensor `{label}` data is stale or missing", f"✅ Sensor `{label}` updates resumed",
            )

    check(
        "firebase", bool(failed_paths),
        "⚠️ Firebase monitoring unavailable: " + ", ".join(failed_paths), "✅ Firebase monitoring restored",
    )
    return current, alerts, failed_paths


async def monitor_robot(bot, channel_id, settings=None, health=None, storage=None):
    settings = settings if settings is not None else MonitoringSettings()
    health = health if health is not None else MonitorHealth()
    await bot.wait_until_ready()

    grace_deadline = monotonic() + settings.startup_grace
    delivery = AlertDelivery(bot, channel_id, health)
    previous = observation = None
    next_storage_log = 0

    while not bot.is_closed():
        try:
            if storage is None:
                storage = await asyncio.to_thread(AlertStorage)
            if previous is None:
                previous = await asyncio.to_thread(storage.load)
                logger.info("Robot monitoring started with %d saved alert states", len(previous))
            if observation is None:
                observation = await poll_robot(bot, previous, settings, grace_deadline)

            current, alerts, failed_paths = observation
            if current != previous:
                await asyncio.to_thread(storage.save, current, alerts)
            previous = current
            observation = None
            health.polling = "Firebase read failed: " + ", ".join(failed_paths) if failed_paths else "Running"
            await delivery.flush(storage)

            if next_storage_log:
                logger.info("SQLite alert storage recovered")
                next_storage_log = 0
        except sqlite3.Error as error:
            health.polling = "SQLite unavailable. Retrying alert storage."
            if monotonic() >= next_storage_log:
                logger.error("SQLite alert storage unavailable (%s). Will retry.", getattr(error, "sqlite_errorname", type(error).__name__))
                next_storage_log = monotonic() + LOG_REPEAT_INTERVAL

        await asyncio.sleep(POLL_INTERVAL)
