import math
import os
from dataclasses import dataclass, field
from urllib.parse import urlsplit


class ConfigurationError(ValueError):
    pass


def required(name):
    value = os.getenv(name)
    if not value or not value.strip():
        raise ConfigurationError(f"Set {name} in discord_bot/.env or the environment.")
    return value


def seconds(name, default, *, allow_zero=False):
    raw = os.getenv(name)
    if raw is None:
        return default

    try:
        value = float(raw)
    except ValueError:
        value = math.nan
    if not math.isfinite(value) or value < 0 or (value == 0 and not allow_zero):
        minimum = "nonnegative" if allow_zero else "positive"
        raise ConfigurationError(f"{name} must be a finite {minimum} number of seconds.")
    return value


def enabled(name):
    value = os.getenv(name, "false").strip().lower()
    if value not in ("true", "false", "1", "0"):
        raise ConfigurationError(f"{name} must be true or false.")
    return value in ("true", "1")


def valid_node_id(value):
    if not isinstance(value, str) or not 0 < len(value) <= 768:
        return False
    if any(char in ".$#[]/" or ord(char) < 32 or ord(char) == 127 for char in value):
        return False
    try:
        return len(value.encode("utf-8")) <= 768
    except UnicodeEncodeError:
        return False


@dataclass(frozen=True)
class MonitoringSettings:
    gateway_timeout: float = 30
    sensor_timeout: float = 40
    expected_nodes: frozenset[str] = frozenset()
    startup_grace: float = 40
    vision_enabled: bool = False
    vision_timeout: float = 30
    activity_enabled: bool = False
    activity_timeout: float = 60
    activity_include_simulated: bool = False

    @classmethod
    def from_env(cls):
        raw_nodes = os.getenv("EXPECTED_SENSOR_NODES", "").strip()
        nodes = frozenset(node.strip() for node in raw_nodes.split(",")) if raw_nodes else frozenset()
        if not all(valid_node_id(node) for node in nodes):
            raise ConfigurationError("EXPECTED_SENSOR_NODES must contain comma-separated Firebase node IDs.")

        return cls(
            gateway_timeout=seconds("GATEWAY_TIMEOUT_SECONDS", cls.gateway_timeout),
            sensor_timeout=seconds("SENSOR_TIMEOUT_SECONDS", cls.sensor_timeout),
            expected_nodes=nodes,
            startup_grace=seconds("SENSOR_STARTUP_GRACE_SECONDS", cls.startup_grace, allow_zero=True),
            vision_enabled=enabled("VISION_MONITORING_ENABLED"),
            vision_timeout=seconds("VISION_TIMEOUT_SECONDS", cls.vision_timeout),
            activity_enabled=enabled("ACTIVITY_MONITORING_ENABLED"),
            activity_timeout=seconds("ACTIVITY_TIMEOUT_SECONDS", cls.activity_timeout),
            activity_include_simulated=enabled("ACTIVITY_INCLUDE_SIMULATED"),
        )


@dataclass(frozen=True)
class FirebaseSettings:
    api_key: str = field(repr=False)
    db_url: str = field(repr=False)
    email: str = field(repr=False)
    password: str = field(repr=False)

    def __post_init__(self):
        try:
            url = urlsplit(self.db_url)
            valid = (
                url.scheme == "https"
                and bool(url.hostname)
                and (url.port is None or url.port > 0)
                and url.username is None
                and url.password is None
                and url.path in ("", "/")
                and not any(char.isspace() or ord(char) < 32 or char in "?#\\" for char in self.db_url)
            )
        except ValueError:
            valid = False
        if not valid:
            raise ConfigurationError(
                "FIREBASE_DB_URL must be an HTTPS database root URL without credentials, a path, or a query."
            )

    @classmethod
    def from_env(cls):
        return cls(
            api_key=required("FIREBASE_API_KEY"),
            db_url=required("FIREBASE_DB_URL"),
            email=required("FIREBASE_EMAIL"),
            password=required("FIREBASE_PASSWORD"),
        )


@dataclass(frozen=True)
class BotSettings:
    token: str = field(repr=False)
    channel_id: int
    firebase: FirebaseSettings
    monitoring: MonitoringSettings
    alert_db_path: str | None = None

    @classmethod
    def from_env(cls):
        token = required("DISCORD_TOKEN").strip()
        if any(char.isspace() for char in token):
            raise ConfigurationError("DISCORD_TOKEN must be the bot token without whitespace.")
        channel = required("DISCORD_ALERT_CHANNEL_ID").strip()
        if not channel.isascii() or not channel.isdecimal() or len(channel) > 20:
            raise ConfigurationError("DISCORD_ALERT_CHANNEL_ID must be a positive numeric Discord channel ID.")
        channel_id = int(channel)
        if not 0 < channel_id < 2**64:
            raise ConfigurationError("DISCORD_ALERT_CHANNEL_ID must be a positive numeric Discord channel ID.")
        return cls(
            token, channel_id, FirebaseSettings.from_env(), MonitoringSettings.from_env(),
            alert_db_path=os.getenv("ALERT_DB_PATH") or None,
        )
