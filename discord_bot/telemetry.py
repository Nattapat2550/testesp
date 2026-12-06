import math
import time

from config import valid_node_id


def sample_age(data, now=None):
    if not isinstance(data, dict):
        return None

    timestamp = data.get("ts")
    now = time.time() if now is None else now
    if (
        not isinstance(timestamp, (int, float))
        or isinstance(timestamp, bool)
        or not 0 < timestamp <= now
    ):
        return None
    return now - timestamp


def is_stale(data, timeout, now=None):
    age = sample_age(data, now)
    return age is None or age > timeout


def sensor_nodes(data):
    if not isinstance(data, dict):
        return {}
    return {node_id: readings for node_id, readings in data.items() if valid_node_id(node_id)}


def numeric_display(value, unit="", *, nonnegative=False, digital=False):
    if value is None:
        return "Unavailable"
    if digital and isinstance(value, bool):
        return str(int(value))
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return "⚠️ Invalid reading"
    try:
        finite = math.isfinite(value)
    except OverflowError:
        finite = False
    if not finite or (nonnegative and value < 0) or (digital and value not in (0, 1)):
        return "⚠️ Invalid reading"
    return f"{value} {unit}".strip()
