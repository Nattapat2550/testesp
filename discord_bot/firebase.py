
import os
import time
import asyncio

import aiohttp
from dotenv import load_dotenv

load_dotenv()


class FirebaseError(Exception):
    pass


class FirebaseClient:
    def __init__(self):
        self.api_key = os.getenv("FIREBASE_API_KEY")
        self.db_url = os.getenv("FIREBASE_DB_URL")
        self.email = os.getenv("FIREBASE_EMAIL")
        self.password = os.getenv("FIREBASE_PASSWORD")

        if not all([
            self.api_key,
            self.db_url,
            self.email,
            self.password
        ]):
            raise RuntimeError("Missing Firebase configuration")

        self.db_url = self.db_url.rstrip("/")

        self.id_token = None
        self.refresh_token = None
        self.expires_at = 0

        self.lock = asyncio.Lock()
        self.session = None

    async def start(self):
        self.session = aiohttp.ClientSession(
            timeout=aiohttp.ClientTimeout(total=10)
        )

    async def close(self):
        if self.session:
            await self.session.close()
            self.session = None

    async def authenticate(self):
        url = (
            "https://identitytoolkit.googleapis.com"
            "/v1/accounts:signInWithPassword"
        )

        async with self.session.post(
            url,
            params={"key": self.api_key},
            json={
                "email": self.email,
                "password": self.password,
                "returnSecureToken": True
            }
        ) as response:

            if response.status != 200:
                raise FirebaseError(
                    f"Authentication failed: {response.status}"
                )

            data = await response.json()

        self.id_token = data["idToken"]
        self.refresh_token = data["refreshToken"]

        self.expires_at = (
            time.monotonic() + int(data["expiresIn"]) - 60
        )

        print("Firebase authenticated")

    async def refresh(self):
        url = "https://securetoken.googleapis.com/v1/token"

        async with self.session.post(
            url,
            params={"key": self.api_key},
            data={
                "grant_type": "refresh_token",
                "refresh_token": self.refresh_token
            }
        ) as response:

            if response.status != 200:
                raise FirebaseError(
                    f"Token refresh failed: {response.status}"
                )

            data = await response.json()

        self.id_token = data["id_token"]
        self.refresh_token = data["refresh_token"]

        self.expires_at = (
            time.monotonic() + int(data["expires_in"]) - 60
        )

        print("Firebase token refreshed")

    async def ensure_token(self):
        async with self.lock:

            if not self.id_token:
                await self.authenticate()

            elif time.monotonic() >= self.expires_at:
                await self.refresh()

            return self.id_token

    async def get(self, path):
        if self.session is None:
            raise FirebaseError("Firebase client has not started")

        url = f"{self.db_url}/{path.strip('/')}.json"

        try:
            for attempt in range(2):
                token = await self.ensure_token()

                async with self.session.get(
                    url,
                    params={"auth": token}
                ) as response:

                    if response.status == 200:
                        return await response.json()

                    if response.status == 401 and attempt == 0:
                        async with self.lock:
                            if self.id_token == token:
                                self.expires_at = 0
                        continue

                    raise FirebaseError(
                        f"Database read failed: {response.status}"
                    )

        except (aiohttp.ClientError, asyncio.TimeoutError):
            raise FirebaseError(
                "Firebase connection failed"
            ) from None


async def main():
    firebase = FirebaseClient()

    try:
        await firebase.start()

        status = await firebase.get("/status/gateway")
        print("Gateway status:", status)

        telemetry = await firebase.get("/telemetry/latest")
        print("Telemetry:", telemetry)

        ack = await firebase.get("/commands/last_ack")
        print("Last ACK:", ack)

    except FirebaseError as error:
        print(error)

    finally:
        await firebase.close()


if __name__ == "__main__":
    asyncio.run(main())
