from storage import AlertStorage
import asyncio
import time

import discord

from firebase import FirebaseError

POLL_INTERVAL = 5
GATEWAY_TIMEOUT = 15
SENSOR_TIMEOUT = 40


def is_stale(data, timeout):
    if not isinstance(data, dict):
        return True

    ts = data.get("ts")

    if (
        not isinstance(ts, (int, float))
        or isinstance(ts, bool)
    ):
        return True

    age = time.time() - ts

    return not (0 <= age <= timeout)


async def monitor_robot(bot, channel_id):
    await bot.wait_until_ready()

    storage = AlertStorage()
    previous = storage.load()

    known_nodes = {
        key.removeprefix("node:")
        for key in previous
        if key.startswith("node:")
    }

    print(f"Loaded {len(previous)} saved alert states")

    print("Robot monitoring started")

    while not bot.is_closed():
        alerts = []
        current = previous.copy()

        def check(key, abnormal, warning, recovery):
            old = previous.get(key)

            if abnormal and old is not True:
                alerts.append(warning)

            elif not abnormal and old is True:
                alerts.append(recovery)

            current[key] = abnormal

        
        failed_paths = []

        # Monitor Gateway independently
        try:
            gateway = await bot.firebase.get(
                "/status/gateway"
            )

            gateway_stale = is_stale(
                gateway, GATEWAY_TIMEOUT
            )

            check(
                "gateway_stale",
                gateway_stale,
                "🔴 Gateway status is stale or unavailable",
                "✅ Gateway updates resumed"
            )

            if not gateway_stale:
                estop = gateway.get("estop")
                obstacle = gateway.get("obstacle")

                if isinstance(estop, bool):
                    check(
                        "estop",
                        estop,
                        "🚨 Emergency stop active",
                        "✅ Emergency stop reported cleared"
                    )

                if isinstance(obstacle, bool):
                    check(
                        "obstacle",
                        obstacle,
                        "⚠️ Obstacle detected",
                        "✅ Obstacle flag cleared"
                    )

        except FirebaseError:
            failed_paths.append("/status/gateway")

        # Monitor telemetry independently
        try:
            telemetry = await bot.firebase.get(
                "/telemetry/latest"
            )

            nodes = (
                telemetry
                if isinstance(telemetry, dict)
                else {}
            )

            known_nodes.update(nodes.keys())

            for node_id in sorted(known_nodes):
                stale = is_stale(
                    nodes.get(node_id),
                    SENSOR_TIMEOUT
                )

                check(
                    f"node:{node_id}",
                    stale,
                    f"⚠️ Sensor `{node_id}` data is stale",
                    f"✅ Sensor `{node_id}` updates resumed"
                )

        except FirebaseError:
            failed_paths.append("/telemetry/latest")

        # Report Firebase connection problems
        check(
            "firebase",
            bool(failed_paths),
            "⚠️ Firebase monitoring unavailable: "
            + ", ".join(failed_paths),
            "✅ Firebase monitoring restored"
        )


        try:
            if alerts:
                channel = bot.get_channel(channel_id)

                if channel is None:
                    channel = await bot.fetch_channel(
                        channel_id
                    )

                embed = discord.Embed(
                    title="🤖 Robot Monitoring Alert",
                    description="\n\n".join(alerts),
                    color=discord.Color.orange(),
                    timestamp=discord.utils.utcnow()
                )

                embed.set_footer(
                    text="Source: Firebase Realtime Database"
                )

                await channel.send(
                    embed=embed,
                    allowed_mentions=discord.AllowedMentions.none()
                )

                print(f"Sent {len(alerts)} alerts")

            # Remember states after successful delivery
            # Save states after successful delivery
            if current != previous:
                storage.save(current)
                previous = current.copy()

        except discord.HTTPException as error:
            print(
                f"Discord alert delivery failed: "
                f"{error.status}"
            )

        await asyncio.sleep(POLL_INTERVAL)
