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
from observations import poll_activity, poll_vision
from storage import AlertStorage
from telemetry import is_stale, sensor_nodes


logger = logging.getLogger(__name__)
POLL_INTERVAL = 5
DELIVERY_TIMEOUT = 10
EMBED_DESCRIPTION_LIMIT = 4096
DELIVERY_PAGE_SIZE = 100
LOG_REPEAT_INTERVAL = 60
OPTIONAL_CHECK_FAILED = "Unavailable · Monitoring check failed"
OPTIONAL_METADATA_INVALID = "Unavailable · Stored monitoring metadata is invalid"


@dataclass
class MonitorHealth:
    polling: str = "Starting"
    delivery: str = "Checking alert channel"
    vision: str = "Disabled"
    activity: str = "Disabled"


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


def check_gateway(gateway, timeout, check):
    stale = is_stale(gateway, timeout)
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


def check_telemetry(telemetry, previous, settings, grace_deadline, check):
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
        check_gateway(gateway, settings.gateway_timeout, check)

    try:
        telemetry = await bot.firebase.get("/telemetry/latest")
    except FirebaseError:
        failed_paths.append("/telemetry/latest")
    else:
        check_telemetry(telemetry, previous, settings, grace_deadline, check)

    check(
        "firebase", bool(failed_paths),
        "⚠️ Firebase monitoring unavailable: " + ", ".join(failed_paths), "✅ Firebase monitoring restored",
    )
    return current, alerts, failed_paths


async def poll_optional(check, feature, firebase, metadata, settings, health):
    try:
        return await check(firebase, metadata, settings, time.time)
    except Exception as error:
        if getattr(health, feature) != OPTIONAL_CHECK_FAILED:
            logger.warning("%s monitoring check failed (%s)", feature, type(error).__name__)
        return {}, [], OPTIONAL_CHECK_FAILED


async def load_optional_metadata(storage, optional, metadata, health):
    if metadata is not None or not optional:
        return metadata
    try:
        return await asyncio.to_thread(storage.load_metadata)
    except ValueError:
        if any(getattr(health, feature) != OPTIONAL_METADATA_INVALID for feature, _ in optional):
            logger.warning("Optional monitoring metadata is invalid. Existing cursors and frame state retained.")
        for feature, _ in optional:
            setattr(health, feature, OPTIONAL_METADATA_INVALID)
        return None


async def collect_observation(bot, previous, settings, grace_deadline, optional, metadata, health):
    enabled = optional if metadata is not None else []
    checks = [poll_robot(bot, previous, settings, grace_deadline)]
    checks.extend(poll_optional(check, feature, bot.firebase, metadata, settings, health)
                  for feature, check in enabled)
    base, *extra = await asyncio.gather(*checks)
    return base, dict(zip((feature for feature, _ in enabled), extra, strict=True))


async def save_observation(storage, previous, metadata, observation):
    (current, alerts, _), extra = observation
    updated = (metadata or {}).copy()
    messages = list(alerts)
    for changes, notifications, _ in extra.values():
        updated.update(changes)
        messages.extend(notifications)
    if updated != (metadata or {}):
        await asyncio.to_thread(storage.save, current, messages, updated)
    elif current != previous or messages:
        await asyncio.to_thread(storage.save, current, messages)
    return current, updated


async def open_monitor_storage(storage, previous):
    if storage is None:
        storage = await asyncio.to_thread(AlertStorage)
    if previous is None:
        previous = await asyncio.to_thread(storage.load)
        logger.info("Robot monitoring started with %d saved alert states", len(previous))
    return storage, previous


def update_monitor_health(health, observation):
    (_, _, failed_paths), extra = observation
    for feature, (_, _, status) in extra.items():
        setattr(health, feature, status)
    health.polling = "Firebase read failed: " + ", ".join(failed_paths) if failed_paths else "Running"


def report_storage_error(health, error, next_log):
    health.polling = "SQLite unavailable. Retrying alert storage."
    if monotonic() < next_log:
        return next_log
    safe_error = RuntimeError(getattr(error, "sqlite_errorname", type(error).__name__))
    logger.exception("SQLite alert storage unavailable. Will retry.",
                     exc_info=(RuntimeError, safe_error, error.__traceback__))
    return monotonic() + LOG_REPEAT_INTERVAL


async def monitor_robot(bot, channel_id, settings=None, health=None, storage=None):
    settings = settings if settings is not None else MonitoringSettings()
    health = health if health is not None else MonitorHealth()
    health.vision = "Starting" if settings.vision_enabled else "Disabled"
    health.activity = "Starting" if settings.activity_enabled else "Disabled"
    await bot.wait_until_ready()

    grace_deadline = monotonic() + settings.startup_grace
    delivery = AlertDelivery(bot, channel_id, health)
    optional = [(feature, check) for feature, check, enabled in (
        ("vision", poll_vision, settings.vision_enabled), ("activity", poll_activity, settings.activity_enabled),
    ) if enabled]
    previous = observation = None
    metadata = None
    next_storage_log = 0

    while not bot.is_closed():
        try:
            storage, previous = await open_monitor_storage(storage, previous)
            if observation is None:
                metadata = await load_optional_metadata(storage, optional, metadata, health)
                observation = await collect_observation(bot, previous, settings, grace_deadline, optional, metadata, health)

            current, updated = await save_observation(storage, previous, metadata, observation)
            previous = current
            if metadata is not None:
                metadata = updated
            completed = observation
            observation = None
            update_monitor_health(health, completed)
            await delivery.flush(storage)

            if next_storage_log:
                logger.info("SQLite alert storage recovered")
                next_storage_log = 0
        except sqlite3.Error as error:
            next_storage_log = report_storage_error(health, error, next_storage_log)

        await asyncio.sleep(POLL_INTERVAL)
