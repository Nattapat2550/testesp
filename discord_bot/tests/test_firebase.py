import asyncio
import unittest
from contextlib import asynccontextmanager
from unittest.mock import Mock

import aiohttp

from config import FirebaseSettings
from firebase import FirebaseAuthRejected, FirebaseClient, FirebaseError


class Response:
    def __init__(self, status, body=None):
        self.status = status
        self.body = body

    async def json(self):
        if isinstance(self.body, Exception):
            raise self.body
        return self.body


@asynccontextmanager
async def reply(status, body=None):
    await asyncio.sleep(0)
    yield Response(status, body)


SIGN_IN_RESPONSE_ID = "test-id"
REFRESH_RESPONSE_ID = "test-new-id"


def sign_in(token=SIGN_IN_RESPONSE_ID):
    return reply(200, {"idToken": token, "refreshToken": "test-refresh", "expiresIn": "3600"})


def refresh(token=REFRESH_RESPONSE_ID):
    return reply(200, {"id_token": token, "refresh_token": "test-new-refresh", "expires_in": "3600"})


class TestFirebase(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.client = FirebaseClient(FirebaseSettings("test-key", "https://database.invalid/", "test@example.invalid", "test-password"))
        self.client.session = Mock()

    async def test_event_query_is_applied_to_authenticated_read(self):
        self.client.session.post.return_value = sign_in()
        self.client.session.get.return_value = reply(200, {})
        query = {"orderBy": '"$key"', "startAt": '"e0000000000000000001"', "limitToFirst": "100"}
        self.assertEqual(await self.client.get("/activity/events", query=query), {})
        self.client.session.get.assert_called_once_with(
            "https://database.invalid/activity/events.json", params={**query, "auth": "test-id"}, allow_redirects=False,
        )

    async def test_rejected_refresh_signs_in_once_and_retries_the_read(self):
        self.client.session.post.side_effect = [sign_in(), reply(400, {"error": {"message": "INVALID_REFRESH_TOKEN"}}), sign_in("test-renewed")]
        self.client.session.get.side_effect = [reply(401), reply(200, {"ts": 123})]
        with self.assertLogs("firebase", level="WARNING"):
            self.assertEqual(await self.client.get("/status/gateway"), {"ts": 123})

        self.assertEqual(self.client.session.post.call_count, 3)
        self.assertEqual(self.client.id_token, "test-renewed")
        self.assertEqual(self.client.session.get.call_args.kwargs["params"], {"auth": "test-renewed"})

    async def test_permanently_rejected_sign_in_is_bounded(self):
        self.client.session.post.side_effect = [sign_in(), reply(401), reply(400)]
        await self.client.ensure_token()
        self.client.expires_at = 0

        with self.assertLogs("firebase", level="WARNING"):
            for _ in range(3):
                with self.assertRaises(FirebaseAuthRejected):
                    await self.client.get("/status/gateway")
        self.assertIsNone(self.client.id_token)
        self.assertIsNone(self.client.refresh_token)
        self.assertEqual(self.client.session.post.call_count, 3)
        self.client.session.get.assert_not_called()

    async def test_transient_refresh_failure_does_not_clear_tokens_or_sign_in(self):
        self.client.session.post.side_effect = [sign_in(), aiohttp.ClientConnectionError("request details"), reply(503), refresh()]
        await self.client.ensure_token()
        self.client.expires_at = 0

        for reason in ("connection failed", "HTTP 503"):
            with self.assertRaisesRegex(FirebaseError, reason) as error:
                await self.client.get("/status/gateway")
            self.assertNotIn("request details", str(error.exception))
            self.assertEqual(self.client.refresh_token, "test-refresh")

        self.client.session.get.return_value = reply(200, {})
        self.assertEqual(await self.client.get("/status/gateway"), {})
        self.assertTrue(all("securetoken" in call.args[0] for call in self.client.session.post.call_args_list[1:]))

    async def test_malformed_authentication_responses_leave_token_state_unchanged(self):
        self.client.session.post.side_effect = [
            reply(200, ValueError("raw response")), reply(200, {}), sign_in(),
            reply(200, {"id_token": "new-id", "refresh_token": "new-refresh", "expires_in": True}),
            reply(200, {"id_token": "new-id", "refresh_token": "", "expires_in": "3600"}),
            reply(200, {"id_token": chr(0xD800), "refresh_token": "new-refresh", "expires_in": "3600"}),
        ]
        for _ in range(2):
            with self.assertRaises(FirebaseError) as error:
                await self.client.get("/status/gateway")
            self.assertNotIn("raw response", str(error.exception))
            self.assertIsNone(self.client.id_token)
            self.assertEqual(self.client.token_generation, 0)

        await self.client.ensure_token()
        self.client.expires_at = 0
        for _ in range(3):
            with self.assertRaisesRegex(FirebaseError, "invalid authentication fields"):
                await self.client.get("/status/gateway")
            self.assertEqual(self.client.id_token, "test-id")
            self.assertEqual(self.client.refresh_token, "test-refresh")
            self.assertEqual(self.client.token_generation, 1)

    async def test_concurrent_initial_sign_in_and_expired_refresh_are_shared(self):
        self.client.session.post.side_effect = [sign_in(), refresh()]
        self.client.session.get.side_effect = lambda *args, **kwargs: reply(200, "ok")
        for expected_posts in (1, 2):
            results = await asyncio.gather(*(self.client.get("/status/gateway") for _ in range(5)))
            self.assertEqual(results, ["ok"] * 5)
            self.assertEqual(self.client.session.post.call_count, expected_posts)
            self.client.expires_at = 0

    async def test_concurrent_unauthorized_reads_refresh_one_generation_even_if_token_is_unchanged(self):
        self.client.session.post.side_effect = [sign_in(), refresh("test-id")]
        all_first_reads_started = asyncio.Event()
        reads = 0

        @asynccontextmanager
        async def database_reply(*args, **kwargs):
            nonlocal reads
            reads += 1
            if reads <= 3:
                if reads == 3:
                    all_first_reads_started.set()
                await all_first_reads_started.wait()
                yield Response(401)
            else:
                yield Response(200, "ok")

        self.client.session.get.side_effect = database_reply
        async with asyncio.timeout(2):
            results = await asyncio.gather(*(self.client.get("/status/gateway") for _ in range(3)))
        self.assertEqual(results, ["ok"] * 3)
        self.assertEqual(self.client.session.post.call_count, 2)
        self.assertEqual(reads, 6)

    async def test_second_unauthorized_read_does_not_retry_again(self):
        self.client.session.post.side_effect = [sign_in(), refresh()]
        self.client.session.get.side_effect = [reply(401), reply(401)]

        with self.assertRaisesRegex(FirebaseError, "HTTP 401"):
            await self.client.get("/status/gateway")
        self.assertEqual(self.client.session.get.call_count, 2)
        self.assertEqual(self.client.session.post.call_count, 2)

    async def test_firebase_requests_use_https_without_following_redirects(self):
        self.client.session.post.side_effect = [sign_in()]
        self.client.session.get.side_effect = [reply(302)]
        with self.assertRaisesRegex(FirebaseError, "HTTP 302"):
            await self.client.get("/status/gateway")

        for call in (self.client.session.post.call_args, self.client.session.get.call_args):
            self.assertTrue(call.args[0].startswith("https://"))
            self.assertIs(call.kwargs["allow_redirects"], False)

    async def test_invalid_database_json_is_a_recoverable_firebase_error(self):
        self.client.session.post.side_effect = [sign_in()]
        self.client.session.get.side_effect = [reply(200, ValueError("raw response"))]
        with self.assertRaisesRegex(FirebaseError, "invalid JSON"):
            await self.client.get("/status/gateway")
