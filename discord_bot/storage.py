
import json
import sqlite3
from pathlib import Path
from contextlib import closing

DB_PATH = Path(__file__).parent / "alerts.db"


class AlertStorage:
    def __init__(self, db_path=None):
        self.db_path = DB_PATH if db_path is None else Path(db_path).absolute()
        with closing(sqlite3.connect(self.db_path)) as conn:
            with conn:
                conn.execute("""
                    CREATE TABLE IF NOT EXISTS alert_states (
                        key TEXT PRIMARY KEY,
                        abnormal INTEGER NOT NULL
                    )
                """)
                conn.execute("""
                    CREATE TABLE IF NOT EXISTS pending_notifications (
                        id INTEGER PRIMARY KEY AUTOINCREMENT,
                        message TEXT NOT NULL
                    )
                """)
                conn.execute("""
                    CREATE TABLE IF NOT EXISTS monitoring_metadata (
                        key TEXT PRIMARY KEY,
                        value TEXT NOT NULL
                    )
                """)

            # Existing tables can open read-only. Test SQLite's write and journal access
            # using the current header value, then roll back before it reaches the database.
            conn.execute("BEGIN IMMEDIATE")
            version, = conn.execute("PRAGMA user_version").fetchone()
            conn.execute(f"PRAGMA user_version = {version}")
            conn.rollback()

    def load(self):
        with closing(sqlite3.connect(self.db_path)) as conn:
            rows = conn.execute("""
                SELECT key, abnormal
                FROM alert_states
            """).fetchall()

        return {
            key: bool(abnormal)
            for key, abnormal in rows
        }

    def load_metadata(self):
        with closing(sqlite3.connect(self.db_path)) as conn:
            return {key: json.loads(value) for key, value in conn.execute("SELECT key, value FROM monitoring_metadata")}

    def save(self, states, alerts=(), metadata=None):
        with closing(sqlite3.connect(self.db_path)) as conn:
            with conn:
                conn.executemany("""
                    INSERT INTO alert_states (key, abnormal)
                    VALUES (?, ?)
                    ON CONFLICT(key) DO UPDATE SET
                        abnormal = excluded.abnormal
                """, [
                    (key, int(value))
                    for key, value in states.items()
                ])
                conn.executemany(
                    "INSERT INTO pending_notifications (message) VALUES (?)",
                    [(message,) for message in alerts]
                )
                if metadata:
                    conn.executemany("""
                        INSERT INTO monitoring_metadata (key, value) VALUES (?, ?)
                        ON CONFLICT(key) DO UPDATE SET value = excluded.value
                    """, [(key, json.dumps(value, allow_nan=False)) for key, value in metadata.items()])

    def pending(self, limit):
        with closing(sqlite3.connect(self.db_path)) as conn:
            return conn.execute("""
                SELECT id, message FROM pending_notifications
                ORDER BY id LIMIT ?
            """, (limit,)).fetchall()

    def acknowledge(self, through_id):
        with closing(sqlite3.connect(self.db_path)) as conn:
            with conn:
                conn.execute("DELETE FROM pending_notifications WHERE id <= ?", (through_id,))
