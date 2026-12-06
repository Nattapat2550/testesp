
import os
import asyncio

import aiohttp
from dotenv import load_dotenv

load_dotenv()

API_KEY = os.getenv("FIREBASE_API_KEY")
DB_URL = os.getenv("FIREBASE_DB_URL")
EMAIL = os.getenv("FIREBASE_EMAIL")
PASSWORD = os.getenv("FIREBASE_PASSWORD")


async def main():
    if not all([API_KEY, DB_URL, EMAIL, PASSWORD]):
        raise RuntimeError("Missing Firebase configuration")

    timeout = aiohttp.ClientTimeout(total=10)

    async with aiohttp.ClientSession(timeout=timeout) as session:

        # Authenticate with Firebase
        auth_url = (
            "https://identitytoolkit.googleapis.com"
            "/v1/accounts:signInWithPassword"
        )

        async with session.post(
            auth_url,
            params={"key": API_KEY},
            json={
                "email": EMAIL,
                "password": PASSWORD,
                "returnSecureToken": True
            }
        ) as response:
            if response.status != 200:
                print(f"Authentication failed: {response.status}")
                return

            data = await response.json()
            token = data["idToken"]

        print("Firebase authentication successful!")

        # Read Gateway status
        url = f"{DB_URL.rstrip('/')}/status/gateway.json"

        async with session.get(
            url,
            params={"auth": token}
        ) as response:
            if response.status != 200:
                print(f"Database read failed: {response.status}")
                return

            data = await response.json()
            print("Gateway status:", data)


if __name__ == "__main__":
    asyncio.run(main())
