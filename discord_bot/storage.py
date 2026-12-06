
import sqlite3
from pathlib import Path
from contextlib import closing

DB_PATH = Path(__file__).parent / "alerts.db"


class AlertStorage:
    def __init__(self):
        with closing(sqlite3.connect(DB_PATH)) as conn:
            with conn:
                conn.execute("""
                    CREATE TABLE IF NOT EXISTS alert_states (
                        key TEXT PRIMARY KEY,
                        abnormal INTEGER NOT NULL
                    )
                """)

    def load(self):
        with closing(sqlite3.connect(DB_PATH)) as conn:
            rows = conn.execute("""
                SELECT key, abnormal
                FROM alert_states
            """).fetchall()

        return {
            key: bool(abnormal)
            for key, abnormal in rows
        }

    def save(self, states):
        with closing(sqlite3.connect(DB_PATH)) as conn:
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
