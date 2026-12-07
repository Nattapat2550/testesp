import asyncio
import logging
import time
from pathlib import Path

import aiohttp
from dotenv import load_dotenv

from config import ConfigurationError, FirebaseSettings


logger = logging.getLogger(__name__)
AUTH_RETRY_DELAY = 30
REFRESH_REJECTION_CODES = frozenset({
    "INVALID_REFRESH_TOKEN", "TOKEN_EXPIRED", "USER_DISABLED", "USER_NOT_FOUND",
    "PROJECT_NUMBER_MISMATCH",
})


class FirebaseError(Exception):
    pass


class FirebaseAuthRejected(FirebaseError):
    pass


async def response_json(response):
    try:
        return await response.json()
    except (aiohttp.ContentTypeError, ValueError, RecursionError):
        raise FirebaseError("Firebase returned an invalid JSON response") from None


class FirebaseClient:
    def __init__(self, settings=None):
        self.settings = settings if settings is not None else FirebaseSettings.from_env()
        self.db_url = self.settings.db_url.rstrip("/")
        self.id_token = None
        self.refresh_token = None
        self.expires_at = 0
        self.token_generation = 0
        self.sign_in_after = 0
        self.lock = asyncio.Lock()
        self.session = None

    async def start(self):
        self.session = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=10))

    async def close(self):
        if self.session is not None:
            await self.session.close()
            self.session = None

    def update_tokens(self, data, id_field, refresh_field, expiry_field):
        try:
            id_token = data[id_field]
            refresh_token = data[refresh_field]
            lifetime = data[expiry_field]
            valid_tokens = all(
                isinstance(token, str) and token and token.isascii() and token.isprintable() and " " not in token
                for token in (id_token, refresh_token)
            )
            if (
                not valid_tokens
                or not isinstance(lifetime, (int, str)) or isinstance(lifetime, bool)
            ):
                raise ValueError
            lifetime = int(lifetime)
            if lifetime <= 0:
                raise ValueError
            expires_at = time.monotonic() + lifetime - min(60, lifetime / 2)
        except (KeyError, TypeError, ValueError, OverflowError):
            raise FirebaseError("Firebase returned invalid authentication fields") from None

        self.id_token = id_token
        self.refresh_token = refresh_token
        self.expires_at = expires_at
        self.token_generation += 1

    async def authenticate(self):
        if time.monotonic() < self.sign_in_after:
            raise FirebaseAuthRejected("Firebase sign-in is temporarily paused after rejection")

        url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword"
        async with self.session.post(
            url,
            params={"key": self.settings.api_key},
            json={
                "email": self.settings.email,
                "password": self.settings.password,
                "returnSecureToken": True,
            },
            allow_redirects=False,
        ) as response:
            if response.status in (400, 401, 403):
                self.sign_in_after = time.monotonic() + AUTH_RETRY_DELAY
                logger.warning("Firebase sign-in rejected (HTTP %d). Check account and project settings.", response.status)
                raise FirebaseAuthRejected(f"Firebase sign-in rejected (HTTP {response.status})")
            if response.status != 200:
                raise FirebaseError(f"Firebase sign-in failed (HTTP {response.status})")
            data = await response_json(response)

        self.update_tokens(data, "idToken", "refreshToken", "expiresIn")
        logger.info("Firebase authenticated")

    async def refresh(self):
        async with self.session.post(
            "https://securetoken.googleapis.com/v1/token",
            params={"key": self.settings.api_key},
            data={"grant_type": "refresh_token", "refresh_token": self.refresh_token},
            allow_redirects=False,
        ) as response:
            if response.status == 401:
                raise FirebaseAuthRejected("Firebase rejected the refresh token (HTTP 401)")
            if response.status in (400, 403):
                data = await response_json(response)
                error = data.get("error") if isinstance(data, dict) else None
                code = error.get("message") if isinstance(error, dict) else None
                if isinstance(code, str) and code in REFRESH_REJECTION_CODES:
                    raise FirebaseAuthRejected("Firebase rejected the refresh token")
            if response.status != 200:
                raise FirebaseError(f"Firebase refresh failed (HTTP {response.status})")
            data = await response_json(response)

        self.update_tokens(data, "id_token", "refresh_token", "expires_in")
        logger.info("Firebase token refreshed")

    async def ensure_token(self, rejected_generation=None):
        async with self.lock:
            if self.token_generation == rejected_generation:
                self.expires_at = 0

            if self.refresh_token and time.monotonic() >= self.expires_at:
                try:
                    await self.refresh()
                except FirebaseAuthRejected:
                    self.id_token = self.refresh_token = None
                    self.expires_at = 0
                    logger.warning("Firebase refresh token rejected. Attempting sign-in.")

            if self.id_token is None:
                await self.authenticate()

            return self.id_token, self.token_generation

    async def get(self, path, *, query=None):
        if self.session is None:
            raise FirebaseError("Firebase client has not started")

        url = f"{self.db_url}/{path.strip('/')}.json"
        rejected_generation = None
        try:
            for attempt in range(2):
                token, generation = await self.ensure_token(rejected_generation)
                async with self.session.get(url, params={**(query or {}), "auth": token}, allow_redirects=False) as response:
                    if response.status == 200:
                        return await response_json(response)
                    if response.status == 401 and attempt == 0:
                        rejected_generation = generation
                        continue
                    raise FirebaseError(f"Firebase database read failed (HTTP {response.status})")
        except (aiohttp.ClientError, TimeoutError):
            raise FirebaseError("Firebase connection failed") from None


async def main():
    firebase = FirebaseClient()
    try:
        await firebase.start()
        for path in ("/status/gateway", "/telemetry/latest", "/commands/last_ack"):
            data = await firebase.get(path)
            print(f"Read {path}: {'data available' if data else 'empty'}")
    except FirebaseError as error:
        raise SystemExit(str(error)) from None
    finally:
        await firebase.close()


if __name__ == "__main__":
    load_dotenv(Path(__file__).with_name(".env"))
    try:
        asyncio.run(main())
    except ConfigurationError as error:
        raise SystemExit(str(error)) from None
