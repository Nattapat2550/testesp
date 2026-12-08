import io
import unittest
from email.message import Message
from urllib.error import HTTPError
from urllib.request import HTTPSHandler, Request, build_opener
from urllib.response import addinfourl
from unittest.mock import patch

import firebase_http


class RedirectingHTTPS(HTTPSHandler):
    def __init__(self):
        super().__init__()
        self.urls = []

    def https_open(self, request):
        self.urls.append(request.full_url)
        headers = Message()
        headers["Location"] = "https://redirect.invalid/"
        response = addinfourl(io.BytesIO(), headers, request.full_url, 302)
        response.msg = "Found"
        return response


class FirebaseHTTPTests(unittest.TestCase):
    def test_rejects_unsafe_database_roots_and_empty_credentials(self):
        for url in (
            "http://db.example", "https://", "https://name:password@db.example",
            "https://db.example/path", "https://db.example?key=value",
            "https://db.example#", "https://db.example:0", "https://db.example\n",
        ):
            with self.subTest(url=url), self.assertRaisesRegex(ValueError, "HTTPS database root"):
                firebase_http.require_config(url, "fixture-token", "", "", "")
        with self.assertRaisesRegex(ValueError, "Set FIREBASE_AUTH_TOKEN"):
            firebase_http.database_url("https://db.example", "/camera/latest", "")
        firebase_http.require_config("https://db.example", "", "key", "user@example.test", "password")

    def test_authenticated_database_path_retains_existing_schema(self):
        self.assertEqual(
            firebase_http.database_url("https://db.example/", "/camera/latest", "fixture + token"),
            "https://db.example/camera/latest.json?auth=fixture+%2B+token",
        )

    def test_plaintext_and_redirects_are_rejected_before_credentials_can_be_forwarded(self):
        redirect = RedirectingHTTPS()
        with patch.object(firebase_http, "_opener", build_opener(redirect, firebase_http._RejectRedirects())):
            with self.assertRaisesRegex(ValueError, "Expected an HTTPS URL"):
                firebase_http.open_https(Request("http://database.invalid/"), timeout=1)
            self.assertEqual(redirect.urls, [])
            url = "https://database.invalid/camera/latest.json?auth=fixture-token"
            with self.assertRaises(HTTPError) as error:
                firebase_http.open_https(Request(url), timeout=1)
            self.assertEqual(error.exception.code, 302)
            self.assertEqual(redirect.urls, [url])
