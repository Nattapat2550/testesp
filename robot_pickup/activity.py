"""Record pickup activity and publish it from a background SQLite outbox."""

import json
import logging
import os
import sqlite3
from dataclasses import dataclass, field
from contextlib import closing, contextmanager
from http.client import HTTPException, HTTPSConnection
from pathlib import Path
from queue import Empty, Full, Queue
from threading import Event, Thread
from time import monotonic, time
from urllib.parse import urlencode, urlsplit
from uuid import uuid4


LOG = logging.getLogger(__name__)
RETENTION = 1024
OUTBOX_LIMIT = 1024
BUFFER_LIMIT = 256
REQUEST_TIMEOUT = 3
SHUTDOWN_TIMEOUT = 6


def event_key(sequence: int) -> str:
    return f"e{sequence:019d}"


class ActivityRecorder:
    def __init__(self, emit, mode: str):
        self._emit = emit
        self._mode = mode
        self._attempt = uuid4().hex
        self._sequence = 0

    def report(self, activity: str, state: str, **details) -> None:
        self._sequence += 1
        self._emit({
            "schema_version": 1,
            "attempt_id": self._attempt,
            "sequence": self._sequence,
            "activity": activity,
            "state": state,
            "ts": int(time()),
            "mode": self._mode,
            **{key: value for key, value in details.items() if value is not None},
        })


class PublicationError(Exception):
    pass


class ActivityConfigurationError(ValueError):
    """Configuration failures whose messages contain only setting names and guidance."""


class FirebaseActivityWriter:
    def __init__(self, db_url: str, api_key: str, email: str, password: str):
        try:
            url = urlsplit(db_url)
            valid = (url.scheme == "https" and url.hostname and url.username is None and url.password is None
                     and url.path in ("", "/")
                     and not any(char.isspace() or ord(char) < 32 or ord(char) == 127 or char in "?#\\"
                                 for char in db_url)
                     and (url.port is None or url.port > 0))
        except ValueError:
            valid = False
        if not valid:
            raise ActivityConfigurationError("FIREBASE_DB_URL must be an HTTPS database root URL.")
        self._host, self._port = url.hostname, url.port
        self._api_key = api_key
        self._credentials = {"email": email, "password": password, "returnSecureToken": True}
        self._token = ""
        self._expires = 0.0

    @staticmethod
    def _request(host, port, method, path, body=None, *, silent=False):
        try:
            data = json.dumps(body, ensure_ascii=True).encode("ascii") if body is not None else None
            with closing(HTTPSConnection(host, port, timeout=REQUEST_TIMEOUT)) as connection:
                connection.request(method, path, data, {"Content-Type": "application/json"})
                with connection.getresponse() as response:
                    status = response.status
                    if not 200 <= status < 300 or silent:
                        return status, None
                    raw = response.read(65_537)
                    if len(raw) > 65_536:
                        raise PublicationError("Oversized Firebase response")
                    return status, json.loads(raw)
        except (OSError, HTTPException, ValueError):
            raise PublicationError("Firebase connection or response failed") from None

    def _authenticate(self):
        path = "/v1/accounts:signInWithPassword?" + urlencode({"key": self._api_key})
        status, data = self._request("identitytoolkit.googleapis.com", None, "POST", path, self._credentials)
        if status != 200 or not isinstance(data, dict):
            raise PublicationError(f"Firebase sign-in failed (HTTP {status})")
        try:
            token, expires = data["idToken"], int(data["expiresIn"])
        except (KeyError, ValueError, TypeError, OverflowError):
            raise PublicationError("Invalid Firebase sign-in response") from None
        if not isinstance(token, str) or not token or not 0 < expires <= 86_400:
            raise PublicationError("Invalid Firebase sign-in response")
        self._token, self._expires = token, monotonic() + max(0, expires - 30)

    def _database(self, method, path, body=None):
        for attempt in range(2):
            if monotonic() >= self._expires:
                self._authenticate()
            params = {"auth": self._token}
            if method == "PATCH":
                params["print"] = "silent"
            status, data = self._request(self._host, self._port, method, path + "?" + urlencode(params), body,
                                         silent=method == "PATCH")
            if 200 <= status < 300:
                return data
            if status != 401 or attempt:
                raise PublicationError(f"Firebase activity request failed (HTTP {status})")
            self._expires = 0

    def latest(self):
        return self._database("GET", "/activity/latest.json")

    def publish(self, event):
        updates = {"latest": event, f"events/{event['event_id']}": event}
        if event["stream_seq"] > RETENTION:
            updates[f"events/{event_key(event['stream_seq'] - RETENTION)}"] = None
        self._database("PATCH", "/activity.json", updates)


class ActivityOutbox:
    def __init__(self, connection):
        self.connection = connection
        with connection:
            connection.execute("""CREATE TABLE IF NOT EXISTS activity_stream (
                singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
                stream_id TEXT NOT NULL, published INTEGER NOT NULL
            )""")
            connection.execute("""CREATE TABLE IF NOT EXISTS activity_outbox (
                seq INTEGER PRIMARY KEY AUTOINCREMENT, payload TEXT NOT NULL
            )""")
            connection.execute("INSERT OR IGNORE INTO activity_stream VALUES (1, ?, 0)", (uuid4().hex,))

    def stage(self, events):
        with self.connection:
            self.connection.execute("BEGIN IMMEDIATE")
            count, = self.connection.execute("SELECT COUNT(*) FROM activity_outbox").fetchone()
            accepted = events[:max(0, OUTBOX_LIMIT - count)]
            self.connection.executemany("INSERT INTO activity_outbox (payload) VALUES (?)",
                                        [(json.dumps(event),) for event in accepted])
        return len(events) - len(accepted)

    def publish_next(self, writer):
        # Serialize publication when two processes temporarily share the same local outbox.
        with self.connection:
            self.connection.execute("BEGIN IMMEDIATE")
            row = self.connection.execute("SELECT seq, payload FROM activity_outbox ORDER BY seq LIMIT 1").fetchone()
            if row is None:
                return False
            sequence, payload = row
            stream_id, published = self.connection.execute("SELECT stream_id, published FROM activity_stream").fetchone()
            event = {**json.loads(payload), "stream_id": stream_id, "event_id": event_key(sequence),
                     "stream_seq": sequence}
            latest = writer.latest()
            if latest is None:
                valid = published == 0
            else:
                valid = (isinstance(latest, dict) and latest.get("stream_id") == stream_id
                         and type(latest.get("stream_seq")) is int
                         and latest["stream_seq"] in (published, sequence)
                         and latest.get("event_id") == event_key(latest["stream_seq"]))
            if not valid:
                raise PublicationError("Firebase activity stream does not match the local outbox")
            if latest is not None and latest["stream_seq"] == sequence and latest != event:
                raise PublicationError("Firebase already contains different data for this activity event")
            # A lost PATCH reply can leave the event already committed. Same key and payload are safe to retry.
            writer.publish(event)
            self.connection.execute("DELETE FROM activity_outbox WHERE seq = ?", (sequence,))
            self.connection.execute("UPDATE activity_stream SET published = ? WHERE singleton = 1", (sequence,))
        return True


@dataclass
class PublicationState:
    pending: list = field(default_factory=list)
    reported_drops: int = 0
    retry_at: float = 0.0
    backoff: int = 1


class ActivityPublisher:
    def __init__(self, writer, path: Path, *, buffer_limit=BUFFER_LIMIT):
        if buffer_limit <= 0:
            raise ActivityConfigurationError("The activity buffer size must be positive.")
        self._writer = writer
        self._path = path
        self._queue = Queue(maxsize=buffer_limit)
        self._wake = Event()
        self._closing = Event()
        self._stopped = Event()
        self._shutdown_deadline = 0.0
        self._dropped = 0
        self._thread = Thread(target=self._run, name="activity-publisher", daemon=True)

    def start(self):
        self._thread.start()

    def offer(self, event):
        if self._closing.is_set() or self._stopped.is_set():
            return
        try:
            self._queue.put_nowait(event)
        except Full:
            self._dropped += 1
        self._wake.set()

    def close(self):
        if not self._closing.is_set():
            self._shutdown_deadline = monotonic() + SHUTDOWN_TIMEOUT
            self._closing.set()
            self._wake.set()
        if self._thread.is_alive():
            self._thread.join(max(0, self._shutdown_deadline - monotonic()))
        if self._thread.is_alive():
            LOG.warning("Activity publisher reached its shutdown deadline. Staged events are retained and buffered events may be lost.")

    def _run(self):
        try:
            self._publish_loop()
        except Exception as error:
            LOG.warning("Activity publisher stopped unexpectedly (%s). Staged events are retained and buffered events may be lost.",
                        type(error).__name__)
        finally:
            self._stopped.set()

    def _shutdown_expired(self):
        return self._closing.is_set() and monotonic() >= self._shutdown_deadline

    def _publish_loop(self):
        state = PublicationState()
        initialized = False
        while True:
            try:
                with closing(sqlite3.connect(self._path, timeout=1)) as connection:
                    outbox = ActivityOutbox(connection)
                    initialized = True
                    self._publish_from_outbox(outbox, state)
                return
            except (OSError, sqlite3.Error):
                if not initialized:
                    LOG.warning("Activity publishing disabled. Could not initialize the SQLite outbox. Check ACTIVITY_OUTBOX_PATH and write access.")
                    return
                LOG.warning("Activity outbox unavailable. Check ACTIVITY_OUTBOX_PATH and write access.")
                if self._closing.wait(2):
                    if state.pending or not self._queue.empty():
                        LOG.warning("Activity publisher stopped with unstaged events.")
                    return

    def _stage_events(self, outbox, state):
        while len(state.pending) < BUFFER_LIMIT:
            try:
                state.pending.append(self._queue.get_nowait())
            except Empty:
                break
        if state.pending:
            rejected = outbox.stage(state.pending)
            state.pending.clear()
            if rejected:
                LOG.warning("Activity outbox full. Dropped %d newest events.", rejected)
        dropped = self._dropped
        if dropped != state.reported_drops:
            LOG.warning("Activity input buffer full. Dropped %d events.", dropped - state.reported_drops)
            state.reported_drops = dropped

    def _publish_next(self, outbox, state):
        if monotonic() < state.retry_at:
            return False
        try:
            if outbox.publish_next(self._writer):
                state.backoff = 1
                return True
        except PublicationError:
            LOG.warning("Activity publication delayed. Check Firebase access and stream identity. Staged events retained.")
            state.retry_at = monotonic() + state.backoff
            state.backoff = min(30, state.backoff * 2)
        return False

    def _publish_from_outbox(self, outbox, state):
        while True:
            self._wake.clear()
            self._stage_events(outbox, state)
            if self._shutdown_expired():
                return
            if self._publish_next(outbox, state):
                continue
            if self._closing.is_set() and self._queue.empty():
                return
            self._wake.wait(max(0.05, min(1, state.retry_at - monotonic())))


@contextmanager
def activity_recorder(mode: str):
    publisher = recorder = None
    try:
        enabled = os.getenv("ACTIVITY_PUBLISH_ENABLED", "false").strip().lower()
        if enabled not in ("true", "false", "1", "0"):
            raise ActivityConfigurationError("ACTIVITY_PUBLISH_ENABLED must be true or false.")
        if enabled in ("true", "1"):
            publisher = configured_publisher()
            candidate = ActivityRecorder(publisher.offer, mode)
            publisher.start()
            recorder = candidate
    except ActivityConfigurationError as error:
        LOG.warning("Activity publishing disabled. %s", error)
    except Exception as error:
        LOG.warning("Activity publishing disabled. Publisher startup failed (%s).", type(error).__name__)

    try:
        yield recorder
    finally:
        if publisher is not None:
            try:
                publisher.close()
            except Exception as error:
                LOG.warning("Activity publisher shutdown failed (%s). Staged events are retained.", type(error).__name__)


def configured_publisher():
    settings = []
    for name in ("FIREBASE_DB_URL", "FIREBASE_API_KEY", "FIREBASE_EMAIL", "FIREBASE_PASSWORD"):
        value = os.getenv(name)
        if not value or not value.strip():
            raise ActivityConfigurationError(f"Set {name} to enable activity publication.")
        settings.append(value)
    path = os.getenv("ACTIVITY_OUTBOX_PATH") or "pickup-activity.sqlite3"
    if not path.strip() or "\x00" in path:
        raise ActivityConfigurationError("ACTIVITY_OUTBOX_PATH must be a valid file path.")
    return ActivityPublisher(FirebaseActivityWriter(*settings), Path(path).absolute())
