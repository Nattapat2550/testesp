FROM python:3.14-slim

COPY --from=ghcr.io/astral-sh/uv:0.13.12 /uv /usr/local/bin/uv
WORKDIR /app

COPY .python-version pyproject.toml uv.lock README.md ./
RUN uv --no-cache sync --locked --no-dev --no-install-project --no-python-downloads

COPY config.py firebase.py main.py monitor.py observations.py storage.py telemetry.py ./

CMD ["/app/.venv/bin/python", "-u", "-B", "main.py"]
