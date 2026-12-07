FROM python:3.14-slim

COPY --from=ghcr.io/astral-sh/uv:0.13.12 /uv /usr/local/bin/uv
WORKDIR /app

COPY .python-version pyproject.toml uv.lock README.md ./
RUN uv --no-cache sync --locked --no-dev --no-install-project --no-python-downloads --no-build \
    && groupadd --gid 10001 discordbot \
    && useradd --uid 10001 --gid discordbot --no-create-home --home-dir /var/lib/discord-bot discordbot \
    && install -d -m 0700 -o discordbot -g discordbot /var/lib/discord-bot
COPY config.py firebase.py main.py monitor.py observations.py storage.py telemetry.py ./
COPY docker_entrypoint.py /usr/local/bin/discord-bot-entrypoint.py

ENV HOME=/var/lib/discord-bot
USER 10001:10001
ENTRYPOINT ["/usr/local/bin/python", "-I", "-S", "-B", "/usr/local/bin/discord-bot-entrypoint.py"]
CMD ["/app/.venv/bin/python", "-u", "-B", "main.py"]
