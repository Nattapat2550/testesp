import os
import stat


BOT_UID = 10001
BOT_GID = 10001
RAILWAY_DB_PATH = "/data/alerts.db"
BOT_PYTHON = "/app/.venv/bin/python"


def prepare_railway_volume():
    for suffix in ("", "-journal", "-wal", "-shm"):
        path = RAILWAY_DB_PATH + suffix
        try:
            file_stat = os.stat(path, follow_symlinks=False)
        except FileNotFoundError:
            continue
        if stat.S_ISREG(file_stat.st_mode) and file_stat.st_uid == 0:
            os.chown(path, BOT_UID, BOT_GID, follow_symlinks=False)
    os.chown("/data", BOT_UID, BOT_GID, follow_symlinks=False)


if __name__ == "__main__":
    db_path = os.environ.get("ALERT_DB_PATH") or "/var/lib/discord-bot/alerts.db"
    if os.getuid() == 0:
        if db_path == RAILWAY_DB_PATH and os.environ.get("RAILWAY_VOLUME_MOUNT_PATH") == "/data":
            prepare_railway_volume()
        os.setgroups([])
        os.setgid(BOT_GID)
        os.setuid(BOT_UID)

    os.environ["ALERT_DB_PATH"] = db_path
    os.execv(BOT_PYTHON, [BOT_PYTHON, "-u", "-B", "/app/main.py"])
